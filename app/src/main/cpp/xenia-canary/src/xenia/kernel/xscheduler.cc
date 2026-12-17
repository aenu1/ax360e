/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xscheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "xenia/base/assert.h"
#include "xenia/base/clock.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/mutex.h"
#include "xenia/base/platform.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/backend/backend.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xobject.h"
#include "xenia/kernel/xthread.h"

#if XE_PLATFORM_WIN32
#include "xenia/kernel/kernel.h"
#include "xenia/base/platform_win.h"
#endif

DEFINE_bool(guest_scheduler, true,
            "Runs guest threads the way the Xbox 360 kernel does: one thread "
            "per guest CPU, highest priority first, equal priorities rotating "
            "every 20ms. Off = every guest thread runs on its own host thread "
            "at the same time.",
            "Kernel");
#if XE_PLATFORM_WIN32
DEFINE_bool(
    sched_async_preempt, true,
    "Lets the guest scheduler suspend a thread that is stuck in a loop without "
    "safe points when it has to hand its CPU over.",
    "Kernel");
#else
DEFINE_bool(
    sched_async_preempt, false,
    "Lets the guest scheduler suspend a thread that is stuck in a loop without "
    "safe points when it has to hand its CPU over.",
    "Kernel");
#endif

DEFINE_bool(sched_trace, false,
            "Logs every decision of the guest scheduler.", "Kernel");
DEFINE_string(
    sched_trace_path, "",
    "With sched_trace: writes the trace to this file at once (the xenia log "
    "reorders and drops lines under load) instead of the log.",
    "Kernel");
DEFINE_int32(
    sched_starve_ms, 250,
    "With the guest scheduler: a thread that stays ready for this many "
    "milliseconds without getting its CPU because a higher-priority thread "
    "keeps running there is boosted to the top of the dynamic priority range "
    "and decays back to its own priority one level per time slice. 0 = off.",
    "Kernel");
DEFINE_bool(
    sched_yield_to_lower, false,
    "With the guest scheduler: NtYieldExecution and a zero-timeout "
    "KeDelayExecutionThread hand the CPU to the best ready thread even when "
    "its priority is lower than the caller's, as on the real console. Off: "
    "only a thread of equal or higher priority takes over.",
    "Kernel");
DEFINE_int32(
    sched_dump_interval_ms, 0,
    "With the guest scheduler: every N milliseconds write where every guest "
    "thread is (scheduler state, kernel object it waits on, guest call stack, "
    "guest instruction it is executing) to the log. 0 = off.",
    "Kernel");
DEFINE_string(
    sched_watch, "",
    "With sched_dump_interval_ms: guest addresses (hex, comma separated) whose "
    "first 64 bytes are written in every dump. They must be committed memory.",
    "Kernel");
DEFINE_uint32(
    sched_sample_handle, 0,
    "With sched_dump_interval_ms: only sample the guest thread with this "
    "handle (its guest call stack), instead of dumping every thread.",
    "Kernel");

namespace xe {
namespace kernel {

namespace {

// 让出请求等 CPU 占有者走到安全点的时间；过了就把占有者就地挂起。
constexpr uint64_t kCooperativeGraceMs = 1;
// 就绪线程等一个没法挂起的占有者（它在宿主调用里）的时间；过了就
// 和它并排跑。
constexpr uint64_t kDetachGuardPreemptMs = 3;
constexpr uint64_t kDetachGuardSliceMs = 6;
// 停靠的线程在条件变量上无超时地等；这个值只是给漏掉通知的情况兜底。
constexpr uint64_t kWaitWatchdogMs = 1000;
// 拆冻结世界的那条线程在判定锁的占有者已被冻结之前，等一个活着的
// 调度器锁占有者的时间。
constexpr uint64_t kTeardownWaitMs = 2;
constexpr uint64_t kTeardownDetectLimitMs = 100;
// 防饿死加成把线程提到这里：动态区间的顶端，实时区间之下。
constexpr int32_t kStarvationBoostPriority = Scheduler::kRealtimePriority - 1;

using cpu::backend::GuestHookReason;

std::mutex g_trace_mutex;
FILE* g_trace_file = nullptr;

// 调用时需持有调度器锁。行的先后就是真实的事件先后。
void Trace(const std::string& line) {
  if (cvars::sched_trace_path.empty()) {
    XELOGI("{}", line);
    return;
  }
  std::lock_guard<std::mutex> lock(g_trace_mutex);
  if (!g_trace_file) {
    g_trace_file = xe::filesystem::OpenFile(cvars::sched_trace_path, "a");
    if (!g_trace_file) {
      return;
    }
  }
  fwrite(line.data(), 1, line.size(), g_trace_file);
  fputc('\n', g_trace_file);
  fflush(g_trace_file);
}

uint64_t HostTimeNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

// 模拟器启动时所在那一拍的宿主时间。
uint64_t TickOriginNs() {
  static const uint64_t origin = HostTimeNs();
  return origin;
}

}  // namespace

bool SchedulerTraceEnabled() { return cvars::sched_trace; }

bool SavestateFreezeActive(KernelState* kernel_state) {
  if (!kernel_state) {
    return false;
  }
  auto* backend = kernel_state->emulator()->processor()->backend();
  auto* flag = backend ? backend->savestate_park_flag() : nullptr;
  return flag && flag->load(std::memory_order_acquire) != 0;
}

void SchedMutex::lock() {
  uint32_t spins = 0;
  while (!try_lock()) {
    ++spins;
    if (spins < 64) {
#if XE_PLATFORM_WIN32
      YieldProcessor();
#elif XE_ARCH_AMD64 == 1
      __builtin_ia32_pause();
#elif XE_ARCH_ARM64 == 1
      asm volatile("yield");
#endif
    } else if (spins < 2048) {
      xe::threading::MaybeYield();
    } else {
      // 要睡而不是只让出：被调出去的、宿主优先级更低的占有者必须拿回
      // 这个处理器。
      xe::threading::Sleep(std::chrono::milliseconds(1));
    }
  }
}

Scheduler* Scheduler::current_ = nullptr;

uint64_t Scheduler::TickIndexOf(uint64_t t_ns) {
  const uint64_t origin = TickOriginNs();
  return t_ns > origin ? (t_ns - origin) / uint64_t(kClockTickNs) : 0;
}

uint64_t Scheduler::TickDeadlineNs(uint32_t ticks) {
  return TickOriginNs() +
         (TickIndexOf(HostTimeNs()) + ticks) * uint64_t(kClockTickNs);
}

uint64_t Scheduler::TickEndAfterNs(uint64_t t_ns) {
  return TickOriginNs() +
         (TickIndexOf(t_ns) + 1) * uint64_t(kClockTickNs);
}

Scheduler::Scheduler(KernelState* kernel_state)
    : kernel_state_(kernel_state), enabled_(cvars::guest_scheduler) {
  current_ = this;
  cpu::backend::SetGuestHook(&Scheduler::GuestHook);
  if (cvars::sched_dump_interval_ms > 0) {
    dump_thread_ = std::thread([this]() { DumpThread(); });
  }
}

Scheduler::~Scheduler() {
  if (tick_started_) {
    stop_.store(true);
    tick_thread_.join();
  }
  if (dump_thread_.joinable()) {
    stop_.store(true);
    dump_thread_.join();
  }
  if (current_ == this) {
    cpu::backend::SetGuestHook(nullptr);
    current_ = nullptr;
  }
}

void Scheduler::DumpThread() {
  xe::threading::set_name("XenonSchedDump");
  uint64_t next_ms = Clock::QueryHostUptimeMillis() + 1000;
  while (!stop_.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (stop_.load(std::memory_order_acquire)) {
      break;
    }
    const uint64_t now_ms = Clock::QueryHostUptimeMillis();
    if (now_ms >= next_ms) {
      next_ms = now_ms + uint64_t(cvars::sched_dump_interval_ms);
      DumpThreads();
    }
  }
}

// 由 JIT 在它所涉及的那个 guest 线程上调用。
void Scheduler::GuestHook(void* guest_context, uint32_t reason) {
  Scheduler* scheduler = current_;
  if (!scheduler || !scheduler->enabled_) {
    return;
  }
  XThread* thread = XThread::GetCurrentThread();
  if (!thread || !thread->is_guest_thread()) {
    return;
  }
  switch (static_cast<GuestHookReason>(reason)) {
    case GuestHookReason::kFreezePark:
      scheduler->ThreadBlocked(thread);
      break;
    case GuestHookReason::kFreezeResume:
      scheduler->ThreadThawed(thread);
      break;
    case GuestHookReason::kSchedCheck:
      scheduler->CheckPoint(thread, thread->SchedParkKind());
      break;
  }
}

void Scheduler::Register(XThread* thread) {
  // 调度器关着时线程表只给诊断转储用。
  if (!enabled_ && cvars::sched_dump_interval_ms <= 0) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  if (std::find(threads_.begin(), threads_.end(), thread) == threads_.end()) {
    threads_.push_back(thread);
  }
  if (enabled_ && thread->is_guest_thread()) {
    EnsureStartedLocked();
  }
}

void Scheduler::Unregister(XThread* thread) {
  if (!enabled_ && cvars::sched_dump_interval_ms <= 0) return;
  auto lock = AcquireForTeardown();
  if (thread->sched_.state != XThreadSchedState::kNone) {
    RemoveLocked(thread);
  }
  auto it = std::find(threads_.begin(), threads_.end(), thread);
  if (it != threads_.end()) {
    threads_.erase(it);
  }
}

std::unique_lock<SchedMutex> Scheduler::AcquireForTeardown() {
  std::unique_lock<SchedMutex> lock(mutex_, std::try_to_lock);
  if (lock.owns_lock()) {
    return lock;
  }
  if (!XThread::IsInThread() && SavestateFreezeActive(kernel_state_)) {
    // 这个线程正在拆一个冻结世界（为了读档而终止 title）。锁可能被一个
    // 在调度器调用中途被冻结或杀掉的 guest 线程持有：它永远不会释放。
    // 活着的占有者只会持锁几微秒。
    const uint64_t start_ms = Clock::QueryHostUptimeMillis();
    while (!lock.owns_lock()) {
      const uint64_t waited_ms = Clock::QueryHostUptimeMillis() - start_ms;
      if (waited_ms >= kTeardownDetectLimitMs) {
        break;
      }
      if (waited_ms >= kTeardownWaitMs &&
          frozen_.load(std::memory_order_acquire)) {
        BeginTeardown();
        break;
      }
      xe::threading::MaybeYield();
      if (lock.try_lock()) {
        break;
      }
    }
  }
  // 重试循环里可能已经拿到了锁；unique_lock 对已持有的锁再上锁会抛异常。
  if (!lock.owns_lock()) {
    lock.lock();
  }
  return lock;
}

void Scheduler::BeginTeardown() {
  teardown_.store(true, std::memory_order_release);
  // 已经进了数据结构的那一拍允许跑完；从现在起到冻结者放行世界之前，
  // 拍都待在外面。
  while (tick_busy_.load(std::memory_order_acquire)) {
    xe::threading::MaybeYield();
  }
  mutex_.abandon();
}

bool Scheduler::EnsureStartedLocked() {
  if (tick_started_) {
    return true;
  }
  tick_started_ = true;
  try {
    tick_thread_ = std::thread([this]() { TickThread(); });
  } catch (const std::system_error&) {
    tick_started_ = false;
    XELOGE("guest scheduler: could not start the clock tick thread");
  }
  return tick_started_;
}

void Scheduler::TickThread() {
  xe::threading::set_name("XenonSched");
  constexpr uint64_t kHalfTickNs = uint64_t(kClockTickNs / 2);
  const uint64_t origin = TickOriginNs();
  uint64_t next_half = (HostTimeNs() - origin) / kHalfTickNs + 1;
  while (!stop_.load(std::memory_order_acquire)) {
    // 每拍醒两次：每拍刚过一次、拍中间一次；刚在一拍之后就拿到 CPU 的
    // 线程下一拍照样计费。
    const int64_t wait_ns =
        int64_t(origin + next_half * kHalfTickNs) - int64_t(HostTimeNs());
    if (wait_ns > 0) {
      xe::threading::NanoSleepPrecise(wait_ns);
    }
    if (stop_.load(std::memory_order_acquire)) {
      break;
    }
    tick_busy_.store(true, std::memory_order_release);
    Tick();
    tick_busy_.store(false, std::memory_order_release);
    // 不要去补调试器停下来期间丢掉的拍。
    const uint64_t now_half = (HostTimeNs() - origin) / kHalfTickNs;
    next_half = std::max(next_half + 1, now_half);
  }
}

// ---------------------------------------------------------------------------
// 就绪链表 / CPU 归属（均需持有 mutex_）
// ---------------------------------------------------------------------------

int Scheduler::IndexOfBestReady(uint8_t cpu) const {
  int best = -1;
  for (int i = int(ready_.size()) - 1; i >= 0; --i) {
    XThread* t = ready_[i];
    if (t->sched_.cpu != cpu) {
      continue;
    }
    if (best < 0 || t->priority_ > ready_[best]->priority_ ||
        (t->priority_ == ready_[best]->priority_ &&
         t->sched_.seq < ready_[best]->sched_.seq)) {
      best = i;
    }
  }
  return best;
}

XThread* Scheduler::BestReady(uint8_t cpu) const {
  int i = IndexOfBestReady(cpu);
  return i < 0 ? nullptr : ready_[i];
}

XThread* Scheduler::BestDetached(uint8_t cpu) const {
  XThread* best = nullptr;
  for (XThread* t : threads_) {
    if (t->sched_.state != XThreadSchedState::kDetached ||
        t->sched_.cpu != cpu) {
      continue;
    }
    if (!best || t->priority_ > best->priority_) {
      best = t;
    }
  }
  return best;
}

void Scheduler::DropReady(XThread* thread) {
  auto it = std::find(ready_.begin(), ready_.end(), thread);
  if (it != ready_.end()) {
    ready_.erase(it);
  }
  // 离开就绪链表：这一段连续就绪到此为止。
  thread->sched_.ready_since_ms = 0;
}

void Scheduler::PushReadyLocked(XThread* thread) {
  auto& s = thread->sched_;
  s.state = XThreadSchedState::kReady;
  s.seq = ++next_seq_;
  s.ready_since_ms = Clock::QueryHostUptimeMillis();
  thread->SetJitFlag(0);
  ready_.push_back(thread);
}

void Scheduler::Wake(XThread* thread) {
  // 所有停靠的线程共用一个条件变量。
  cv_.notify_all();
  if (thread->sched_.async_held) {
    thread->sched_.async_held = false;
    if (thread->thread()) {
      thread->thread()->Resume(nullptr);
    }
  }
}

void Scheduler::SetOwnerLocked(uint8_t cpu, XThread* thread) {
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] cpu{} <- {:08X} (prio {}) t={:X}",
                      Clock::QueryHostUptimeMillis(), cpu, thread->handle(),
                      thread->priority_, xe::threading::current_thread_id()));
  }
  cpu_owner_[cpu] = thread;
  auto& s = thread->sched_;
  s.state = XThreadSchedState::kRunning;
  s.yield_wanted = false;
  s.quantum_end = false;
  s.unresponsive = false;
  s.account_ns = HostTimeNs();
  s.charged_tick = TickIndexOf(s.account_ns);
  thread->SetJitFlag(0);
  // 之前和占有者并排跑着的线程重新排队。
  for (XThread* t : threads_) {
    if (t != thread && t->sched_.state == XThreadSchedState::kDetached &&
        t->sched_.cpu == cpu) {
      t->SetJitFlag(1);
    }
  }
  Wake(thread);
  RefreshReadyLocked(cpu);
}

