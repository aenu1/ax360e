/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/threading.h"

#include "xenia/base/assert.h"
#include "xenia/base/chrono_steady_cast.h"
#include "xenia/base/platform.h"
#include "xenia/base/threading_timer_queue.h"

#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#if XE_PLATFORM_AX360E
#include <ucontext.h>
#endif
#if XE_PLATFORM_LINUX
#include <linux/futex.h>
#endif
#include <unistd.h>
#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <ctime>

#include "logging.h"

#if XE_PLATFORM_ANDROID
#include <dlfcn.h>

#include "xenia/base/main_android.h"
#include "xenia/base/string_util.h"
#endif

#if XE_PLATFORM_LINUX
// SIGEV_THREAD_ID in timer_create(...) is a Linux extension
#define XE_HAS_SIGEV_THREAD_ID 1
#ifdef __GLIBC__
#define sigev_notify_thread_id _sigev_un._tid
#endif
#if __GLIBC__ == 2 && __GLIBC_MINOR__ < 30
#define gettid() syscall(SYS_gettid)
#endif
#else
#define XE_HAS_SIGEV_THREAD_ID 0
#endif

namespace xe {
namespace threading {

#if XE_PLATFORM_ANDROID
// May be null if no dynamically loaded functions are required.
static void* android_libc_;
// API 26+.
static int (*android_pthread_getname_np_)(pthread_t pthread, char* buf,
                                          size_t n);

void AndroidInitialize() {
  if (xe::GetAndroidApiLevel() >= 26) {
    android_libc_ = dlopen("libc.so", RTLD_NOW);
    assert_not_null(android_libc_);
    if (android_libc_) {
      android_pthread_getname_np_ =
          reinterpret_cast<decltype(android_pthread_getname_np_)>(
              dlsym(android_libc_, "pthread_getname_np"));
      assert_not_null(android_pthread_getname_np_);
    }
  }
}

void AndroidShutdown() {
  android_pthread_getname_np_ = nullptr;
  if (android_libc_) {
    dlclose(android_libc_);
    android_libc_ = nullptr;
  }
}
#endif

template <typename _Rep, typename _Period>
timespec DurationToTimeSpec(std::chrono::duration<_Rep, _Period> duration) {
  auto nanoseconds =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration);
  auto div = ldiv(nanoseconds.count(), 1000000000L);
  return timespec{div.quot, div.rem};
}

// Thread interruption is done using user-defined signals
// This implementation uses the SIGRTMAX - SIGRTMIN to signal to a thread
// gdb tip, for SIG = SIGRTMIN + SignalType : handle SIG nostop
// lldb tip, for SIG = SIGRTMIN + SignalType : process handle SIG -s false
enum class SignalType {
  kThreadSuspend,
  kThreadUserCallback,
#if XE_PLATFORM_ANDROID||XE_PLATFORM_AX360E
  // pthread_cancel is not available on Android, using a signal handler for
  // simplified PTHREAD_CANCEL_ASYNCHRONOUS-like behavior - not disabling
  // cancellation currently, so should be enough.
  kThreadTerminate,
#endif
  k_Count
};

int GetSystemSignal(SignalType num) {
  auto result = SIGRTMIN + static_cast<int>(num);
  assert_true(result < SIGRTMAX);
  return result;
}

SignalType GetSystemSignalType(int num) {
  return static_cast<SignalType>(num - SIGRTMIN);
}

std::array<std::atomic<bool>, static_cast<size_t>(SignalType::k_Count)>
    signal_handler_installed = {};

static void signal_handler(int signal, siginfo_t* info, void* context);

void install_signal_handler(SignalType type) {
  bool expected = false;
  if (!signal_handler_installed[static_cast<size_t>(type)]
           .compare_exchange_strong(expected, true)) {
    return;  // Already installed
  }
  struct sigaction action{};
  action.sa_flags = SA_SIGINFO | SA_RESTART;
  action.sa_sigaction = signal_handler;
  sigemptyset(&action.sa_mask);
  if (sigaction(GetSystemSignal(type), &action, nullptr) != 0) {
    // Failed to install, reset the flag
    signal_handler_installed[static_cast<size_t>(type)] = false;
  }
}

// TODO(dougvj)
void EnableAffinityConfiguration() {}

// uint64_t ticks() { return mach_absolute_time(); }

uint32_t current_thread_system_id() {
  return static_cast<uint32_t>(syscall(SYS_gettid));
}

void MaybeYield() {
  sched_yield();
  __sync_synchronize();
}

void SyncMemory() { __sync_synchronize(); }

static void SleepFor(timespec rqtp) {
  timespec rmtp = {};
  auto p_rqtp = &rqtp;
  auto p_rmtp = &rmtp;
  int ret = 0;
  do {
    ret = nanosleep(p_rqtp, p_rmtp);
    // Swap requested for remaining in case of signal interruption
    // in which case, we start sleeping again for the remainder
    std::swap(p_rqtp, p_rmtp);
  } while (ret == -1 && errno == EINTR);
}

void Sleep(std::chrono::microseconds duration) {
  SleepFor(DurationToTimeSpec(duration));
}

void NanoSleep(int64_t duration) {
  // Not Sleep(nanoseconds(duration)): the conversion to microseconds
  // truncates, so anything under 1000 ns became nanosleep(0).
  if (duration <= 0) {
    return;
  }
  SleepFor({static_cast<time_t>(duration / 1000000000LL),
            static_cast<long>(duration % 1000000000LL)});
}

void NanoSleepPrecise(int64_t ns) {
#if XE_PLATFORM_MAC
  // Darwin's nanosleep can oversleep by 100-500us under load. Land precisely
  // on the deadline by using mach_wait_until for the bulk of the wait and
  // busy-waiting the last ~200us.
  if (ns <= 0) {
    return;
  }
  static const mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t i;
    mach_timebase_info(&i);
    return i;
  }();
  constexpr uint64_t kSpinTailNs = 200'000;
  const uint64_t deadline =
      mach_absolute_time() +
      static_cast<uint64_t>((static_cast<__uint128_t>(ns) * tb.denom) /
                            tb.numer);
  const uint64_t spin_tail = static_cast<uint64_t>(
      (static_cast<__uint128_t>(kSpinTailNs) * tb.denom) / tb.numer);
  if (deadline > mach_absolute_time() + spin_tail) {
    mach_wait_until(deadline - spin_tail);
  }
  while (mach_absolute_time() < deadline) {
  }
#else
  SleepUntilPrecise(uint64_t(int64_t(SteadyNowNs()) + ns));
#endif
}

namespace {
// 精确睡眠的最后一小段忙等。
constexpr int64_t kPreciseSpinTailNs = 200000;
}  // namespace

uint64_t SteadyNowNs() {
  return uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void SleepUntilPrecise(uint64_t deadline_ns) {
  for (;;) {
    const int64_t remaining = int64_t(deadline_ns) - int64_t(SteadyNowNs());
    if (remaining <= kPreciseSpinTailNs) {
      break;
    }
    auto target = std::chrono::steady_clock::now() +
                  std::chrono::nanoseconds(remaining - kPreciseSpinTailNs);
    timespec ts = {};
    const auto secs =
        std::chrono::duration_cast<std::chrono::seconds>(target.time_since_epoch());
    ts.tv_sec = static_cast<time_t>(secs.count());
    ts.tv_nsec = static_cast<long>(
        (target.time_since_epoch() - secs).count());
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
  }
  while (int64_t(SteadyNowNs()) < int64_t(deadline_ns)) {
#if XE_ARCH_ARM64 == 1
    asm volatile("yield");
#endif
  }
}

// 线程此刻在可警醒等待里。
thread_local bool alertable_state_ = false;
// 有用户回调（或 xenia 往这个线程入队的 APC）在等：QueueUserCallback 的
// 信号处理函数置位，一直保持到下一次可警醒等待消费它（提前返回）。
thread_local std::atomic<bool> user_alert_{false};
// 可警醒等待此刻睡在哪个条件变量上（信号处理函数去广播它）。
thread_local pthread_cond_t* alert_wait_cond_ = nullptr;

// 有警醒在等（见 user_alert_）。
inline bool UserAlerted() {
  return user_alert_.load(std::memory_order_relaxed);
}
// 可警醒等待的醒来条件。
inline bool AlertableWake() { return alertable_state_ && UserAlerted(); }

namespace {
// 可警醒等待的一段的长度。信号处理函数在条件变量循环刚要睡下去的
// 那个极小窗口里叫不醒它，警醒最多因此晚这么久。
constexpr std::chrono::milliseconds kAlertSlice(20);
// 同一个长度换成 steady clock 的单位：拿 milliseconds::max() 去转纳秒会
// 溢出成负数。
constexpr auto kAlertSliceNs =
    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        kAlertSlice);

// 睡到 |deadline_ns|；user_alert_ 置位就提前返回 false。信号（挂起、
// 用户回调）会打断 clock_nanosleep，所以每次醒来都看一眼。
bool SleepUntilPreciseOrAlerted(uint64_t deadline_ns) {
  for (;;) {
    const int64_t remaining = int64_t(deadline_ns) - int64_t(SteadyNowNs());
    if (remaining <= kPreciseSpinTailNs) {
      break;
    }
    auto target = std::chrono::steady_clock::now() +
                  std::chrono::nanoseconds(remaining - kPreciseSpinTailNs);
    timespec ts = {};
    const auto secs =
        std::chrono::duration_cast<std::chrono::seconds>(target.time_since_epoch());
    ts.tv_sec = static_cast<time_t>(secs.count());
    ts.tv_nsec = static_cast<long>(
        (target.time_since_epoch() - secs).count());
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
    if (UserAlerted()) {
      return false;
    }
  }
  while (int64_t(SteadyNowNs()) < int64_t(deadline_ns)) {
    if (UserAlerted()) {
      return false;
    }
#if XE_ARCH_ARM64 == 1
    asm volatile("yield");
#endif
  }
  return true;
}
}  // namespace

