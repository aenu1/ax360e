/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XTIMER_H_
#define XENIA_KERNEL_XTIMER_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "xenia/base/threading.h"
#include "xenia/kernel/xobject.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

class KernelState;
class XThread;
class XTimer;

// 定时器和带超时的等待到期的地方。到期时间都按 guest 中断时间（100ns）计，由
// 一条宿主线程在时钟拍的开头检查；实现在 xtimer.cc。
//
// 真机的规则（tmr_probe 的真机日志实测）：
//  - 到期时间 = 调用时的中断时间 + 相对时间，尾数保留（中断时间本身是整拍，所以
//    整拍数的相对时间落在拍边界上，1.5 拍这样的落在两拍之间）；
//  - 每一拍只检查一件事：表里有没有到期时间严格早于这一拍的。有才扫描整张
//    表，把到期时间不晚于这一拍的全部到期；没有就什么都不做。
//  - 所以落在两拍之间的到期时间在它之后的第一拍到期（不足一拍的就是下一
//    拍）；正好落在某一拍开头上的，平时要等到再下一拍（相对 1ms 的定时器在
//    第 2 拍到期、睡眠 1ms 睡 2 拍），同一拍里另有严格早到的才被"带到"这一拍。
class TimerQueue {
 public:
  // 排到这个到期时间上的定时器不会被处理（撤掉它的安排）。
  static constexpr uint64_t kUnscheduled = ~0ull;

  virtual ~TimerQueue() = default;

  // 把 |timer| 的到期排在中断时间 |due_time|，换掉它原来的安排；kUnscheduled
  // 是撤掉。已经过去的到期时间由 XTimer 当场处理，不经过这里。排着的定时器
  // 由队列持有一份引用，句柄关掉了它也活到下一次到期（同真机）。
  virtual void Schedule(XTimer* timer, uint64_t due_time) = 0;
  virtual void Remove(XTimer* timer) = 0;
  // 标题要拆了：忘掉所有定时器，线程退出。
  virtual void Stop() = 0;

  // 带超时的等待把自己排进同一张表（见 TickWait）。
  virtual uint64_t ArmWait(uint64_t due_time) = 0;
  virtual void DisarmWait(uint64_t id) = 0;
  // 到期时间正好是 |due_time|（某一拍的开头）的等待会不会在那一拍就被带走。
  virtual bool WaitWouldBePulledIn(uint64_t due_time) = 0;

  // 这个模拟器的那一条，第一次用到时建。
  static std::shared_ptr<TimerQueue> Get(KernelState* kernel_state);
};

// 一次带超时的等待（延迟、等对象）：醒来落在哪一拍的末尾、对应的宿主时刻，并把
// 到期时间排进定时器队列——它到期的下一拍要触发定时器扫描，同一拍里严格早到的
// 到期也会把它带到那一拍的开头。
class TickWait {
 public:
  // |ticks| 是要等的拍数，正在走的这一拍算第一拍（超时 N 拍是 N+1）。
  TickWait(KernelState* kernel_state, uint32_t ticks);
  ~TickWait();

  TickWait(const TickWait&) = delete;
  TickWait& operator=(const TickWait&) = delete;

  uint64_t deadline_ns() const { return deadline_ns_; }

 private:
  std::shared_ptr<TimerQueue> queue_;
  uint64_t id_ = 0;
  uint64_t deadline_ns_ = 0;
};