// |cpu| 的占有者走了：把 CPU 交给等它的最该跑的线程。
void Scheduler::FillCpu(uint8_t cpu) {
  if (cpu_owner_[cpu]) {
    return;
  }
  XThread* next = BestReady(cpu);
  XThread* detached = BestDetached(cpu);
  if (next && detached && detached->priority_ > next->priority_) {
    // 它本来就在执行；接着跑，只是现在成了占有者。
    SetOwnerLocked(cpu, detached);
    return;
  }
  if (next) {
    DropReady(next);
    SetOwnerLocked(cpu, next);
  } else if (detached) {
    SetOwnerLocked(cpu, detached);
  } else {
    RefreshReadyLocked(cpu);
  }
}

void Scheduler::DumpLocked(const char* what) {
  if (!cvars::sched_trace) {
    return;
  }
  std::string line = fmt::format("[{}] {} owners",
                                 Clock::QueryHostUptimeMillis(), what);
  for (int cpu = 0; cpu < kCpuCount; ++cpu) {
    fmt::format_to(std::back_inserter(line), " cpu{}={:08X}", cpu,
                   cpu_owner_[cpu] ? cpu_owner_[cpu]->handle() : 0);
  }
  for (XThread* t : threads_) {
    if (t->is_guest_thread()) {
      auto& s = t->sched_;
      fmt::format_to(std::back_inserter(line),
                     " | {:08X} st{} cpu{} q{} p{}{}{}", t->handle(),
                     int(s.state), s.cpu, s.quantum, t->priority_,
                     s.yield_wanted ? " yield" : "", s.unresponsive ? " slow" : "");
    }
  }
  Trace(line);
}

void Scheduler::DumpForDiagnostics(const char* what) {
  std::unique_lock<SchedMutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    XELOGE("guest scheduler: {} (scheduler lock busy)", what);
    return;
  }
  static const char* kStateNames[] = {"none", "running", "ready", "detached",
                                      "blocked"};
  static const char* kWaitNames[] = {"kernel", "safe point", "export exit"};
  std::string owners = fmt::format("guest scheduler: {} owners", what);
  for (int cpu = 0; cpu < kCpuCount; ++cpu) {
    fmt::format_to(std::back_inserter(owners), " cpu{}={:08X}", cpu,
                   cpu_owner_[cpu] ? cpu_owner_[cpu]->handle() : 0);
  }
  XELOGE("{}", owners);
  for (XThread* thread : threads_) {
    if (!thread->is_guest_thread()) {
      continue;
    }
    auto& s = thread->sched_;
    XELOGE(
        "guest scheduler:   {:08X} state={} cpu={} prio={}/{} quantum={} "
        "depth={} jit={} parked={} waiting={} kind={} abort={} "
        "yield(wanted={} slice={} exit={} asked {}ms ago) step_aside={} "
        "unresponsive={} dispatch_irql={} no_preempt={} host_suspended={}",
        thread->handle(), kStateNames[s.state], int(s.cpu), thread->priority_,
        thread->base_priority_, s.quantum, thread->HostCallDepth(),
        thread->jit_flag(), thread->SchedParked(), s.waiting,
        kWaitNames[static_cast<int>(s.wait_kind)], s.abort_wait,
        s.yield_wanted, s.yield_for_slice, s.yield_for_exit,
        s.yield_req_ms
            ? Clock::QueryHostUptimeMillis() - s.yield_req_ms
            : uint64_t(0),
        s.step_aside, s.unresponsive, thread->AtDispatchIrql(), s.no_preempt,
        s.host_suspended);
  }
}