SleepResult AlertableSleepUntilPrecise(uint64_t deadline_ns) {
  alertable_state_ = true;
  const bool slept = SleepUntilPreciseOrAlerted(deadline_ns);
  alertable_state_ = false;
  if (slept) {
    return SleepResult::kSuccess;
  }
  user_alert_.store(false, std::memory_order_relaxed);
  return SleepResult::kAlerted;
}

SleepResult AlertableSleep(std::chrono::microseconds duration) {
  alertable_state_ = true;
  const bool slept = SleepUntilPreciseOrAlerted(
      uint64_t(int64_t(SteadyNowNs()) + duration.count() * 1000));
  alertable_state_ = false;
  if (slept) {
    return SleepResult::kSuccess;
  }
  user_alert_.store(false, std::memory_order_relaxed);
  return SleepResult::kAlerted;
}

TlsHandle AllocateTlsHandle() {
  auto key = static_cast<pthread_key_t>(-1);
  auto res = pthread_key_create(&key, nullptr);
  assert_zero(res);
  assert_true(key != static_cast<pthread_key_t>(-1));
  return static_cast<TlsHandle>(key);
}

bool FreeTlsHandle(TlsHandle handle) { return pthread_key_delete(handle) == 0; }

uintptr_t GetTlsValue(TlsHandle handle) {
  return reinterpret_cast<uintptr_t>(pthread_getspecific(handle));
}

bool SetTlsValue(TlsHandle handle, uintptr_t value) {
  return pthread_setspecific(handle, reinterpret_cast<void*>(value)) == 0;
}

// A multi-object wait blocks on this counter instead of polling. Every signal
// bumps it and, on Linux, wakes the waiters with a futex. Neither side takes a
// lock, so signalling stays safe from a user callback running in a signal
// handler. With no multi-object wait in progress, signalling is one load.
std::atomic<uint32_t> multi_wait_epoch{0};
std::atomic<uint32_t> multi_wait_waiters{0};

