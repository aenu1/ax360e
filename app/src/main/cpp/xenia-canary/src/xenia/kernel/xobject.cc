/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xobject.h"

#include <atomic>
#include <optional>

#include "xenia/base/byte_stream.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xtimer.h"
#include "xenia/kernel/xfile.h"
#include "xenia/kernel/xmodule.h"
#include "xenia/kernel/xmutant.h"
#include "xenia/kernel/xnotifylistener.h"
#include "xenia/kernel/xsemaphore.h"
#include "xenia/kernel/xsymboliclink.h"
#include "xenia/kernel/xscheduler.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

// See xobject.h. Zero = no grace window open.
std::atomic<uint64_t> thaw_grace_deadline_host_ms{0};

// Wait-diagnostic budget for thread-object waits (see
// XObject::Wait); restored-to-full by ResetWaitDiag around restores.
std::atomic<uint32_t> waitdiag_budget{0};

void ResetWaitDiag() {
  waitdiag_budget.store(32, std::memory_order_relaxed);
}

namespace {
bool InThawGrace() {
  const uint64_t deadline =
      thaw_grace_deadline_host_ms.load(std::memory_order_relaxed);
  if (!deadline) {
    return false;
  }
  const auto now_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  return now_ms < deadline;
}
// During the thaw grace window a timed wait returns TIMEOUT at
// once: the replayed call carries its FULL original timeout, and waiting it
// out again stalls the game after every resume (polling threads).
std::chrono::milliseconds AdjustWaitTimeout(
    XThread* current_thread, std::chrono::milliseconds timeout_ms) {
  if (timeout_ms == std::chrono::milliseconds::max() ||
      !InThawGrace()) {
    return timeout_ms;
  }
  // One fast iteration per thread per thaw window - see
  // XThread::consume_thaw_grace. Threads without an XThread context
  // (host workers running guest code) skip the grace entirely: they cannot
  // be tracked one-shot and burning their queues is fatal.
  if (current_thread && current_thread->consume_thaw_grace()) {
    return std::chrono::milliseconds(0);
  }
  return timeout_ms;
}
}  // namespace

XObject::XObject(Type type)
    : kernel_state_(nullptr), pointer_ref_count_(1), type_(type) {
  handles_.reserve(10);
}

XObject::XObject(KernelState* kernel_state, Type type, bool host_object)
    : kernel_state_(kernel_state),
      type_(type),
      pointer_ref_count_(1),
      guest_object_ptr_(0),
      allocated_guest_object_(false),
      host_object_(host_object) {
  handles_.reserve(10);

  // TODO: Assert kernel_state != nullptr in this constructor.
  if (kernel_state) {
    kernel_state->object_table()->AddHandle(this, nullptr);
  }
}

XObject::~XObject() {
  assert_true(handles_.empty());
  assert_zero(pointer_ref_count_);

  if (allocated_guest_object_) {
    uint32_t ptr = guest_object_ptr_ - sizeof(X_OBJECT_HEADER);
    auto header = memory()->TranslateVirtual<X_OBJECT_HEADER*>(ptr);

    // Free the object creation info
    if (header->object_type_ptr) {
      memory()->SystemHeapFree(header->object_type_ptr);
    }

    memory()->SystemHeapFree(ptr);
  }
}

Emulator* XObject::emulator() const { return kernel_state_->emulator_; }
KernelState* XObject::kernel_state() const { return kernel_state_; }
Memory* XObject::memory() const { return kernel_state_->memory(); }

XObject::Type XObject::type() const { return type_; }

void XObject::RetainHandle() {
  kernel_state_->object_table()->RetainHandle(handles_[0]);
}

bool XObject::ReleaseHandle() {
  // FIXME: Return true when handle is actually released.
  return kernel_state_->object_table()->ReleaseHandle(handles_[0]) ==
         X_STATUS_SUCCESS;
}

void XObject::Retain() { ++pointer_ref_count_; }

void XObject::Release() {
  if (--pointer_ref_count_ == 0) {
    delete this;
  }
}