namespace {

// 调度器状态的快照：在调度器锁下采集，其余工作都在锁外做。
struct ThreadSnapshot {
  XThread* thread;
  XThreadSchedState::State state;
  uint8_t cpu;
  int32_t priority;
  int32_t base_priority;
  int32_t quantum;
  bool waiting;
  SchedWaitKind wait_kind;
  XObject::Type wait_type;
  uint32_t wait_object_ptr;
};

const char* ObjectTypeName(XObject::Type type) {
  switch (type) {
    case XObject::Type::Event:
      return "event";
    case XObject::Type::Mutant:
      return "mutant";
    case XObject::Type::Semaphore:
      return "semaphore";
    case XObject::Type::Timer:
      return "timer";
    case XObject::Type::Thread:
      return "thread";
    case XObject::Type::IOCompletion:
      return "io completion";
    case XObject::Type::File:
      return "file";
    case XObject::Type::Session:
      return "session";
    case XObject::Type::Socket:
      return "socket";
    case XObject::Type::Device:
      return "device";
    default:
      return "object";
  }
}

// 读 guest 内存里连续的字，写成十六进制。地址所在的页没提交时返回 false：
// 诊断参数是随手填的，不能让它把进程弄崩。
bool FormatGuestWords(xe::Memory* memory, uint32_t address, size_t count,
                      std::string* out) {
  xe::HeapAllocationInfo info = {};
  auto* heap = memory->LookupHeap(address);
  if (!heap || !heap->QueryRegionInfo(address, &info) ||
      !(info.state & xe::kMemoryAllocationCommit)) {
    return false;
  }
  const size_t available =
      (info.base_address + info.region_size - address) / sizeof(uint32_t);
  const size_t words = std::min(count, available);
  for (size_t n = 0; n < words; ++n) {
    fmt::format_to(std::back_inserter(*out), " {:08X}",
                   xe::load_and_swap<uint32_t>(
                       memory->TranslateVirtual(address + uint32_t(n * 4))));
  }
  return true;
}

bool SampleHostThread(XThread* thread, uint64_t* host_pc, uint64_t* host_sp,
                      std::vector<uint64_t>* stack_words);

#if XE_PLATFORM_WIN32
// 主程序模块在宿主里的地址范围：栈上落在其中的字是程序里的返回地址。
void GetMainModuleRange(uintptr_t* base, uintptr_t* end) {
  HMODULE module = nullptr;
  if (!GetModuleHandleEx(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCTSTR>(&SampleHostThread), &module)) {
    *base = *end = 0;
    return;
  }
  auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
  auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
      reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
  *base = reinterpret_cast<uintptr_t>(module);
  *end = *base + nt->OptionalHeader.SizeOfImage;
}
#endif

// 挂起宿主线程一小会儿，抄下它的指令指针和栈上的字（x64）。调用者随后把
// 落在 JIT 代码里的地址换算成 guest 地址。
// 被挂起的线程可能正攥着任何一把宿主锁（比如 CRT 堆锁），所以从挂起到恢复
// 之间只做栈上的内存读写和不会分配内存的系统调用。
bool SampleHostThread(XThread* thread, uint64_t* host_pc, uint64_t* host_sp,
                      std::vector<uint64_t>* stack_words) {
#if XE_PLATFORM_WIN32
  auto* host_thread = thread->thread();
  if (!host_thread) {
    return false;
  }
  HANDLE handle = static_cast<HANDLE>(host_thread->native_handle());
  if (!handle || SuspendThread(handle) == static_cast<DWORD>(-1)) {
    return false;
  }
  constexpr size_t kMaxWords = 256;
  uint64_t words[kMaxWords];
  size_t count = 0;
  CONTEXT context = {};
  context.ContextFlags = CONTEXT_CONTROL;
  const bool ok = GetThreadContext(handle, &context) != 0;
  if (ok) {
    *host_pc = context.Rip;
    *host_sp = context.Rsp;
    MEMORY_BASIC_INFORMATION info = {};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(context.Rsp), &info,
                     sizeof(info)) &&
        info.State == MEM_COMMIT) {
      const size_t available =
          reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize -
          context.Rsp;
      count = std::min(available / sizeof(uint64_t), kMaxWords);
      const auto* source = reinterpret_cast<const uint64_t*>(context.Rsp);
      for (size_t n = 0; n < count; ++n) {
        words[n] = source[n];
      }
    }
  }
  ResumeThread(handle);
  stack_words->assign(words, words + count);
  return ok;
#else
  return false;
#endif
}

}  // namespace

void Scheduler::DumpThreads() {
  // 查模块要拿全局锁；冻结者拿着它的时候不去抢，这一轮不采样。
  auto global = global_critical_region::TryAcquire();
  if (!global.owns_lock()) {
    return;
  }
  const bool sampling = cvars::sched_sample_handle != 0;
  static const char* kStateNames[] = {"none", "running", "ready", "detached",
                                      "blocked"};
  static const char* kWaitNames[] = {"kernel", "safe point", "export exit"};
  std::vector<ThreadSnapshot> snapshots;
  uint32_t owners[kCpuCount] = {};
  {
    std::unique_lock<SchedMutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      return;
    }
    for (int cpu = 0; cpu < kCpuCount; ++cpu) {
      owners[cpu] = cpu_owner_[cpu] ? cpu_owner_[cpu]->handle() : 0;
    }
    for (XThread* thread : threads_) {
      if (!thread->is_guest_thread()) {
        continue;
      }
      if (sampling && thread->handle() != cvars::sched_sample_handle) {
        continue;
      }
      auto& s = thread->sched_;
      ThreadSnapshot snapshot = {};
      snapshot.thread = thread;
      snapshot.state = s.state;
      snapshot.cpu = s.cpu;
      snapshot.priority = thread->priority_;
      snapshot.base_priority = thread->base_priority_;
      snapshot.quantum = s.quantum;
      snapshot.waiting = s.waiting;
      snapshot.wait_kind = s.wait_kind;
      snapshot.wait_object_ptr = s.wait_object ? s.wait_object->guest_object() : 0;
      snapshot.wait_type =
          s.wait_object ? s.wait_object->type() : XObject::Type::Undefined;
      snapshots.push_back(snapshot);
    }
  }
  auto* processor = kernel_state_->emulator()->processor();
  auto* backend = processor->backend();
  auto* memory = kernel_state_->memory();
  if (sampling) {
    for (const ThreadSnapshot& snapshot : snapshots) {
      XThread* thread = snapshot.thread;
      auto* context = thread->thread_state()->context();
      std::string line;
      std::vector<uint64_t> stack_words;
      if (snapshot.state != XThreadSchedState::kNone) {
        uint64_t host_pc = 0;
        uint64_t host_sp = 0;
        if (SampleHostThread(thread, &host_pc, &host_sp, &stack_words)) {
          const auto to_guest = [backend, thread](uint64_t host_address) -> uint32_t {
            return thread->InJitCode(host_address)
                       ? backend->savestate_host_lr_to_guest_pc(host_address)
                       : 0;
          };
          uint32_t last = to_guest(host_pc);
          if (last) {
            line = fmt::format("{:08X}", last);
          }
          int shown = 0;
          for (uint64_t word : stack_words) {
            const uint32_t guest = to_guest(word);
            if (!guest || guest == last) {
              continue;
            }
            last = guest;
            fmt::format_to(std::back_inserter(line), ">{:08X}", guest);
            if (++shown >= 8) {
              break;
            }
          }
        }
      }
      uint32_t sp = uint32_t(context->r[1]);
      const uint32_t stack_limit = thread->stack_limit();
      const uint32_t stack_base = thread->stack_base();
      std::string frames;
      for (int depth = 0; depth < 4; ++depth) {
        if (sp < stack_limit || sp + 8 > stack_base) {
          break;
        }
        const uint32_t next =
            xe::load_and_swap<uint32_t>(memory->TranslateVirtual(sp));
        if (next <= sp || next > stack_base || next - sp > 0x20000) {
          break;
        }
        for (uint32_t address = sp + 4;
             address + 4 <= next && address < sp + 0x200; address += 4) {
          const uint32_t value =
              xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
          if (value < 0x80000000 || !processor->LookupModule(value)) {
            continue;
          }
          fmt::format_to(std::back_inserter(frames), "{:08X} ", value);
          break;
        }
        sp = next;
      }
      std::string host_chain;
      uintptr_t sampled_module_base = 0;
#if XE_PLATFORM_WIN32
      {
        uintptr_t module_base = 0;
        uintptr_t module_end = 0;
        GetMainModuleRange(&module_base, &module_end);
        sampled_module_base = module_base;
        int shown = 0;
        for (uint64_t word : stack_words) {
          if (word < module_base || word >= module_end) {
            continue;
          }
          fmt::format_to(std::back_inserter(host_chain), "{:X} ", word);
          if (++shown >= 6) {
            break;
          }
        }
      }
#endif
      XELOGI("guest sample: {} state={} lr={:08X} {} | {} | host {}base {:X}",
             line, kStateNames[snapshot.state], uint32_t(context->lr), frames,
             thread->thread_name(), host_chain, sampled_module_base);
    }
    return;
  }
  std::string owner_line = fmt::format("guest threads: t={} owners",
                                       Clock::QueryHostUptimeMillis());
  for (int cpu = 0; cpu < kCpuCount; ++cpu) {
    fmt::format_to(std::back_inserter(owner_line), " cpu{}={:08X}", cpu,
                   owners[cpu]);
  }
  XELOGI("{}", owner_line);
  if (!cvars::sched_watch.empty()) {
    for (const auto& token : xe::utf8::split(cvars::sched_watch, ",")) {
      const uint32_t address = uint32_t(
          std::strtoull(std::string(token).c_str(), nullptr, 16));
      if (!address) {
        continue;
      }
      std::string words;
      if (!FormatGuestWords(memory, address, 16, &words)) {
        words = " (not committed)";
      }
      XELOGI("guest watch: {:08X}:{}", address, words);
    }
  }

  for (const ThreadSnapshot& snapshot : snapshots) {
    XThread* thread = snapshot.thread;
    auto* context = thread->thread_state()->context();
    std::string line = fmt::format(
        "guest threads:   {:08X} start={:08X} state={} cpu={} prio={}/{} "
        "quantum={} parked={}{}{}{} | lr={:08X} ctr={:08X} r1={:08X} "
        "r3={:08X} r4={:08X} r5={:08X}",
        thread->handle(), thread->start_address(),
        kStateNames[snapshot.state], int(snapshot.cpu), snapshot.priority,
        snapshot.base_priority, snapshot.quantum,
        snapshot.waiting ? kWaitNames[static_cast<int>(snapshot.wait_kind)] : "-",
        snapshot.wait_object_ptr
            ? fmt::format(" on {} {:08X}", ObjectTypeName(snapshot.wait_type),
                          snapshot.wait_object_ptr)
            : std::string(),
        snapshot.state == XThreadSchedState::kReady && thread->SchedParked()
            ? " (savestate park)"
            : "",
        thread->AtDispatchIrql() ? " dispatch_irql" : "",
        uint32_t(context->lr), uint32_t(context->ctr),
        uint32_t(context->r[1]), uint32_t(context->r[3]),
        uint32_t(context->r[4]), uint32_t(context->r[5]));
    // guest 调用栈：PowerPC 回溯链。保存 LR 的位置每个函数不同（stwu 之后
    // 在 +4，之前是 −8），所以把每帧里落在已加载模块中的字都列出来。
    uint32_t sp = uint32_t(context->r[1]);
    const uint32_t stack_limit = thread->stack_limit();
    const uint32_t stack_base = thread->stack_base();
    for (int depth = 0; depth < 16; ++depth) {
      if (sp < stack_limit || sp + 8 > stack_base) {
        break;
      }
      const uint32_t next =
          xe::load_and_swap<uint32_t>(memory->TranslateVirtual(sp));
      if (next <= sp || next > stack_base || next - sp > 0x20000) {
        break;
      }
      std::string returns;
      int shown = 0;
      for (uint32_t address = sp + 4;
           address + 4 <= next && shown < 3 && address < sp + 0x300;
           address += 4) {
        const uint32_t value =
            xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
        if (value < 0x80000000 || !processor->LookupModule(value)) {
          continue;
        }
        fmt::format_to(std::back_inserter(returns), "{:08X} ", value);
        ++shown;
      }
      fmt::format_to(std::back_inserter(line), " [{:08X} {}]", sp, returns);
      sp = next;
    }
    if (!enabled_ || snapshot.state == XThreadSchedState::kRunning ||
        snapshot.state == XThreadSchedState::kDetached) {
      uint64_t host_pc = 0;
      uint64_t host_sp = 0;
      std::vector<uint64_t> stack_words;
      if (SampleHostThread(thread, &host_pc, &host_sp, &stack_words)) {
        const auto to_guest = [backend, thread](uint64_t host_address) -> uint32_t {
          return thread->InJitCode(host_address)
                     ? backend->savestate_host_lr_to_guest_pc(host_address)
                     : 0;
        };
        // 宿主栈上依次出现的 JIT 代码地址就是 guest 调用链上的返回点。
        std::string chain;
        uint32_t last = to_guest(host_pc);
        if (last) {
          chain = fmt::format("{:08X}", last);
        }
        int shown = 0;
        for (uint64_t word : stack_words) {
          const uint32_t guest = to_guest(word);
          if (!guest || guest == last) {
            continue;
          }
          last = guest;
          fmt::format_to(std::back_inserter(chain), ">{:08X}", guest);
          if (++shown >= 12) {
            break;
          }
        }
        fmt::format_to(std::back_inserter(line), " | host_pc={:X} guest: {}",
                       host_pc, chain.empty() ? "(host code)" : chain);
      }
    }
    XELOGI("{}", line);
  }
}

