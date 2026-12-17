/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xtimer.h"

#include "xenia/base/byte_stream.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xscheduler.h"
#include "xenia/kernel/xthread.h"

namespace xe {
namespace kernel {

XTimer::XTimer(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {}

XTimer::~XTimer() = default;

void XTimer::Initialize(uint32_t timer_type) {
  assert_false(timer_);
  timer_type_ = timer_type;
  switch (timer_type) {
    case 0:  // NotificationTimer
      timer_ = xe::threading::Timer::CreateManualResetTimer();
      break;
    case 1:  // SynchronizationTimer
      timer_ = xe::threading::Timer::CreateSynchronizationTimer();
      break;
    default:
      assert_always();
      break;
  }
  assert_not_null(timer_);
}

// Arming core shared by SetTimer and savestate Restore; caller
// holds timer_lock_ and has already set callback_thread_.
bool XTimer::ArmLocked(int64_t due_time, uint32_t period_ms) {
  using xe::chrono::WinSystemClock;
  using xe::chrono::XSystemClock;

  period_ms = Clock::ScaleGuestDurationMillis(period_ms);
  // GetSystemTimeAsFileTime 读到的系统时间只在宿主定时器节拍上前进，
  // 拿它当“现在”会让定时器早这么久触发。
  const auto now_tp =
      WinSystemClock::from_file_time(Clock::QueryHostSystemTimePrecise());
  int64_t wait_ns;
  WinSystemClock::time_point due_tp;
  if (due_time < 0) {
    // Any timer implementation uses absolute times eventually, convert as early
    // as possible for increased accuracy
    auto after = xe::chrono::hundrednanoseconds(-due_time);
    due_tp = now_tp + after;
    wait_ns = int64_t(-due_time) * 100;
  } else {
    due_tp = date::clock_cast<WinSystemClock>(
        XSystemClock::from_file_time(due_time));
    wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(due_tp -
                                                                   now_tp)
                  .count();
  }
  if (wait_ns > 0) {
    // 内核在时钟中断里让定时器到期：定时器在到期时间之后（含）的第一个
    // 拍末结束（真机上 10ms 定时器的 APC 在设定后 10.96ms 跑了，11 拍）。
    const uint64_t now_ns = xe::threading::SteadyNowNs();
    const uint64_t fire_ns =
        Scheduler::TickEndAfterNs(now_ns + uint64_t(wait_ns));
    due_tp = now_tp + std::chrono::duration_cast<WinSystemClock::duration>(
                         std::chrono::nanoseconds(int64_t(fire_ns - now_ns)));
  }

  // This callback will only be issued when the timer is fired.
  // Capture values by value to avoid racing with a future SetTimer() call.
  std::function<void()> callback = nullptr;
  if (callback_routine_) {
    auto cb_thread = callback_thread_;
    auto cb_routine = callback_routine_;
    auto cb_routine_arg = callback_routine_arg_;
    auto cb_mode = callback_mode_;
    callback = [cb_thread, cb_routine, cb_routine_arg, cb_mode]() {
      // Queue APC to call back routine with (arg, low, high).
      // It'll be executed on the thread that requested the timer.
      uint64_t time = xe::Clock::QueryGuestSystemTime();
      uint32_t time_low = static_cast<uint32_t>(time);
      uint32_t time_high = static_cast<uint32_t>(time >> 32);
      XELOGI(
          "XTimer enqueuing timer callback to {:08X}({:08X}, {:08X}, {:08X})",
          cb_routine, cb_routine_arg, time_low, time_high);
      cb_thread->EnqueueApc(cb_routine, cb_routine_arg, time_low, time_high,
                           cb_mode, false);
    };
  }

  if (!period_ms) {
    return timer_->SetOnceAt(due_tp, std::move(callback));
  }
  return timer_->SetRepeatingAt(due_tp, std::chrono::milliseconds(period_ms),
                                std::move(callback));
}

X_STATUS XTimer::SetTimer(int64_t due_time, uint32_t period_ms,
                          uint32_t routine, uint32_t routine_arg, bool resume,
                          uint32_t apc_mode) {
  std::lock_guard<std::mutex> lock(timer_lock_);

  // savestate: remember the guest-visible arming parameters.
  armed_ = true;
  armed_due_time_ = due_time;
  armed_period_ms_ = period_ms;

  // Stash routine for callback.
  callback_thread_ = XThread::GetCurrentThread();
  callback_routine_ = routine;
  callback_routine_arg_ = routine_arg;
  callback_mode_ = apc_mode;

  const bool result = ArmLocked(due_time, period_ms);

  if (resume) {
    XThread::SetLastError(X_ERROR_NOT_SUPPORTED);
    return X_STATUS_TIMER_RESUME_IGNORED;
  }

  return result ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

X_STATUS XTimer::Cancel() {
  std::lock_guard<std::mutex> lock(timer_lock_);
  armed_ = false;
  return timer_->Cancel() ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
}

// Savestate: persist the timer setup; on restore the timer is
// re-armed with the original guest parameters (a relative due time restarts
// its delay - acceptable for gameplay loops, which are overwhelmingly
// periodic).
bool XTimer::Save(ByteStream* stream) {
  XELOGD("XTimer {:08X} (type {}, armed {})", handle(), timer_type_, armed_);
  SaveObject(stream);

  stream->Write(timer_type_);
  stream->Write(armed_);
  stream->Write(armed_due_time_);
  stream->Write(armed_period_ms_);
  stream->Write(callback_routine_);
  stream->Write(callback_routine_arg_);
  // Handle of the thread that armed the timer (for APC delivery on restore).
  stream->Write(callback_thread_ ? callback_thread_->handle() : uint32_t(0));
  return true;
}

object_ref<XTimer> XTimer::Restore(KernelState* kernel_state,
                                   ByteStream* stream) {
  auto timer = new XTimer(nullptr);
  timer->kernel_state_ = kernel_state;

  timer->RestoreObject(stream);
  timer->timer_type_ = stream->Read<uint32_t>();
  const bool armed = stream->Read<bool>();
  timer->armed_due_time_ = stream->Read<int64_t>();
  timer->armed_period_ms_ = stream->Read<uint32_t>();
  timer->callback_routine_ = stream->Read<uint32_t>();
  timer->callback_routine_arg_ = stream->Read<uint32_t>();
  const uint32_t callback_thread_handle = stream->Read<uint32_t>();

  timer->Initialize(timer->timer_type_);
  if (!timer->timer_) {
    XELOGE("XTimer::Restore: Initialize failed for type {}",
           timer->timer_type_);
    return nullptr;
  }
  if (armed) {
    // Resolve the callback thread (a restored XThread) so timer APCs are
    // enqueued on the right thread again.
    if (callback_thread_handle) {
      timer->callback_thread_ = kernel_state->object_table()
                                    ->LookupObject<XThread>(
                                        callback_thread_handle, true)
                                    .get();
    }
    // Restore marks the timer armed without re-arming here: SetTimer would
    // capture GetCurrentThread() (the restore thread). Re-arm via the
    // remembered fields directly.
    std::lock_guard<std::mutex> lock(timer->timer_lock_);
    timer->armed_ = true;
    timer->ArmLocked(timer->armed_due_time_, timer->armed_period_ms_);
  }
  XELOGD("XTimer restored {:08X} (armed={})", timer->handle(), armed);
  return object_ref<XTimer>(timer);
}

}  // namespace kernel
}  // namespace xe