void NotifyMultiObjectWaiters() {
  if (multi_wait_waiters.load(std::memory_order_seq_cst) == 0) {
    return;
  }
  multi_wait_epoch.fetch_add(1, std::memory_order_seq_cst);
#if XE_PLATFORM_LINUX
  syscall(SYS_futex, reinterpret_cast<uint32_t*>(&multi_wait_epoch),
          FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
#endif
}

// Blocks until the epoch differs from `expected` or `timeout` passes.
void WaitForMultiObjectSignal(uint32_t expected,
                              std::chrono::milliseconds timeout) {
#if XE_PLATFORM_LINUX
  timespec ts{};
  ts.tv_sec = static_cast<time_t>(timeout.count() / 1000);
  ts.tv_nsec = static_cast<long>((timeout.count() % 1000) * 1000000);
  syscall(SYS_futex, reinterpret_cast<uint32_t*>(&multi_wait_epoch),
          FUTEX_WAIT_PRIVATE, expected, &ts, nullptr, 0);
#else
  if (multi_wait_epoch.load(std::memory_order_seq_cst) == expected) {
    std::this_thread::sleep_for(
        std::min(timeout, std::chrono::milliseconds(1)));
  }
#endif
}

class PosixConditionBase {
 public:
  PosixConditionBase() {
#if !XE_PLATFORM_AX360E
    // Initialize as robust mutex to handle thread termination gracefully
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);

    // Get the native handle and set it as robust
    auto native_mutex = static_cast<pthread_mutex_t*>(mutex_.native_handle());
    pthread_mutex_destroy(native_mutex);      // Destroy default mutex
    pthread_mutex_init(native_mutex, &attr);  // Reinit as robust
    pthread_mutexattr_destroy(&attr);
#endif
  }

  virtual ~PosixConditionBase() = default;
  virtual bool Signal() = 0;

  virtual WaitResult Wait(std::chrono::milliseconds timeout) {
    auto lock = LockForWait();
    if (!lock.owns_lock()) {
      return WaitResult::kFailed;
    }

    // 可警醒等待里，“有警醒在等”也结束等待（见 WaitCondition）。
    const bool woken = signaled() ||
                       WaitCondition(lock, timeout, [this] {
                         return signaled() || AlertableWake();
                       });
    if (signaled()) {
      post_execution();
      return WaitResult::kSuccess;
    }
    return woken ? WaitResult::kUserCallback : WaitResult::kTimeout;
  }

  // (z163, XenDroid port) Signal first and drop its lock (ABBA/self-deadlock
  // otherwise), then wait through this object's own Wait() so type-specific
  // machinery is kept. Types with stricter needs (auto-reset event hand-off)
  // override this.
  virtual WaitResult SignalAndWaitOn(PosixConditionBase* to_signal,
                                     std::chrono::milliseconds timeout) {
    if (!to_signal->Signal()) {
      return WaitResult::kFailed;
    }
    return Wait(timeout);
  }

  static std::pair<WaitResult, size_t> WaitMultiple(
      std::vector<PosixConditionBase*>&& handles, bool wait_all,
      std::chrono::milliseconds timeout) {
    assert_true(!handles.empty());

    // For single handle, just use the normal Wait path
    if (handles.size() == 1) {
      auto result = handles[0]->Wait(timeout);
      return std::make_pair(result, 0);
    }

    // Check the handles in turn and block on the multi-object epoch between
    // checks.
    auto start_time = std::chrono::steady_clock::now();
    auto end_time = (timeout == std::chrono::milliseconds::max())
                        ? std::chrono::steady_clock::time_point::max()
                        : start_time + timeout;

    // Registered before the first check, so a later signal bumps the epoch.
    multi_wait_waiters.fetch_add(1, std::memory_order_seq_cst);
    struct MultiWaitRegistration {
      ~MultiWaitRegistration() {
        multi_wait_waiters.fetch_sub(1, std::memory_order_seq_cst);
      }
    } multi_wait_registration;
    while (true) {
      // A signal while the handles are read changes the epoch, and the wait
      // below then returns at once.
      uint32_t epoch_before_check =
          multi_wait_epoch.load(std::memory_order_seq_cst);

      // Check all handles to see if any/all are signaled
      // Use try_lock to avoid deadlocks from lock ordering issues
      size_t first_signaled = std::numeric_limits<size_t>::max();
      bool condition_met = false;

      // Try to acquire all locks without blocking
      std::vector<std::unique_lock<std::mutex>> locks;
      locks.reserve(handles.size());
      bool all_locked = true;

      for (size_t i = 0; i < handles.size(); ++i) {
#if XE_PLATFORM_AX360E 
        if (handles[i]->mutex_.try_lock()) {
          locks.emplace_back(handles[i]->mutex_, std::adopt_lock);
        } else {
          all_locked = false;
          break;
        }
#else
        // Try to lock, handling robust mutex EOWNERDEAD case
        auto native_mutex =
            static_cast<pthread_mutex_t*>(handles[i]->mutex_.native_handle());
        int result = pthread_mutex_trylock(native_mutex);

        if (result == 0 || result == EOWNERDEAD) {
          // Successfully acquired lock or recovered from dead owner
          if (result == EOWNERDEAD) {
            // Make mutex consistent after previous owner died
            pthread_mutex_consistent(native_mutex);
          }
          locks.emplace_back(handles[i]->mutex_, std::adopt_lock);
        } else {
          // Couldn't acquire lock
          all_locked = false;
          break;
        }
#endif
      }

      // If we couldn't acquire all locks, release what we have and retry
      if (!all_locked) {
        locks.clear();
        std::this_thread::yield();
        continue;
      }

      // Now we have all locks, check the condition
      if (wait_all) {
        // For wait_all, check if ALL are signaled
        bool all_signaled = true;
        for (size_t i = 0; i < handles.size(); ++i) {
          if (!handles[i]->signaled()) {
            all_signaled = false;
            break;
          }
          if (first_signaled == std::numeric_limits<size_t>::max()) {
            first_signaled = i;
          }
        }
        condition_met = all_signaled;
      } else {
        // For wait_any, check if ANY is signaled
        for (size_t i = 0; i < handles.size(); ++i) {
          if (handles[i]->signaled()) {
            first_signaled = i;
            condition_met = true;
            break;
          }
        }
      }

      if (condition_met) {
        // Execute post_execution for the signaled handle(s)
        if (wait_all) {
          for (size_t i = 0; i < handles.size(); ++i) {
            handles[i]->post_execution();
          }
        } else {
          handles[first_signaled]->post_execution();
        }
        return std::make_pair(WaitResult::kSuccess, first_signaled);
      }

      if (AlertableWake()) {
        locks.clear();
        return std::pair<WaitResult, size_t>(WaitResult::kUserCallback, 0);
      }

      // Release locks before sleeping
      locks.clear();

      // Check timeout
      auto now = std::chrono::steady_clock::now();
      if (now >= end_time) {
        return std::make_pair<WaitResult, size_t>(WaitResult::kTimeout, 0);
      }

      auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(end_time - now);
      WaitForMultiObjectSignal(
          epoch_before_check,
          std::min(remaining, std::chrono::milliseconds(50)));
    }
  }

  [[nodiscard]] virtual void* native_handle() const {
    return const_cast<std::condition_variable&>(cond_).native_handle();
  }

 protected:
  // Locks mutex_ for a wait path. On non-AX360E the underlying pthread mutex
  // is robust, so a previous owner's death is recovered from instead of
  // wedging the object forever; a non-owning lock is returned on failure.
  // Every Wait override must acquire the mutex through this so the robust
  // handling is not bypassed.
  std::unique_lock<std::mutex> LockForWait() {
#if !XE_PLATFORM_AX360E
    auto native_mutex = static_cast<pthread_mutex_t*>(mutex_.native_handle());
    int lock_result = pthread_mutex_lock(native_mutex);
    if (lock_result == EOWNERDEAD) {
      // Recover from dead owner
      pthread_mutex_consistent(native_mutex);
    } else if (lock_result != 0) {
      return std::unique_lock<std::mutex>();
    }
    return std::unique_lock<std::mutex>(mutex_, std::adopt_lock);
#else
    return std::unique_lock<std::mutex>(mutex_);
#endif
  }

  // Queue of single-object waiters that are handed their wake-up in FIFO
  // order (NT semantics). Only types that override HeadCanClaimLocked use it.
  struct Waiter {
    bool released = false;
    Waiter* prev = nullptr;
    Waiter* next = nullptr;
  };

  void NotifyAllLocked() {
    cond_.notify_all();
    NotifyMultiObjectWaiters();
  }

  bool ReleaseOneWaiterLocked() {
    for (Waiter* w = head_; w != nullptr; w = w->next) {
      if (!w->released) {
        w->released = true;
        return true;
      }
    }
    return false;
  }

  // Marks up to `counts` unreleased waiters as released; returns how many of
  // them were left without a taker.
  uint32_t ReleaseWaitersLocked(uint32_t counts) {
    for (Waiter* w = head_; w != nullptr && counts > 0; w = w->next) {
      if (!w->released) {
        w->released = true;
        --counts;
      }
    }
    return counts;
  }

  // Locks without the option of giving up, for paths where a Waiter node is
  // already linked and returning would leave a dangling stack node in the
  // queue (LockForWait only fails on a hard robust-mutex error, which is
  // practically unreachable for a healthy object).
  std::unique_lock<std::mutex> LockOrSpin() {
    while (true) {
      auto lock = LockForWait();
      if (lock.owns_lock()) {
        return lock;
      }
      MaybeYield();
    }
  }

  // Blocks on an already-enqueued node and always unlinks it before
  // returning. The outcome is re-derived from the node state under the lock
  // rather than trusting wait_for's return value: a release may land while a
  // timed-out call is reacquiring the mutex, and that release must win.
  WaitResult WaitEnqueuedLocked(std::unique_lock<std::mutex>& lock, Waiter* node,
                                std::chrono::milliseconds timeout) {
    (void)WaitCondition(lock, timeout, [this, node] {
      return node->released || (HeadCanClaimLocked() && head_ == node) ||
             AlertableWake();
    });

    if (node->released) {
      Unlink(node);
      return WaitResult::kSuccess;
    }
    if (HeadCanClaimLocked() && head_ == node) {
      ConsumeHeadClaimLocked();
      Unlink(node);
      return WaitResult::kSuccess;
    }
    Unlink(node);
    return AlertableWake() ? WaitResult::kUserCallback
                           : WaitResult::kTimeout;
  }

  // 等到 |pred| 为真或超时，返回 |pred| 是否为真。可警醒等待（谓词里
  // 带了 AlertableWake）按一小段一小段地等：信号处理函数叫不醒条件变量
  // 循环的那个极小窗口，最多让警醒晚一段。等待期间把正在等的条件变量
  // 记下来，信号处理函数好来广播。
  template <typename Pred>
  bool WaitCondition(std::unique_lock<std::mutex>& lock,
                     std::chrono::milliseconds timeout, Pred pred) {
    if (pred()) {
      return true;
    }
    struct AlertTarget {
      explicit AlertTarget(std::condition_variable& cond) {
        if (alertable_state_) {
          alert_wait_cond_ = static_cast<pthread_cond_t*>(cond.native_handle());
        }
      }
      ~AlertTarget() { alert_wait_cond_ = nullptr; }
    } alert_target(cond_);
    // 只有可警醒等待才分段；普通等待照旧一次等到头。
    const bool sliced = alertable_state_;
    if (timeout == std::chrono::milliseconds::max()) {
      if (!sliced) {
        cond_.wait(lock, pred);
        return true;
      }
      while (!cond_.wait_for(lock, kAlertSlice, pred)) {
      }
      return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        break;
      }
      const auto remaining = deadline - now;
      if (cond_.wait_for(lock, sliced ? std::min(remaining, kAlertSliceNs)
                                      : remaining,
                         pred)) {
        return true;
      }
      if (!sliced) {
        break;
      }
    }
    return pred();
  }

  void PushBack(Waiter* node) {
    node->prev = tail_;
    node->next = nullptr;
    if (tail_ != nullptr) {
      tail_->next = node;
    } else {
      head_ = node;
    }
    tail_ = node;
  }

  void Unlink(Waiter* node) {
    const bool was_head = (head_ == node);
    if (node->prev != nullptr) {
      node->prev->next = node->next;
    } else {
      head_ = node->next;
    }
    if (node->next != nullptr) {
      node->next->prev = node->prev;
    } else {
      tail_ = node->prev;
    }
    node->prev = node->next = nullptr;
    // With the head gone a latched token may now be claimable by the next
    // head or, once the queue has drained, by a multi-object waiter.
    if (was_head && HeadCanClaimLocked()) {
      if (head_ != nullptr) {
        cond_.notify_all();
      }
      NotifyMultiObjectWaiters();
    }
  }

  // Whether a latched token can be claimed by the queue head.
  [[nodiscard]] virtual bool HeadCanClaimLocked() const { return false; }
  virtual void ConsumeHeadClaimLocked() {}

  [[nodiscard]] inline virtual bool signaled() const = 0;
  inline virtual void post_execution() = 0;
  std::condition_variable cond_;
  std::mutex mutex_;
  Waiter* head_ = nullptr;
  Waiter* tail_ = nullptr;
};

// There really is no native POSIX handle for a single wait/signal construct
// pthreads is at a lower level with more handles for such a mechanism.
// This simple wrapper class functions as our handle and uses conditional
// variables for waits and signals.
template <typename T>
class PosixCondition {};