bool Scheduler::RunOrDetachLocked(XThread* thread, bool at_safe_point) {
  auto& s = thread->sched_;
  XThread* owner = cpu_owner_[s.cpu];
  if (owner == thread) {
    if (s.state != XThreadSchedState::kRunning) {
      s.account_ns = HostTimeNs();
      s.charged_tick = TickIndexOf(s.account_ns);
    }
    s.state = XThreadSchedState::kRunning;
    return true;
  }
  if (!owner) {
    SetOwnerLocked(s.cpu, thread);
    return true;
  }
  s.account_ns = HostTimeNs();
  s.charged_tick = TickIndexOf(s.account_ns);
  // 既不在安全点、也不在内核导出里的线程没地方等：它接着跑，到下一个
  // 安全点再给自己排队。
  if (owner->sched_.unresponsive ||
      (!at_safe_point && thread->HostCallDepth() == 0)) {
    s.state = XThreadSchedState::kDetached;
    thread->SetJitFlag(1);
    return true;
  }
  PushReadyLocked(thread);
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] {:08X} queued (prio {}) behind {:08X} (prio {})",
                      Clock::QueryHostUptimeMillis(), thread->handle(),
                      thread->priority_, owner->handle(), owner->priority_));
  }
  // 同优先级的线程不抢占正在跑的线程，等它的时间片结束。高一级的才
  // 抢占，除非占有者在 DISPATCH_LEVEL 上——那时它的 CPU 上什么都不能
  // 调度。占有者 quantum 用完时没有别的线程在等，同优先级的线程下一个上。
  const bool slice_over = thread->priority_ == owner->priority_ &&
                          owner->sched_.quantum == 0 && !owner->sched_.rt;
  if ((thread->priority_ > owner->priority_ || slice_over) &&
      !owner->AtDispatchIrql()) {
    RequestYieldLocked(owner, false);
  }
  return false;
}

void Scheduler::RequestYieldLocked(XThread* thread, bool for_slice) {
  auto& s = thread->sched_;
  if (cvars::sched_trace && !s.yield_wanted) {
    Trace(fmt::format("[{}] ask {:08X} to yield (slice={}) t={:X}",
                      Clock::QueryHostUptimeMillis(), thread->handle(),
                      for_slice, xe::threading::current_thread_id()));
  }
  if (!s.yield_wanted) {
    s.yield_wanted = true;
    s.yield_for_slice = for_slice;
    s.yield_req_ms = Clock::QueryHostUptimeMillis();
  } else if (!for_slice) {
    // 被抢占比时间片用完优先。
    s.yield_for_slice = false;
  }
  thread->SetJitFlag(1);
}

void Scheduler::FinishQuantumLocked(XThread* thread) {
  auto& s = thread->sched_;
  s.quantum_end = false;
  // 线程交出的是用完的那一片：下一片从满的开始。
  if (s.quantum == 0) {
    s.quantum = kBaseQuantum;
  }
}

bool Scheduler::ChargeLocked(XThread* thread, uint64_t now_ns) {
  auto& s = thread->sched_;
  if (s.rt || s.state != XThreadSchedState::kRunning) {
    return false;
  }
  uint64_t first = std::max(s.charged_tick, TickIndexOf(s.account_ns)) + 1;
  const uint64_t last = TickIndexOf(now_ns);
  // 宿主调试器把拍线程停了很久，不构成一次给线程记几千拍的理由。
  first = std::max(first, last > 2000 ? last - 2000 : 0);
  const int32_t priority = thread->priority_;
  for (uint64_t tick = first; tick <= last; ++tick) {
    s.charged_tick = tick;
    ClockTickLocked(thread);
  }
  if (thread->priority_ != priority) {
    s.rt = thread->priority_ >= kRealtimePriority;
    MirrorLocked(thread);
    return true;
  }
  if (first <= last) {
    MirrorLocked(thread);
  }
  return false;
}

void Scheduler::ClockTickLocked(XThread* thread) {
  auto& s = thread->sched_;
  if (s.quantum == 0) {
    // 一片跑完时没人在等：下一拍显示 57。
    s.quantum = kBaseQuantum;
  }
  s.quantum = std::max(0, s.quantum - kQuantumPerTick);
  if (s.quantum != 0) {
    return;
  }
  if (thread->priority_ > thread->base_priority_) {
    // quantum 在 base 之上用完：降一级，从这一拍起给满的新 quantum。加成
    // 回落到加成前的优先级了，这段防饿死加成结束。
    thread->priority_--;
    s.quantum = kBaseQuantum;
    if (s.starve_boosted && thread->priority_ <= s.starve_unboosted) {
      s.starve_boosted = false;
    }
  }
  // 让不让出按降完之后的优先级判断：有优先级不低于它的线程在等才让，
  // 否则它接着跑。真机实测，加成的线程降回 13 的那一刻，等着它的同优先级
  // 线程立刻拿到 CPU。
  s.quantum_end = true;
}

bool Scheduler::StopRunningLocked(XThread* thread) {
  const bool decayed = ChargeLocked(thread, HostTimeNs());
  FinishQuantumLocked(thread);
  return decayed;
}

