/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XSCHEDULER_H_
#define XENIA_KERNEL_XSCHEDULER_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "xenia/base/clock.h"
#include "xenia/cpu/backend/backend.h"

namespace xe {
namespace kernel {

class KernelState;
class XObject;
class XThread;

// 存档冻结（或建立在它上面的暂停）进行期间为真。
bool SavestateFreezeActive(KernelState* kernel_state);

// sched_trace 开着：内核导出里与线程调度有关的调用也写日志。
bool SchedulerTraceEnabled();

// guest 调度器的锁。它只会被持有几微秒（等 CPU 的线程会放开它），
// 所以等待者自旋而不是睡进宿主内核。与 std::mutex 不同，占有者在
// 拆冻结世界时被杀掉的话，这把锁可以被放弃。
class SchedMutex {
 public:
  bool try_lock() { return !locked_.exchange(1, std::memory_order_acquire); }
  // 先短暂自旋，然后退让，免得被调出去的、宿主优先级更低的占有者
  // 被等待者饿死。
  void lock();
  void unlock() { locked_.store(0, std::memory_order_release); }
  // 替一个再也不会运行的占有者释放锁。
  void abandon() { locked_.store(0, std::memory_order_release); }

 private:
  std::atomic<uint32_t> locked_{0};
};

// 等自己 guest CPU 的线程停靠在哪里。决定 savestate 冻结怎样处理它。
enum class SchedWaitKind : uint8_t {
  // 在它阻塞的那个内核导出里（它的等待或睡眠刚返回）：冻结像对待任何
  // 在宿主代码里的线程一样挂起它。
  kKernel = 0,
  // 在 guest 安全点上（guest 函数入口或导出调用入口）：冻结把它当作
  // 停靠的线程接走。
  kSafePoint,
  // 导出调用返回 guest 代码的地方。不是存档能描述的点，所以冻结开始时
  // 它回到 guest 代码。
  kExportExit,
};

// 一个 guest 线程的调度器视图。照 Xbox 360 内核的做法建模（用
// thr_probe xex 在真机上实测）：每个硬件线程同一时刻只跑一个线程，
// 优先级最高的就绪线程先上，同优先级在 20ms 的时间片末尾轮转，
// 和正在跑的线程同优先级被唤醒的线程等那一片结束。
//
// 这里的所有内容都由 Scheduler::mutex_ 保护。
struct XThreadSchedState {
  enum State : uint8_t {
    kNone = 0,   // 没在跑 guest 代码（没启动 / 已退出）
    kRunning,  // 占有它的 guest CPU
    kReady,  // 在它的 guest CPU 上排队
    kDetached,  // 在跑 guest 代码，但不占有 CPU
    kBlocked,  // 在内核等待里，或被挂起
  };

  State state = kNone;
  uint8_t cpu = 0;

  // 实时区间（优先级 >= 18）：完全不记 quantum。
  bool rt = false;
  int32_t quantum = 60;
  // 线程在 DISPATCH_LEVEL 或之上时 quantum 用完了；回落 / 交接推迟到
  // IRQL 降下来。
  bool quantum_end = false;

  // 置在 CPU 占有者上：有就绪线程该换下它。占有者在下一个 guest 安全
  // 点报到；|yield_req_ms| 是第一次被要求的时间。
  bool yield_wanted = false;
  bool yield_for_slice = false;
  uint64_t yield_req_ms = 0;
  // 占有者正要离开它所在的导出，出去时必须把 CPU 交给最该跑的就绪
  // 线程（降了 IRQL、NtYieldExecution）。
  bool yield_for_exit = false;
  // 这次让出是主动交接给了优先级更低的线程（真机实测，只有 NtYieldExecution
  // 和零超时延迟会这样，降 IRQL 只交给同优先级或更高的）。默认关着，
  // 见 sched_yield_to_lower。
  bool yield_grant = false;
  // 这个线程唤醒了某个将以更高优先级运行的东西：它在调用返回 guest
  // 代码的地方交出自己的 CPU。
  bool step_aside = false;
  // 占有者没及时响应让出请求（卡在宿主调用里，或在没有安全点的循环里）。
  // 等待的线程随后和它并排跑，同调度器出现之前一样。
  bool unresponsive = false;