// (z163, XenDroid port) NT auto-reset SetEvent semantics (hand-off mode): a
// Set releases one ALREADY-WAITING thread via a per-waiter FIFO, so the
// setter can never reclaim its own signal; with no waiter it latches one
// idempotent token. This closes the lost-wakeup window of the two-step
// SignalAndWait below: a reply Set racing the signal/wait gap hands its
// token to the queued waiter (or latches for it) instead of being stolen
// by a WaitMultiple poller -- the systematic stall rescue used to paper
// over (ACE6: main thread & audio worker both SignalAndWait the same
// mutant+auto-reset event pair; z161 KWait trace caught them parked).
template <>
class PosixCondition<Event> : public PosixConditionBase {
 public:
  PosixCondition(bool manual_reset, bool initial_state)
      : signal_(initial_state), manual_reset_(manual_reset) {}
  ~PosixCondition() override = default;

  // SetEvent.
  bool Signal() override {
    auto lock = std::unique_lock(mutex_);
    if (manual_reset_) {
      signal_ = true;
      NotifyAllLocked();
      return true;
    }
    if (ReleaseOneWaiterLocked()) {
      NotifyAllLocked();
      return true;
    }
    // No waiter: latch one idempotent token.
    signal_ = true;
    NotifyAllLocked();
    return true;
  }

  void Reset() {
    auto lock = std::unique_lock(mutex_);
    signal_ = false;
  }

  EventInfo Query() {
    auto lock = std::unique_lock(mutex_);
    // EVENT_TYPE: NotificationEvent = 0, SynchronizationEvent = 1.
    return EventInfo{manual_reset_ ? 0u : 1u, signal_ ? 1u : 0u};
  }

  // WaitForSingleObject.
  WaitResult Wait(std::chrono::milliseconds timeout) override {
    auto lock = LockForWait();
    if (!lock.owns_lock()) {
      return WaitResult::kFailed;
    }
    return WaitLocked(lock, timeout);
  }

  // (z163, XenDroid port) Register as a waiter BEFORE signalling so a reply
  // Set that is causally downstream of the signal must hand its token to
  // this node -- a WaitMultiple poller cannot steal it in the signal/wait
  // gap. At most one lock is held at any point, so this cannot deadlock.
  WaitResult SignalAndWaitOn(PosixConditionBase* to_signal,
                             std::chrono::milliseconds timeout) override {
    if (manual_reset_) {
      // No hand-off state exists for manual reset; signal first, then wait.
      if (!to_signal->Signal()) {
        return WaitResult::kFailed;
      }
      auto lock = LockForWait();
      if (!lock.owns_lock()) {
        return WaitResult::kFailed;
      }
      return WaitLocked(lock, timeout);
    }
    Waiter node;
    {
      auto lock = LockForWait();
      if (!lock.owns_lock()) {
        return WaitResult::kFailed;
      }
      PushBack(&node);
    }
    if (!to_signal->Signal()) {
      auto lock = LockOrSpin();
      Unlink(&node);
      return WaitResult::kFailed;
    }
    auto lock = LockOrSpin();
    return WaitEnqueuedLocked(lock, &node, timeout);
  }

 private:
  WaitResult WaitLocked(std::unique_lock<std::mutex>& lock,
                        std::chrono::milliseconds timeout) {
    if (manual_reset_) {
      // Plain latch; manual reset stays set until Reset().
      (void)WaitCondition(lock, timeout, [this] {
        return signal_ || AlertableWake();
      });
      if (signal_) {
        return WaitResult::kSuccess;
      }
      return AlertableWake() ? WaitResult::kUserCallback
                             : WaitResult::kTimeout;
    }

    // Latched token with an empty queue: consume directly.
    if (signal_ && head_ == nullptr) {
      signal_ = false;
      return WaitResult::kSuccess;
    }

    // Enqueue under the lock so a concurrent Set observes us; complete on
    // our released flag or, as the head, on the latch.
    Waiter node;
    PushBack(&node);
    return WaitEnqueuedLocked(lock, &node, timeout);
  }

  // WaitMultiple view: auto-reset reports signaled only when no queued
  // single-object waiter could claim the token.
  [[nodiscard]] bool signaled() const override {
    if (manual_reset_) {
      return signal_;
    }
    return signal_ && head_ == nullptr;
  }
  void post_execution() override {
    if (!manual_reset_) {
      signal_ = false;
    }
  }

  [[nodiscard]] bool HeadCanClaimLocked() const override { return signal_; }
  void ConsumeHeadClaimLocked() override { signal_ = false; }

  bool signal_;
  const bool manual_reset_;
};

template <>
class PosixCondition<Semaphore> final : public PosixConditionBase {
 public:
  PosixCondition(uint32_t initial_count, uint32_t maximum_count)
      : count_(initial_count), maximum_count_(maximum_count) {}

  bool Signal() override { return Release(1, nullptr); }

  // Like NT, each released count is handed to one queued waiter in FIFO
  // order and only counts without a taker are added to the count. A woken
  // thread that waits again joins the back of the queue, so it cannot take
  // the counts released for the threads still queued ahead of it: a
  // first-come-first-served count lets a thread that loops without doing
  // work drain a whole release and strand the batch the release was for.
  bool Release(uint32_t release_count, int* out_previous_count) {
    auto lock = std::unique_lock(mutex_);
    // Validate that releasing would not exceed the maximum count
    if (count_ + release_count > maximum_count_) {
      return false;
    }
    if (out_previous_count) {
      *out_previous_count = static_cast<int>(count_);
    }
    count_ += ReleaseWaitersLocked(release_count);
    NotifyAllLocked();
    return true;
  }

  // WaitForSingleObject.
  WaitResult Wait(std::chrono::milliseconds timeout) override {
    auto lock = LockForWait();
    if (!lock.owns_lock()) {
      return WaitResult::kFailed;
    }
    // Counts are only left unclaimed when no waiter was queued for them.
    if (count_ > 0) {
      count_--;
      return WaitResult::kSuccess;
    }
    Waiter node;
    PushBack(&node);
    return WaitEnqueuedLocked(lock, &node, timeout);
  }

 private:
  [[nodiscard]] bool signaled() const override { return count_ > 0; }
  void post_execution() override {
    count_--;
    cond_.notify_all();
    NotifyMultiObjectWaiters();
  }
  [[nodiscard]] bool HeadCanClaimLocked() const override { return count_ > 0; }
  void ConsumeHeadClaimLocked() override { count_--; }

  uint32_t count_;
  const uint32_t maximum_count_;
};

template <>
class PosixCondition<Mutant> final : public PosixConditionBase {
 public:
  explicit PosixCondition(bool initial_owner) : count_(0) {
    if (initial_owner) {
      count_ = 1;
      owner_ = std::this_thread::get_id();
    }
  }

  bool Signal() override { return Release(); }

  bool Release() {
    if (owner_ == std::this_thread::get_id() && count_ > 0) {
      auto lock = std::unique_lock(mutex_);
      --count_;
      // Free to be acquired by another thread
      if (count_ == 0) {
        cond_.notify_all();
        NotifyMultiObjectWaiters();
      }
      return true;
    }
    return false;
  }

  [[nodiscard]] void* native_handle() const override {
    return const_cast<std::mutex&>(mutex_).native_handle();
  }

 private:
  [[nodiscard]] bool signaled() const override {
    return count_ == 0 || owner_ == std::this_thread::get_id();
  }
  void post_execution() override {
    count_++;
    owner_ = std::this_thread::get_id();
  }
  uint32_t count_;
  std::thread::id owner_;
};

template <>
class PosixCondition<Timer> final : public PosixConditionBase {
 public:
  explicit PosixCondition(bool manual_reset)
      : callback_(nullptr), signal_(false), manual_reset_(manual_reset) {}

  ~PosixCondition() override { Cancel(); }

  bool Signal() override {
    std::lock_guard lock(mutex_);
    signal_ = true;
    cond_.notify_all();
    NotifyMultiObjectWaiters();
    return true;
  }

  void SetOnce(std::chrono::steady_clock::time_point due_time,
               std::function<void()> opt_callback) {
    Cancel();

    std::lock_guard lock(mutex_);

    callback_ = std::move(opt_callback);
    signal_ = false;
    wait_item_ = QueueTimerOnce(&CompletionRoutine, this, due_time);
  }

  void SetRepeating(std::chrono::steady_clock::time_point due_time,
                    std::chrono::milliseconds period,
                    std::function<void()> opt_callback) {
    Cancel();

    std::lock_guard lock(mutex_);

    callback_ = std::move(opt_callback);
    signal_ = false;
    wait_item_ =
        QueueTimerRecurring(&CompletionRoutine, this, due_time, period);
  }

  void Cancel() const {
    if (auto wait_item = wait_item_.lock()) {
      wait_item->Disarm();
    }
  }