void Scheduler::ApplyWakeLocked(XThread* thread, int32_t increment) {
  auto& s = thread->sched_;
  // 真机实测：从等待中醒来的线程让出 10 个 quantum（减没了就再降一级
  // 并开始满的一片），被设到 base 以下的线程醒来回到 base，唤醒者的
  // increment 加在 base 上，封顶 max_dynamic_priority。实时区间的线程
  // quantum 不动。
  if (!s.rt) {
    s.quantum -= kWakeQuantumDecrement;
    if (s.quantum <= 0) {
      s.quantum = kBaseQuantum;
      if (thread->priority_ > thread->base_priority_) {
        thread->priority_--;
      }
    }
  }
  if (thread->priority_ < thread->base_priority_) {
    thread->priority_ = thread->base_priority_;
  }
  if (s.starve_boosted && thread->priority_ <= s.starve_unboosted) {
    s.starve_boosted = false;
  }
  if (increment > 0 && thread->guest_object()) {
    int32_t boosted = std::min<int32_t>(thread->base_priority_ + increment,
                                        DynamicCap(thread));
    if (boosted > thread->priority_) {
      thread->priority_ = boosted;
    }
  }
  s.rt = thread->priority_ >= kRealtimePriority;
}

// 给就绪太久、一直拿不到 CPU 的线程一次防饿死加成：像唤醒加成那样把它
// 提到动态区间的顶端（从满的 quantum 开始），让现在占着它 CPU 的线程让路，
// 之后照常每跑完一片降一级，降回加成前的优先级为止。没有这一条，一个
// 空转的高优先级线程会让同 CPU 上优先级更低的线程永远不运行——游戏把
// 加载之类的后台线程设成低优先级、主线程却在轮询空转时就是这样。
// 加成回落到一半又被挡住（挡路的线程一直在 17 或更高）也是同一种情况：
// 它重新就绪满 sched_starve_ms 就再提一次，回落的目标仍是加成前的优先级。
// **真机上没有这个机制**（探针 v4 的 T17：低优先级线程在空转线程后面
// 4.5 秒也轮不到）。它留在模拟器里是为了让"在真机上靠别的途径能让出
// CPU、模拟器里却让不出"的游戏能跑起来；sched_starve_ms = 0 关掉。
// 调用时需持有调度器锁。
void Scheduler::StarvationScanLocked(uint64_t now_ms) {
  const int64_t threshold = cvars::sched_starve_ms;
  if (threshold <= 0) {
    return;
  }
  for (XThread* thread : ready_) {
    auto& s = thread->sched_;
    if (!s.ready_since_ms ||
        now_ms - s.ready_since_ms < uint64_t(threshold)) {
      continue;
    }
    int32_t boosted = kStarvationBoostPriority;
    if (thread->guest_object()) {
      boosted = std::min(boosted, DynamicCap(thread));
    }
    if (boosted <= thread->priority_) {
      continue;
    }
    const int32_t previous = thread->priority_;
    if (!s.starve_boosted) {
      s.starve_unboosted = previous;
    }
    s.starve_boosted = true;
    thread->priority_ = boosted;
    s.rt = false;
    s.quantum = kBaseQuantum;
    if (cvars::sched_trace) {
      Trace(fmt::format(
          "[{}] starve {:08X} after {} ms: prio {} -> {} behind {:08X} (prio {})",
          now_ms, thread->handle(), now_ms - s.ready_since_ms, previous,
          boosted, cpu_owner_[s.cpu] ? cpu_owner_[s.cpu]->handle() : 0,
          cpu_owner_[s.cpu] ? cpu_owner_[s.cpu]->priority_ : 0));
    }
    XThread* owner = cpu_owner_[s.cpu];
    if (owner && boosted > owner->priority_ && !owner->AtDispatchIrql()) {
      RequestYieldLocked(owner, false);
    }
    RefreshReadyLocked(s.cpu);
  }
}

void Scheduler::RemoveLocked(XThread* thread) {
  auto& s = thread->sched_;
  if (s.state == XThreadSchedState::kReady) {
    DropReady(thread);
  }
  const uint8_t cpu = s.cpu;
  const bool was_owner =
      s.state == XThreadSchedState::kRunning && cpu_owner_[cpu] == thread;
  if (was_owner) {
    StopRunningLocked(thread);
    cpu_owner_[cpu] = nullptr;
  }
  s.state = XThreadSchedState::kNone;
  s.yield_wanted = false;
  s.yield_for_exit = false;
  s.yield_grant = false;
  s.quantum_end = false;
  s.unresponsive = false;
  s.async_held = false;
  s.step_aside = false;
  s.wait_object = nullptr;
  s.requeue_on_resume = false;
  s.resume_detached = false;
  s.starve_boosted = false;
  thread->SetJitFlag(0);
  if (s.waiting) {
    // 停靠期间被终止：没有人会回到这次等待。
    s.waiting = false;
    thread->SetSchedParked(0);
  }
  if (was_owner) {
    FillCpu(cpu);
  } else {
    RefreshReadyLocked(cpu);
  }
}

void Scheduler::RefreshReadyLocked(uint8_t cpu) {
  for (XThread* t : ready_) {
    if (t->sched_.cpu == cpu) {
      MirrorLocked(t);
    }
  }
}

void Scheduler::MirrorLocked(XThread* thread) {
  if (!thread->is_guest_thread() || !thread->guest_object()) {
    return;
  }
  X_KTHREAD* kt = thread->guest_object<X_KTHREAD>();
  auto& s = thread->sched_;
  kt->priority = static_cast<uint8_t>(thread->priority_);
  kt->base_priority = static_cast<uint8_t>(thread->base_priority_);
  kt->quantum = s.quantum;
  kt->saturation_increment = s.saturation;
  uint8_t state;
  switch (s.state) {
    case XThreadSchedState::kRunning:
    case XThreadSchedState::kDetached:
      state = KTHREAD_STATE_RUNNING;
      break;
    case XThreadSchedState::kReady:
      // 内核把下一个要派发的线程保持在 Standby。
      state =
          cpu_owner_[s.cpu] &&
                  thread->priority_ > cpu_owner_[s.cpu]->priority_
              ? KTHREAD_STATE_STANDBY
              : KTHREAD_STATE_READY;
      break;
    case XThreadSchedState::kBlocked:
      // 就绪时被挂起的线程仍是 Ready（真机实测）。
      state = s.requeue_on_resume ? KTHREAD_STATE_READY
                                  : KTHREAD_STATE_WAITING;
      break;
    default:
      return;
  }
  kt->thread_state = state;
}

// ---------------------------------------------------------------------------
// 线程状态变化
// ---------------------------------------------------------------------------

void Scheduler::ThreadAttached(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  // 从存档恢复出来的线程，它的优先级只在 guest 对象里。
  if (thread->guest_object()) {
    auto* kt = thread->guest_object<X_KTHREAD>();
    auto* process =
        thread->memory()->TranslateVirtual<X_KPROCESS*>(kt->process.m_ptr);
    if (process) {
      s.process_base = process->default_thread_priority;
    }
    thread->priority_ = kt->priority;
    thread->base_priority_ = kt->base_priority;
    s.saturation = kt->saturation_increment;
    s.quantum = kt->quantum > 0 && kt->quantum <= kBaseQuantum
                    ? int32_t(kt->quantum)
                    : kBaseQuantum;
  }
  s.cpu = thread->active_cpu() % kCpuCount;
  s.rt = thread->priority_ >= kRealtimePriority;
  if (s.resumed_before_start && !s.rt) {
    s.quantum = std::max<int32_t>(s.quantum - kWakeQuantumDecrement, 1);
  }
  s.resumed_before_start = false;
  s.state = XThreadSchedState::kBlocked;
  s.ready_since_ms = 0;
  s.starve_boosted = false;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] attach {:08X} cpu {} prio {} t={:X}",
                      Clock::QueryHostUptimeMillis(), thread->handle(), s.cpu,
                      thread->priority_, xe::threading::current_thread_id()));
  }
  RunOrDetachLocked(thread, false);
  MirrorLocked(thread);
  lock.unlock();
  thread->UpdateHostPriority();
}

void Scheduler::ThreadBlocked(XThread* thread, XObject* object) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  const uint8_t cpu = s.cpu;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] block {:08X} cpu {} state {} t={:X}",
                      Clock::QueryHostUptimeMillis(), thread->handle(), cpu,
                      int(s.state), xe::threading::current_thread_id()));
  }
  s.wait_object = object;
  s.yield_wanted = false;
  s.unresponsive = false;
  bool decayed = false;
  switch (s.state) {
    case XThreadSchedState::kRunning:
      decayed = StopRunningLocked(thread);
      cpu_owner_[cpu] = nullptr;
      s.state = XThreadSchedState::kBlocked;
      FillCpu(cpu);
      break;
    case XThreadSchedState::kReady:
      DropReady(thread);
      s.state = XThreadSchedState::kBlocked;
      RefreshReadyLocked(cpu);
      break;
    case XThreadSchedState::kDetached:
      s.state = XThreadSchedState::kBlocked;
      thread->SetJitFlag(0);
      break;
    default:
      s.state = XThreadSchedState::kBlocked;
      break;
  }
  MirrorLocked(thread);
  lock.unlock();
  if (decayed) {
    thread->UpdateHostPriority();
  }
}

void Scheduler::ThreadReady(XThread* thread, int32_t increment) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  if (XThread::GetCurrentThread() != thread ||
      s.state != XThreadSchedState::kBlocked) {
    return;
  }
  ApplyWakeLocked(thread, increment);
  s.wait_object = nullptr;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] ready {:08X} cpu {} inc {} q {} p {}",
                      Clock::QueryHostUptimeMillis(), thread->handle(), s.cpu,
                      increment, s.quantum, thread->priority_));
  }
  if (RunOrDetachLocked(thread, false)) {
    MirrorLocked(thread);
    lock.unlock();
    thread->UpdateHostPriority();
    return;
  }
  MirrorLocked(thread);
  WaitForTurn(lock, thread, SchedWaitKind::kKernel);
}