  // 停靠在 Scheduler::WaitForTurn 里。
  bool waiting = false;
  SchedWaitKind wait_kind = SchedWaitKind::kKernel;
  // 冻结开始了：停靠在 kExportExit 的线程放弃等待，回到 guest 代码。
  bool abort_wait = false;
  // 宿主线程被调度器挂在 JIT 代码中途。
  bool async_held = false;
  // 线程在内核等待里阻塞所针对的对象（不知道时为空）。
  XObject* wait_object = nullptr;

  // 同优先级就绪线程之间的 FIFO 次序。
  uint64_t seq = 0;
  // 这一次连续就绪的起点（宿主毫秒），用来判断它是不是被挡在自己的 CPU 外
  // 太久了。0 = 没在排队。
  uint64_t ready_since_ms = 0;
  // 正处在一段防饿死加成里：它被提到动态区间顶端，照常每跑完一片降一级，
  // 降回 |starve_unboosted| 时这段加成结束。期间要是又被挡住、重新就绪满
  // 阈值，会再提到顶端，回落目标不变。
  bool starve_boosted = false;
  int32_t starve_unboosted = 0;
  // 线程占有它的 CPU 以来的宿主时间（ns），以及最后一次计到的那一拍。
  // 等 CPU 期间落下的拍从不计费。
  uint64_t account_ns = 0;
  uint64_t charged_tick = 0;

  // 进程默认线程优先级（新线程的基优先级）。
  int32_t process_base = 13;
  // KTHREAD 的 saturation_increment：基优先级的增量超过了动态区间的顶端
  // （真机实测增量 >= 16），之后 KeQueryBasePriorityThread 报 16。
  uint8_t saturation = 0;
  // guest 的挂起计数靠挂起宿主线程来实现。
  bool host_suspended = false;
  // 被调度器停靠时遭挂起：恢复时把它放回就绪链表，而不是让它接着跑。
  bool requeue_on_resume = false;
  // 执行中遭挂起：恢复时让它接着跑（不占有 CPU），到下一个安全点再
  // 给自己排队。
  bool resume_detached = false;
  // 挂起创建的线程在开始跑之前就被恢复了：真机上这次恢复同样算一次唤醒，
  // 它第一次跑 quantum 是 60 − 10（不是挂起创建的是 60）。
  bool resumed_before_start = false;
  // 持有锁的宿主代码在跑 guest 代码时 >0。
  uint32_t no_preempt = 0;
};

// guest 线程用的、按 guest CPU 划分的调度器。所有入口都忽略不是 guest
// 线程的线程（宿主工作线程从不被调度）。
class Scheduler {
 public:
  static constexpr int kCpuCount = 6;
  static constexpr int32_t kBaseQuantum = 60;
  static constexpr int32_t kQuantumPerTick = 3;
  static constexpr int32_t kWakeQuantumDecrement = 10;
  static constexpr int kRealtimePriority = 18;
  static constexpr int kMinBasePriority = 10;
  // KeSetBasePriorityThread 的增量到了这个数，基优先级停在动态区间顶端，
  // 线程被标成"饱和"（真机实测）。
  static constexpr int32_t kSaturatedIncrement = 16;
  static constexpr int64_t kClockTickNs =
      int64_t(xe::Clock::kGuestClockTickNs);

  // 宿主时间 |t_ns|（steady clock 的纳秒数）时已经过去了多少个时钟拍，
  // 从模拟器启动算起。
  static uint64_t TickIndexOf(uint64_t t_ns);
  // |ticks| 拍时钟拍的 guest 睡眠或等待超时结束的宿主时间：正在走的
  // 这一拍算第一拍。
  static uint64_t TickDeadlineNs(uint32_t ticks);
  // 包含 |t_ns| 的那一拍结束的宿主时间：定时器在那儿到期。
  static uint64_t TickEndAfterNs(uint64_t t_ns);