  [[nodiscard]] void* native_handle() const override {
    assert_always();
    return nullptr;
  }

 private:
  static void CompletionRoutine(void* userdata) {
    assert_not_null(userdata);
    auto timer = static_cast<PosixCondition*>(userdata);
    timer->Signal();
    // As the callback may reset the timer, store local.
    std::function<void()> callback;
    {
      std::lock_guard lock(timer->mutex_);
      callback = timer->callback_;
    }
    if (callback) {
      callback();
    }
  }

  [[nodiscard]] bool signaled() const override { return signal_; }
  void post_execution() override {
    if (!manual_reset_) {
      signal_ = false;
    }
  }
  std::weak_ptr<TimerQueueWaitItem> wait_item_;
  std::function<void()> callback_;
  bool signal_;  // Protected by mutex_
  const bool manual_reset_;
};

struct ThreadStartData {
  std::function<void()> start_routine;
  bool create_suspended;
  Thread* thread_obj;
};

template <>
class PosixCondition<Thread> final : public PosixConditionBase {
  enum class State {
    kUninitialized,
    kRunning,
    kSuspended,
    kFinished,
  };

 public:
  PosixCondition()
      : thread_(0),
        signaled_(false),
        exit_code_(0),
        state_(State::kUninitialized),
        suspend_count_(0) {
    sem_init(&suspend_sem_, 0, 0);
#if XE_PLATFORM_ANDROID
    android_pre_api_26_name_[0] = '\0';
#endif
  }
  bool Initialize(Thread::CreationParameters params,
                  ThreadStartData* start_data) {
    start_data->create_suspended = params.create_suspended;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
      return false;
    }
    if (pthread_attr_setstacksize(&attr, params.stack_size) != 0) {
      pthread_attr_destroy(&attr);
      return false;
    }
    if (params.initial_priority != 0) {
      sched_param sched{};
      sched.sched_priority = params.initial_priority + 1;
      if (pthread_attr_setschedpolicy(&attr, SCHED_FIFO) != 0) {
        pthread_attr_destroy(&attr);
        return false;
      }
      if (pthread_attr_setschedparam(&attr, &sched) != 0) {
        pthread_attr_destroy(&attr);
        return false;
      }
    }
    if (pthread_create(&thread_, &attr, ThreadStartRoutine, start_data) != 0) {
      pthread_attr_destroy(&attr);
      return false;
    }
    pthread_attr_destroy(&attr);
    return true;
  }

  /// Constructor for existing thread. This should only happen once called by
  /// Thread::GetCurrentThread() on the main thread
  explicit PosixCondition(pthread_t thread)
      : thread_(thread),
        tid_(static_cast<pid_t>(syscall(SYS_gettid))),
        signaled_(false),
        exit_code_(0),
        state_(State::kRunning),
        suspend_count_(0) {
    sem_init(&suspend_sem_, 0, 0);
#if XE_PLATFORM_ANDROID
    android_pre_api_26_name_[0] = '\0';
#endif
  }

  ~PosixCondition() override {
    // FIXME(RodoMa92): This causes random crashes.
    //  The proper way to handle them according to the webs is properly shutdown
    //  instead on relying on killing them using pthread_cancel.
    /*
    if (thread_ && !signaled_) {
#if XE_PLATFORM_ANDROID
      if (pthread_kill(thread_,
                       GetSystemSignal(SignalType::kThreadTerminate)) != 0) {
        assert_always();
      }
#else
      if (pthread_cancel(thread_) != 0) {
        assert_always();
      }
#endif
      if (pthread_join(thread_, nullptr) != 0) {
        assert_always();
      }
    }
    */
  }

  bool Signal() override { return true; }

  std::string name() const {
    WaitStarted();
    auto result = std::array<char, 17>{'\0'};
    std::unique_lock lock(state_mutex_);
    if (state_ != State::kUninitialized && state_ != State::kFinished) {
#if XE_PLATFORM_ANDROID
      // pthread_getname_np was added in API 26 - below that, store the name in
      // this object, which may be only modified through Xenia threading, but
      // should be enough in most cases.
      if (android_pthread_getname_np_) {
        if (android_pthread_getname_np_(thread_, result.data(),
                                        result.size() - 1) != 0) {
          assert_always();
        }
      } else {
        std::lock_guard<std::mutex> lock(android_pre_api_26_name_mutex_);
        std::strcpy(result.data(), android_pre_api_26_name_);
      }
#else
      if (pthread_getname_np(thread_, result.data(), result.size() - 1) != 0) {
        assert_always();
      }
#endif
    }
    return std::string(result.data());
  }

  void set_name(const std::string& name) const {
    WaitStarted();
    std::unique_lock<std::mutex> lock(state_mutex_);
    if (state_ != State::kUninitialized && state_ != State::kFinished) {
      pthread_setname_np(thread_, std::string(name).c_str());
#if XE_PLATFORM_ANDROID
      SetAndroidPreApi26Name(name);
#endif
    }
  }

#if XE_PLATFORM_ANDROID
  void SetAndroidPreApi26Name(const std::string_view name) {
    if (android_pthread_getname_np_) {
      return;
    }
    std::lock_guard<std::mutex> lock(android_pre_api_26_name_mutex_);
    xe::string_util::copy_truncating(android_pre_api_26_name_, name,
                                     xe::countof(android_pre_api_26_name_));
  }