// 阻塞在对象上的线程醒来时的优先级。|max_dynamic| 是线程的动态优先级上限。
static int32_t WakePriority(XThread* waiter, int32_t increment,
                            int32_t max_dynamic) {
  int32_t priority = waiter->priority();
  if (increment > 0 && waiter->guest_object()) {
    priority = std::max(priority, std::min(waiter->base_priority() + increment,
                                           max_dynamic));
  }
  return priority;
}

void Scheduler::ThreadWaking(XThread* thread, XObject* object,
                             int32_t increment) {
  if (!enabled_ || !object) return;
  const bool scheduled = thread && thread->is_guest_thread();
  std::unique_lock<SchedMutex> lock(mutex_);
  // 被唤醒的线程如果和正在跑的同优先级，就等那个线程的时间片结束；
  // 高一级的立刻抢占。
  for (XThread* waiter : threads_) {
    auto& ws = waiter->sched_;
    if (ws.state != XThreadSchedState::kBlocked || ws.wait_object != object ||
        ws.requeue_on_resume) {
      continue;
    }
    const int32_t wake_priority =
        WakePriority(waiter, increment, DynamicCap(waiter));
    XThread* owner = cpu_owner_[ws.cpu];
    if (!owner || wake_priority <= owner->priority_ ||
        owner->AtDispatchIrql()) {
      continue;
    }
    if (owner == thread) {
      // 要抢占的正是调用者：它在调用返回 guest 代码的地方交出 CPU，
      // 被唤醒的线程过去时 CPU 已经空了。
      if (owner->sched_.state == XThreadSchedState::kRunning) {
        owner->sched_.step_aside = true;
        owner->SetJitFlag(1);
      }
      break;
    }
    // 等待者的 guest CPU 上是别的线程在跑（或调用者是宿主代码）：
    // 请那个线程让开。
    RequestYieldLocked(owner, false);
  }
}

void Scheduler::ThreadThawed(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  if (s.state == XThreadSchedState::kReady) {
    // 停靠期间被唤醒并排了队。它正处在 guest 安全点上，所以能规规矩矩
    // 等轮到自己。
    MirrorLocked(thread);
    WaitForTurn(lock, thread, SchedWaitKind::kSafePoint);
    return;
  }
  if (s.state != XThreadSchedState::kBlocked) {
    return;
  }
  s.account_ns = HostTimeNs();
  s.charged_tick = TickIndexOf(s.account_ns);
  if (RunOrDetachLocked(thread, true)) {
    MirrorLocked(thread);
    lock.unlock();
    thread->UpdateHostPriority();
    return;
  }
  MirrorLocked(thread);
  WaitForTurn(lock, thread, SchedWaitKind::kSafePoint);
}

void Scheduler::ThreadExit(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  auto lock = AcquireForTeardown();
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] exit {:08X} state {}",
                      Clock::QueryHostUptimeMillis(), thread->handle(),
                      int(thread->sched_.state)));
  }
  RemoveLocked(thread);
  auto it = std::find(threads_.begin(), threads_.end(), thread);
  if (it != threads_.end()) {
    threads_.erase(it);
  }
  if (thread->guest_object()) {
    thread->guest_object<X_KTHREAD>()->thread_state =
        KTHREAD_STATE_TERMINATED;
  }
}

void Scheduler::CheckPoint(XThread* thread, int kind) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  if (thread->jit_flag() == 0) return;
  auto& s = thread->sched_;
  // 持有锁的宿主代码在跑 guest 代码，不能在这里停。
  if (s.no_preempt) return;
  // 线程必须直接在它最外层 Execute 之下：函数入口处和导出返回处不持
  // 任何宿主锁，导出入口处这个导出必须是最外层的那个。
  const int depth = thread->HostCallDepth();
  if (kind == 1 ? depth != 1 : depth != 0) return;

  std::unique_lock<SchedMutex> lock(mutex_);
  const bool was_unresponsive = s.unresponsive;
  s.unresponsive = false;
  thread->SetJitFlag(0);
  const SchedWaitKind wait_kind =
      kind == 3 ? SchedWaitKind::kExportExit : SchedWaitKind::kSafePoint;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] checkin {:08X} kind {} state {} yield {} slice {} "
                      "exit {}",
                      Clock::QueryHostUptimeMillis(), thread->handle(), kind,
                      int(s.state), s.yield_wanted, s.yield_for_slice,
                      s.yield_for_exit));
  }
  if (s.state == XThreadSchedState::kDetached) {
    if (RunOrDetachLocked(thread, true)) {
      lock.unlock();
      thread->UpdateHostPriority();
      return;
    }
    MirrorLocked(thread);
    WaitForTurn(lock, thread, wait_kind);
    return;
  }
  if (s.state != XThreadSchedState::kRunning ||
      cpu_owner_[s.cpu] != thread) {
    return;
  }
  const bool decayed = ChargeLocked(thread, HostTimeNs());
  const bool step_aside = s.step_aside;
  s.step_aside = false;
  const bool yield_for_exit = s.yield_for_exit;
  s.yield_for_exit = false;
  const bool yield_grant = s.yield_grant;
  s.yield_grant = false;
  if (thread->AtDispatchIrql()) {
    // PASSIVE_LEVEL 之上这个 CPU 上不做调度。挂着的请求继续挂着；
    // IRQL 降下来时 IrqlLowered 会再提一次。
    MirrorLocked(thread);
    lock.unlock();
    if (decayed) {
      thread->UpdateHostPriority();
    }
    return;
  }
  bool slice_ended = false;
  if (s.quantum_end) {
    FinishQuantumLocked(thread);
    slice_ended = true;
  }
  if (step_aside) {
    // 这个线程唤醒的某个线程会比它优先：从现在起 CPU 给那个线程让路，
    // 同真机。
    PushReadyLocked(thread);
    cpu_owner_[s.cpu] = nullptr;
    FillCpu(s.cpu);
    MirrorLocked(thread);
    WaitForTurn(lock, thread, SchedWaitKind::kExportExit);
    return;
  }
  // 正在跑的线程继续占着 CPU，除非时间片结束、被要求让开，或者正要
  // 离开一个必须交接的调用。
  XThread* next = BestReady(s.cpu);
  bool hand_over = false;
  if (next) {
    if (yield_for_exit) {
      hand_over = yield_grant || next->priority_ >= thread->priority_;
    } else if (s.yield_wanted && !s.yield_for_slice) {
      // 抢占：只有优先级更高的线程能赶走它。
      hand_over = next->priority_ > thread->priority_;
    } else if (slice_ended || was_unresponsive ||
               (s.yield_wanted && s.yield_for_slice)) {
      hand_over = next->priority_ >= thread->priority_;
    }
  }
  s.yield_wanted = false;
  if (!hand_over) {
    MirrorLocked(thread);
    lock.unlock();
    thread->UpdateHostPriority();
    return;
  }
  DropReady(next);
  PushReadyLocked(thread);
  cpu_owner_[s.cpu] = nullptr;
  SetOwnerLocked(s.cpu, next);
  MirrorLocked(thread);
  WaitForTurn(lock, thread, wait_kind);
}

void Scheduler::ThreadYield(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  s.unresponsive = false;
  if (s.state != XThreadSchedState::kRunning ||
      cpu_owner_[s.cpu] != thread) {
    return;
  }
  XThread* next = BestReady(s.cpu);
  if (!next) {
    return;
  }
  // 真机实测：让出之后接手的是就绪线程里优先级最高的那个，哪怕它比让出
  // 者低；让出者回到就绪态，要等接手者的一片用完（或别的调度机会）才
  // 轮得到它，不会反过来马上抢回去。
  // 交给更低优先级线程这一半默认关着（sched_yield_to_lower）：开着的时候
  // 有的游戏在模拟器里会出乱子——新线程在创建者初始化完之前就跑起来、
  // 读档之后离开自己并不持有的临界段——原因还没查清。
  // 在调用返回 guest 代码的地方交 CPU，线程等待期间手里不会攥着导出
  // 持有的东西。
  const bool to_lower = next->priority_ < thread->priority_;
  if (to_lower && !cvars::sched_yield_to_lower) {
    return;
  }
  s.yield_grant = to_lower;
  s.yield_for_exit = true;
  thread->SetJitFlag(1);
}

void Scheduler::IrqlLowered(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  s.unresponsive = false;
  if (s.state != XThreadSchedState::kRunning ||
      cpu_owner_[s.cpu] != thread) {
    return;
  }
  XThread* next = BestReady(s.cpu);
  if (next && next->priority_ >= thread->priority_) {
    // 降到 DISPATCH_LEVEL 之下时，内核派发这个 CPU 不能切换期间堆积起来
    // 的线程。
    s.yield_for_exit = true;
    thread->SetJitFlag(1);
  }
}

// ---------------------------------------------------------------------------
// 优先级 / 亲和性
// ---------------------------------------------------------------------------

