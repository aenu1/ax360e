/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xthread.h"

#if !XE_PLATFORM_WIN32
#include <signal.h>

#include <optional>
#endif

#include "xenia/base/byte_stream.h"
#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/base/profiling.h"
#include "xenia/base/threading.h"
#include "xenia/cpu/backend/code_cache.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xscheduler.h"
#include "xenia/kernel/xtimer.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xobject.h"
#if XE_PLATFORM_AX360E
#include "xenia/cpu/backend/a64/a64_backend.h"
#endif

DEFINE_bool(ignore_thread_priorities, false,
            "Ignores game-specified thread priorities.", "Kernel");
UPDATE_from_bool(ignore_thread_priorities, 2026, 4, 9, 12, true);
DEFINE_bool(ignore_thread_affinities, true,
            "Ignores game-specified thread affinities.", "Kernel");

#if 0
DEFINE_int64(stack_size_multiplier_hack, 1,
             "A hack for games with setjmp/longjmp issues.", "Kernel");
DEFINE_int64(main_xthread_stack_size_multiplier_hack, 1,
             "A hack for games with setjmp/longjmp issues.", "Kernel");
#endif

namespace xe {
namespace kernel {

const uint32_t XAPC::kSize;
const uint32_t XAPC::kDummyKernelRoutine;
const uint32_t XAPC::kDummyRundownRoutine;

using namespace xe::literals;

#if XE_PLATFORM_AX360E
static thread_local std::jmp_buf* tls_fiber_reentry_jmpbuf = nullptr;

static void fiber_reentry_terminate_handler() {
  if (tls_fiber_reentry_jmpbuf) {
    std::longjmp(*tls_fiber_reentry_jmpbuf, 1);
  }
  //
  std::abort();
}
#endif

uint32_t next_xthread_id_ = 0;

XThread::XThread(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType), guest_thread_(true) {}

XThread::XThread(KernelState* kernel_state, uint32_t stack_size,
                 uint32_t xapi_thread_startup, uint32_t start_address,
                 uint32_t start_context, uint32_t creation_flags,
                 bool guest_thread, bool main_thread, uint32_t guest_process)
    : XObject(kernel_state, kObjectType, !guest_thread),
      thread_id_(++next_xthread_id_),
      guest_thread_(guest_thread),
      main_thread_(main_thread) {
  creation_params_.stack_size = stack_size;
  creation_params_.xapi_thread_startup = xapi_thread_startup;
  creation_params_.start_address = start_address;
  creation_params_.start_context = start_context;

  // top 8 bits = processor ID (or 0 for default)
  // bit 0 = 1 to create suspended
  creation_params_.creation_flags = creation_flags;

  // Adjust stack size - min of 16k.
  if (creation_params_.stack_size < 16 * 1024) {
    creation_params_.stack_size = 16 * 1024;
  }
  creation_params_.guest_process = guest_process;
  // The kernel does not take a reference. We must unregister in the dtor.
  kernel_state_->RegisterThread(this);
}

XThread::~XThread() {
  // Unregister first to prevent lookups while deleting.
  kernel_state_->UnregisterThread(this);

  // Notify processor of our impending destruction.
  emulator()->processor()->OnThreadDestroyed(thread_id_);

  thread_.reset();

  if (thread_state_) {
    delete thread_state_;
  }
  kernel_state()->memory()->SystemHeapFree(tls_static_address_);
  kernel_state()->memory()->SystemHeapFree(pcr_address_);
  FreeStack();

  if (thread_) {
    // TODO(benvanik): platform kill
    XELOGE("Thread disposed without exiting");
  }
}

thread_local XThread* current_xthread_tls_ = nullptr;

bool XThread::IsInThread() { return Thread::IsInThread(); }

bool XThread::IsInThread(XThread* other) {
  return current_xthread_tls_ == other;
}

XThread* XThread::GetCurrentThread() {
  XThread* thread = reinterpret_cast<XThread*>(current_xthread_tls_);
  if (!thread) {
    assert_always("Attempting to use guest stuff from a non-guest thread.");
  }
  return thread;
}

uint32_t XThread::GetCurrentThreadHandle() {
  XThread* thread = XThread::GetCurrentThread();
  return thread->handle();
}

uint32_t XThread::GetCurrentThreadId() {
  XThread* thread = XThread::GetCurrentThread();
  return thread->guest_object<X_KTHREAD>()->thread_id;
}

uint32_t XThread::GetLastError() {
  XThread* thread = XThread::GetCurrentThread();
  return thread->last_error();
}

void XThread::SetLastError(uint32_t error_code) {
  XThread* thread = XThread::GetCurrentThread();
  thread->set_last_error(error_code);
}

uint32_t XThread::last_error() { return guest_object<X_KTHREAD>()->last_error; }

void XThread::set_last_error(uint32_t error_code) {
  guest_object<X_KTHREAD>()->last_error = error_code;
}

void XThread::set_name(const std::string_view name) {
  std::lock_guard<std::mutex> lock(thread_lock_);
  thread_name_ = fmt::format("{} ({:08X})", name, handle());

  if (thread_) {
    // May be getting set before the thread is created.
    // One the thread is ready it will handle it.
    thread_->set_name(thread_name_);
  }
}

static uint8_t next_cpu = 0;
static uint8_t GetFakeCpuNumber(uint8_t proc_mask) {
  // NOTE: proc_mask is logical processors, not physical processors or cores.
  if (!proc_mask) {
    // On Xbox 360, threads without an explicit processor assignment stay on
    // the same hardware thread as the parent.  Preserve this so that the
    // guest CPU assignment reflects the game's intent — parent-child thread
    // pairs that share a HW thread may rely on implicit serialization.
    // https://docs.microsoft.com/en-us/windows/win32/dxtecharts/coding-for-multiple-cores
    XThread* parent = current_xthread_tls_;
    if (parent) {
      return parent->active_cpu();
    }
    next_cpu = (next_cpu + 1) % 6;
    return next_cpu;
  }
  assert_false(proc_mask & 0xC0);

  uint8_t cpu_number = 7 - xe::lzcnt(proc_mask);
  assert_true(1 << cpu_number == proc_mask);
  assert_true(cpu_number < 6);
  return cpu_number;
}

void XThread::InitializeGuestObject() {
  auto guest_thread = guest_object<X_KTHREAD>();
  auto thread_guest_ptr = guest_object();
  guest_thread->header.type = X_OBJECT_TYPES::ThreadObject;
  guest_thread->suspend_count =
      (creation_params_.creation_flags & X_CREATE_SUSPENDED) ? 1 : 0;

  guest_thread->mutants_list.flink_ptr = (thread_guest_ptr + 0x10);
  guest_thread->mutants_list.blink_ptr = (thread_guest_ptr + 0x10);

  auto timer_wait_header_list_entry = memory()->HostToGuestVirtual(
      &guest_thread->wait_timeout_timer.header.wait_list);
  guest_thread->wait_timeout_block.wait_list_entry.flink_ptr =
      timer_wait_header_list_entry;
  guest_thread->wait_timeout_block.wait_list_entry.blink_ptr =
      timer_wait_header_list_entry;
  guest_thread->wait_timeout_block.thread = thread_guest_ptr;
  guest_thread->wait_timeout_block.object =
      memory()->HostToGuestVirtual(&guest_thread->wait_timeout_timer);
  guest_thread->wait_timeout_block.wait_result_xstatus = X_STATUS_TIMEOUT;
  guest_thread->wait_timeout_block.wait_type = X_KWAIT_REASON::WaitAny;

  guest_thread->stack_base = (this->stack_base_);
  guest_thread->stack_limit = (this->stack_limit_);
  guest_thread->stack_kernel = (this->stack_base_ - 240);
  guest_thread->tls_address = (this->tls_dynamic_address_);
  guest_thread->thread_state = KTHREAD_STATE_INITIALIZED;
  uint32_t process_info_block_address =
      creation_params_.guest_process ? creation_params_.guest_process
                                     : this->kernel_state_->GetTitleProcess();

  X_KPROCESS* process =
      memory()->TranslateVirtual<X_KPROCESS*>(process_info_block_address);
  uint32_t kpcrb = pcr_address_ + offsetof(X_KPCR, prcb_data);

  auto process_type = process->process_type;
  guest_thread->process_type_dup = process_type;
  guest_thread->process_type = process_type;
  guest_thread->apc_lists[0].Initialize(memory());
  guest_thread->apc_lists[1].Initialize(memory());

  guest_thread->process_priority_class = process->process_priority_class;
  auto base_prio = process->default_thread_priority;
  guest_thread->base_priority_copy = base_prio;
  guest_thread->base_priority = base_prio;
  guest_thread->priority = base_prio;
  guest_thread->max_dynamic_priority = process->max_dynamic_priority;
  guest_thread->quantum = process->quantum;

  // Sync the host-side priority tracking to match the guest defaults.
  // Games may later override these via KeSetPriorityThread.
  priority_ = base_prio;
  base_priority_ = base_prio;

  guest_thread->a_prcb_ptr = kpcrb;
  guest_thread->another_prcb_ptr = kpcrb;

  guest_thread->may_queue_apcs = 1;
  guest_thread->msr_mask = 0xFDFFD7FF;
  guest_thread->process = process_info_block_address;
  guest_thread->stack_alloc_base = this->stack_base_;
  guest_thread->create_time = Clock::QueryGuestSystemTime();
  guest_thread->timer_list.flink_ptr = thread_guest_ptr + 324;
  guest_thread->timer_list.blink_ptr = thread_guest_ptr + 324;
  guest_thread->thread_id = this->thread_id_;
  guest_thread->start_address = this->creation_params_.start_address;
  guest_thread->unk_154.flink_ptr = thread_guest_ptr + 340;
  uint32_t v9 = thread_guest_ptr;
  guest_thread->last_error = 0;
  guest_thread->unk_154.blink_ptr = v9 + 340;
  guest_thread->creation_flags = this->creation_params_.creation_flags;
  // According to nukernel.
  // guest_thread->host_xthread_stash = reinterpret_cast<void*>(this);

  /*
   * not doing this right at all! we're not using our threads context, because
   * we may be on the host and have no underlying context. in reality we should
   * have a context and acquire any locks using that context!
   */
  auto context_here = thread_state_->context();
  auto old_irql = xboxkrnl::xeKeKfAcquireSpinLock(
      context_here, &process->thread_list_spinlock);

  // todo: acquire dispatcher lock here?

  util::XeInsertTailList(&process->thread_list, &guest_thread->process_threads,
                         context_here);
  process->thread_count += 1;
  // todo: release dispatcher lock here?
  xboxkrnl::xeKeKfReleaseSpinLock(context_here, &process->thread_list_spinlock,
                                  old_irql);
}

bool XThread::AllocateStack(uint32_t size) {
  auto heap = memory()->LookupHeap(kStackAddressRangeBegin);

  auto alignment = heap->page_size();
  auto padding = heap->page_size() * 2;  // Guard page size * 2
  size = xe::round_up(size, alignment);
  auto actual_size = size + padding;

  uint32_t address = 0;
  if (!heap->AllocRange(
          kStackAddressRangeBegin, kStackAddressRangeEnd, actual_size,
          alignment, kMemoryAllocationReserve | kMemoryAllocationCommit,
          kMemoryProtectRead | kMemoryProtectWrite, false, &address)) {
    return false;
  }

  stack_alloc_base_ = address;
  stack_alloc_size_ = actual_size;
  stack_limit_ = address + (padding / 2);
  stack_base_ = stack_limit_ + size;

  // Setup the guard pages
  heap->Protect(stack_alloc_base_, padding / 2, kMemoryProtectNoAccess);
  heap->Protect(stack_base_, padding / 2, kMemoryProtectNoAccess);

  return true;
}

void XThread::FreeStack() {
  if (stack_alloc_base_) {
    auto heap = memory()->LookupHeap(kStackAddressRangeBegin);
    heap->Release(stack_alloc_base_);

    stack_alloc_base_ = 0;
    stack_alloc_size_ = 0;
    stack_base_ = 0;
    stack_limit_ = 0;
  }
}

X_STATUS XThread::Create() {
  // Thread kernel object.
  if (!CreateNative<X_KTHREAD>()) {
    XELOGW("Unable to allocate thread object");
    return X_STATUS_NO_MEMORY;
  }

  // Allocate a stack.
  if (!AllocateStack(creation_params_.stack_size)) {
    return X_STATUS_NO_MEMORY;
  }

  // Allocate TLS block.
  // Games will specify a certain number of 4b slots that each thread will get.
  xex2_opt_tls_info* tls_header = nullptr;
  auto module = kernel_state()->GetExecutableModule();
  if (module) {
    module->GetOptHeader(XEX_HEADER_TLS_INFO, &tls_header);
  }

  constexpr uint32_t kDefaultTlsSlotCount = 1024;
  uint32_t tls_slots = kDefaultTlsSlotCount;
  uint32_t tls_extended_size = 0;
  if (tls_header && tls_header->slot_count) {
    tls_slots = tls_header->slot_count;
    tls_extended_size = tls_header->data_size;
  }

  // Allocate both the slots and the extended data.
  // Some TLS is compiled with the binary (declspec(thread)) vars. The game
  // will directly access those through 0(r13).
  uint32_t tls_slot_size = tls_slots * 4;
  tls_total_size_ = tls_slot_size + tls_extended_size;
  tls_static_address_ = memory()->SystemHeapAlloc(tls_total_size_);
  tls_dynamic_address_ = tls_static_address_ + tls_extended_size;
  if (!tls_static_address_) {
    XELOGW("Unable to allocate thread local storage block");
    return X_STATUS_NO_MEMORY;
  }

  // Zero all of TLS.
  memory()->Fill(tls_static_address_, tls_total_size_, 0);
  if (tls_extended_size) {
    // If game has extended data, copy in the default values.
    assert_not_zero(tls_header->raw_data_address);
    memory()->Copy(tls_static_address_, tls_header->raw_data_address,
                   tls_header->raw_data_size);
  }

  // Allocate thread state block from heap.
  // https://web.archive.org/web/20170704035330/https://www.microsoft.com/msj/archive/S2CE.aspx
  // This is set as r13 for user code and some special inlined Win32 calls
  // (like GetLastError/etc) will poke it directly.
  // We try to use it as our primary store of data just to keep things all
  // consistent.
  // 0x000: pointer to tls data
  // 0x100: pointer to TEB(?)
  // 0x10C: Current CPU(?)
  // 0x150: if >0 then error states don't get set (DPC active bool?)
  // TEB:
  // 0x14C: thread id
  // 0x160: last error
  // So, at offset 0x100 we have a 4b pointer to offset 200, then have the
  // structure.
  pcr_address_ = memory()->SystemHeapAlloc(0x2D8);
  if (!pcr_address_) {
    XELOGW("Unable to allocate thread state block");
    return X_STATUS_NO_MEMORY;
  }

  // Allocate processor thread state.
  // This is thread safe.
  thread_state_ = new cpu::ThreadState(kernel_state()->processor(), thread_id_,
                                       stack_base_, pcr_address_);
  XELOGI("XThread{:08X} ({:X}) Stack: {:08X}-{:08X}", handle(), thread_id_,
         stack_limit_, stack_base_);

  // Exports use this to get the kernel.
  thread_state_->context()->kernel_state = kernel_state_;

#if XE_PLATFORM_AX360E
  // Enable the JIT guest-function-entry savestate park check for real
  // guest threads only. Host threads that run guest code (audio / command
  // processor workers) must never self-park: the savestate freeze tracks and
  // thaws only guest threads, so a parked host worker would stay suspended
  // forever and deadlock audio/graphics pause+restore.
  if (guest_thread_) {
    auto* a64b = static_cast<cpu::backend::a64::A64Backend*>(
        kernel_state()->processor()->backend());
    a64b->BackendContextForGuestContext(thread_state_->context())
        ->savestate_park_flag_addr =
        &cpu::backend::a64::A64Backend::g_savestate_park_flag;
  }
#elif XE_PLATFORM_WIN32
  // (Windows) x64 后端同款协作停靠:真 guest 线程置可停靠,宿主 worker
  // 保持 park_flag_addr 为 null(永不停靠)。经 Backend 虚接口分发。
  if (guest_thread_) {
    kernel_state()->processor()->backend()->savestate_thread_set_parkable(
        thread_state_->context());
  }
#endif

  uint8_t cpu_index = GetFakeCpuNumber(
      static_cast<uint8_t>(creation_params_.creation_flags >> 24));

  // Initialize the KTHREAD object.
  InitializeGuestObject();

  X_KPCR* pcr = memory()->TranslateVirtual<X_KPCR*>(pcr_address_);

  pcr->tls_ptr = tls_static_address_;
  pcr->pcr_ptr = pcr_address_;
  pcr->prcb_data.current_thread = guest_object();
  pcr->prcb = pcr_address_ + offsetof(X_KPCR, prcb_data);
  pcr->host_stash = reinterpret_cast<uint64_t>(thread_state_->context());
  pcr->stack_base_ptr = stack_base_;
  pcr->stack_end_ptr = stack_limit_;

  pcr->prcb_data.dpc_active = 0;  // DPC active bool?

  // Always retain when starting - the thread owns itself until exited.
  RetainHandle();

  xe::threading::Thread::CreationParameters params;

  params.create_suspended = true;

  params.stack_size = 16_MiB;  // Allocate a big host stack.
  thread_ = xe::threading::Thread::Create(params, [this]() {
#if XE_PLATFORM_AX360E
    // Keep the XThread object alive until this host thread is completely
    // done. On POSIX platforms XThread::Exit() releases the last handle and
    // then still needs to run xe::threading::Thread::Exit() (self-terminate,
    // which locks members of the threading wrapper). Without this extra
    // reference the object could be deleted right after ReleaseHandle(),
    // causing "pthread_mutex_lock called on a destroyed mutex".
    // The reference is dropped when leaving this lambda, including stack
    // unwinding triggered by pthread_exit() on thread termination.
    // Not needed on Windows: Thread::Exit() is ExitThread() there and never
    // touches the object after ReleaseHandle().
    struct HostThreadLifetimeGuard {
      XThread* t;
      explicit HostThreadLifetimeGuard(XThread* t) : t(t) { t->Retain(); }
      ~HostThreadLifetimeGuard() { t->Release(); }
    } lifetime_guard(this);
#endif

    // Set thread ID override. This is used by logging.
    xe::threading::set_current_thread_id(handle());

    // Set name immediately, if we have one.
    thread_->set_name(thread_name_);

    // Profiler needs to know about the thread.
    xe::Profiler::ThreadEnter(thread_name_.c_str());

    // Execute user code.
    current_xthread_tls_ = this;
    current_thread_ = this;
    cpu::ThreadState::Bind(this->thread_state());
    if (guest_thread_) {
      kernel_state()->scheduler()->ThreadAttached(this);
    }
    running_ = true;
    Execute();
    running_ = false;
    current_thread_ = nullptr;
    current_xthread_tls_ = nullptr;

    xe::Profiler::ThreadExit();

    // Release the self-reference to the thread.
    ReleaseHandle();
  });

  if (!thread_) {
    // TODO(benvanik): translate error?
    XELOGE("CreateThread failed");
    return X_STATUS_NO_MEMORY;
  }
  // 缓存调度器会读的这个线程的后端上下文字段。
  SchedBindBackendState();
  if (creation_params_.creation_flags & X_CREATE_SUSPENDED) {
    sched_.host_suspended = true;
  }

  // Set the thread name based on host ID (for easier debugging).
  if (thread_name_.empty()) {
    set_name(fmt::format("XThread{:04X}", thread_->system_id()));
  }

  if (creation_params_.creation_flags & 0x60) {
    host_priority_ = creation_params_.creation_flags & 0x20 ? 1 : 0;
    host_priority_set_ = true;
    thread_->set_priority(host_priority_);
  }

  // Assign the newly created thread to the logical processor, and also set up
  // the current CPU in KPCR and KTHREAD.
  SetActiveCpu(cpu_index);

  // Notify processor of our creation.
  emulator()->processor()->OnThreadCreated(handle(), thread_state_, this);

  if ((creation_params_.creation_flags & X_CREATE_SUSPENDED) == 0) {
    // Start the thread now that we're all setup.
    thread_->Resume();
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XThread::Exit(int exit_code) {
  // This may only be called on the thread itself.
  assert_true(XThread::GetCurrentThread() == this);
  // Diagnostic: threads have been observed exiting wholesale right
  // after a pause/resume thaw, leaving a screen-frozen game. Log the guest
  // call site (LR): LR in GAME code = the game decided to exit (trace its
  // condition); LR in the kernel/xapi startup shim = the thread function
  // RETURNED (replay unwound early - stack/return-path corruption).
  {
    auto* exit_context = thread_state_ ? thread_state_->context() : nullptr;
    if (exit_context) {
      const uint32_t exit_lr = static_cast<uint32_t>(exit_context->lr);
      const uint32_t exit_r1 = static_cast<uint32_t>(exit_context->r[1]);
      const uint32_t exit_r3 = static_cast<uint32_t>(exit_context->r[3]);
      const uint32_t exit_r4 = static_cast<uint32_t>(exit_context->r[4]);
      XELOGI(
          "XThread {:08X} '{}' exiting (code {}) at guest LR={:08X} "
          "r1={:08X} r3={:08X} r4={:08X}",
          handle(), name(), exit_code, exit_lr, exit_r1, exit_r3, exit_r4);
      // Hex of the call site for offline disassembly.
      if (exit_lr >= 16) {
        const uint32_t dump_va = exit_lr - 16;
        const auto* code_bytes =
            kernel_state()->memory()->TranslateVirtual<const uint8_t*>(
                dump_va);
        if (code_bytes) {
          XELOGI(
              "XThread {:08X} exit-site code {:08X}: "
              "{:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X} "
              "{:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X}",
              handle(), dump_va, code_bytes[0], code_bytes[1], code_bytes[2],
              code_bytes[3], code_bytes[4], code_bytes[5], code_bytes[6],
              code_bytes[7], code_bytes[8], code_bytes[9], code_bytes[10],
              code_bytes[11], code_bytes[12], code_bytes[13], code_bytes[14],
              code_bytes[15]);
        }
      }
    } else {
      XELOGI("XThread {:08X} '{}' exiting (code {})", handle(), name(),
             exit_code);
    }
  }
  // TODO(chrispy): not sure if this order is correct, should it come after
  // apcs?
  auto kthread = guest_object<X_KTHREAD>();
  auto cpu_context = thread_state_->context();
  kthread->terminated = 1;

  // TODO(benvanik): dispatch events? waiters? etc?
  RundownAPCs();

  // Set exit code.
  kthread->header.signal_state = 1;
  kthread->exit_status = exit_code;

  auto kprocess = cpu_context->TranslateVirtual(kthread->process);

  uint32_t old_irql = xboxkrnl::xeKeKfAcquireSpinLock(
      cpu_context, &kprocess->thread_list_spinlock);

  util::XeRemoveEntryList(&kthread->process_threads, cpu_context);

  kprocess->thread_count = kprocess->thread_count - 1;

  xboxkrnl::xeKeKfReleaseSpinLock(cpu_context, &kprocess->thread_list_spinlock,
                                  old_irql);

  if (auto* scheduler = kernel_state() ? kernel_state()->scheduler() : nullptr) {
    scheduler->ThreadExit(this);
  }
  kernel_state()->OnThreadExit(this);

  // Notify processor of our exit.
  emulator()->processor()->OnThreadExit(thread_id_);

  // NOTE: unless PlatformExit fails, expect it to never return!
  current_xthread_tls_ = nullptr;
  current_thread_ = nullptr;
  xe::Profiler::ThreadExit();

  running_ = false;
#if XE_PLATFORM_AX360E
  // Balance the HostThreadLifetimeGuard reference taken in the host thread
  // routine, keeping the object alive through the Thread::Exit() call below.
  Retain();
#endif
  ReleaseHandle();

  // NOTE: this does not return!
  xe::threading::Thread::Exit(exit_code);
  return X_STATUS_SUCCESS;
}

X_STATUS XThread::Terminate(int exit_code) {
  // Diagnostic: catch terminations.
  XELOGI("XThread {:08X} '{}' TERMINATED (code {})", handle(), name(),
         exit_code);
  // TODO(benvanik): inform the profiler that this thread is exiting.

  // Set exit code.
  X_KTHREAD* thread = guest_object<X_KTHREAD>();
  thread->header.signal_state = 1;
  thread->exit_status = exit_code;

  if (auto* scheduler = kernel_state() ? kernel_state()->scheduler() : nullptr) {
    scheduler->ThreadExit(this);
  }
  // Notify processor of our exit.
  emulator()->processor()->OnThreadExit(thread_id_);

  running_ = false;
  if (XThread::IsInThread(this)) {
#if XE_PLATFORM_AX360E
    // Balance the HostThreadLifetimeGuard reference taken in the host thread
    // routine, keeping the object alive through the Thread::Exit() call.
    Retain();
#endif
    ReleaseHandle();
    xe::threading::Thread::Exit(exit_code);
  } else {
    thread_->Terminate(exit_code);
    ReleaseHandle();
  }

  return X_STATUS_SUCCESS;
}

void XThread::Execute() {
  XELOGKERNEL("XThread::Execute thid {} (handle={:08X}, '{}', native={:08X})",
              thread_id_, handle(), thread_name_, thread_->system_id());
  // Let the kernel know we are starting.
  kernel_state()->OnThreadExecute(this);

  // Dispatch any APCs that were queued before the thread was created first.
  DeliverAPCs();

  uint32_t address;
  std::vector<uint64_t> args;
  bool want_exit_code;
  int exit_code = 0;

  // If a XapiThreadStartup value is present, we use that as a trampoline.
  // Otherwise, we are a raw thread.
  if (creation_params_.xapi_thread_startup) {
    address = creation_params_.xapi_thread_startup;
    args.push_back(creation_params_.start_address);
    args.push_back(creation_params_.start_context);
    want_exit_code = false;
  } else {
    // Run user code.
    address = creation_params_.start_address;
    args.push_back(creation_params_.start_context);
    want_exit_code = true;
  }

  // Set up reentry mechanism for fiber-based stack switching.
  // When Reenter() is called (e.g., by KeSetCurrentStackPointers), it
  // unwinds back here to re-enter at a new guest address.
  //
  // On Linux, C++ exceptions are used so that DWARF unwind info (registered
  // for JIT code via __register_frame) allows proper destructor/RAII cleanup
  // through both JIT and host C++ frames.
  //
  // On Windows, setjmp/longjmp is used because MSVC's longjmp performs SEH
  // stack unwinding which already calls destructors.
  uint32_t next_address;
#if XE_PLATFORM_AX360E
    // FiberReentryException has a low chance of not being caught, causing termination after.
    // avoid error "terminating due to uncaught exception of type xe::kernel::FiberReentryException"

    auto old_terminate = std::set_terminate(fiber_reentry_terminate_handler);
    tls_fiber_reentry_jmpbuf = &reentry_jmp_buf_;

    if (setjmp(reentry_jmp_buf_) == 0) {
      try {
        exit_code = static_cast<int>(kernel_state()->processor()->Execute(
            thread_state_, address, args.data(), args.size()));
        next_address = 0;
      } catch (const FiberReentryException& e) {
#if XE_PLATFORM_LINUX
        // Ensure SIGRTMIN (used for thread suspend) is not left blocked.
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGRTMIN);
        pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
#endif
        next_address = e.address;
      }
    }
    else {
      XELOGW("XThread::Execute longjmp FALLBACK: thread='{}', next_addr={:08X}",
             thread_name_, pending_reenter_address_);
      next_address = pending_reenter_address_;
      pending_reenter_address_ = 0;
    }

    while (next_address != 0) {
      if (setjmp(reentry_jmp_buf_) == 0) {
        try {
          kernel_state()->processor()->ExecuteRaw(thread_state_, next_address);
          next_address = 0;
          if (want_exit_code) {
            exit_code = static_cast<int>(thread_state_->context()->r[3]);
          }
        } catch (const FiberReentryException& e) {
#if XE_PLATFORM_LINUX
          sigset_t set;
          sigemptyset(&set);
          sigaddset(&set, SIGRTMIN);
          pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
#endif
          next_address = e.address;
        }
      } else {
        XELOGW("XThread::Execute longjmp FALLBACK: thread='{}', next_addr={:08X}",
               thread_name_, pending_reenter_address_);
        next_address = pending_reenter_address_;
        pending_reenter_address_ = 0;
      }
    }

    std::set_terminate(old_terminate);
    tls_fiber_reentry_jmpbuf = nullptr;

#elif !XE_PLATFORM_WIN32
  try {
    exit_code = static_cast<int>(kernel_state()->processor()->Execute(
        thread_state_, address, args.data(), args.size()));
    next_address = 0;
  } catch (const FiberReentryException& e) {
#if XE_PLATFORM_LINUX
    // Ensure SIGRTMIN (used for thread suspend) is not left blocked.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGRTMIN);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
#endif
    next_address = e.address;
  }

  while (next_address != 0) {
    try {
      kernel_state()->processor()->ExecuteRaw(thread_state_, next_address);
      next_address = 0;
      if (want_exit_code) {
        exit_code = static_cast<int>(thread_state_->context()->r[3]);
      }
    } catch (const FiberReentryException& e) {
#if XE_PLATFORM_LINUX
      sigset_t set;
      sigemptyset(&set);
      sigaddset(&set, SIGRTMIN);
      pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
#endif
      next_address = e.address;
    }
  }
#else
  if (setjmp(reentry_jmp_buf_) != 0) {
    next_address = reentry_address_;
  } else {
    exit_code = static_cast<int>(kernel_state()->processor()->Execute(
        thread_state_, address, args.data(), args.size()));
    next_address = 0;
  }

  while (next_address != 0) {
    if (setjmp(reentry_jmp_buf_) != 0) {
      next_address = reentry_address_;
    } else {
      kernel_state()->processor()->ExecuteRaw(thread_state_, next_address);
      next_address = 0;
      if (want_exit_code) {
        exit_code = static_cast<int>(thread_state_->context()->r[3]);
      }
    }
  }
#endif

  // If we got here it means the execute completed without an exit being called.
  // Treat the return code as an implicit exit code (if desired).
  Exit(!want_exit_code ? 0 : exit_code);
}

void XThread::Reenter(uint32_t address) {
  // Called when the game switches fiber stacks (e.g., via
  // KeSetCurrentStackPointers in games like Forza Horizon 2).
  // Must unwind through all frames between here and Execute().
#if !XE_PLATFORM_WIN32
  // Throw a C++ exception that unwinds through JIT frames (using DWARF
  // .eh_frame info) and host frames (using compiler-generated DWARF),
  // calling destructors properly along the way.
#if XE_PLATFORM_AX360E
  pending_reenter_address_ = address;
#endif
  throw FiberReentryException{address};
#else
  reentry_address_ = address;
  std::longjmp(reentry_jmp_buf_, 1);
#endif
}

void XThread::EnterCriticalRegion() {
  guest_object<X_KTHREAD>()->apc_disable_count--;
}

void XThread::LeaveCriticalRegion() {
  auto kthread = guest_object<X_KTHREAD>();
  // this has nothing to do with user mode apcs!
  auto apc_disable_count = ++kthread->apc_disable_count;
}

void XThread::EnqueueApc(uint32_t normal_routine, uint32_t normal_context,
                         uint32_t arg1, uint32_t arg2, uint32_t apc_mode,
                         bool internal_apc) {
  const bool success = TryEnqueueApc(normal_routine, normal_context, arg1,
                                     arg2, apc_mode, internal_apc);
  xenia_assert(success);
}

bool XThread::TryEnqueueApc(uint32_t normal_routine, uint32_t normal_context,
                            uint32_t arg1, uint32_t arg2, uint32_t apc_mode,
                            bool internal_apc,
                            std::function<void()> completion,
                            uint32_t* out_apc_ptr) {
  if (out_apc_ptr) {
    *out_apc_ptr = 0;
  }
  // 入队要借一份 guest 上下文：翻译地址，自旋锁记持有者、升降 IRQL。这里
  // 跑的不一定是入队的目标线程，所以不能用 this 的上下文，借调用线程
  // 自己的；调用方是没有 ThreadState 的宿主线程时（定时器线程、I/O 完成
  // 线程），用内核状态给宿主线程备的那份。
  auto* thread_state = cpu::ThreadState::Get();
  cpu::ppc::PPCContext* context =
      thread_state ? thread_state->context()
                   : xboxkrnl::xeHostThreadContext(kernel_state());
  if (!context) {
    XELOGE("EnqueueApc: no guest context on a host thread, APC {:08X} "
           "dropped",
           normal_routine);
    return false;
  }
  const bool queued = xboxkrnl::xeNtQueueApcThread(
                          this->handle(), normal_routine, normal_context, arg1,
                          arg2, context, apc_mode, internal_apc,
                          std::move(completion), out_apc_ptr) ==
                      X_STATUS_SUCCESS;
  return queued;
}

bool XThread::RemoveQueuedApc(uint32_t apc_ptr) {
  auto* thread_state = cpu::ThreadState::Get();
  cpu::ppc::PPCContext* context =
      thread_state ? thread_state->context()
                   : xboxkrnl::xeHostThreadContext(kernel_state());
  if (!context) {
    return false;
  }
  return xboxkrnl::xeRemoveQueuedApc(this, apc_ptr, context);
}

void XThread::SetCurrentThread() { current_xthread_tls_ = this; }

void XThread::DeliverAPCs() {
  // https://www.drdobbs.com/inside-nts-asynchronous-procedure-call/184416590?pgno=1
  // https://www.drdobbs.com/inside-nts-asynchronous-procedure-call/184416590?pgno=7
  xboxkrnl::xeProcessUserApcs(thread_state_->context());
}

void XThread::RundownAPCs() {
  xboxkrnl::xeRundownApcs(thread_state_->context());
}

int32_t XThread::QueryPriority() { return thread_->priority(); }

// Map Xenon's 0-31 priority range across the available host priority levels.
// Priority 18 (0x12) is the Xenon real-time threshold — threads at or above
// it don't get quantum decay on real hardware.
static int32_t GuestPriorityToHost(int32_t guest_priority) {
  if (guest_priority >= 24) {
    return xe::threading::ThreadPriority::kHighest;
  } else if (guest_priority >= 17) {
    return xe::threading::ThreadPriority::kAboveNormal;
  } else if (guest_priority >= 10) {
    return xe::threading::ThreadPriority::kNormal;
  } else if (guest_priority >= 5) {
    return xe::threading::ThreadPriority::kBelowNormal;
  } else {
    return xe::threading::ThreadPriority::kLowest;
  }
}

bool XThread::SchedulerActive() const {
  auto* scheduler = Scheduler::current();
  return scheduler && scheduler->enabled() && is_guest_thread();
}

int32_t XThread::SetPriority(int32_t new_priority) {
  if (SchedulerActive()) {
    return kernel_state()->scheduler()->SetPriority(this, new_priority);
  }
  // 不挂调度器时的退路：负值可能来自 KeSetBasePriorityThread
  // （相对进程 base 的带符号偏移）。
  int32_t clamped = std::max(new_priority, 0);
  int32_t previous = priority_;
  if (is_guest_thread()) {
    guest_object<X_KTHREAD>()->priority = static_cast<uint8_t>(clamped);
  }
  priority_ = clamped;
  base_priority_ = clamped;
  quantum_start_ms_ = Clock::QueryHostUptimeMillis();
  UpdateHostPriority();
  return previous;
}

int32_t XThread::QueryBasePriority() {
  if (SchedulerActive()) {
    return kernel_state()->scheduler()->QueryBasePriority(this);
  }
  // 不挂调度器时的退路：基优先级就是按 increment 本身存的。
  return QueryPriority();
}

int32_t XThread::SetBasePriority(int32_t increment) {
  if (SchedulerActive()) {
    return kernel_state()->scheduler()->SetBasePriority(this, increment);
  }
  int32_t previous = QueryPriority();
  SetPriority(increment);
  return previous;
}

void XThread::UpdateHostPriority() {
  if (!thread_ || cvars::ignore_thread_priorities) {
    return;
  }
  int32_t host_priority = GuestPriorityToHost(priority_);
  if (!host_priority_set_ || host_priority != host_priority_) {
    host_priority_set_ = true;
    host_priority_ = host_priority;
    thread_->set_priority(host_priority);
  }
}

void XThread::SchedBindBackendState() {
  if (!kernel_state_ || !thread_state_) {
    return;
  }
  auto* backend = kernel_state_->emulator()->processor()->backend();
  void* context = thread_state_->context();
  auto state = backend->savestate_thread(context);
  host_call_depth_ = state.host_call_depth;
  savestate_parked_ = state.parked;
  park_kind_ = state.park_kind;
  jit_flag_ = backend->guest_sched_flag(context);
  auto* code_cache = backend->code_cache();
  if (code_cache) {
    jit_code_base_ = code_cache->execute_base_address();
    jit_code_size_ = code_cache->total_size();
  }
  if (pcr_address_) {
    pcr_ = memory()->TranslateVirtual<X_KPCR*>(pcr_address_);
  }
}

bool XThread::SavestateFreezeActive() const {
  return kernel_state_ && xe::kernel::SavestateFreezeActive(kernel_state_);
}

void XThread::YieldExecution() {
  if (SchedulerActive()) {
    kernel_state()->scheduler()->ThreadYield(this);
  } else {
    xe::threading::MaybeYield();
  }
}

void XThread::OnIrqlLowered() {
  if (SchedulerActive()) {
    kernel_state()->scheduler()->IrqlLowered(this);
  }
}

void XThread::CheckQuantumAndDecay() {
  if (cvars::ignore_thread_priorities) {
    return;
  }
  if (SchedulerActive()) {
    // 调度器的时钟拍按线程真正在跑的时间记账。
    return;
  }
  // Real-time threads (current priority >= 0x12) don't decay on Xenon.
  if (priority_ >= 18) {
    return;
  }

  uint64_t now = Clock::QueryHostUptimeMillis();
  uint64_t elapsed = now - quantum_start_ms_;
  // On Xenon, the clock interrupt fires every ~1ms and decrements the
  // thread's quantum by 3.  The process quantum is 60, so it takes ~20ms
  // for quantum to expire.  When it does, the scheduler decays the
  // effective priority by exactly 1 and resets quantum.  We approximate
  // this by decaying 1 priority level per 20ms of elapsed wall-clock time.
  constexpr uint64_t kQuantumPeriodMs = 20;
  if (elapsed < kQuantumPeriodMs) {
    return;
  }

  int32_t decay_steps = static_cast<int32_t>(elapsed / kQuantumPeriodMs);
  // On the first decay step, drain the accumulated priority boost as well.
  // The real kernel computes: new_prio = priority - boost_accumulator - 1
  // then zeroes the accumulator.  Additional decay steps (if the timer
  // callback was late) each subtract 1 more.
  int32_t total_decay = boost_amount_ + decay_steps;
  boost_amount_ = 0;

  int32_t new_priority = priority_ - total_decay;
  if (new_priority < base_priority_) {
    new_priority = base_priority_;
  }
  if (new_priority != priority_) {
    priority_ = new_priority;
    if (is_guest_thread()) {
      guest_object<X_KTHREAD>()->priority = static_cast<uint8_t>(new_priority);
    }
    thread_->set_priority(GuestPriorityToHost(new_priority));
  }
  quantum_start_ms_ = now;
}

void XThread::BoostOnWake(int32_t increment) {
  if (cvars::ignore_thread_priorities) {
    return;
  }
  if (SchedulerActive()) {
    // 由调度器在线程变为就绪时施加。
    return;
  }

  // Real-time threads (priority >= 0x12) just get their quantum reset.
  if (priority_ >= 18) {
    boost_amount_ = 0;
    quantum_start_ms_ = Clock::QueryHostUptimeMillis();
    return;
  }

  // Match the real kernel (xeEnqueueThreadPostWait):
  //   - Only apply boost if there is no pending decay (priority_decrement == 0)
  //     AND boost is not disabled on this thread.
  //   - Boosted priority = base + increment, clamped to max_priority_cap.
  //   - Only boost UP — never lower priority below its current value.
  bool apply_boost = false;
  if (increment > 0 && is_guest_thread()) {
    auto* kthread = guest_object<X_KTHREAD>();
    if (kthread->priority_decrement == 0 && !kthread->boost_disabled) {
      apply_boost = true;
    }
  } else if (increment > 0) {
    // Host threads (non-guest): apply boost unconditionally.
    apply_boost = true;
  }

  if (apply_boost) {
    int32_t boosted = base_priority_ + increment;
    // Clamp to the per-thread max dynamic priority cap.
    // For title threads this is 17 (just below real-time threshold).
    int32_t max_cap = 17;
    if (is_guest_thread()) {
      uint8_t guest_cap = guest_object<X_KTHREAD>()->max_dynamic_priority;
      if (guest_cap > 0) {
        max_cap = guest_cap;
      }
    }
    if (boosted > max_cap) {
      boosted = max_cap;
    }
    // Only boost UP, never lower.
    if (boosted > priority_) {
      priority_ = boosted;
      boost_amount_ = priority_ - base_priority_;
      if (is_guest_thread()) {
        guest_object<X_KTHREAD>()->priority = static_cast<uint8_t>(priority_);
      }
      thread_->set_priority(GuestPriorityToHost(priority_));
    }
  }

  quantum_start_ms_ = Clock::QueryHostUptimeMillis();
}

void XThread::SetAffinity(uint32_t affinity) {
  SetActiveCpu(GetFakeCpuNumber(affinity));
}

uint8_t XThread::active_cpu() const {
  const X_KPCR& pcr = *memory()->TranslateVirtual<const X_KPCR*>(pcr_address_);
  return pcr.prcb_data.current_cpu;
}

void XThread::SetActiveCpu(uint8_t cpu_index) {
  // May be called during thread creation - don't skip if current == new.

  assert_true(cpu_index < 6);

  X_KPCR& pcr = *memory()->TranslateVirtual<X_KPCR*>(pcr_address_);
  pcr.prcb_data.current_cpu = cpu_index;

  if (is_guest_thread()) {
    X_KTHREAD& thread_object =
        *memory()->TranslateVirtual<X_KTHREAD*>(guest_object());
    thread_object.current_cpu = cpu_index;
    if (auto* scheduler = kernel_state() ? kernel_state()->scheduler() : nullptr) {
      scheduler->SetCpu(this, cpu_index);
    }
  }

  if (xe::threading::logical_processor_count() >= 6) {
    if (!cvars::ignore_thread_affinities) {
      thread_->set_affinity_mask(uint64_t(1) << cpu_index);
    }
  } else {
    // there no good reason why we need to log this... we don't perfectly
    // emulate the 360's scheduler in any way
    // XELOGW("Too few processor cores - scheduling will be wonky");
  }
}

bool XThread::GetTLSValue(uint32_t slot, uint32_t* value_out) {
  if (slot * 4 > tls_total_size_) {
    return false;
  }

  auto mem = memory()->TranslateVirtual(tls_dynamic_address_ + slot * 4);
  *value_out = xe::load_and_swap<uint32_t>(mem);
  return true;
}

bool XThread::SetTLSValue(uint32_t slot, uint32_t value) {
  if (slot * 4 >= tls_total_size_) {
    return false;
  }

  auto mem = memory()->TranslateVirtual(tls_dynamic_address_ + slot * 4);
  xe::store_and_swap<uint32_t>(mem, value);
  return true;
}

uint32_t XThread::suspend_count() {
  return guest_object<X_KTHREAD>()->suspend_count;
}

X_FILETIME XThread::creation_time() {
  return static_cast<X_FILETIME>(guest_object<X_KTHREAD>()->create_time);
}

uint32_t XThread::start_address() {
  return guest_object<X_KTHREAD>()->start_address;
}

X_STATUS XThread::Resume(uint32_t* out_suspend_count) {
  // 从存档恢复出来时已终止的线程根本没有宿主线程。真正的 NT 语义：
  // 恢复已终止的线程会失败，且没有副作用。
  if (!thread_) {
    if (out_suspend_count) {
      *out_suspend_count = 0;
    }
    return X_STATUS_SUSPEND_COUNT_EXCEEDED;
  }
  X_KTHREAD* guest_thread = guest_object<X_KTHREAD>();
  auto* count =
      reinterpret_cast<std::atomic_uint8_t*>(&guest_thread->suspend_count);
  uint8_t previous = count->load(std::memory_order_acquire);
  if (previous == 0) {
    if (out_suspend_count) {
      *out_suspend_count = 0;
    }
    return X_STATUS_SUSPEND_COUNT_EXCEEDED;
  }
  uint8_t expected = previous;
  count->compare_exchange_strong(expected, uint8_t(previous - 1));
  if (out_suspend_count) {
    *out_suspend_count = previous;
  }
  if (previous != 1) {
    return X_STATUS_SUCCESS;
  }
  {
    std::lock_guard<std::mutex> lock(suspend_mutex_);
    suspend_cv_.notify_all();
  }
  if (SchedulerActive()) {
    kernel_state()->scheduler()->GuestResumed(this);
  }
  if (sched_.host_suspended) {
    sched_.host_suspended = false;
    uint32_t unused_host_suspend_count = 0;
    thread_->Resume(&unused_host_suspend_count);
  }
  return X_STATUS_SUCCESS;
}

X_STATUS XThread::Suspend(uint32_t* out_suspend_count) {
  // See Resume(): dead-restored threads have no host thread.
  if (!thread_) {
    if (out_suspend_count) {
      *out_suspend_count = 0;
    }
    return X_STATUS_SUSPEND_COUNT_EXCEEDED;
  }
  // this normally holds the apc lock for the thread, because it queues a kernel
  // mode apc that does the actual suspension

  X_KTHREAD* guest_thread = guest_object<X_KTHREAD>();

  uint8_t previous_suspend_count =
      reinterpret_cast<std::atomic_uint8_t*>(&guest_thread->suspend_count)
          ->fetch_add(1);
  if (out_suspend_count) {
    *out_suspend_count = previous_suspend_count;
  }

  // If we had suspend count wrap around and go back to 0 then thread is not
  // suspended.
  if (guest_thread->suspend_count == 0) {
    return X_STATUS_SUCCESS;
  }

  if (SchedulerActive()) {
    if (IsInThread(this)) {
      // 就地挂起宿主线程会让它的 CPU 一直被锁着；有了调度器之后，
      // 那个 CPU 上的其它线程也跟着锁死。
      SuspendSelf();
      return X_STATUS_SUCCESS;
    }
    if (kernel_state()->scheduler()->GuestSuspend(this)) {
      return X_STATUS_SUCCESS;
    }
  }

  uint32_t unused_host_suspend_count = 0;
  sched_.host_suspended = true;
  thread_->Suspend(&unused_host_suspend_count);
  return X_STATUS_SUCCESS;
}

void XThread::SuspendSelf() {
  X_KTHREAD* guest_thread = guest_object<X_KTHREAD>();
  bool scheduled = SchedulerActive();
  if (scheduled) {
    kernel_state()->scheduler()->ThreadBlocked(this);
  }
  {
    std::unique_lock<std::mutex> lock(suspend_mutex_);
    suspend_cv_.wait(lock, [guest_thread]() { return guest_thread->suspend_count == 0; });
  }
  if (scheduled) {
    kernel_state()->scheduler()->ThreadReady(this, 0);
  }
}

#if !XE_PLATFORM_WIN32
uint32_t XThread::SelfSuspend() {
  auto guest_thread = guest_object<X_KTHREAD>();
  uint32_t previous;
  {
    std::unique_lock<std::mutex> lock(suspend_mutex_);
    previous = guest_thread->suspend_count;
    guest_thread->suspend_count++;
  }
  SuspendSelf();
  return previous;
}
#endif  // !XE_PLATFORM_WIN32

X_STATUS XThread::Delay(uint32_t processor_mode, uint32_t alertable,
                        uint64_t interval) {
  int64_t timeout_ticks = interval;
  uint32_t timeout_ms;
  if (timeout_ticks > 0) {
    // Absolute time, based on January 1, 1601.
    // TODO(benvanik): convert time to relative time.
    assert_always();
    timeout_ms = 0;
  } else if (timeout_ticks < 0) {
    // Relative time. The kernel wakes the thread on a clock tick, so a delay
    // always lasts until the next tick boundary: 1ms asks for 2ms.
    timeout_ms = uint32_t(-timeout_ticks / 10000) + 1;
  } else {
    timeout_ms = 0;
  }

  bool scheduled = SchedulerActive();
  if (timeout_ms == 0) {
    // 零超时就是把这个 CPU 交给下一个线程。
    if (alertable) {
      auto result = xe::threading::AlertableSleep(std::chrono::milliseconds(0));
      if (result == xe::threading::SleepResult::kAlerted &&
          xboxkrnl::xeDeliverApcs(thread_state_->context(), processor_mode) ==
              X_STATUS_USER_APC) {
        return X_STATUS_USER_APC;
      }
    }
    YieldExecution();
    return X_STATUS_SUCCESS;
  }

  timeout_ms = Clock::ScaleGuestDurationMillis(timeout_ms);
  // Thaw grace: a thread parked at the Delay thunk replays the
  // call with its FULL duration, re-sleeping time the game already spent
  // before the pause. During the grace window treat the delay as expired
  // (one immediate wake-up); the guest clock keeps the game's sense of
  // time consistent. See xobject.h.
  if (consume_thaw_grace()) {
    // One-shot per thread (see consume_thaw_grace): only the
    // FIRST delay after a thaw is fast-forwarded.
    const uint64_t grace_deadline = thaw_grace_deadline_host_ms.load(
        std::memory_order_relaxed);
    if (grace_deadline) {
      const auto now_ms = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
      if (now_ms < grace_deadline) {
        timeout_ms = 0;
      }
    }
  }
  if (timeout_ms == 0) {
    YieldExecution();
    return X_STATUS_SUCCESS;
  }
  // 延迟在某一拍的末尾结束，正在走的这一拍算第一拍（真机实测）。到期时间排进
  // 定时器队列：同一拍里另有严格早到的到期会把它带到那一拍的开头，它自己到期
  // 的下一拍也会触发定时器扫描。
  std::optional<TickWait> tick_wait;
  tick_wait.emplace(kernel_state(), uint32_t(timeout_ms));
  const uint64_t deadline_ns = tick_wait->deadline_ns();
  if (scheduled) {
    kernel_state()->scheduler()->ThreadBlocked(this);
  }
  X_STATUS result = X_STATUS_SUCCESS;
  if (alertable) {
    while (xe::threading::AlertableSleepUntilPrecise(deadline_ns) ==
           xe::threading::SleepResult::kAlerted) {
      // 宿主警醒只说明可能有 APC 在等。内核 APC 现在跑、延迟继续；用户 APC
      // 结束它，但只限以用户模式请求的延迟（同真机）。
      if (scheduled) {
        kernel_state()->scheduler()->ThreadReady(this, 0);
      }
      if (xboxkrnl::xeDeliverApcs(thread_state_->context(), processor_mode) ==
          X_STATUS_USER_APC) {
        return X_STATUS_USER_APC;
      }
      if (xe::threading::SteadyNowNs() >= deadline_ns) {
        return result;
      }
      if (scheduled) {
        kernel_state()->scheduler()->ThreadBlocked(this);
      }
    }
  } else {
    // 宿主这一侧照样用可警醒的睡眠：内核 APC 排过来时要把它叫醒。内核 APC
    // 现在跑、延迟继续（同真机）；用户 APC 留着。
    while (xe::threading::AlertableSleepUntilPrecise(deadline_ns) ==
           xe::threading::SleepResult::kAlerted) {
      if (scheduled) {
        kernel_state()->scheduler()->ThreadReady(this, 0);
      }
      xboxkrnl::xeProcessKernelApcs(thread_state_->context());
      if (xe::threading::SteadyNowNs() >= deadline_ns) {
        break;
      }
      if (scheduled) {
        kernel_state()->scheduler()->ThreadBlocked(this);
      }
    }
    // 延迟结束时还挂着的内核 APC 在回到 guest 之前跑掉（同真机的调用返回路径）。
    xboxkrnl::xeProcessKernelApcs(thread_state_->context());
  }
  if (scheduled) {
    kernel_state()->scheduler()->ThreadReady(this, 0);
  }
  return result;
}

struct ThreadSavedState {
  uint32_t thread_id;
  bool is_main_thread;  // Is this the main thread?
  bool is_running;

  uint32_t apc_head;
  uint32_t tls_static_address;
  uint32_t tls_dynamic_address;
  uint32_t tls_total_size;
  uint32_t pcr_address;
  uint32_t stack_base;        // High address
  uint32_t stack_limit;       // Low address
  uint32_t stack_alloc_base;  // Allocation address
  uint32_t stack_alloc_size;  // Allocation size

  // Context (invalid if not running)
  struct {
    uint64_t lr;
    uint64_t ctr;
    uint64_t r[32];
    double f[32];
    vec128_t v[128];
    uint32_t cr[8];
    uint32_t fpscr;
    uint8_t xer_ca;
    uint8_t xer_ov;
    uint8_t xer_so;
    uint8_t vscr_sat;
    uint32_t pc;
  } context;
};

bool XThread::Save(ByteStream* stream) {
  if (!guest_thread_) {
    // Host XThreads are expected to be recreated on their own.
    return false;
  }

  XELOGI("XThread {:08X} serializing (running={} guest={})...", handle(),
         running_, guest_thread_);

#if XE_PLATFORM_AX360E
  // There is no win32-style stack walker on Android, so threads
  // cannot be stepped to a safe point from outside. Instead the savestate
  // flow parks every guest thread either at a guest-to-host thunk entry
  // (savestate_parked) or suspends it while it is inside host code entered
  // through the thunk (host_call_depth > 0). In both cases the live JIT
  // register state was spilled into the backend context by the thunk itself,
  // and the replay PC maps back from the thunk return address.
  auto* a64_backend = static_cast<cpu::backend::a64::A64Backend*>(
      emulator()->processor()->backend());
  cpu::backend::a64::A64BackendContext* bc = nullptr;
  if (thread_state_) {
    bc = a64_backend->BackendContextForGuestContext(thread_state_->context());
  }

  uint32_t pc = 0;
  if (running_) {
    if (!bc) {
      XELOGE("XThread {:08X} failed to save: no thread state!", handle());
      return false;
    }
    const bool parked =
        bc->savestate_parked.load(std::memory_order_acquire) != 0;
    if (!parked && bc->host_call_depth == 0) {
      XELOGE("XThread {:08X} failed to save: not at a savestate safe point!",
             handle());
      assert_always();
      return false;
    }
    if (parked && bc->savestate_park_kind == 2) {
      // Frozen at a guest function entry: the JIT recorded the replay
      // PC and all guest state is synchronized into the PPCContext here, so
      // there is no live register spill to map or reload.
      pc = bc->savestate_replay_pc;
    } else {
      pc = a64_backend->SavestateHostLrToGuestPc(bc->saved_host_lr);
    }
    if (!pc) {
      XELOGE("XThread {:08X} failed to save: could not map replay PC!",
             handle());
      return false;
    }
    // Diagnostic: where each running thread was frozen.
    XELOGI("XThread {:08X} '{}' save: park_kind={} replay_pc={:08X}", handle(),
           thread_name_, parked ? bc->savestate_park_kind : 0, pc);
  }
#else
  uint32_t pc = 0;
  // (Windows) x64 协作停靠优先:冻结编排保证每个运行中的 guest 线程要么
  // 停在安全点(parked),要么经 thunk 进入宿主代码(host_call_depth>0,
  // 寄存器溢出新鲜)。停靠不可用时回退到旧的步进路径(有跑真实 guest 代码
  // 的固有风险,见 t 压测记录)。
  auto* backend = emulator()->processor()->backend();
  const bool parked_mode = backend->supports_savestate_park();
  uint32_t park_kind = 0;
  if (running_ && parked_mode) {
    auto st = backend->savestate_thread(thread_state_->context());
    const bool parked =
        st.parked && st.parked->load(std::memory_order_acquire) != 0;
    park_kind = st.park_kind ? *st.park_kind : 0;
    if (parked && park_kind == 2) {
      // 函数入口停靠:guest 状态已全部同步进 PPCContext,无寄存器溢出。
      pc = st.replay_pc ? *st.replay_pc : 0;
    } else if (st.host_call_depth && *st.host_call_depth != 0 &&
               st.saved_host_lr && *st.saved_host_lr) {
      pc = backend->savestate_host_lr_to_guest_pc(*st.saved_host_lr);
    }
    if (!pc) {
      XELOGE("XThread {:08X} failed to save: not at a savestate safe point!",
             handle());
      return false;
    }
    XELOGI("XThread {:08X} '{}' save: park_kind={} replay_pc={:08X}", handle(),
           thread_name_, park_kind, pc);
  } else if (running_) {
    XELOGI("savestate: thread {:08X} stepping to guest safe point...",
           thread_id_);
    pc = emulator()->processor()->StepToGuestSafePoint(thread_id_);
    if (!pc) {
      // (Windows 修复) 不能 assert_always:线程恰好卡在踩不到安全点的位置
      // 是可重试状况(桌面 SaveToFile 有解冻-重冻结-重试循环),调试版的
      // assert 直接弹 CRT abort 框把整个流程变成死挂(实测主线程
      // F8000008 踩点失败即触发)。返回 false 交给上层重试。
      XELOGE("XThread {:08X} failed to save: could not step to a safe point!",
             handle());
      return false;
    }
    XELOGI("savestate: thread {:08X} stepped to {:08X}", thread_id_, pc);
  }
#endif

  const size_t dbg_obj_off = stream->offset();
  if (!SaveObject(stream)) {
    return false;
  }
  const size_t dbg_sig_off = stream->offset();
  stream->Write(kThreadSaveSignature);
  const size_t dbg_name_off = stream->offset();
  stream->Write(thread_name_);
  XELOGD(
      "XThread {:08X} save fields: obj_off={} sig_off={} name_off={} "
      "after_name={}",
      handle(), dbg_obj_off, dbg_sig_off, dbg_name_off, stream->offset());

  ThreadSavedState state;
  state.thread_id = thread_id_;
  state.is_main_thread = main_thread_;
  state.is_running = running_;
  state.tls_static_address = tls_static_address_;
  state.tls_dynamic_address = tls_dynamic_address_;
  state.tls_total_size = tls_total_size_;
  state.pcr_address = pcr_address_;
  state.stack_base = stack_base_;
  state.stack_limit = stack_limit_;
  state.stack_alloc_base = stack_alloc_base_;
  state.stack_alloc_size = stack_alloc_size_;

  if (running_) {
    // Context information
    auto context = thread_state_->context();
    state.context.lr = context->lr;
    state.context.ctr = context->ctr;
    std::memcpy(state.context.r, context->r, 32 * 8);
    std::memcpy(state.context.f, context->f, 32 * 8);
    std::memcpy(state.context.v, context->v, 128 * 16);
    state.context.cr[0] = context->cr0.value;
    state.context.cr[1] = context->cr1.value;
    state.context.cr[2] = context->cr2.value;
    state.context.cr[3] = context->cr3.value;
    state.context.cr[4] = context->cr4.value;
    state.context.cr[5] = context->cr5.value;
    state.context.cr[6] = context->cr6.value;
    state.context.cr[7] = context->cr7.value;
    state.context.fpscr = context->fpscr.value;
    state.context.xer_ca = context->xer_ca;
    state.context.xer_ov = context->xer_ov;
    state.context.xer_so = context->xer_so;
    state.context.vscr_sat = context->vscr_sat;
    state.context.pc = pc;
  }

  stream->Write(&state, sizeof(ThreadSavedState));
#if XE_PLATFORM_AX360E
  XELOGD(
      "XThread {:08X} save: running={} name_len={} sizeof(state)={} "
      "a64_off={}",
      handle(), running_, thread_name_.size(), sizeof(ThreadSavedState),
      stream->offset());
  // Append the live JIT register snapshot spilled by the thunk.
  // Exited threads (running_ == 0) carry zeroes; restore skips them.
  {
    const uint32_t kA64ThreadSavestateMagic = 0xA64A360Eu;
    static const uint8_t kZeroGprs[7 * 8] = {};
    static const uint8_t kZeroVecs[28 * 16] = {};
    stream->Write(kA64ThreadSavestateMagic);
    // park kind: 1 = guest->host thunk (register spill is live and
    // must be reloaded on restore), 2 = guest function entry (guest state is
    // fully in the PPCContext, spill must NOT be reloaded).
    const uint32_t park_kind = (running_ && bc) ? bc->savestate_park_kind : 0u;
    stream->Write<uint32_t>(park_kind);
    if (running_ && bc && park_kind != 2) {
      stream->Write(bc->saved_gprs, sizeof(bc->saved_gprs));
      stream->Write(bc->saved_vecs, sizeof(bc->saved_vecs));
    } else {
      stream->Write(kZeroGprs, sizeof(kZeroGprs));
      stream->Write(kZeroVecs, sizeof(kZeroVecs));
    }
  }
#else
  // (Windows) x64 停靠模式:附加溢出的活跃 JIT 寄存器快照(rbx/r10-r15 +
  // xmm4-15)。步进回退模式不写 spill 块(restore 按旧语义处理)。
  if (parked_mode) {
    const uint32_t kX64ThreadSavestateMagic = 0x5864A360u;  // "x64A360"
    static const uint8_t kZeroGprs[7 * 8] = {};
    static const uint8_t kZeroVecs[12 * 16] = {};
    stream->Write(kX64ThreadSavestateMagic);
    stream->Write<uint32_t>(park_kind);
    if (running_ && park_kind != 2) {
      auto st = backend->savestate_thread(thread_state_->context());
      stream->Write(st.saved_gprs, 7 * 8);
      stream->Write(st.saved_vecs, st.saved_vec_count * 16);
    } else {
      stream->Write(kZeroGprs, sizeof(kZeroGprs));
      stream->Write(kZeroVecs, sizeof(kZeroVecs));
    }
  }
#endif
  return true;
}

object_ref<XThread> XThread::Restore(KernelState* kernel_state,
                                     ByteStream* stream) {
  // Kind-of a hack, but we need to set the kernel state outside of the object
  // constructor so it doesn't register a handle with the object table.
  auto thread = new XThread(nullptr);
  thread->kernel_state_ = kernel_state;

  const size_t dbg_obj_off = stream->offset();
  if (!thread->RestoreObject(stream)) {
    return nullptr;
  }
  const size_t dbg_sig_off = stream->offset();
  if (stream->Read<uint32_t>() != kThreadSaveSignature) {
    XELOGE("Could not restore XThread - invalid magic!");
    return nullptr;
  }
  const size_t dbg_name_off = stream->offset();

  XELOGD("XThread {:08X}", thread->handle());

  thread->thread_name_ = stream->Read<std::string>();

  ThreadSavedState state;
  const size_t dbg_state_off = stream->offset();
  stream->Read(&state, sizeof(ThreadSavedState));
#if XE_PLATFORM_AX360E
  // Read back the live JIT register snapshot appended by Save.
  uint8_t a64_saved_gprs[7 * 8] = {};
  uint8_t a64_saved_vecs[28 * 16] = {};
  uint32_t a64_park_kind = 0;
  {
    const uint32_t kA64ThreadSavestateMagic = 0xA64A360Eu;
    const size_t dbg_magic_off = stream->offset();
    const uint32_t got_magic = stream->Read<uint32_t>();
    XELOGD(
        "XThread restore: obj_off={} sig_off={} name_off={} state_off={} "
        "name_len={} sizeof(state)={} magic_off={} got={:08X} want={:08X}",
        dbg_obj_off, dbg_sig_off, dbg_name_off, dbg_state_off,
        thread->thread_name_.size(), sizeof(ThreadSavedState), dbg_magic_off,
        got_magic, kA64ThreadSavestateMagic);
    if (got_magic != kA64ThreadSavestateMagic) {
      XELOGE("Could not restore XThread - missing a64 savestate block!");
      return nullptr;
    }
    a64_park_kind = stream->Read<uint32_t>();
    stream->Read(a64_saved_gprs, sizeof(a64_saved_gprs));
    stream->Read(a64_saved_vecs, sizeof(a64_saved_vecs));
  }
  // The thunk-park replay PC is mapped from the JIT return address
  // (saved_host_lr) of the guest->host thunk call. For kernel import thunks
  // ([sc; blr; nop; nop]) the SC's emitted code ends exactly at the BLR's
  // source-map entry, so the mapping can land on the BLR (sc+4): replaying
  // there executes a one-instruction function that skips the export call and
  // "returns" to the caller with a stale r3. Every game thread parked inside
  // NtWaitForSingleObjectEx etc. then took a bogus-status branch right after
  // restore (audio worker threads exited; see the post-restore autopsies).
  // Back the PC up so the SC re-executes the export with the restored
  // registers - identical semantics to the pre-save call.
#else
  // (Windows) 读取 x64 停靠模式的寄存器溢出块;老档/步进模式没有该块
  // (magic 不匹配时视为步进模式,按旧语义继续)。
  uint8_t x64_saved_gprs[7 * 8] = {};
  uint8_t x64_saved_vecs[12 * 16] = {};
  uint32_t x64_park_kind = 0;
  bool x64_spill_valid = false;
  {
    const uint32_t kX64ThreadSavestateMagic = 0x5864A360u;
    const size_t magic_off = stream->offset();
    const uint32_t got_magic = stream->Read<uint32_t>();
    if (got_magic == kX64ThreadSavestateMagic) {
      x64_park_kind = stream->Read<uint32_t>();
      stream->Read(x64_saved_gprs, sizeof(x64_saved_gprs));
      stream->Read(x64_saved_vecs, sizeof(x64_saved_vecs));
      x64_spill_valid = true;
    } else {
      // 旧格式档(步进时代保存):回退读取位置,按旧语义继续。
      stream->set_offset(magic_off);
      XELOGW("XThread restore: no x64 spill block (legacy savestate)");
    }
  }
#endif
  thread->thread_id_ = state.thread_id;
  thread->main_thread_ = state.is_main_thread;
  thread->running_ = state.is_running;
  thread->tls_static_address_ = state.tls_static_address;
  thread->tls_dynamic_address_ = state.tls_dynamic_address;
  thread->tls_total_size_ = state.tls_total_size;
  thread->pcr_address_ = state.pcr_address;
  thread->stack_base_ = state.stack_base;
  thread->stack_limit_ = state.stack_limit;
  thread->stack_alloc_base_ = state.stack_alloc_base;
  thread->stack_alloc_size_ = state.stack_alloc_size;

  // Register now that we know our thread ID.
  kernel_state->RegisterThread(thread);

  // A thread saved as not running has no host thread to wait on.
  // On real hardware a terminated thread object stays signaled forever, and
  // games join such handles (observed: DW's main thread KeWaitForSingleObject
  // on an exited-at-save-time worker -> blocked forever because
  // GetWaitHandle returned null). Stand in a permanently-signaled event.
  if (!state.is_running) {
    thread->terminated_event_ =
        xe::threading::Event::CreateManualResetEvent(true);
    XELOGI("XThread {:08X} restored as terminated (permanently signaled)",
           thread->handle());
  }

  thread->thread_state_ =
      new cpu::ThreadState(kernel_state->processor(), thread->thread_id_,
                           thread->stack_base_, thread->pcr_address_);

#if XE_PLATFORM_AX360E
  // Stash the saved live register snapshot; HostToGuestThunk
  // reloads it once when the thread re-enters the guest at the replay PC.
  if (state.is_running) {
    auto* a64_backend = static_cast<cpu::backend::a64::A64Backend*>(
        kernel_state->processor()->backend());
    auto* bc = a64_backend->BackendContextForGuestContext(
        thread->thread_state_->context());
    // Restored threads are always guest threads, so enable the JIT
    // guest-function-entry savestate park check for them (host workers keep a
    // null flag address and never park).
    bc->savestate_park_flag_addr =
        &cpu::backend::a64::A64Backend::g_savestate_park_flag;
    std::memcpy(bc->saved_gprs, a64_saved_gprs, sizeof(bc->saved_gprs));
    std::memcpy(bc->saved_vecs, a64_saved_vecs, sizeof(bc->saved_vecs));
    bc->savestate_park_kind = a64_park_kind;
    // Only a guest->host thunk park (kind 1) carries a live JIT register spill
    // that must be reloaded before replaying. A guest-function-entry park
    // (kind 2) re-enters with all guest state already in the PPCContext, so
    // reloading the (zeroed) spill would corrupt the register allocator.
    bc->savestate_restore_pending = (a64_park_kind == 2) ? 0u : 1u;
  }
#else
  // (Windows) x64 同款:stash 溢出快照,置可停靠;kind 1(thunk 停靠)
  // 需要 HostToGuestThunk 重载溢出寄存器,kind 2(函数入口)全部状态在
  // PPCContext,不重载。
  if (state.is_running && x64_spill_valid) {
    auto* backend = kernel_state->processor()->backend();
    auto st = backend->savestate_thread(thread->thread_state_->context());
    if (st.park_flag_addr) {
      *st.park_flag_addr = backend->savestate_park_flag();
      std::memcpy(st.saved_gprs, x64_saved_gprs, 7 * 8);
      std::memcpy(st.saved_vecs, x64_saved_vecs, 12 * 16);
      *st.park_kind = x64_park_kind;
      *st.host_call_depth = 0;
      *st.replay_pc = 0;
      *st.saved_host_lr = 0;
      st.parked->store(0, std::memory_order_relaxed);
      // restore_pending:仅 kind 1(thunk 停靠)需要重载寄存器。
      *st.restore_pending = (x64_park_kind == 2) ? 0u : 1u;
    }
  }
#endif

  if (state.is_running) {
    auto context = thread->thread_state_->context();
    context->kernel_state = kernel_state;
    context->lr = state.context.lr;
    context->ctr = state.context.ctr;
    std::memcpy(context->r, state.context.r, 32 * 8);
    std::memcpy(context->f, state.context.f, 32 * 8);
    std::memcpy(context->v, state.context.v, 128 * 16);
    context->cr0.value = state.context.cr[0];
    context->cr1.value = state.context.cr[1];
    context->cr2.value = state.context.cr[2];
    context->cr3.value = state.context.cr[3];
    context->cr4.value = state.context.cr[4];
    context->cr5.value = state.context.cr[5];
    context->cr6.value = state.context.cr[6];
    context->cr7.value = state.context.cr[7];
    context->fpscr.value = state.context.fpscr;
    context->xer_ca = state.context.xer_ca;
    context->xer_ov = state.context.xer_ov;
    context->xer_so = state.context.xer_so;
    context->vscr_sat = state.context.vscr_sat;

    // Always retain when starting - the thread owns itself until exited.
    thread->RetainHandle();

    xe::threading::Thread::CreationParameters params;
    params.create_suspended = true;  // Not done restoring yet.
    params.stack_size = 16_MiB;
    thread->thread_ = xe::threading::Thread::Create(params, [thread, state]() {
      // Set thread ID override. This is used by logging.
      xe::threading::set_current_thread_id(thread->handle());

      // Set name immediately, if we have one.
      thread->thread_->set_name(thread->name());

      // Profiler needs to know about the thread.
      xe::Profiler::ThreadEnter(thread->name().c_str());

      current_xthread_tls_ = thread;
      current_thread_ = thread;
      thread->SchedBindBackendState();
      if (thread->is_guest_thread()) {
        thread->kernel_state_->scheduler()->ThreadAttached(thread);
      }

      // Acquire any mutants
      for (auto mutant : thread->pending_mutant_acquires_) {
        uint64_t timeout = 0;
        auto status = mutant->Wait(0, 0, 0, &timeout);
        assert_true(status == X_STATUS_SUCCESS);
      }
      thread->pending_mutant_acquires_.clear();

      // Execute user code.
      thread->running_ = true;
      XELOGI("XThread {:08X} '{}' replay begin at {:08X}", thread->handle(),
             thread->name(), state.context.pc);

      uint32_t pc = state.context.pc;
#if XE_PLATFORM_AX360E || XE_PLATFORM_WIN32
      // The thunk-park replay PC is mapped from the JIT return
      // address of the guest->host thunk call. For kernel import thunks
      // ([sc; blr; nop; nop]) the mapping can land on the BLR (sc+4):
      // replaying there executes a one-instruction function that skips the
      // export call and "returns" to the caller with a stale r3 - every
      // thread parked inside a blocking export then took a bogus-status
      // branch right after restore (observed: audio workers exited en
      // masse; post-restore autopsies). The lambda runs after Memory::
      // Restore, so the SC bytes are readable - back the PC up and re-execute
      // the export with the restored registers, matching the pre-save call.
      {
        const auto* code = static_cast<const uint32_t*>(
            thread->kernel_state_->memory()->TranslateVirtual<const uint32_t*>(
                pc - 4));
        if (code && xe::load_and_swap<uint32_t>(code) == 0x44000042u) {
          XELOGI("XThread {:08X} replay pc {:08X} -> {:08X} (re-execute SC)",
                 thread->handle(), pc, pc - 4);
          pc -= 4;
        }
      }
#if XE_PLATFORM_AX360E
      // Restored threads replay guest code that may call
      // KeSetCurrentStackPointers -> XThread::Reenter throws
      // FiberReentryException to unwind to the fiber loop. Without the
      // same setjmp/terminate guard XThread::Execute installs, the throw
      // terminates the process (observed on Super Robot Taisen XO).
      auto old_terminate = std::set_terminate(fiber_reentry_terminate_handler);
      tls_fiber_reentry_jmpbuf = &thread->reentry_jmp_buf_;

      uint32_t next_address = 0;
      if (setjmp(thread->reentry_jmp_buf_) == 0) {
        try {
          thread->kernel_state_->processor()->ExecuteRaw(thread->thread_state_,
                                                         pc);
        } catch (const FiberReentryException& e) {
#if XE_PLATFORM_LINUX
          sigset_t set;
          sigemptyset(&set);
          sigaddset(&set, SIGRTMIN);
          pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
#endif
          next_address = e.address;
        }
      } else {
        next_address = thread->pending_reenter_address_;
        thread->pending_reenter_address_ = 0;
      }
      while (next_address != 0) {
        if (setjmp(thread->reentry_jmp_buf_) == 0) {
          try {
            thread->kernel_state_->processor()->ExecuteRaw(
                thread->thread_state_, next_address);
            next_address = 0;
          } catch (const FiberReentryException& e) {
#if XE_PLATFORM_LINUX
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGRTMIN);
            pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
#endif
            next_address = e.address;
          }
        } else {
          next_address = thread->pending_reenter_address_;
          thread->pending_reenter_address_ = 0;
        }
      }

      std::set_terminate(old_terminate);
      tls_fiber_reentry_jmpbuf = nullptr;
#else
      // (Windows 修复) 重放的 guest 代码可能调用 KeSetCurrentStackPointers
      // -> XThread::Reenter -> longjmp(reentry_jmp_buf_)(如 FCCD67BE 实测:
      // 无 setjmp 时 GSF 崩溃)。与 XThread::Execute 的 Win32 分支同款:
      // 安装 setjmp 缓冲,Reenter 跳回后从新地址继续执行。
      {
        uint32_t next_address = 0;
        if (setjmp(thread->reentry_jmp_buf_) != 0) {
          next_address = thread->reentry_address_;
          thread->reentry_address_ = 0;
        } else {
          thread->kernel_state_->processor()->ExecuteRaw(thread->thread_state_,
                                                         pc);
        }
        while (next_address != 0) {
          if (setjmp(thread->reentry_jmp_buf_) != 0) {
            next_address = thread->reentry_address_;
            thread->reentry_address_ = 0;
          } else {
            thread->kernel_state_->processor()->ExecuteRaw(
                thread->thread_state_, next_address);
            next_address = 0;
          }
        }
      }
#endif
#endif

      current_thread_ = nullptr;
      current_xthread_tls_ = nullptr;

      xe::Profiler::ThreadExit();

      // Release the self-reference to the thread.
      thread->ReleaseHandle();
    });
    assert_not_null(thread->thread_);

    // Notify processor we were recreated.
    thread->emulator()->processor()->OnThreadCreated(
        thread->handle(), thread->thread_state(), thread);
  }

  return object_ref<XThread>(thread);
}

XHostThread::XHostThread(KernelState* kernel_state, uint32_t stack_size,
                         uint32_t creation_flags, std::function<int()> host_fn,
                         uint32_t guest_process)
    : XThread(kernel_state, stack_size, 0, 0, 0, creation_flags, false, false,
              guest_process),
      host_fn_(host_fn) {
  // By default host threads are not debugger suspendable. If the thread runs
  // any guest code this must be overridden.
  can_debugger_suspend_ = false;
}

void XHostThread::Execute() {
  XELOGKERNEL(
      "XThread::Execute thid {} (handle={:08X}, '{}', native={:08X}, <host>)",
      thread_id_, handle(), thread_name_, thread_->system_id());
  // Let the kernel know we are starting.
  kernel_state()->OnThreadExecute(this);
  int ret = host_fn_();

  // Exit.
  Exit(ret);
}

}  // namespace kernel
}  // namespace xe