#endif

  uint32_t system_id() const { return static_cast<uint32_t>(thread_); }

  uint64_t affinity_mask() const {
    WaitStarted();
    cpu_set_t cpu_set;
#if XE_PLATFORM_ANDROID||XE_PLATFORM_AX360E
    if (sched_getaffinity(pthread_gettid_np(thread_), sizeof(cpu_set_t),
                          &cpu_set) != 0) {
      assert_always();
    }
#else
    if (pthread_getaffinity_np(thread_, sizeof(cpu_set_t), &cpu_set) != 0) {
      assert_always();
    }
#endif
    uint64_t result = 0;
    auto cpu_count = std::min(CPU_SETSIZE, 64);
    for (auto i = 0u; i < cpu_count; i++) {
      // CPU_ISSET returns int, so `set << i` was an int shift: undefined from
      // bit 31 and wrapping above it.
      if (CPU_ISSET(i, &cpu_set)) {
        result |= uint64_t(1) << i;
      }
    }
    return result;
  }

  void set_affinity_mask(uint64_t mask) const {
    WaitStarted();
    cpu_set_t cpu_set;
    CPU_ZERO(&cpu_set);
    for (auto i = 0u; i < 64; i++) {
      if (mask & (uint64_t(1) << i)) {
        CPU_SET(i, &cpu_set);
      }
    }
#if XE_PLATFORM_ANDROID||XE_PLATFORM_AX360E
    if (sched_setaffinity(pthread_gettid_np(thread_), sizeof(cpu_set_t),
                          &cpu_set) != 0) {
      assert_always();
    }
#else
    if (pthread_setaffinity_np(thread_, sizeof(cpu_set_t), &cpu_set) != 0) {
      assert_always();
    }
#endif
  }

  int priority() const {
    WaitStarted();
    if (!fifo_failed_) {
      int policy;
      sched_param param{};
      int ret = pthread_getschedparam(thread_, &policy, &param);
      if (ret != 0) {
        return -1;
      }
      return param.sched_priority;
    }
    // When using nice values, map back to the SCHED_FIFO range (1-32)
    // so callers see a consistent priority space.
    int nice_val = getpriority(PRIO_PROCESS, tid_);
    // nice -19..19 → fifo 32..1
    return 16 - nice_val;
  }

  void set_priority(int new_priority) const {
    WaitStarted();
    if (!fifo_failed_) {
      // Try real-time SCHED_FIFO for best priority control.
      sched_param param{};
      param.sched_priority = new_priority;
      int res = pthread_setschedparam(thread_, SCHED_FIFO, &param);
      if (res == 0) {
        return;
      }
      if (res == EPERM) {
        fifo_failed_ = true;
      } else {
        XELOGW("Unexpected error {} while setting SCHED_FIFO priority", res);
        fifo_failed_ = true;
      }
    }
    // Fall back to nice values under SCHED_OTHER.
    // Map SCHED_FIFO range (1-32) to nice range (19 to -19).
    // Center: fifo 16 → nice 0.
    int nice_val = 16 - new_priority;
    // Clamp to valid nice range.
    if (nice_val < -20) {
      nice_val = -20;
    }
    if (nice_val > 19) {
      nice_val = 19;
    }
    if (tid_ > 0) {
      setpriority(PRIO_PROCESS, tid_, nice_val);
    }
  }

  void QueueUserCallback(std::function<void()> callback) {
    WaitStarted();
    std::unique_lock lock(callback_mutex_);
    user_callback_ = std::move(callback);
    sigval value{};
    value.sival_ptr = this;
#if XE_PLATFORM_AX360E
      pthread_kill(thread_,GetSystemSignal(SignalType::kThreadUserCallback));
#elif XE_PLATFORM_ANDROID
    sigqueue(pthread_gettid_np(thread_),
             GetSystemSignal(SignalType::kThreadUserCallback), value);
#else
    pthread_sigqueue(thread_, GetSystemSignal(SignalType::kThreadUserCallback),
                     value);
#endif
  }

  void CallUserCallback() const {
    std::unique_lock lock(callback_mutex_);
    user_callback_();
  }

  bool Resume(uint32_t* out_previous_suspend_count = nullptr) {
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = 0;
    }
    WaitStarted();
    std::unique_lock lock(state_mutex_);
    // Check if thread has any suspend count (Windows allows resume even if
    // running)
    if (suspend_count_ == 0) {
      return false;
    }
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = suspend_count_;
    }
    --suspend_count_;
    // If suspend count reaches 0, transition to running and wake the thread
    if (suspend_count_ == 0 && state_ == State::kSuspended) {
      state_ = State::kRunning;
      // Post to the semaphore to wake the thread from WaitSuspended.
      // sem_post is async-signal-safe, so this is safe even if called
      // from unusual contexts.
      sem_post(&suspend_sem_);
    }
    state_signal_.notify_all();
    return true;
  }

  bool Suspend(uint32_t* out_previous_suspend_count = nullptr) {
    if (out_previous_suspend_count) {
      *out_previous_suspend_count = 0;
    }
    WaitStarted();

    // Check if we're trying to suspend ourselves
    bool is_current_thread = pthread_self() == thread_;
    bool already_suspended = false;

    {
      std::unique_lock lock(state_mutex_);
      if (out_previous_suspend_count) {
        *out_previous_suspend_count = suspend_count_;
      }
      already_suspended = (state_ == State::kSuspended);
      state_ = State::kSuspended;
      ++suspend_count_;
    }

    // If already suspended, just increment the count — don't send another
    // signal. A second pthread_kill while the thread is in sem_wait would
    // nest signal handlers and create multiple outstanding sem_waits, but
    // Resume only posts once when count reaches 0.
    if (already_suspended) {
      return true;
    }

    if (is_current_thread) {
      // Self-suspension: Instead of sending a signal, directly call
      // WaitSuspended. This avoids the signal handler complexity for the
      // self-suspend case.
      WaitSuspended();
      return true;
    }

    int result =
        pthread_kill(thread_, GetSystemSignal(SignalType::kThreadSuspend));
    return result == 0;
  }

  void Terminate(int exit_code) {
    bool is_current_thread = pthread_self() == thread_;
    {
      std::unique_lock lock(state_mutex_);
      if (state_ == State::kFinished) {
        if (is_current_thread) {
          // Another thread's Terminate() raced ours and already marked us
          // finished. Its pthread_cancel is not guaranteed to arrive, and
          // this loop burned a core waiting for it. Leave under our own
          // power instead.
          XELOGW("PosixThread::Terminate: thread was already finished");
          lock.unlock();
          pthread_exit(reinterpret_cast<void*>(exit_code));
        }
        return;
      }
      state_ = State::kFinished;
    }

    {
      std::lock_guard lock(mutex_);

      exit_code_ = exit_code;
      signaled_ = true;
      cond_.notify_all();
      NotifyMultiObjectWaiters();
    }
    if (is_current_thread) {
      pthread_exit(reinterpret_cast<void*>(exit_code));
    }
#if XE_PLATFORM_ANDROID||XE_PLATFORM_AX360E
    if (pthread_kill(thread_, GetSystemSignal(SignalType::kThreadTerminate)) !=
        0) {
      assert_always();
    }
#else
    if (pthread_cancel(thread_) != 0) {
      assert_always();
    }
#endif
  }

  void WaitStarted() const {
    std::unique_lock lock(state_mutex_);
    state_signal_.wait(lock,
                       [this] { return state_ != State::kUninitialized; });
  }

  /// Set state to suspended and wait until it is reset by another thread.
  /// Uses sem_wait which is async-signal-safe, allowing this to be called
  /// from a signal handler (e.g., the SIGRTMIN suspend signal handler)
  /// without risking deadlock or heap corruption from non-reentrant
  /// mutex/condvar operations.
  void WaitSuspended() {
    // The suspend signal does not queue, and a Resume() whose sem_post lands
    // before the signal is delivered leaves a token behind. Re-check the
    // count rather than trusting one token, or that stale post releases the
    // next suspend immediately.
    while (suspend_count_.load(std::memory_order_acquire) > 0) {
      int ret;
      do {
        ret = sem_wait(&suspend_sem_);
      } while (ret == -1 && errno == EINTR);
      if (ret == -1) {
        // The semaphore is gone (the thread has been joined). Do not spin.
        break;
      }
    }
  }

  void* native_handle() const override {
    return reinterpret_cast<void*>(thread_);
  }

 private:
  static void* ThreadStartRoutine(void* parameter);
  bool signaled() const override { return signaled_; }
  void post_execution() override {
    // Every wait that a thread handle satisfies used to land here, so a
    // handle waited on twice joined the same thread twice, which is
    // undefined once the id can be reused, and tore down the suspend
    // semaphore each time rather than once after the join.
    bool expected = false;
    if (thread_ && joined_.compare_exchange_strong(expected, true)) {
      pthread_join(thread_, nullptr);
      sem_destroy(&suspend_sem_);
    }
  }
  pthread_t thread_;
  pid_t tid_ = 0;                     // Kernel TID for setpriority() fallback
  mutable bool fifo_failed_ = false;  // True after SCHED_FIFO was rejected
  bool signaled_;
  int exit_code_;
  State state_;  // Protected by state_mutex_
  // Written under state_mutex_, but read from the suspend signal handler.
  std::atomic<uint32_t> suspend_count_;
  std::atomic<bool> joined_{false};  // Prevents a second pthread_join
  sem_t suspend_sem_;  // Async-signal-safe suspend/resume semaphore
  mutable std::mutex state_mutex_;
  mutable std::mutex callback_mutex_;
  mutable std::condition_variable state_signal_;
  std::function<void()> user_callback_;
#if XE_PLATFORM_ANDROID
  // Name accessible via name() on Android before API 26 which added
  // pthread_getname_np.
  mutable std::mutex android_pre_api_26_name_mutex_;
  char android_pre_api_26_name_[16];
#endif
};

class PosixWaitHandle {
 public:
  virtual ~PosixWaitHandle();
  virtual PosixConditionBase& condition() = 0;
};

// Out-of-line destructor to ensure proper RTTI/vtable emission
PosixWaitHandle::~PosixWaitHandle() = default;

// This wraps a condition object as our handle because posix has no single
// native handle for higher level concurrency constructs such as semaphores
template <typename T>
class PosixConditionHandle : public T, public PosixWaitHandle {
 public:
  PosixConditionHandle() = default;
  explicit PosixConditionHandle(bool);
  explicit PosixConditionHandle(pthread_t thread);
  PosixConditionHandle(bool manual_reset, bool initial_state);
  PosixConditionHandle(uint32_t initial_count, uint32_t maximum_count);
  ~PosixConditionHandle() override = default;

  PosixCondition<T>& condition() override { return handle_; }
  [[nodiscard]] void* native_handle() const override {
    return handle_.native_handle();
  }

 protected:
  PosixCondition<T> handle_;
  friend PosixCondition<T>;
};

template <>
PosixConditionHandle<Semaphore>::PosixConditionHandle(uint32_t initial_count,
                                                      uint32_t maximum_count)
    : handle_(initial_count, maximum_count) {}

template <>
PosixConditionHandle<Mutant>::PosixConditionHandle(bool initial_owner)
    : handle_(initial_owner) {}

template <>
PosixConditionHandle<Timer>::PosixConditionHandle(bool manual_reset)
    : handle_(manual_reset) {}

template <>
PosixConditionHandle<Event>::PosixConditionHandle(bool manual_reset,
                                                  bool initial_state)
    : handle_(manual_reset, initial_state) {}

template <>
PosixConditionHandle<Thread>::PosixConditionHandle(pthread_t thread)
    : handle_(thread) {}