X_STATUS XObject::Delete() {
  if (kernel_state_ == nullptr) {
    // Fake return value for api-scanner
    return X_STATUS_SUCCESS;
  } else {
    if (!name_.empty()) {
      kernel_state_->object_table()->RemoveNameMapping(name_);
    }
    return kernel_state_->object_table()->RemoveHandle(handles_[0]);
  }
}

bool XObject::SaveObject(ByteStream* stream) {
  stream->Write<uint32_t>(allocated_guest_object_);
  stream->Write<uint32_t>(guest_object_ptr_);
  stream->Write<uint32_t>(guest_object_type_ptr_.load());

  stream->Write(uint32_t(handles_.size()));
  stream->Write(&handles_[0], handles_.size() * sizeof(X_HANDLE));

  return true;
}

bool XObject::RestoreObject(ByteStream* stream) {
  allocated_guest_object_ = stream->Read<uint32_t>() > 0;
  guest_object_ptr_ = stream->Read<uint32_t>();
  guest_object_type_ptr_.store(stream->Read<uint32_t>());

  handles_.resize(stream->Read<uint32_t>());
  stream->Read(&handles_[0], handles_.size() * sizeof(X_HANDLE));

  // Restore our pointer to our handles in the object table.
  for (size_t i = 0; i < handles_.size(); i++) {
    kernel_state_->object_table()->RestoreHandle(handles_[i], this);
  }

  return true;
}

void XObject::SetNativeType() {
  // Use the host object type for these objects.
  if (allocated_guest_object_) {
    return;
  }

  auto header = memory()->TranslateVirtual<X_OBJECT_HEADER*>(
      guest_object_ptr_ - sizeof(X_OBJECT_HEADER));

  guest_object_type_ptr_.store(header->object_type_ptr);
}

object_ref<XObject> XObject::Restore(KernelState* kernel_state, Type type,
                                     ByteStream* stream) {
  switch (type) {
    case Type::Enumerator:
      break;
    case Type::Event:
      return XEvent::Restore(kernel_state, stream);
    case Type::File:
      return XFile::Restore(kernel_state, stream);
    case Type::IOCompletion:
      break;
    case Type::Module:
      return XModule::Restore(kernel_state, stream);
    case Type::Mutant:
      return XMutant::Restore(kernel_state, stream);
    case Type::NotifyListener:
      return XNotifyListener::Restore(kernel_state, stream);
    case Type::Semaphore:
      return XSemaphore::Restore(kernel_state, stream);
    case Type::Session:
      break;
    case Type::Socket:
      break;
    case Type::SymbolicLink:
      return XSymbolicLink::Restore(kernel_state, stream);
    case Type::Thread:
      return XThread::Restore(kernel_state, stream);
    case Type::Timer:
      // timers are savable now (see XTimer::Save)
      return XTimer::Restore(kernel_state, stream);
    case Type::Undefined:
      break;
  }

  assert_always("No restore handler exists for this object!");
  return nullptr;
}

void XObject::SetAttributes(uint32_t obj_attributes_ptr) {
  if (!obj_attributes_ptr) {
    return;
  }

  auto name = util::TranslateAnsiStringAddress(
      memory(), xe::load_and_swap<uint32_t>(
                    memory()->TranslateVirtual(obj_attributes_ptr + 4)));
  if (!name.empty()) {
    name_ = std::string(name);
    kernel_state_->object_table()->AddNameMapping(name_, handles_[0]);
  }
}

// 受调度的 guest 线程在内核等待里阻塞时交出自己的 CPU。返回之后要
// 置为就绪的线程；等待不受调度时返回空（宿主线程、调度器关闭，
// 或没真正阻塞就返回的等待）。
static XThread* BeginKernelWait(std::chrono::milliseconds timeout,
                                XObject* object) {
  if (!XThread::IsInThread()) {
    return nullptr;
  }
  XThread* thread = XThread::GetCurrentThread();
  if (!thread->SchedulerActive() || timeout == std::chrono::milliseconds(0)) {
    return nullptr;
  }
  thread->kernel_state()->scheduler()->ThreadBlocked(thread, object);
  return thread;
}

void XObject::NoteWake(int32_t increment) {
  if (kernel_state_) {
    kernel_state_->scheduler()->ThreadWaking(
        XThread::IsInThread() ? XThread::GetCurrentThread() : nullptr, this,
        increment);
  }
}