  explicit Scheduler(KernelState* kernel_state);
  ~Scheduler();

  static Scheduler* current() { return current_; }

  bool enabled() const { return enabled_; }

  void Register(XThread* thread);
  void Unregister(XThread* thread);

  // 由 JIT 在 guest 线程上调用。|reason| 是 GuestSchedReason（内核下面的
  // 后端层不认识那个枚举）。
  static void GuestHook(void* guest_context, uint32_t reason);

  // 线程即将第一次执行 guest 代码（新建，或从存档恢复）。
  void ThreadAttached(XThread* thread);
  // 线程即将在 |object| 上阻塞进内核等待（没有单一对象时为空）：
  // 它交出自己的 CPU。
  void ThreadBlocked(XThread* thread, XObject* object = nullptr);
  // 调用线程的等待或睡眠返回了：它重新可运行。|increment| 是满足等待
  // 的对象的优先级增量（超时为 0）。
  void ThreadReady(XThread* thread, int32_t increment);
  // 调用线程正以 |increment| 给 |object| 置信号：等在它上面、醒来后
  // 优先级更高的线程在调用一返回 guest 代码时就先拿走调用者的 CPU。
  void ThreadWaking(XThread* thread, XObject* object, int32_t increment);
  void ThreadExit(XThread* thread);
  // 从存档停靠中恢复（由线程自己在它停靠的安全点上调用）：重新拿回
  // 它的 CPU，不做唤醒记账。
  void ThreadThawed(XThread* thread);

  // 线程自己在一个 guest 安全点上调用，那里的 JIT 检查发现它的调度器
  // 旗标置位。|kind| 是位置：1 = 导出调用入口，2 = guest 函数入口，
  // 3 = 导出调用返回。
  void CheckPoint(XThread* thread, int kind);
  // 主动交接（NtYieldExecution、零超时延迟）：线程在调用返回 guest 代码
  // 的地方把 CPU 交给最该跑的就绪线程。
  void ThreadYield(XThread* thread);
  // IRQL 降到了 DISPATCH_LEVEL 之下：同优先级或更高优先级的就绪线程
  // 在调用返回 guest 代码的地方拿走 CPU。
  void IrqlLowered(XThread* thread);

  int32_t SetPriority(XThread* thread, int32_t new_priority);
  // KeSetBasePriorityThread：base = 进程 base + increment，夹在 [下限,
  // max_dynamic_priority] 里；增量 >= 16 的是"饱和"。返回之前的 increment
  // （也就是 KeQueryBasePriorityThread 会报的那个）。
  int32_t SetBasePriority(XThread* thread, int32_t increment);
  int32_t QueryBasePriority(XThread* thread) const;

 private:
  // 线程的动态优先级上限（真机上是 KTHREAD 的 max_dynamic_priority）。那个
  // 字段没填（0）或者比下限还小的，当成不设限：动态区间的顶端。
  static int32_t DynamicCap(XThread* thread);
  // KeQueryBasePriorityThread 的算法，持有调度器锁时用。
  int32_t BaseIncrementLocked(XThread* thread) const;

 public:

  // 线程的 guest CPU 变了（亲和性）。
  void SetCpu(XThread* thread, uint8_t cpu);

  // NtSuspendThread / KeSuspendThread。调度器处理了、调用者不得再挂起
  // 宿主线程时返回 true。
  bool GuestSuspend(XThread* thread);
  // NtResumeThread / KeResumeThread，在 guest 挂起计数减过之后。
  void GuestResumed(XThread* thread);