void Scheduler::ApplyPriorityLocked(XThread* thread, int32_t priority,
                                    bool set_base) {
  auto& s = thread->sched_;
  // guest 自己改优先级：防饿死加成作废。
  s.starve_boosted = false;
  if (cvars::sched_trace &&
      (thread->priority_ != priority ||
       (set_base && thread->base_priority_ != priority))) {
    Trace(fmt::format("[{}] prio {:08X} {} -> {} base {} -> {}",
                      Clock::QueryHostUptimeMillis(), thread->handle(),
                      thread->priority_, priority, thread->base_priority_,
                      set_base ? priority : thread->base_priority_));
  }
  thread->priority_ = std::clamp<int32_t>(priority, 0, 31);
  if (set_base) {
    thread->base_priority_ = thread->priority_;
  }
  s.rt = thread->priority_ >= kRealtimePriority;
  // 优先级变了就开始新的一片。
  s.quantum = kBaseQuantum;
  XThread* owner = cpu_owner_[s.cpu];
  if (s.state == XThreadSchedState::kRunning && owner == thread) {
    XThread* next = BestReady(s.cpu);
    if (next && next->priority_ > thread->priority_) {
      RequestYieldLocked(thread, false);
    }
  } else if (s.state == XThreadSchedState::kReady && owner &&
             thread->priority_ > owner->priority_ &&
             !owner->AtDispatchIrql()) {
    RequestYieldLocked(owner, false);
  }
  RefreshReadyLocked(s.cpu);
  MirrorLocked(thread);
}

int32_t Scheduler::SetPriority(XThread* thread, int32_t new_priority) {
  if (!enabled_ || !thread->is_guest_thread()) return thread->priority_;
  std::unique_lock<SchedMutex> lock(mutex_);
  const int32_t old = thread->priority_;
  ApplyPriorityLocked(thread, new_priority, false);
  XThread* owner = cpu_owner_[thread->sched_.cpu];
  lock.unlock();
  thread->UpdateHostPriority();
  if (owner && owner != thread) {
    owner->UpdateHostPriority();
  }
  return old;
}

int32_t Scheduler::DynamicCap(XThread* thread) {
  // 有的游戏建的线程，KTHREAD 里的 max_dynamic_priority 是 0；照着它夹会
  // 把基优先级夹到 10 以下，线程从此轮不到，唤醒加成也永远加不上。
  int32_t cap = Scheduler::kRealtimePriority - 1;
  if (thread->guest_object()) {
    const int32_t guest_cap =
        thread->guest_object<X_KTHREAD>()->max_dynamic_priority;
    if (guest_cap >= kMinBasePriority) {
      cap = std::min(cap, guest_cap);
    }
  }
  return cap;
}

int32_t Scheduler::BaseIncrementLocked(XThread* thread) const {
  // 真机实测：饱和的线程报 16；其余报"基优先级相对进程默认值差几级"
  // （下限处是 -3，动态区间顶端处是 4），不是当初传进来的那个数。
  if (thread->sched_.saturation) {
    return kSaturatedIncrement;
  }
  return thread->base_priority_ - thread->sched_.process_base;
}

int32_t Scheduler::SetBasePriority(XThread* thread, int32_t increment) {
  if (!enabled_ || !thread->is_guest_thread()) return 0;
  std::unique_lock<SchedMutex> lock(mutex_);
  const int32_t previous = BaseIncrementLocked(thread);
  auto& s = thread->sched_;
  // 真机实测：基优先级夹在 [下限, max_dynamic_priority] 里，没有更高的基
  // 优先级——增量 +5 和 +18 得到的都是 17，所以基优先级从来进不了实时
  // 区间。增量到了 16 线程被标成饱和。
  const int32_t max_base = DynamicCap(thread);
  s.saturation = increment >= kSaturatedIncrement ? 1 : 0;
  const int32_t base =
      std::clamp<int32_t>(s.process_base + increment, kMinBasePriority, max_base);
  ApplyPriorityLocked(thread, base, true);
  XThread* owner = cpu_owner_[thread->sched_.cpu];
  lock.unlock();
  thread->UpdateHostPriority();
  if (owner && owner != thread) {
    owner->UpdateHostPriority();
  }
  return previous;
}

int32_t Scheduler::QueryBasePriority(XThread* thread) const {
  if (!enabled_ || !thread->is_guest_thread()) return 0;
  return BaseIncrementLocked(thread);
}

void Scheduler::SetCpu(XThread* thread, uint8_t cpu) {
  if (!enabled_ || !thread->is_guest_thread() || cpu >= kCpuCount) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  if (s.state == XThreadSchedState::kNone || s.cpu == cpu) {
    return;
  }
  const uint8_t old = s.cpu;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] cpu {:08X} {} -> {} state {}",
                      Clock::QueryHostUptimeMillis(), thread->handle(), old,
                      cpu, int(s.state)));
  }
  s.cpu = cpu;
  switch (s.state) {
    case XThreadSchedState::kRunning:
      // 它此刻正在执行：新 CPU 空着就立刻占有它，否则到下一个安全点再给
      // 自己排队。
      if (cpu_owner_[cpu]) {
        StopRunningLocked(thread);
      }
      cpu_owner_[old] = nullptr;
      if (!cpu_owner_[cpu]) {
        cpu_owner_[cpu] = thread;
        s.account_ns = HostTimeNs();
        s.charged_tick = TickIndexOf(s.account_ns);
      } else {
        s.state = XThreadSchedState::kDetached;
        thread->SetJitFlag(1);
      }
      FillCpu(old);
      break;
    case XThreadSchedState::kReady: {
      XThread* owner = cpu_owner_[cpu];
      if (!owner) {
        DropReady(thread);
        SetOwnerLocked(cpu, thread);
      } else if (thread->priority_ > owner->priority_ &&
                 !owner->AtDispatchIrql()) {
        RequestYieldLocked(owner, false);
      }
      FillCpu(old);
      break;
    }
    default:
      break;
  }
  MirrorLocked(thread);
}

// ---------------------------------------------------------------------------
// 挂起 / 恢复
// ---------------------------------------------------------------------------

bool Scheduler::GuestSuspend(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return false;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  s.yield_wanted = false;
  s.unresponsive = false;
  if (s.state == XThreadSchedState::kReady) {
    // 被调度器停靠着：只需把它从队列里拿掉。它停在原地等；GuestResumed
    // 会把它放回去。
    DropReady(thread);
    s.state = XThreadSchedState::kBlocked;
    s.requeue_on_resume = true;
    RefreshReadyLocked(s.cpu);
    MirrorLocked(thread);
    // 除非是调度器自己在 JIT 代码中途挂起了它，否则这个线程已经停着了。
    if (!s.async_held) {
      return true;
    }
  } else if (s.state == XThreadSchedState::kRunning) {
    // 宿主线程马上要在它所在的地方被挂起。它的 CPU 从现在起空出来。
    StopRunningLocked(thread);
    cpu_owner_[s.cpu] = nullptr;
    s.state = XThreadSchedState::kBlocked;
    s.resume_detached = true;
    thread->SetJitFlag(1);
    FillCpu(s.cpu);
  } else if (s.state == XThreadSchedState::kDetached) {
    s.state = XThreadSchedState::kBlocked;
    s.resume_detached = true;
  } else {
    // 在内核等待里被挂起：恢复算一次唤醒（真机实测：NtResumeThread 之后
    // quantum 是 60 − 10）。
    s.quantum = kBaseQuantum;
    if (!s.rt) {
      s.quantum -= kWakeQuantumDecrement;
    }
  }
  MirrorLocked(thread);
  return false;
}

void Scheduler::GuestResumed(XThread* thread) {
  if (!enabled_ || !thread->is_guest_thread()) return;
  std::unique_lock<SchedMutex> lock(mutex_);
  auto& s = thread->sched_;
  if (s.state == XThreadSchedState::kNone) {
    // 还没启动：等它开始跑时再记账（见 ThreadAttached）。
    s.resumed_before_start = true;
    return;
  }
  // 被恢复会开始满的 quantum（真机实测）。
  s.quantum = kBaseQuantum;
  s.quantum_end = false;
  if (s.requeue_on_resume) {
    s.requeue_on_resume = false;
    PushReadyLocked(thread);
    XThread* owner = cpu_owner_[s.cpu];
    if (!owner) {
      DropReady(thread);
      SetOwnerLocked(s.cpu, thread);
    } else if (thread->priority_ > owner->priority_ &&
               !owner->AtDispatchIrql()) {
      RequestYieldLocked(owner, false);
    }
  } else if (s.resume_detached) {
    // 在 guest 代码某处、或正在进内核调用的路上被挂起：它从那里接着跑，
    // 到下一个安全点再给自己排队。
    s.resume_detached = false;
    s.state = XThreadSchedState::kDetached;
    s.account_ns = HostTimeNs();
    s.charged_tick = TickIndexOf(s.account_ns);
    thread->SetJitFlag(1);
  }
  MirrorLocked(thread);
}

// ---------------------------------------------------------------------------
// 等待 CPU
// ---------------------------------------------------------------------------

// savestate 冻结进行期间这个线程拿到了它的 CPU。只有在世界未冻结时
// 它才能离开安全点，而且它是在持有全局锁时清停靠旗标的：冻结者在扫
// 线程结束到解冻之间一直持有那把锁，并在锁下读停靠旗标，所以绝不会
// 在一个正在跑的线程上看到停靠旗标。
bool Scheduler::MayLeaveSafePoint(std::unique_lock<SchedMutex>& lock,
                                  XThread* thread) {
  lock.unlock();
  auto global = global_critical_region::TryAcquire();
  if (!global.owns_lock()) {
    lock.lock();
    return false;
  }
  lock.lock();
  thread->SetSchedParked(0);
  lock.unlock();
  global.unlock();
  lock.lock();
  return true;
}