static void EndKernelWait(XThread* thread, int32_t increment) {
  if (thread) {
    thread->kernel_state()->scheduler()->ThreadReady(thread, increment);
  }
}

uint32_t XObject::TimeoutTicksToMs(int64_t timeout_ticks) {
  if (timeout_ticks > 0) {
    // NetDll_WSAWaitForMultipleEvents provides timeout in form of MS.
    return (uint32_t)timeout_ticks;
  } else if (timeout_ticks < 0) {
    // Relative time. The kernel wakes waiting threads on clock ticks, so a
    // wait always lasts until the next tick boundary: asking for 1ms waits 2.
    return (uint32_t)(-timeout_ticks / 10000) + 1;
  } else {
    return 0;
  }
}

X_STATUS XObject::Wait(uint32_t wait_reason, uint32_t processor_mode,
                       uint32_t alertable, uint64_t* opt_timeout) {
  auto wait_handle = GetWaitHandle();
  if (!wait_handle) {
    // Object doesn't support waiting.
    return X_STATUS_SUCCESS;
  }
#if XE_PLATFORM_AX360E
  // Diagnostic: DW post-restore livelock - the main thread parks in
  // a 1ms poll loop (KeWaitForSingleObjectEx on a thread handle, timeout
  // -10000 = 1ms). Log thread-object waits so the poll target and timeout
  // are visible; ResetWaitDiag() re-arms the cap around a restore so
  // the boot-time budget doesn't hide the post-restore waits.
  if (type() == XObject::Type::Thread) {
    if (waitdiag_budget.load(std::memory_order_relaxed) > 0 &&
        waitdiag_budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
      XELOGW("ax360e waitdiag: thread wait on {:08X} timeout={} ticks",
             handle(), opt_timeout ? int64_t(*opt_timeout) : -1);
    }
  }
#endif

  auto timeout_ms =
      opt_timeout ? std::chrono::milliseconds(Clock::ScaleGuestDurationMillis(
                        TimeoutTicksToMs(*opt_timeout)))
                  : std::chrono::milliseconds::max();
  timeout_ms = AdjustWaitTimeout(XThread::GetCurrentThread(), timeout_ms);
  // 立刻就满足的等待对 guest 调度器来说不算等待：既不交出 CPU 也不算
  // 唤醒（不扣 quantum、不加优先级）——真机上线程同样没有阻塞。
  xe::threading::WaitResult result = xe::threading::WaitResult::kTimeout;
  XThread* waiting_thread = nullptr;
  const bool alertable_wait = alertable ? true : false;
  const bool infinite = timeout_ms == std::chrono::milliseconds::max();
  const bool blocking = timeout_ms != std::chrono::milliseconds(0);
  std::optional<TickWait> tick_wait;
  if (blocking && !infinite) {
    tick_wait.emplace(kernel_state(), uint32_t(timeout_ms.count()));
  }
  const uint64_t deadline_ns = tick_wait ? tick_wait->deadline_ns() : 0;

  // 先看对象。已经置了信号的等待立刻成功，不送 APC：真机上等待先被满足、APC
  // 排在后面时也是这样（定时器到期时线程正可警醒地等着它自己），那个 APC 留在
  // 队列里。
  result = xe::threading::Wait(wait_handle, false,
                               std::chrono::milliseconds(0));
  if (result == xe::threading::WaitResult::kTimeout && alertable_wait) {
    // 对象没置信号、等待要睡下去：可警醒的等待在睡前先送排着的 APC（同真机）。
    // 不能只靠宿主的警醒：上一次等待被信号满足时宿主那边的警醒已经被消耗掉，
    // 而 guest 的 APC 还排在链上。
    if (xboxkrnl::xeDeliverApcs(nullptr, processor_mode) == X_STATUS_USER_APC) {
      return X_STATUS_USER_APC;
    }
  }
  if (result == xe::threading::WaitResult::kTimeout && blocking) {
    for (;;) {
      waiting_thread = BeginKernelWait(timeout_ms, this);
      // 宿主这一侧一律用可警醒的等待：内核 APC 排过来时要把等待叫醒。
      if (infinite) {
        result = xe::threading::Wait(wait_handle, true, timeout_ms);
      } else {
        result = xe::threading::WaitPrecise(
            wait_handle, true,
            int64_t(deadline_ns) - int64_t(xe::threading::SteadyNowNs()));
      }
      if (result != xe::threading::WaitResult::kUserCallback) {
        break;
      }
      EndKernelWait(waiting_thread, 0);
      waiting_thread = nullptr;
      // 被叫醒只说明可能有 APC 在等。再看一眼对象：到期那一拍里先置信号、后排
      // APC 的，等待以成功结束，APC 留着。
      result = xe::threading::Wait(wait_handle, false,
                                   std::chrono::milliseconds(0));
      if (result != xe::threading::WaitResult::kTimeout) {
        break;
      }
      if (alertable_wait) {
        // 内核 APC 现在跑、等待继续；用户 APC 结束等待，但只限用户模式的
        // 等待（同真机）。
        if (xboxkrnl::xeDeliverApcs(nullptr, processor_mode) ==
            X_STATUS_USER_APC) {
          return X_STATUS_USER_APC;
        }
      } else {
        // 内核 APC 在不可警醒的等待里照样跑，等待继续（同真机）。
        xboxkrnl::xeProcessKernelApcs(nullptr);
      }
      if (!infinite && xe::threading::SteadyNowNs() >= deadline_ns) {
        return X_STATUS_TIMEOUT;
      }
      // 继续等：等超时的剩余部分，除非 APC 跑的时候对象已经被置了信号。
      if (!infinite) {
        timeout_ms = std::chrono::milliseconds(
            (deadline_ns - xe::threading::SteadyNowNs() + 999999) / 1000000);
      }
      result = xe::threading::Wait(wait_handle, false,
                                   std::chrono::milliseconds(0));
      if (result != xe::threading::WaitResult::kTimeout) {
        break;
      }
    }
  }

  // 等待结束时还挂着的内核 APC 在回到 guest 之前跑掉（同真机的调用返回路径）。
  xboxkrnl::xeProcessKernelApcs(nullptr);

  switch (result) {
    case xe::threading::WaitResult::kSuccess:
    case xe::threading::WaitResult::kUserCallback: {
      EndKernelWait(waiting_thread,
                    result == xe::threading::WaitResult::kSuccess
                        ? int32_t(priority_increment())
                        : 0);
      if (result == xe::threading::WaitResult::kSuccess) {
        WaitCallback();
        return X_STATUS_SUCCESS;
      }
      return X_STATUS_USER_APC;
    }
    case xe::threading::WaitResult::kTimeout:
      EndKernelWait(waiting_thread, 0);
      return X_STATUS_TIMEOUT;
    default:
    case xe::threading::WaitResult::kAbandoned:
    case xe::threading::WaitResult::kFailed:
      EndKernelWait(waiting_thread, 0);
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

X_STATUS XObject::SignalAndWait(XObject* signal_object, XObject* wait_object,
                                uint32_t wait_reason, uint32_t processor_mode,
                                uint32_t alertable, uint64_t* opt_timeout) {
  auto timeout_ms =
      opt_timeout ? std::chrono::milliseconds(Clock::ScaleGuestDurationMillis(
                        TimeoutTicksToMs(*opt_timeout)))
                  : std::chrono::milliseconds::max();
  timeout_ms = AdjustWaitTimeout(XThread::GetCurrentThread(), timeout_ms);
  // 同 XObject::Wait：先看对象，被叫醒时也一样；然后才轮到 APC，投递完接着等
  // 剩下的时间。信号对象只在第一轮置一次信号，之后只剩等待本身。
  const bool alertable_wait = alertable ? true : false;
  const bool infinite = timeout_ms == std::chrono::milliseconds::max();
  const bool blocking = timeout_ms != std::chrono::milliseconds(0);
  std::optional<TickWait> tick_wait;
  if (blocking && !infinite) {
    tick_wait.emplace(wait_object->kernel_state(),
                      uint32_t(timeout_ms.count()));
  }
  const uint64_t deadline_ns = tick_wait ? tick_wait->deadline_ns() : 0;
  XThread* waiting_thread = nullptr;
  xe::threading::WaitResult result;
  // 先置信号对象，再看等待的对象：已经置了信号的等待立刻成功，不送 APC
  // （同 XObject::Wait）。信号只置这一次，之后只剩等待本身。
  result = xe::threading::SignalAndWait(signal_object->GetWaitHandle(),
                                        wait_object->GetWaitHandle(), false,
                                        std::chrono::milliseconds(0));
  if (result == xe::threading::WaitResult::kTimeout && alertable_wait) {
    // 要睡下去了：可警醒的等待在睡前先送排着的 APC（同 XObject::Wait）。
    if (xboxkrnl::xeDeliverApcs(nullptr, processor_mode) == X_STATUS_USER_APC) {
      return X_STATUS_USER_APC;
    }
  }
  for (;;) {
    waiting_thread = BeginKernelWait(timeout_ms, nullptr);
    // 宿主这一侧一律用可警醒的等待：内核 APC 排过来时要把等待叫醒。
    result = xe::threading::Wait(wait_object->GetWaitHandle(), true,
                                 timeout_ms);
    if (result != xe::threading::WaitResult::kUserCallback) {
      break;
    }
    EndKernelWait(waiting_thread, 0);
    waiting_thread = nullptr;
    // 被叫醒只说明可能有 APC 在等。先看对象：已经置了信号的等待以成功结束，
    // APC 留在队列里（同真机）。
    result = xe::threading::Wait(wait_object->GetWaitHandle(), false,
                                 std::chrono::milliseconds(0));
    if (result != xe::threading::WaitResult::kTimeout) {
      break;
    }
    if (alertable_wait) {
      // 内核 APC 现在跑、等待继续；用户 APC 结束等待，但只限用户模式的
      // 等待（同真机）。
      if (xboxkrnl::xeDeliverApcs(nullptr, processor_mode) ==
          X_STATUS_USER_APC) {
        return X_STATUS_USER_APC;
      }
    } else {
      // 内核 APC 在不可警醒的等待里照样跑，等待继续（同真机）。
      xboxkrnl::xeProcessKernelApcs(nullptr);
    }
    int64_t remaining_ns =
        infinite ? 1
                 : int64_t(deadline_ns) - int64_t(xe::threading::SteadyNowNs());
    if (remaining_ns <= 0) {
      result = xe::threading::WaitResult::kTimeout;
      break;
    }
    timeout_ms =
        infinite ? std::chrono::milliseconds::max()
                 : std::chrono::milliseconds((remaining_ns + 999999) / 1000000);
  }

  // 等待结束时还挂着的内核 APC 在回到 guest 之前跑掉（同真机的调用返回路径）。
  xboxkrnl::xeProcessKernelApcs(nullptr);

  switch (result) {
    case xe::threading::WaitResult::kSuccess:
    case xe::threading::WaitResult::kUserCallback: {
      auto current_thread = XThread::GetCurrentThread();
      if (current_thread) {
        current_thread->BoostOnWake(wait_object->priority_increment());
      }
      EndKernelWait(waiting_thread,
                    result == xe::threading::WaitResult::kSuccess
                        ? int32_t(wait_object->priority_increment())
                        : 0);
      if (result == xe::threading::WaitResult::kSuccess) {
        wait_object->WaitCallback();
        return X_STATUS_SUCCESS;
      }
      return X_STATUS_USER_APC;
    }
    case xe::threading::WaitResult::kTimeout:
      EndKernelWait(waiting_thread, 0);
      return X_STATUS_TIMEOUT;
    default:
    case xe::threading::WaitResult::kAbandoned:
    case xe::threading::WaitResult::kFailed:
      EndKernelWait(waiting_thread, 0);
      return X_STATUS_ABANDONED_WAIT_0;
  }
}

X_STATUS XObject::WaitMultiple(uint32_t count, XObject** objects,
                               uint32_t wait_type, uint32_t wait_reason,
                               uint32_t processor_mode, uint32_t alertable,
                               uint64_t* opt_timeout) {
  xe::threading::WaitHandle* wait_handles[64];

  for (size_t i = 0; i < count; ++i) {
    wait_handles[i] = objects[i]->GetWaitHandle();
    assert_not_null(wait_handles[i]);
  }

  auto timeout_ms =
      opt_timeout ? std::chrono::milliseconds(Clock::ScaleGuestDurationMillis(
                        TimeoutTicksToMs(*opt_timeout)))
                  : std::chrono::milliseconds::max();
  timeout_ms = AdjustWaitTimeout(XThread::GetCurrentThread(), timeout_ms);
  // 同 XObject::Wait：先看对象，被叫醒时也一样；然后才轮到 APC，投递完接着等
  // 剩下的时间。
  const bool alertable_wait = alertable ? true : false;
  const bool infinite = timeout_ms == std::chrono::milliseconds::max();
  const bool blocking = timeout_ms != std::chrono::milliseconds(0);
  std::optional<TickWait> tick_wait;
  if (blocking && !infinite) {
    tick_wait.emplace(objects[0]->kernel_state(),
                      uint32_t(timeout_ms.count()));
  }
  const uint64_t deadline_ns = tick_wait ? tick_wait->deadline_ns() : 0;
  using WaitOutcome = std::pair<xe::threading::WaitResult, size_t>;
  const auto wait_once = [&](bool host_alertable,
                            std::chrono::milliseconds timeout) -> WaitOutcome {
    if (wait_type) {
      return xe::threading::WaitAny(wait_handles, count, host_alertable,
                                    timeout);
    }
    return std::make_pair(
        xe::threading::WaitAll(wait_handles, count, host_alertable, timeout),
        size_t(0));
  };
  XThread* waiting_thread = nullptr;
  // 先看对象。已经置了信号的等待立刻成功，不送 APC（同 XObject::Wait）。
  WaitOutcome result = wait_once(false, std::chrono::milliseconds(0));
  if (result.first == xe::threading::WaitResult::kTimeout && alertable_wait) {
    // 要睡下去了：可警醒的等待在睡前先送排着的 APC（同 XObject::Wait）。
    if (xboxkrnl::xeDeliverApcs(nullptr, processor_mode) == X_STATUS_USER_APC) {
      return X_STATUS_USER_APC;
    }
  }
  if (result.first == xe::threading::WaitResult::kTimeout && blocking) {
    for (;;) {
      waiting_thread = BeginKernelWait(timeout_ms, nullptr);
      // 宿主这一侧一律用可警醒的等待：内核 APC 排过来时要把等待叫醒。
      result = wait_once(true, timeout_ms);
      if (result.first != xe::threading::WaitResult::kUserCallback) {
        break;
      }
      EndKernelWait(waiting_thread, 0);
      waiting_thread = nullptr;
      // 被叫醒只说明可能有 APC 在等。先看对象：已经置了信号的等待以成功结束，
      // APC 留在队列里（同真机）。
      result = wait_once(false, std::chrono::milliseconds(0));
      if (result.first != xe::threading::WaitResult::kTimeout) {
        break;
      }
      if (alertable_wait) {
        // 内核 APC 现在跑、等待继续；用户 APC 结束等待，但只限用户模式的
        // 等待（同真机）。
        if (xboxkrnl::xeDeliverApcs(nullptr, processor_mode) ==
            X_STATUS_USER_APC) {
          return X_STATUS_USER_APC;
        }
      } else {
        // 内核 APC 在不可警醒的等待里照样跑，等待继续（同真机）。
        xboxkrnl::xeProcessKernelApcs(nullptr);
      }
      int64_t remaining_ns = infinite
                                 ? 1
                                 : int64_t(deadline_ns) -
                                       int64_t(xe::threading::SteadyNowNs());
      if (remaining_ns <= 0) {
        result.first = xe::threading::WaitResult::kTimeout;
        break;
      }
      timeout_ms = infinite
                       ? std::chrono::milliseconds::max()
                       : std::chrono::milliseconds((remaining_ns + 999999) /
                                                   1000000);
    }
  }

  // 等待结束时还挂着的内核 APC 在回到 guest 之前跑掉（同真机的调用返回路径）。
  xboxkrnl::xeProcessKernelApcs(nullptr);


  X_STATUS status;
  uint32_t boost_increment = 0;
  if (wait_type) {
    switch (result.first) {
      case xe::threading::WaitResult::kSuccess:
        objects[result.second]->WaitCallback();
        boost_increment = objects[result.second]->priority_increment();
        status = X_STATUS(result.second);
        break;
      case xe::threading::WaitResult::kUserCallback:
        status = X_STATUS_USER_APC;
        break;
      case xe::threading::WaitResult::kTimeout:
        xe::threading::MaybeYield();
        status = X_STATUS_TIMEOUT;
        break;
      case xe::threading::WaitResult::kAbandoned:
        status = X_STATUS(X_STATUS_ABANDONED_WAIT_0 + result.second);
        break;
      default:
      case xe::threading::WaitResult::kFailed:
        status = X_STATUS_UNSUCCESSFUL;
        break;
    }
  } else {
    switch (result.first) {
      case xe::threading::WaitResult::kSuccess:
        for (uint32_t i = 0; i < count; i++) {
          objects[i]->WaitCallback();
          // Use the largest increment among the signaled objects.
          if (objects[i]->priority_increment() > boost_increment) {
            boost_increment = objects[i]->priority_increment();
          }
        }
        status = X_STATUS_SUCCESS;
        break;
      case xe::threading::WaitResult::kUserCallback:
        status = X_STATUS_USER_APC;
        break;
      case xe::threading::WaitResult::kTimeout:
        xe::threading::MaybeYield();
        status = X_STATUS_TIMEOUT;
        break;
      default:
      case xe::threading::WaitResult::kAbandoned:
      case xe::threading::WaitResult::kFailed:
        status = X_STATUS_ABANDONED_WAIT_0;
        break;
    }
  }

  // Apply priority boost if the thread actually blocked (not on
  // timeout/failure).
  if (status != X_STATUS_TIMEOUT && status != X_STATUS_UNSUCCESSFUL &&
      status != X_STATUS_ABANDONED_WAIT_0) {
    auto current_thread = XThread::GetCurrentThread();
    if (current_thread) {
      current_thread->BoostOnWake(boost_increment);
    }
  }
  EndKernelWait(
      waiting_thread,
      status == X_STATUS_TIMEOUT ? 0 : int32_t(boost_increment));
  return status;
}

uint8_t* XObject::CreateNative(uint32_t size) {
  auto global_lock = xe::global_critical_region::AcquireDirect();

  uint32_t total_size = size + sizeof(X_OBJECT_HEADER);

  auto mem = memory()->SystemHeapAlloc(total_size);
  if (!mem) {
    // Out of memory!
    return nullptr;
  }

  allocated_guest_object_ = true;
  memory()->Zero(mem, total_size);
  SetNativePointer(mem + sizeof(X_OBJECT_HEADER), true);

  auto header = memory()->TranslateVirtual<X_OBJECT_HEADER*>(mem);

  auto object_type = memory()->SystemHeapAlloc(sizeof(X_OBJECT_TYPE));
  if (object_type) {
    // Set it up in the header.
    // Some kernel method is accessing this struct and dereferencing a member
    // @ offset 0x14
    header->object_type_ptr = object_type;
  }

  return memory()->TranslateVirtual(guest_object_ptr_);
}

void XObject::SetNativePointer(uint32_t native_ptr, bool uninitialized) {
  auto global_lock = xe::global_critical_region::AcquireDirect();

  // If hit: We've already setup the native ptr with CreateNative!
  assert_zero(guest_object_ptr_);

  auto header =
      kernel_state_->memory()->TranslateVirtual<X_DISPATCH_HEADER*>(native_ptr);

  // Memory uninitialized, so don't bother with the check.
  if (!uninitialized) {
    assert_true(!(header->wait_list.blink_ptr & 0x1));
  }

  // Stash pointer in struct.
  // FIXME: This assumes the object has a dispatch header (some don't!)
  StashHandle(header, handle());

  guest_object_ptr_ = native_ptr;
}

void XObject::RestashNativePointer() {
  auto global_lock = xe::global_critical_region::AcquireDirect();
  StashHandle(memory()->TranslateVirtual<X_DISPATCH_HEADER*>(guest_object_ptr_),
              handle());
}

namespace {
bool IsTimerType(X_OBJECT_TYPES type) {
  return type == X_OBJECT_TYPES::TimerNotificationObject ||
         type == X_OBJECT_TYPES::TimerSynchronizationObject;
}
}  // namespace

object_ref<XObject> XObject::GetNativeObject(KernelState* kernel_state,
                                             void* native_ptr,
                                             X_OBJECT_TYPES as_type,
                                             bool already_locked) {
  assert_not_null(native_ptr);

  // Unfortunately the XDK seems to inline some KeInitialize calls, meaning
  // we never see it and just randomly start getting passed events/timers/etc.
  // Luckily it seems like all other calls (Set/Reset/Wait/etc) are used and
  // we don't have to worry about PPC code poking the struct. Because of that,
  // we init on first use, store our handle in the struct, and dereference it
  // each time.
  // We identify this by setting wait_list.flink_ptr to a magic value. When set,
  // wait_list.blink_ptr will hold a handle to our object.
  if (!already_locked) {
    global_critical_region::mutex().lock();
  }

  XObject* result = nullptr;

  auto header = reinterpret_cast<X_DISPATCH_HEADER*>(native_ptr);
  X_OBJECT_TYPES type = as_type;

  if (as_type == X_OBJECT_TYPES::UndefinedObject) {
    type = header->type;
  }

  if (header->wait_list.flink_ptr == kXObjSignature) {
    // Already initialized.
    // TODO: assert if the type of the object != as_type
    uint32_t handle = header->wait_list.blink_ptr;
    result = kernel_state->object_table()
                 ->LookupObject<XObject>(handle, true)
                 .release();
    if (result && IsTimerType(type) &&
        result->type() != XObject::Type::Timer) {
      // 这块地址以前挂过别种对象，guest 现在把 KTIMER 放在了这儿：那个不能
      // 用，下面按定时器新建一个。
      result->Release();
      result = nullptr;
    } else if (result) {
      // The only place the guest hands us a raw dispatch header, so the only
      // place a direct write to it can be picked up.
      result->SyncFromGuest();
    }
  }
  if (!result) {
    // First use, create new.
    // https://www.nirsoft.net/kernel_struct/vista/KOBJECTS.html
    switch (type) {
      case X_OBJECT_TYPES::EventNotificationObject:
      case X_OBJECT_TYPES::EventSynchronizationObject: {
        auto ev = new XEvent(kernel_state);
        ev->InitializeNative(native_ptr, header);
        result = ev;
      } break;
      case X_OBJECT_TYPES::MutantObject: {
        auto mutant = new XMutant(kernel_state);
        mutant->InitializeNative(native_ptr, header);
        result = mutant;
      } break;
      case X_OBJECT_TYPES::SemaphoreObject: {
        auto sem = new XSemaphore(kernel_state);
        auto success = sem->InitializeNative(native_ptr, header);
        // Can't report failure to the guest at late initialization:
        assert_true(success);
        result = sem;
      } break;
      case X_OBJECT_TYPES::TimerNotificationObject:
      case X_OBJECT_TYPES::TimerSynchronizationObject: {
        // guest 自己的 KTIMER（KeSetTimer / KeWaitForSingleObject 按指针用它）。
        auto timer = new XTimer(kernel_state);
        timer->InitializeNative(native_ptr, header);
        result = timer;
      } break;
      case X_OBJECT_TYPES::ProcessObject:
      case X_OBJECT_TYPES::QueueObject:
      case X_OBJECT_TYPES::ThreadObject:
      case X_OBJECT_TYPES::Spare1Object:
      case X_OBJECT_TYPES::ApcObject:
      case X_OBJECT_TYPES::DpcObject:
      case X_OBJECT_TYPES::DeviceQueueObject:
      case X_OBJECT_TYPES::EventPairObject:
      case X_OBJECT_TYPES::InterruptObject:
      case X_OBJECT_TYPES::ProfileObject:
      default:
        assert_always();
        result = nullptr;
    }
    // Stash pointer in struct.
    // FIXME: This assumes the object contains a dispatch header (some don't!)
    if (result) {
      StashHandle(header, result->handle());
    }
  }

  if (!already_locked) {
    global_critical_region::mutex().unlock();
  }
  return object_ref<XObject>(result);
}

}  // namespace kernel
}  // namespace xe