WaitResult Wait(WaitHandle* wait_handle, bool is_alertable,
                std::chrono::milliseconds timeout) {
  auto posix_wait_handle = dynamic_cast<PosixWaitHandle*>(wait_handle);
  if (posix_wait_handle == nullptr) {
    return WaitResult::kFailed;
  }
  if (is_alertable) {
    alertable_state_ = true;
  }
  auto result = posix_wait_handle->condition().Wait(timeout);
  if (is_alertable) {
    alertable_state_ = false;
    if (result == WaitResult::kUserCallback) {
      user_alert_.store(false, std::memory_order_relaxed);
    }
  }
  return result;
}

// 条件变量只能按整毫秒等：先等整毫秒，剩下不足 1ms 的用轮询看着。
WaitResult WaitPrecise(WaitHandle* wait_handle, bool is_alertable,
                       int64_t timeout_ns) {
  const int64_t whole_ms = timeout_ns / 1000000;
  if (whole_ms > 0) {
    auto result = Wait(wait_handle, is_alertable,
                       std::chrono::milliseconds(whole_ms));
    if (result != WaitResult::kTimeout) {
      return result;
    }
    timeout_ns -= whole_ms * 1000000;
  }
  const uint64_t deadline_ns = uint64_t(int64_t(SteadyNowNs()) + timeout_ns);
  for (;;) {
    auto result = Wait(wait_handle, is_alertable, std::chrono::milliseconds(0));
    if (result != WaitResult::kTimeout) {
      return result;
    }
    const int64_t remaining = int64_t(deadline_ns) - int64_t(SteadyNowNs());
    if (remaining <= 0) {
      return WaitResult::kTimeout;
    }
    SleepUntilPrecise(uint64_t(int64_t(SteadyNowNs()) +
                               std::min<int64_t>(remaining, 200000)));
  }
}

WaitResult SignalAndWait(WaitHandle* wait_handle_to_signal,
                         WaitHandle* wait_handle_to_wait_on, bool is_alertable,
                         std::chrono::milliseconds timeout) {
  auto result = WaitResult::kFailed;
  auto posix_wait_handle_to_signal =
      dynamic_cast<PosixWaitHandle*>(wait_handle_to_signal);
  auto posix_wait_handle_to_wait_on =
      dynamic_cast<PosixWaitHandle*>(wait_handle_to_wait_on);
  if (posix_wait_handle_to_signal == nullptr ||
      posix_wait_handle_to_wait_on == nullptr) {
    return WaitResult::kFailed;
  }
  if (is_alertable) {
    alertable_state_ = true;
  }
  // (z163, XenDroid port) route through the wait target so an auto-reset
  // event can hand the token to this waiter via its FIFO queue, closing the
  // lost-wakeup gap of a plain signal-then-wait.
  result = posix_wait_handle_to_wait_on->condition().SignalAndWaitOn(
      &posix_wait_handle_to_signal->condition(), timeout);
  if (is_alertable) {
    alertable_state_ = false;
    if (result == WaitResult::kUserCallback) {
      user_alert_.store(false, std::memory_order_relaxed);
    }
  }
  return result;
}

std::pair<WaitResult, size_t> WaitMultiple(WaitHandle* wait_handles[],
                                           size_t wait_handle_count,
                                           bool wait_all, bool is_alertable,
                                           std::chrono::milliseconds timeout) {
  std::vector<PosixConditionBase*> conditions;
  conditions.reserve(wait_handle_count);
  for (size_t i = 0u; i < wait_handle_count; ++i) {
    auto handle = dynamic_cast<PosixWaitHandle*>(wait_handles[i]);
    if (handle == nullptr) {
      return std::make_pair(WaitResult::kFailed, 0);
    }
    conditions.push_back(&handle->condition());
  }
  if (is_alertable) {
    alertable_state_ = true;
  }
  auto result = PosixConditionBase::WaitMultiple(std::move(conditions),
                                                 wait_all, timeout);
  if (is_alertable) {
    alertable_state_ = false;
    if (result.first == WaitResult::kUserCallback) {
      user_alert_.store(false, std::memory_order_relaxed);
    }
  }
  return result;
}

class PosixEvent final : public PosixConditionHandle<Event> {
 public:
  PosixEvent(bool manual_reset, bool initial_state)
      : PosixConditionHandle(manual_reset, initial_state) {}
  ~PosixEvent() override = default;
  void Set() override { handle_.Signal(); }
  void Reset() override { handle_.Reset(); }
  EventInfo Query() override { return handle_.Query(); }
  void Pulse() override {
    using namespace std::chrono_literals;
    handle_.Signal();
    MaybeYield();
    Sleep(10us);
    handle_.Reset();
  }
};

std::unique_ptr<Event> Event::CreateManualResetEvent(bool initial_state) {
  return std::make_unique<PosixEvent>(true, initial_state);
}

std::unique_ptr<Event> Event::CreateAutoResetEvent(bool initial_state) {
  return std::make_unique<PosixEvent>(false, initial_state);
}

class PosixSemaphore final : public PosixConditionHandle<Semaphore> {
 public:
  PosixSemaphore(int initial_count, int maximum_count)
      : PosixConditionHandle(static_cast<uint32_t>(initial_count),
                             static_cast<uint32_t>(maximum_count)) {}
  ~PosixSemaphore() override = default;
  bool Release(int release_count, int* out_previous_count) override {
    if (release_count < 1) {
      return false;
    }
    return handle_.Release(static_cast<uint32_t>(release_count),
                           out_previous_count);
  }
};

std::unique_ptr<Semaphore> Semaphore::Create(int initial_count,
                                             int maximum_count) {
  if (initial_count < 0 || initial_count > maximum_count ||
      maximum_count <= 0) {
    return nullptr;
  }
  return std::make_unique<PosixSemaphore>(initial_count, maximum_count);
}

class PosixMutant final : public PosixConditionHandle<Mutant> {
 public:
  explicit PosixMutant(bool initial_owner)
      : PosixConditionHandle(initial_owner) {}
  ~PosixMutant() override = default;
  bool Release() override { return handle_.Release(); }
};

std::unique_ptr<Mutant> Mutant::Create(bool initial_owner) {
  return std::make_unique<PosixMutant>(initial_owner);
}

class PosixTimer final : public PosixConditionHandle<Timer> {
  using WClock_ = WClock_;
  using GClock_ = GClock_;

 public:
  explicit PosixTimer(bool manual_reset) : PosixConditionHandle(manual_reset) {}
  ~PosixTimer() override = default;

  bool SetOnceAfter(xe::chrono::hundrednanoseconds rel_time,
                    std::function<void()> opt_callback = nullptr) override {
    return SetOnceAt(GClock_::now() + rel_time, std::move(opt_callback));
  }
  bool SetOnceAt(WClock_::time_point due_time,
                 std::function<void()> opt_callback = nullptr) override {
    return SetOnceAt(date::clock_cast<GClock_>(due_time),
                     std::move(opt_callback));
  };
  bool SetOnceAt(GClock_::time_point due_time,
                 std::function<void()> opt_callback = nullptr) override {
    handle_.SetOnce(due_time, std::move(opt_callback));
    return true;
  }

  bool SetRepeatingAfter(
      xe::chrono::hundrednanoseconds rel_time, std::chrono::milliseconds period,
      std::function<void()> opt_callback = nullptr) override {
    return SetRepeatingAt(GClock_::now() + rel_time, period,
                          std::move(opt_callback));
  }
  bool SetRepeatingAt(WClock_::time_point due_time,
                      std::chrono::milliseconds period,
                      std::function<void()> opt_callback = nullptr) override {
    return SetRepeatingAt(date::clock_cast<GClock_>(due_time), period,
                          std::move(opt_callback));
  }
  bool SetRepeatingAt(GClock_::time_point due_time,
                      std::chrono::milliseconds period,
                      std::function<void()> opt_callback = nullptr) override {
    handle_.SetRepeating(due_time, period, std::move(opt_callback));
    return true;
  }
  bool Cancel() override {
    handle_.Cancel();
    return true;
  }
};

std::unique_ptr<Timer> Timer::CreateManualResetTimer() {
  return std::make_unique<PosixTimer>(true);
}

std::unique_ptr<Timer> Timer::CreateSynchronizationTimer() {
  return std::make_unique<PosixTimer>(false);
}

class PosixThread final : public PosixConditionHandle<Thread> {
 public:
  PosixThread() = default;
  explicit PosixThread(pthread_t thread) : PosixConditionHandle(thread) {}
  ~PosixThread() override = default;

  bool Initialize(CreationParameters params,
                  std::function<void()> start_routine) {
    auto start_data =
        new ThreadStartData({std::move(start_routine), false, this});
    return handle_.Initialize(params, start_data);
  }