// 线程交出 mutex_ 直到它占有自己的 CPU。|lock| 必须持有 mutex_；
// 返回时锁已释放。
void Scheduler::WaitForTurn(std::unique_lock<SchedMutex>& lock, XThread* thread,
                            SchedWaitKind kind) {
  auto& s = thread->sched_;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] park {:08X} kind {} owner={:08X} t={:X}",
                      Clock::QueryHostUptimeMillis(), thread->handle(),
                      int(kind),
                      cpu_owner_[s.cpu] ? cpu_owner_[s.cpu]->handle() : 0,
                      xe::threading::current_thread_id()));
  }
  s.waiting = true;
  s.wait_kind = kind;
  for (;;) {
    if (kind == SchedWaitKind::kExportExit && s.abort_wait) {
      // savestate 冻结开始了：回到 guest 代码，冻结会在下一个函数入口处
      // 接住它。
      s.abort_wait = false;
      DropReady(thread);
      s.state = XThreadSchedState::kDetached;
      thread->SetJitFlag(1);
      break;
    }
    if (kind == SchedWaitKind::kSafePoint &&
        thread->SavestateFreezeActive()) {
      // 让冻结看到这是一个停靠在 guest 安全点上的线程。
      thread->SetSchedParked(1);
    }
    if (s.state == XThreadSchedState::kRunning ||
        s.state == XThreadSchedState::kDetached) {
      if (kind != SchedWaitKind::kSafePoint) {
        break;
      }
      if (!thread->SchedParked() || MayLeaveSafePoint(lock, thread)) {
        break;
      }
    }
    cv_.wait_for(lock, std::chrono::milliseconds(kWaitWatchdogMs));
  }
  s.waiting = false;
  MirrorLocked(thread);
  lock.unlock();
  thread->UpdateHostPriority();
}

// ---------------------------------------------------------------------------
// Savestate 冻结
// ---------------------------------------------------------------------------

void Scheduler::OnFreezeBeginLocked() {
  for (XThread* thread : threads_) {
    auto& s = thread->sched_;
    if (s.waiting) {
      if (s.wait_kind == SchedWaitKind::kSafePoint) {
        thread->SetSchedParked(1);
      } else if (s.wait_kind == SchedWaitKind::kExportExit) {
        s.abort_wait = true;
        Wake(thread);
      }
    } else if (s.async_held) {
      // 在 JIT 代码中途被挂起，这是任何存档都描述不了的：让它接着跑；
      // 冻结会在下一个函数入口停靠它。
      DropReady(thread);
      s.async_held = false;
      s.state = XThreadSchedState::kDetached;
      thread->SetJitFlag(1);
      Wake(thread);
    }
  }
}

void Scheduler::OnFreezeEndLocked() {
  for (XThread* thread : threads_) {
    if (thread->sched_.waiting &&
        thread->sched_.wait_kind == SchedWaitKind::kSafePoint) {
      thread->SetSchedParked(0);
    }
  }
  cv_.notify_all();
}

// ---------------------------------------------------------------------------
// 时钟拍
// ---------------------------------------------------------------------------

bool Scheduler::AsyncPreemptLocked(XThread* owner) {
#if XE_PLATFORM_WIN32
  auto* host_thread = owner->thread();
  if (!host_thread) {
    return false;
  }
  HANDLE handle = static_cast<HANDLE>(host_thread->native_handle());
  if (!handle || SuspendThread(handle) == static_cast<DWORD>(-1)) {
    return false;
  }
  // 只有被逮到在跑普通 guest 代码的线程才不持任何宿主锁。其它情况
  // （宿主调用、嵌套的 guest 调用、已经被挂起的线程）都放回去，再客气地
  // 请一次。
  CONTEXT context = {};
  context.ContextFlags = CONTEXT_CONTROL;
  const bool safe = GetThreadContext(handle, &context) &&
                    owner->InJitCode(static_cast<uint64_t>(context.Rip)) &&
                    owner->HostCallDepth() == 0 &&
                    owner->sched_.no_preempt == 0 && !owner->SchedParked();
  if (!safe) {
    ResumeThread(handle);
    return false;
  }
  auto& s = owner->sched_;
  s.async_held = true;
  s.yield_wanted = false;
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] async preempt {:08X}", Clock::QueryHostUptimeMillis(),
                      owner->handle()));
  }
  StopRunningLocked(owner);
  PushReadyLocked(owner);
  cpu_owner_[s.cpu] = nullptr;
  FillCpu(s.cpu);
  return true;
#else
  return false;
#endif
}

void Scheduler::DetachReadyLocked(XThread* ready, XThread* owner) {
  if (cvars::sched_trace) {
    Trace(fmt::format("[{}] detach {:08X} from {:08X} (req {} ms ago)",
                      Clock::QueryHostUptimeMillis(), ready->handle(),
                      owner->handle(),
                      Clock::QueryHostUptimeMillis() -
                          owner->sched_.yield_req_ms));
  }
  DropReady(ready);
  ready->sched_.state = XThreadSchedState::kDetached;
  ready->SetJitFlag(1);
  owner->sched_.unresponsive = true;
  owner->sched_.yield_wanted = false;
  Wake(ready);
  RefreshReadyLocked(ready->sched_.cpu);
}

// 占有者被要求交出 CPU，却在宽限期内没走到安全点。
void Scheduler::PreemptTickLocked(XThread* owner, uint64_t now_ms) {
  auto& s = owner->sched_;
  XThread* next = BestReady(s.cpu);
  if (cpu_owner_[s.cpu] != owner || !next ||
      next->priority_ < owner->priority_ ||
      (!s.yield_for_slice && next->priority_ == owner->priority_)) {
    // 它被要求让路的对象已经不在了。
    if (cvars::sched_trace) {
      Trace(fmt::format("[{}] yield request on {:08X} dropped (next {})",
                        Clock::QueryHostUptimeMillis(), owner->handle(),
                        next ? next->handle() : 0));
    }
    s.yield_wanted = false;
    if (!s.yield_for_exit) {
      owner->SetJitFlag(0);
    }
    return;
  }
  if (owner->AtDispatchIrql()) {
    // 占有者降下 IRQL 之前，这个 CPU 上什么都不能调度。
    return;
  }
  // 继续请求：占有者会在它停不下来的那些安全点把旗标清掉。
  owner->SetJitFlag(1);
  if (now_ms - s.yield_req_ms < kCooperativeGraceMs) {
    return;
  }
  if (!freeze_flag_ && cvars::sched_async_preempt &&
      AsyncPreemptLocked(owner)) {
    return;
  }
  // 占有者在宿主调用里，或者根本没法挂起：过了保护时间，等待的线程
  // 就不再等它。
  const uint64_t guard =
      s.yield_for_slice ? kDetachGuardSliceMs : kDetachGuardPreemptMs;
  if (now_ms - s.yield_req_ms >= guard) {
    DetachReadyLocked(next, owner);
  }
}

void Scheduler::Tick() {
  if (!enabled_) return;
  // 是否有别的线程（冻结者）持有全局锁，在拿我们自己的锁之前采样。
  // 给拆冻结世界的那条线程读。
  bool world_frozen;
  {
    auto global = global_critical_region::TryAcquire();
    world_frozen = !global.owns_lock();
    if (global.owns_lock()) {
      global.unlock();
    }
    frozen_.store(world_frozen, std::memory_order_release);
  }
  if (teardown_.load(std::memory_order_acquire)) {
    // 在拆冻结世界的线程放开全局锁之前，这些结构归它所有。
    if (!world_frozen) {
      teardown_.store(false, std::memory_order_release);
    }
    return;
  }
  // 在调度器里被冻结的 guest 线程（内核导出里的线程做存档）不能拖住
  // 这条线程。
  std::unique_lock<SchedMutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    return;
  }
  if (teardown_.load(std::memory_order_acquire)) {
    return;
  }
  const uint64_t now_ms = Clock::QueryHostUptimeMillis();
  static uint64_t dump_ms = 0;
  if (now_ms - dump_ms > 200) {
    dump_ms = now_ms;
    DumpLocked("tick");
  }
  const bool freezing = SavestateFreezeActive(kernel_state_);
  if (freezing != freeze_flag_) {
    freeze_flag_ = freezing;
    if (freezing) {
      OnFreezeBeginLocked();
    } else {
      OnFreezeEndLocked();
    }
  }
  // 冻结者扫线程期间游戏还在跑，好让互相等待的线程都走到停靠点。
  // 世界冻结之后不再记账、不再调度。
  if (freezing && world_frozen) {
    return;
  }
  std::vector<XThread*> decayed;
  const uint64_t now_ns = HostTimeNs();
  StarvationScanLocked(now_ms);
  for (XThread* thread : threads_) {
    auto& s = thread->sched_;
    if (s.state != XThreadSchedState::kRunning) {
      continue;
    }
    // 线程运行期间落下的每一拍从它的 quantum 里扣 3；60 是一片。
    if (ChargeLocked(thread, now_ns)) {
      decayed.push_back(thread);
    }
    if (s.quantum_end && !thread->AtDispatchIrql()) {
      // 它的一片跑完了，但没人在等：它继续占着 CPU，quantum 停在 0 直到
      // 下一拍（那时内核显示 57）。
      s.quantum_end = false;
      XThread* next = BestReady(s.cpu);
      if (next && next->priority_ >= thread->priority_) {
        FinishQuantumLocked(thread);
        RequestYieldLocked(thread, true);
      }
    }
    if (s.yield_wanted) {
      PreemptTickLocked(thread, now_ms);
    }
  }
  lock.unlock();
  for (XThread* thread : decayed) {
    thread->UpdateHostPriority();
  }
}

}  // namespace kernel
}  // namespace xe