  // 1ms 时钟拍。
  void Tick();
  void DumpLocked(const char* what);
  // 故障诊断（不需要开 sched_trace）：把每个 guest 线程在调度器里的样子
  // 写进日志——它在等什么、谁占着它的 CPU。只在出错路径上调用。
  void DumpForDiagnostics(const char* what);
  // 诊断（sched_dump_interval_ms）：每个 guest 线程此刻的调度器状态、等
  // 的内核对象、guest 调用栈、正在执行的 guest 指令。
  void DumpThreads();

 private:
  void TickThread();
  // 诊断转储线程（sched_dump_interval_ms），不依赖调度器是否开着。
  void DumpThread();
  bool EnsureStartedLocked();
  // 用于移除线程的锁。正在拆冻结世界（为读档终止了 title）时，这把锁
  // 可能被永远持有。
  std::unique_lock<SchedMutex> AcquireForTeardown();
  void BeginTeardown();

  int IndexOfBestReady(uint8_t cpu) const;
  XThread* BestReady(uint8_t cpu) const;
  XThread* BestDetached(uint8_t cpu) const;
  void DropReady(XThread* thread);
  void PushReadyLocked(XThread* thread);
  void Wake(XThread* thread);
  void SetOwnerLocked(uint8_t cpu, XThread* thread);
  void FillCpu(uint8_t cpu);
  // 线程现在在运行（占有 CPU 或不占有 CPU 地在跑）返回 true；被排队
  // 返回 false。既不在安全点、也不在内核导出里的线程没有可以等待的
  // 安全点。
  bool RunOrDetachLocked(XThread* thread, bool at_safe_point);
  void RequestYieldLocked(XThread* thread, bool for_slice);
  void FinishQuantumLocked(XThread* thread);
  // 按线程拿到 CPU 或上次记账以来落下的时钟拍计费。降了一级优先级
  // 返回 true：调用者随后在放锁之后更新宿主优先级。
  bool ChargeLocked(XThread* thread, uint64_t now_ns);
  // 给一个正在运行的线程来一次时钟中断。
  void ClockTickLocked(XThread* thread);
  // 线程停止运行（阻塞、被排队、被挂起或退出）：计到此刻，收掉一片
  // 用完的 quantum。
  bool StopRunningLocked(XThread* thread);
  void ApplyWakeLocked(XThread* thread, int32_t increment);
  // 给就绪太久、一直拿不到 CPU 的线程一次防饿死加成。
  void StarvationScanLocked(uint64_t now_ms);
  void RemoveLocked(XThread* thread);
  void ApplyPriorityLocked(XThread* thread, int32_t priority, bool set_base);
  void RefreshReadyLocked(uint8_t cpu);
  void MirrorLocked(XThread* thread);
  // |lock| 必须持有 mutex_；返回时锁已释放。
  void WaitForTurn(std::unique_lock<SchedMutex>& lock, XThread* thread,
                   SchedWaitKind kind);
  bool MayLeaveSafePoint(std::unique_lock<SchedMutex>& lock, XThread* thread);

  void OnFreezeBeginLocked();
  void OnFreezeEndLocked();
  bool AsyncPreemptLocked(XThread* owner);
  void DetachReadyLocked(XThread* ready, XThread* owner);
  // 占有者被要求交出 CPU，却在宽限期内没走到安全点。
  void PreemptTickLocked(XThread* owner, uint64_t now_ms);

  KernelState* kernel_state_ = nullptr;
  bool enabled_ = false;

  static Scheduler* current_;

  SchedMutex mutex_;
  std::condition_variable_any cv_;
  std::vector<XThread*> threads_;
  std::vector<XThread*> ready_;
  XThread* cpu_owner_[kCpuCount] = {};
  uint64_t next_seq_ = 0;
  bool freeze_flag_ = false;

  // 由拍线程写，由拆冻结世界的线程读。
  std::atomic<bool> frozen_{false};
  std::atomic<bool> teardown_{false};
  std::atomic<bool> tick_busy_{false};

  std::thread tick_thread_;
  bool tick_started_ = false;
  std::atomic<bool> stop_{false};
  std::thread dump_thread_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XSCHEDULER_H_