  void set_name(std::string name) override {
    handle_.WaitStarted();
    Thread::set_name(name);
    if (name.length() > 15) {
      name = name.substr(0, 15);
    }
    handle_.set_name(name);
  }

  uint32_t system_id() const override { return handle_.system_id(); }

  uint64_t affinity_mask() override { return handle_.affinity_mask(); }
  void set_affinity_mask(uint64_t mask) override {
    handle_.set_affinity_mask(mask);
  }

  int priority() override { return handle_.priority(); }
  void set_priority(int new_priority) override {
    handle_.set_priority(new_priority);
  }

  void QueueUserCallback(std::function<void()> callback) override {
    handle_.QueueUserCallback(std::move(callback));
  }

  bool Resume(uint32_t* out_previous_suspend_count) override {
    return handle_.Resume(out_previous_suspend_count);
  }

  bool Suspend(uint32_t* out_previous_suspend_count) override {
    return handle_.Suspend(out_previous_suspend_count);
  }

  void Terminate(int exit_code) override { handle_.Terminate(exit_code); }

  void WaitSuspended() { handle_.WaitSuspended(); }

#if XE_PLATFORM_AX360E
  // Record the PC captured by the suspend signal handler.
  void store_interrupted_pc(uintptr_t pc) {
    interrupted_pc_.store(pc, std::memory_order_release);
  }
  uint64_t suspended_interrupted_pc() const override {
    return interrupted_pc_.load(std::memory_order_acquire);
  }
  // 被打断那一刻的 LR：卡在 libc 的系统调用包装里时，PC 只能说明“在等
  // futex”，LR 才指向是模拟器的哪一处发起的等待。
  void store_interrupted_lr(uintptr_t lr) {
    interrupted_lr_.store(lr, std::memory_order_release);
  }
  uint64_t suspended_interrupted_lr() const override {
    return interrupted_lr_.load(std::memory_order_acquire);
  }
  // 同一次打断的帧指针（x29）：沿它能取到宿主栈。
  void store_interrupted_fp(uintptr_t fp) {
    interrupted_fp_.store(fp, std::memory_order_release);
  }
  uint64_t suspended_interrupted_fp() const override {
    return interrupted_fp_.load(std::memory_order_acquire);
  }
  // 挂起信号处理函数每跑一次加一。等“这次挂起真的生效了”比较的是它：
  // 线程两次都停在同一个等待里时，被打断的 PC 是不会变的。
  void note_interrupted() {
    interrupted_seq_.fetch_add(1, std::memory_order_release);
  }
  uint32_t suspended_interrupt_seq() const override {
    return interrupted_seq_.load(std::memory_order_acquire);
  }

 private:
  std::atomic<uintptr_t> interrupted_pc_{0};
  std::atomic<uintptr_t> interrupted_lr_{0};
  std::atomic<uintptr_t> interrupted_fp_{0};
  std::atomic<uint32_t> interrupted_seq_{0};
#endif
};

thread_local PosixThread* current_thread_ = nullptr;

void* PosixCondition<Thread>::ThreadStartRoutine(void* parameter) {
#if !XE_PLATFORM_ANDROID&&!XE_PLATFORM_AX360E
  if (pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, nullptr) != 0) {
    assert_always();
  }
#endif
  threading::set_name("");

  auto start_data = static_cast<ThreadStartData*>(parameter);
  assert_not_null(start_data);
  assert_not_null(start_data->thread_obj);

  auto thread = dynamic_cast<PosixThread*>(start_data->thread_obj);
  auto start_routine = std::move(start_data->start_routine);
  auto create_suspended = start_data->create_suspended;
  delete start_data;

  current_thread_ = thread;
  thread->handle_.tid_ = static_cast<pid_t>(syscall(SYS_gettid));
  {
    std::unique_lock lock(thread->handle_.state_mutex_);
    thread->handle_.state_ =
        create_suspended ? State::kSuspended : State::kRunning;
    // Set the initial suspend count before Resume can pass WaitStarted.
    if (create_suspended) {
      thread->handle_.suspend_count_ = 1;
    }
    thread->handle_.state_signal_.notify_all();
  }

  if (create_suspended) {
    // Wait on the semaphore Resume posts when the suspend count reaches zero.
    thread->handle_.WaitSuspended();
  }

  start_routine();

  {
    std::unique_lock lock(thread->handle_.state_mutex_);
    thread->handle_.state_ = State::kFinished;
  }

  {
    std::unique_lock lock(thread->handle_.mutex_);
    thread->handle_.exit_code_ = 0;
    thread->handle_.signaled_ = true;
    thread->handle_.cond_.notify_all();
    NotifyMultiObjectWaiters();
  }

  current_thread_ = nullptr;
  return nullptr;
}

std::unique_ptr<Thread> Thread::Create(CreationParameters params,
                                       std::function<void()> start_routine) {
  install_signal_handler(SignalType::kThreadSuspend);
  install_signal_handler(SignalType::kThreadUserCallback);
#if XE_PLATFORM_ANDROID||XE_PLATFORM_AX360E
  install_signal_handler(SignalType::kThreadTerminate);
#endif
  auto thread = std::make_unique<PosixThread>();
  if (!thread->Initialize(params, std::move(start_routine))) {
    return nullptr;
  }
  assert_not_null(thread);
  return thread;
}

Thread* Thread::GetCurrentThread() {
  if (current_thread_) {
    return current_thread_;
  }

  // Should take this route only for threads not created by Thread::Create.
  // The only thread not created by Thread::Create should be the main thread.
  pthread_t handle = pthread_self();

  current_thread_ = new PosixThread(handle);
  // TODO(bwrsandman): Disabling deleting thread_local current thread to prevent
  //                   assert in destructor. Since this is thread local, the
  //                   "memory leaking" is controlled.
  // atexit([] { delete current_thread_; });

  return current_thread_;
}

void Thread::Exit(int exit_code) {
  if (current_thread_) {
    current_thread_->Terminate(exit_code);
  } else {
    // Should only happen with the main thread
    pthread_exit(reinterpret_cast<void*>(exit_code));
  }
  // Function must not return
  assert_always();
}

void set_name(const std::string_view name) {
  pthread_setname_np(pthread_self(), std::string(name).c_str());
#if XE_PLATFORM_ANDROID
  if (!android_pthread_getname_np_ && current_thread_) {
    current_thread_->condition().SetAndroidPreApi26Name(name);
  }
#endif
}

static void signal_handler(int signal, siginfo_t* info, void* context) {
  switch (GetSystemSignalType(signal)) {
    case SignalType::kThreadSuspend: {
      if (!current_thread_) {
        // current_thread_ is NULL - this can happen if the signal arrives
        // before the thread has initialized or after it has exited
        return;
      }
#if XE_PLATFORM_AX360E
      // Capture the interrupted PC so the savestate logic can tell
      // guest JIT code from host code while the thread is suspended.
      if (context) {
        auto* uc = static_cast<ucontext_t*>(context);
        current_thread_->store_interrupted_pc(
            static_cast<uintptr_t>(uc->uc_mcontext.pc));
        current_thread_->store_interrupted_lr(
            static_cast<uintptr_t>(uc->uc_mcontext.regs[30]));
        current_thread_->store_interrupted_fp(
            static_cast<uintptr_t>(uc->uc_mcontext.regs[29]));
        current_thread_->note_interrupted();
      }
#endif
      current_thread_->WaitSuspended();
    } break;
    case SignalType::kThreadUserCallback: {
#if XE_PLATFORM_AX360E
      // 记下“有用户回调（或入队的 APC）在等”，下一次可警醒等待看到它就
      // 提前返回。正在可警醒等待里的话顺手叫醒它：条件变量循环靠谓词
      // 里的这个标志返回，多对象等待靠 epoch。这里只用无锁的原语。
      user_alert_.store(true, std::memory_order_relaxed);
      if (alert_wait_cond_) {
        pthread_cond_broadcast(alert_wait_cond_);
      }
      NotifyMultiObjectWaiters();
        if (!current_thread_||!alertable_state_) {
            return;
        }
        current_thread_->condition().CallUserCallback();
#else
        assert_not_null(info->si_value.sival_ptr);
        auto p_thread = static_cast<PosixCondition<Thread>*>(info->si_value.sival_ptr);

        if (alertable_state_) {
            p_thread->CallUserCallback();
        }
#endif
      } break;
#if XE_PLATFORM_ANDROID||XE_PLATFORM_AX360E
    case SignalType::kThreadTerminate: {
      pthread_exit(reinterpret_cast<void*>(-1));
    } break;
#endif
    default:
      assert_always();
  }
}

}  // namespace threading
}  // namespace xe