// NtCreateTimer / NtSetTimerEx / NtCancelTimer 的定时器对象；也是 guest 自己
// 的 KTIMER（KeSetTimer / KeSetTimerEx / KeCancelTimer、按指针等它）在 xenia
// 这一侧的那一半。
//
// 到期规则见 TimerQueue。另外几条也是照真机（tmr_probe xex 实测）：
//  - 相对到期时间从调用时的中断时间算起；相对 INT64_MIN 永不到期；已经过去的
//    到期时间（相对 0、过去的绝对时间）当场到期；
//  - 周期定时器每次从到期的那一拍起再排一个周期（16ms 的平时每 17 拍）；
//  - 定时器的 APC 同一时刻只排着一个，上一个没跑完之前到期不再排；取消或重新
//    设定会把还排着没跑的那个撤掉，它不会再来；
//  - 句柄关掉时还设定着的定时器再到期一次（排它的 APC），然后随对象一起消失。
//
// Ke 定时器（KTIMER + KDPC）的到期规则相同，另有：
//  - 到期时间已经过去的由调用线程当场跑 DPC，在 KeSetTimer(Ex) 返回之前（irql 2）；
//  - 推迟的 DPC 在别的线程上下文里跑，排给 CPU 0；同一个 KDPC 只排着一个，
//    它还排着的时候再到期不再排；那个 CPU 上有线程在 DISPATCH_LEVEL 时它等着；
//  - KeSetTimer(Ex) 返回调用之前定时器在不在表里，KeCancelTimer 返回原先在不在
//    表里；取消不清信号。
class XTimer : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Timer;

  explicit XTimer(KernelState* kernel_state);
  ~XTimer() override;

  void Initialize(uint32_t timer_type);
  // guest 自己内存里的 KTIMER：对象的状态就在那块内存里，这里只管宿主事件
  // 和到期安排。|header->type| 说的是通知型还是同步型。
  void InitializeNative(void* native_ptr, const X_DISPATCH_HEADER* header);
  bool is_ke_timer() const { return ke_timer_; }
  // guest 重新初始化了这个 KTIMER（KeInitializeTimerEx）：原先的安排撤掉、信号
  // 清零，之后它还是这个定时器。
  void Reinitialize();

  // |previous_state_ptr| 非空时往那儿写一个字节：调用之前定时器是否置着
  // 信号（真机如此；参数名原来叫 unk_zero）。
  X_STATUS SetTimer(int64_t due_time, uint32_t period_ms, uint32_t routine,
                    uint32_t routine_arg, bool resume, uint32_t apc_mode = 1,
                    uint32_t previous_state_ptr = 0);
  // |current_state_ptr| 非空时往那儿写一个字节：取消时定时器是否置着信号。
  X_STATUS Cancel(uint32_t current_state_ptr = 0);

  // KeSetTimer / KeSetTimerEx：|dpc_ptr| 是到期时排的 KDPC（0 = 没有）。返回
  // 调用之前定时器在不在表里。
  bool KeSetTimer(int64_t due_time, uint32_t period_ms, uint32_t dpc_ptr);
  // KeCancelTimer：从表里摘掉，不清信号。返回原先在不在表里。
  bool KeCancelTimer();

  // 到期的那一下，TimerQueue 在拍开头调用，|interrupt_time| 是那一拍开头的
  // 中断时间：置信号、排 APC 或 DPC、周期定时器排下一次。|in_call|：到期时间
  // 已经过去，是设定定时器的线程自己调的——Ke 定时器的 DPC 当场跑。
  void Expire(uint64_t interrupt_time, bool in_call = false);

  // savestate support: without it timers are skipped on save and
  // guest code keeps dangling handles after a restore.
  bool Save(ByteStream* stream) override;
  static object_ref<XTimer> Restore(KernelState* kernel_state,
                                    ByteStream* stream);

 protected:
  xe::threading::WaitHandle* GetWaitHandle() override { return event_.get(); }
  void WaitCallback() override;
  void SyncFromGuest() override;
  void LastHandleClosed() override;

 private:
  // 排这个定时器的 APC 用：APC 跑完时回到定时器（见 ApcDone）。定时器析构后
  // 回调拿着的是空的弱引用，什么也不做。
  struct ApcSlot {
    XTimer* timer;
  };

  // 通知定时器用手动复位事件，同步定时器用自动复位事件。
  void CreateEventForType();

  // 算出到期的中断时间并排队。调用者持有 timer_lock_ 并已经设好 APC 的各个
  // 字段。到期时间已经过去时返回 true，由调用者放开锁之后当场 Expire。
  bool Arm(int64_t due_time, uint32_t period_ms, uint64_t now_time);
  void ApcDone(uint32_t id);
  // 把还排着的那个 APC 从线程的链上摘掉。调用者不能持有 timer_lock_（摘的时候
  // 收尾回调要回来拿这把锁）。
  static void ForgetQueuedApc(KernelState* kernel_state, uint32_t thread_handle,
                              uint32_t apc_ptr);

  std::unique_ptr<xe::threading::Event> event_;
  std::shared_ptr<TimerQueue> queue_;
  std::shared_ptr<ApcSlot> apc_slot_;
  std::mutex timer_lock_;

  // guest 自己的 KTIMER（Ke* 那一套），不是 NtCreateTimer 建的。
  bool ke_timer_ = false;

  // 最后一个句柄关掉了：下一次到期之后就不再排（NtClose 关掉还设定着的定时器）。
  std::atomic<bool> closed_{false};

  // APC 排给设定时器的那个线程。按句柄存：线程先于定时器退了，这里不会留下
  // 悬空指针。
  uint32_t callback_thread_handle_ = 0;
  uint32_t callback_routine_ = 0;
  uint32_t callback_routine_arg_ = 0;
  // 回调进哪条 APC 链：0 内核，1 用户。
  uint32_t callback_mode_ = 1;
  // Ke 定时器到期时排的 KDPC（0 = 没有）。
  uint32_t dpc_ptr_ = 0;

  // 以下由 timer_lock_ 保护。
  uint64_t due_time_ = TimerQueue::kUnscheduled;  // 下一次到期的中断时间
  uint32_t period_ms_ = 0;                        // 周期定时器的周期，0 = 一次性
  bool signaled_ = false;                         // 对象的信号状态
  uint32_t apc_ptr_ = 0;  // 排给线程的那个 XAPC，0 = 没有排着的
  bool apc_queuing_ = false;  // 正在往外排一个，还没排完
  uint32_t apc_id_ = 0;   // 最近一次排出去的 APC 的编号（收尾回调认它）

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
