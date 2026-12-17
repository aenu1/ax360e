/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XTIMER_H_
#define XENIA_KERNEL_XTIMER_H_

#include <mutex>

#include "xenia/base/threading.h"
#include "xenia/kernel/xobject.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

class XThread;

class XTimer : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Timer;

  explicit XTimer(KernelState* kernel_state);
  ~XTimer() override;

  void Initialize(uint32_t timer_type);

  X_STATUS SetTimer(int64_t due_time, uint32_t period_ms, uint32_t routine,
                    uint32_t routine_arg, bool resume,
                    uint32_t apc_mode = 1);
  X_STATUS Cancel();

  // savestate support: without it timers are skipped on save and
  // guest code keeps dangling handles after a restore.
  bool Save(ByteStream* stream) override;
  static object_ref<XTimer> Restore(KernelState* kernel_state,
                                    ByteStream* stream);

 protected:
  xe::threading::WaitHandle* GetWaitHandle() override { return timer_.get(); }

 private:
  std::unique_ptr<xe::threading::Timer> timer_;
  std::mutex timer_lock_;

  XThread* callback_thread_ = nullptr;
  uint32_t callback_routine_ = 0;
  uint32_t callback_routine_arg_ = 0;
  // 回调进哪条 APC 链：0 内核，1 用户。
  uint32_t callback_mode_ = 1;

  // Arming core shared by SetTimer and Restore; caller holds
  // timer_lock_ and has set callback_thread_.
  bool ArmLocked(int64_t due_time, uint32_t period_ms);

  // Savestate: remember the setup so the timer can be re-armed on
  // restore.
  uint32_t timer_type_ = 0;
  bool armed_ = false;
  int64_t armed_due_time_ = 0;
  uint32_t armed_period_ms_ = 0;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XTIMER_H_
