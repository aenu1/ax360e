/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "xenia/kernel/xtimer.h"

#include "xenia/base/byte_stream.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/object_table.h"
#include "xenia/kernel/xscheduler.h"
#include "xenia/kernel/xthread.h"

namespace xe {
namespace kernel {

namespace {

constexpr uint64_t kTick = 10000;  // 一拍的中断时间长度（100ns）

// 存档里 Ke 定时器的记号（写在"排 APC 的线程句柄"那一栏）：句柄不会是这个值。
constexpr uint32_t kKeTimerTag = 0xFFFFFFFFu;

// 一次最多睡这么远（拍）。更远的到期时间（几百年后的那种）先睡一段，
// 醒来再重算。
constexpr uint64_t kMaxSleepTicks = 3600ull * 1000;
// 时钟停着（暂停、存读档冻结）时隔多久看一眼。
constexpr auto kFrozenPoll = std::chrono::milliseconds(2);
// 到点前多久改成忙等。宿主的等待即使带“高分辨率”定时器，在 Windows 11 上
// 也要晚 0～0.6ms 才醒（wtimer_hires_latency.py 实测），所以最后这一段
// 自己盯着时钟转。
#if XE_PLATFORM_WIN32
constexpr int64_t kSpinTailNs = 700000;
#else
constexpr int64_t kSpinTailNs = 100000;
#endif

// 真机上定时器在时钟中断里到期：中断时间走到第 T 拍的那一刻，检查表里有没有
// 到期时间严格早于这一拍的，有才把不晚于这一拍的全都到期。这里让一条宿主线程
// 睡到那个时刻做同样的事。
class TimerQueueImpl final : public TimerQueue,
                             public std::enable_shared_from_this<TimerQueueImpl> {
 public:
  explicit TimerQueueImpl(KernelState* kernel_state)
      : kernel_state_(kernel_state),
        wake_(xe::threading::Event::CreateAutoResetEvent(false)) {}

  void Schedule(XTimer* timer, uint64_t due_time) override {
    object_ref<XTimer> dropped;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopped_) {
        return;
      }
      if (due_time == kUnscheduled) {
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
          if (it->timer.get() == timer) {
            // 引用拿到锁外去放：放掉最后一个引用会析构定时器，它的析构要回到这里来。
            dropped = std::move(it->timer);
            entries_.erase(it);
            break;
          }
        }
      } else {
        timer->Retain();
        bool found = false;
        for (auto& entry : entries_) {
          if (entry.timer.get() == timer) {
            entry.due_time = due_time;
            found = true;
          }
        }
        if (found) {
          // 表里那一份引用还在，这一份多了。
          timer->Release();
        } else {
          entries_.push_back(Entry{object_ref<XTimer>(timer), due_time});
        }
        if (!started_) {
          started_ = true;
          std::thread([self = shared_from_this()] { Main(self); }).detach();
        }
      }
    }
    wake_->Set();
  }

  void Remove(XTimer* timer) override {
    object_ref<XTimer> dropped;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->timer.get() == timer) {
          dropped = std::move(it->timer);
          entries_.erase(it);
          break;
        }
      }
    }
    wake_->Set();
  }

  void Stop() override {
    std::vector<Entry> entries;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopped_ = true;
      entries.swap(entries_);
      waits_.clear();
    }
    wake_->Set();
  }

  uint64_t ArmWait(uint64_t due_time) override {
    std::lock_guard<std::mutex> lock(mutex_);
    PurgeWaitsLocked(Clock::QueryGuestInterruptTickCount());
    waits_.push_back(
        WaitEntry{due_time, kAlive, ++next_wait_id_});
    return next_wait_id_;
  }

  void DisarmWait(uint64_t id) override {
    std::lock_guard<std::mutex> lock(mutex_);
    // 不马上删：它是在这一拍里结束的，这一拍的定时器扫描还要把它算成触发源。
    const uint64_t now_tick = Clock::QueryGuestInterruptTickCount();
    for (auto& wait : waits_) {
      if (wait.id == id) {
        wait.dead_tick = now_tick;
        break;
      }
    }
  }

  bool WaitWouldBePulledIn(uint64_t due_time) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (due_time < kTick) {
      return false;
    }
    const uint64_t earliest = due_time - kTick;
    for (const auto& entry : entries_) {
      if (entry.due_time >= earliest && entry.due_time < due_time) {
        return true;
      }
    }
    const uint64_t now_tick = Clock::QueryGuestInterruptTickCount();
    for (const auto& wait : waits_) {
      if (IsWaitAliveAt(wait, now_tick) && wait.due_time >= earliest &&
          wait.due_time < due_time) {
        return true;
      }
    }
    return false;
  }

 private:
  static constexpr uint64_t kAlive = ~0ull;

  struct Entry {
    object_ref<XTimer> timer;
    uint64_t due_time;
  };

  // 带超时的等待的到期时间。dead_tick 是它结束的那一拍，kAlive 是还等着。
  struct WaitEntry {
    uint64_t due_time;
    uint64_t dead_tick;
    uint64_t id;
  };

  static bool IsWaitAliveAt(const WaitEntry& wait, uint64_t tick) {
    return wait.dead_tick == kAlive || wait.dead_tick >= tick;
  }

  // 落在拍边界上的到期时间要到那一拍开头看一眼会不会被带到；落在两拍之间的
  // 只要它之后的第一拍。
  static uint64_t WakeTick(uint64_t due_time) {
    const uint64_t tick = due_time / kTick;
    return due_time % kTick ? tick + 1 : tick;
  }

  void PurgeWaitsLocked(uint64_t now_tick) {
    waits_.erase(std::remove_if(waits_.begin(), waits_.end(),
                                [now_tick](const WaitEntry& wait) {
                                  return wait.dead_tick != kAlive &&
                                         wait.dead_tick < now_tick;
                                }),
                 waits_.end());
  }

  // 这一拍里结束的等待里，有没有到期时间落在 [这一拍 − 10000, 这一拍) 里的：
  // 真机上它们还在表里，同样会触发这一拍的扫描。
  bool WaitTriggersScanLocked(uint64_t interrupt_time, uint64_t now_tick) const {
    if (interrupt_time < kTick) {
      return false;
    }
    const uint64_t earliest = interrupt_time - kTick;
    for (const auto& wait : waits_) {
      if (wait.due_time >= earliest && wait.due_time < interrupt_time &&
          IsWaitAliveAt(wait, now_tick)) {
        return true;
      }
    }
    return false;
  }

  static void Main(std::shared_ptr<TimerQueueImpl> self) {
    std::vector<Entry> due;
    // 可被打断地睡到 |target_tick| 那一拍的开头（最后 kSpinTailNs 自己盯着时钟转）。
    // 睡满返回 false；中途有定时器排进来、改了或者取消了返回 true。
    const auto sleep_to_tick = [&self](uint64_t target_tick) {
      const int64_t deadline_ns =
          int64_t(Clock::GuestInterruptTickTimeNs(target_tick));
      const int64_t target_ns = deadline_ns - kSpinTailNs;
      for (;;) {
        const int64_t now_ns = int64_t(xe::threading::SteadyNowNs());
        if (now_ns >= target_ns) {
          break;
        }
        if (xe::threading::WaitPrecise(self->wake_.get(), false,
                                       target_ns - now_ns) ==
            xe::threading::WaitResult::kSuccess) {
          return true;
        }
      }
      while (int64_t(xe::threading::SteadyNowNs()) < deadline_ns) {
        xe::threading::MaybeYield();
      }
      return false;
    };
    for (;;) {
      uint64_t now_tick = 0;
      uint64_t wake_tick = 0;
      bool idle = false;
      {
        std::lock_guard<std::mutex> lock(self->mutex_);
        if (self->stopped_) {
          return;
        }
        if (self->entries_.empty()) {
          // 队列上只剩这条线程自己那一份引用：不会再有定时器排进来了。
          idle = true;
          if (self.use_count() == 1) {
            return;
          }
        } else {
          now_tick = Clock::QueryGuestInterruptTickCount();
          wake_tick = kUnscheduled;
          for (const auto& entry : self->entries_) {
            wake_tick = std::min(wake_tick, WakeTick(entry.due_time));
          }
          self->PurgeWaitsLocked(now_tick);
        }
      }
      if (idle) {
        xe::threading::Wait(self->wake_.get(), false,
                            std::chrono::milliseconds::max());
        continue;
      }
      if (wake_tick > now_tick) {
        sleep_to_tick(std::min(wake_tick, now_tick + kMaxSleepTicks));
        continue;
      }
      // 到点了。时钟停着的时候什么都不推进，等它再走。
      if (Clock::guest_clock_paused() || SavestateFreezeActive(self->kernel_state_)) {
        xe::threading::Sleep(kFrozenPoll);
        continue;
      }
      // 取出来再处理：到期处理里会去动定时器自己的锁、排 APC，队列的锁
      // 不能一直攥着（别的线程设定定时器时是先拿定时器的锁再来这里）。
      due.clear();
      {
        std::lock_guard<std::mutex> lock(self->mutex_);
        if (self->stopped_) {
          return;
        }
        now_tick = Clock::QueryGuestInterruptTickCount();
        const uint64_t interrupt_time = now_tick * kTick;
        // 同真机：有到期时间严格早于这一拍的才扫描；扫描时把不晚于这一拍的
        // 全部到期，正好落在这一拍开头上的也被带到。
        bool scan = false;
        for (const auto& entry : self->entries_) {
          if (entry.due_time < interrupt_time) {
            scan = true;
            break;
          }
        }
        if (!scan) {
          scan = self->WaitTriggersScanLocked(interrupt_time, now_tick);
        }
        if (scan) {
          for (auto it = self->entries_.begin(); it != self->entries_.end();) {
            if (it->due_time <= interrupt_time) {
              due.push_back(std::move(*it));
              it = self->entries_.erase(it);
            } else {
              ++it;
            }
          }
        }
      }
      for (auto& entry : due) {
        entry.timer->Expire(now_tick * kTick);
        // 引用在锁外放（析构会回到 Remove）。
        entry.timer.reset();
      }
      if (due.empty()) {
        // 这一拍没有可到期的：最早的到期时间就是这一拍本身（再早的刚才就
        // 扫描了），而这一拍的扫描已经做过。等下一拍，别空转。
        sleep_to_tick(now_tick + 1);
      }
    }
  }

  KernelState* kernel_state_;
  std::unique_ptr<xe::threading::Event> wake_;
  std::mutex mutex_;
  std::vector<Entry> entries_;      // guarded by mutex_
  std::vector<WaitEntry> waits_;    // guarded by mutex_
  uint64_t next_wait_id_ = 0;       // guarded by mutex_
  bool started_ = false;            // guarded by mutex_
  bool stopped_ = false;            // guarded by mutex_：标题拆了，线程该退了
};

// 到期那一刻的系统时间：APC 的参数就是它（真机如此）。系统时间和中断时间在
// 同一串时钟中断里一起走，只差一个常数。
uint64_t SystemTimeAt(uint64_t interrupt_time) {
  uint64_t time = Clock::QueryGuestSystemTime();
  const uint64_t now_time = Clock::QueryGuestInterruptTime();
  if (now_time > interrupt_time) {
    const uint64_t back = now_time - interrupt_time;
    time = time > back ? time - back : 0;
  }
  return time;
}

}  // namespace

std::shared_ptr<TimerQueue> TimerQueue::Get(KernelState* kernel_state) {
  if (!kernel_state) {
    return nullptr;
  }
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  auto& queue = kernel_state->timer_queue();
  if (!queue) {
    queue = std::make_shared<TimerQueueImpl>(kernel_state);
  }
  return queue;
}

TickWait::TickWait(KernelState* kernel_state, uint32_t ticks)
    : queue_(TimerQueue::Get(kernel_state)) {
  assert_true(ticks > 0);
  const uint64_t now_tick = Clock::QueryGuestInterruptTickCount();
  // 到期时间在现在这一拍之后 ticks-1 拍的开头。
  const uint64_t due_tick = now_tick + ticks - 1;
  if (Clock::guest_clock_paused()) {
    // 时钟停着的期间拍不走：按宿主时间睡，不登记。
    deadline_ns_ = uint64_t(int64_t(xe::threading::SteadyNowNs()) +
                            int64_t(ticks) * int64_t(Clock::kGuestClockTickNs));
    return;
  }
  const uint64_t due_time = due_tick * kTick;
  // 正好落在拍开头上的到期时间，同一拍里另有严格早到的就被带到这一拍。只
  // 限还没走到的拍：正在走的这一拍扫描已经过了。
  const bool pulled_in = due_tick > now_tick && queue_ &&
                         queue_->WaitWouldBePulledIn(due_time);
  deadline_ns_ =
      Clock::GuestInterruptTickTimeNs(due_tick + (pulled_in ? 0 : 1));
  if (queue_) {
    id_ = queue_->ArmWait(due_time);
  }
}

TickWait::~TickWait() {
  if (queue_ && id_) {
    queue_->DisarmWait(id_);
  }
}

XTimer::XTimer(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType),
      apc_slot_(std::make_shared<ApcSlot>()) {
  apc_slot_->timer = this;
}

XTimer::~XTimer() {
  if (queue_) {
    queue_->Remove(this);
  }
}

void XTimer::CreateEventForType() {
  // 通知定时器置了信号就一直留着，同步定时器满足一次等待就复位：正是
  // 手动复位和自动复位事件的区别。
  switch (timer_type_) {
    case 0:  // NotificationTimer
      event_ = xe::threading::Event::CreateManualResetEvent(false);
      break;
    case 1:  // SynchronizationTimer
      event_ = xe::threading::Event::CreateAutoResetEvent(false);
      break;
    default:
      assert_always();
      break;
  }
}

void XTimer::Initialize(uint32_t timer_type) {
  assert_false(event_);
  timer_type_ = timer_type;
  CreateEventForType();
  queue_ = TimerQueue::Get(kernel_state_);
}

void XTimer::InitializeNative(void* native_ptr,
                              const X_DISPATCH_HEADER* header) {
  assert_false(event_);

  switch (header->type) {
    case X_OBJECT_TYPES::TimerNotificationObject:
      timer_type_ = 0;
      break;
    case X_OBJECT_TYPES::TimerSynchronizationObject:
      timer_type_ = 1;
      break;
    default:
      assert_always();
      return;
  }
  ke_timer_ = true;
  CreateEventForType();
  queue_ = TimerQueue::Get(kernel_state_);

  signaled_ = header->signal_state ? true : false;
  if (signaled_) {
    event_->Set();
  }
  // 不碰 wait_list 以外的字段：表头就是 guest 的 KTIMER 的。
  SetNativePointer(memory()->HostToGuestVirtual(native_ptr), true);
}

void XTimer::Reinitialize() {
  std::lock_guard<std::mutex> lock(timer_lock_);
  armed_ = false;
  due_time_ = TimerQueue::kUnscheduled;
  period_ms_ = 0;
  dpc_ptr_ = 0;
  callback_routine_ = 0;
  callback_thread_handle_ = 0;
  signaled_ = false;
  if (event_) {
    event_->Reset();
  }
  if (queue_) {
    queue_->Schedule(this, TimerQueue::kUnscheduled);
  }
}

bool XTimer::Arm(int64_t due_time, uint32_t period_ms, uint64_t now_time) {
  period_ms_ = period_ms;
  // 新设一次把信号状态清掉。
  signaled_ = false;
  event_->Reset();

  uint64_t due = now_time;
  if (due_time == INT64_MIN) {
    // 相对 INT64_MIN 是"永远"：设定成功，永不到期。
    due = TimerQueue::kUnscheduled;
  } else if (due_time < 0) {
    // 相对时间加到中断时间上。
    due = now_time + (uint64_t(-(due_time + 1)) + 1u);
  } else if (due_time > 0) {
    // 绝对到期时间按系统时间给。系统时间和中断时间在同一串时钟中断里一起
    // 走，只差一个常数。已经过去的到期时间当场到期。
    const uint64_t system_time = Clock::QueryGuestSystemTime();
    if (due_time > system_time) {
      due = now_time + uint64_t(due_time - system_time);
    }
  }
  if (due == now_time) {
    due_time_ = now_time;
    return true;
  }
  // 到期时间的尾数保留：不足一拍的相对时间（比如 1.5 拍）落在两拍之间，到它
  // 之后的第一拍才到期，同拍里严格早到的也不能把它提前（真机 O3）。
  due_time_ = due;
  if (due != TimerQueue::kUnscheduled && queue_) {
    queue_->Schedule(this, due);
  }
  return false;
}

void XTimer::Expire(uint64_t interrupt_time, bool in_call) {
  bool was_signaled;
  bool apc = false;
  bool dpc = false;
  uint64_t next;
  uint32_t routine = 0, routine_arg = 0, apc_mode = 1, thread_handle = 0;
  uint32_t dpc_ptr = 0;
  uint32_t id = 0;
  {
    std::lock_guard<std::mutex> lock(timer_lock_);
    if (due_time_ == TimerQueue::kUnscheduled || due_time_ > interrupt_time) {
      // 重新设过、取消了，或者还没到。
      return;
    }
    was_signaled = signaled_;
    signaled_ = true;
    event_->Set();
    // 周期定时器从到期的那一拍起再排一个周期；句柄已经关掉的排完这一次就算了。
    next = period_ms_ && !closed_.load(std::memory_order_acquire)
               ? interrupt_time + uint64_t(period_ms_) * kTick
               : TimerQueue::kUnscheduled;
    due_time_ = next;
    if (ke_timer_) {
      // 对象的状态在 guest 的 KTIMER 里，照着写。
      auto* guest_timer = guest_object<X_KTIMER>();
      guest_timer->header.signal_state = 1;
      guest_timer->header.inserted =
          next != TimerQueue::kUnscheduled ? 1 : 0;
      if (next != TimerQueue::kUnscheduled) {
        guest_timer->due_time = next;
      }
      // 排不排得进去由 KDPC 自己的"已入队"标志说了算（见 QueueTimerDpc）。
      if (dpc_ptr_) {
        dpc = true;
        dpc_ptr = dpc_ptr_;
      }
    } else if (callback_routine_ && !apc_ptr_ && !apc_queuing_) {
      // 这个定时器的 APC 同一时刻只排着一个（内核里它是同一个 KAPC），上一个没
      // 跑完之前到期不再排。先占位再出去排：排的过程中线程那边可能已经把它跑完。
      apc = true;
      routine = callback_routine_;
      routine_arg = callback_routine_arg_;
      apc_mode = callback_mode_;
      thread_handle = callback_thread_handle_;
      apc_queuing_ = true;
      id = ++apc_id_;
    }
  }
  if (!was_signaled) {
    NoteWake(0);
  }
  // 先排下一次再去送回调：例程里取消、重新设定这个定时器时表里的状态是齐的。
  if (next != TimerQueue::kUnscheduled && queue_) {
    queue_->Schedule(this, next);
  }
  if (dpc) {
    // 到期那一刻的系统时间是 DPC 的参数（真机如此）。当场到期的是设定定时器的
    // 线程自己在这儿，DPC 在它上面、调用返回前跑完。
    const uint64_t time = SystemTimeAt(interrupt_time);
    kernel_state()->QueueTimerDpc(dpc_ptr, uint32_t(time), uint32_t(time >> 32),
                                  in_call);
  }
  if (apc) {
    // 线程已经退了（或者正在退）就不再往它那儿排。
    bool queued = false;
    uint32_t queued_ptr = 0;
    auto thread =
        kernel_state()->object_table()->LookupObject<XThread>(thread_handle);
    if (thread && thread->is_running()) {
      const uint64_t time = SystemTimeAt(interrupt_time);
      std::weak_ptr<ApcSlot> slot = apc_slot_;
      queued = thread->TryEnqueueApc(
          routine, routine_arg, uint32_t(time), uint32_t(time >> 32), apc_mode,
          false,
          [slot, id]() {
            if (auto alive = slot.lock()) {
              alive->timer->ApcDone(id);
            }
          },
          &queued_ptr);
    }
    bool stale = false;
    {
      std::lock_guard<std::mutex> lock(timer_lock_);
      if (apc_id_ != id) {
        // 排的过程中被取消或者重新设定了：这一个照它们的规矩撤掉。
        apc_queuing_ = false;
        stale = queued;
      } else if (apc_queuing_) {
        // 位子还占着：记下地址，之后取消、重新设定撤的就是它。
        apc_queuing_ = false;
        apc_ptr_ = queued ? queued_ptr : 0;
      }
      // 否则排出去的那一个已经跑完，收尾回调把位子腾开了。
    }
    if (stale) {
      ForgetQueuedApc(kernel_state(), thread_handle, queued_ptr);
    }
  }
}

void XTimer::ApcDone(uint32_t id) {
  std::lock_guard<std::mutex> lock(timer_lock_);
  if (apc_id_ == id) {
    apc_ptr_ = 0;
    apc_queuing_ = false;
  }
}

void XTimer::ForgetQueuedApc(KernelState* kernel_state, uint32_t thread_handle,
                             uint32_t apc_ptr) {
  // 线程已经退了（或者正在退）就不再去动它的链：撤销时收尾已经调过了。
  auto thread = kernel_state->object_table()->LookupObject<XThread>(thread_handle);
  if (thread && thread->is_running()) {
    thread->RemoveQueuedApc(apc_ptr);
  }
}

X_STATUS XTimer::SetTimer(int64_t due_time, uint32_t period_ms, uint32_t routine,
                          uint32_t routine_arg, bool resume,
                          uint32_t apc_mode, uint32_t previous_state_ptr) {
  XThread* self = XThread::GetCurrentThread();
  uint64_t now_time = 0;
  bool expired = false;
  uint32_t old_thread_handle = 0, old_apc_ptr = 0;
  {
    std::lock_guard<std::mutex> lock(timer_lock_);
    // savestate: remember the guest-visible arming parameters.
    armed_ = true;
    armed_due_time_ = due_time;
    armed_period_ms_ = period_ms;

    // 上一次设定排出去、还没跑的 APC 不会再来（真机如此，同一个 KAPC 被重用）。
    // 正在排的那一个由排它的线程自己撤，这里只换编号让它认出来。
    if (apc_ptr_) {
      old_thread_handle = callback_thread_handle_;
      old_apc_ptr = apc_ptr_;
      apc_ptr_ = 0;
    }
    if (apc_queuing_) {
      ++apc_id_;
    }

    callback_thread_handle_ = self ? self->handle() : 0;
    callback_routine_ = routine;
    callback_routine_arg_ = routine_arg;
    callback_mode_ = apc_mode;

    if (previous_state_ptr) {
      *memory()->TranslateVirtual<uint8_t*>(previous_state_ptr) =
          signaled_ ? 1 : 0;
    }
    now_time = Clock::QueryGuestInterruptTime();
    expired = Arm(due_time, period_ms, now_time);
  }
  if (old_apc_ptr) {
    ForgetQueuedApc(kernel_state(), old_thread_handle, old_apc_ptr);
  }
  // 已经过去的到期时间当场到期：APC 当场排进线程，对象在调用返回前置信号。
  if (expired) {
    Expire(now_time);
  }

  if (resume) {
    XThread::SetLastError(X_ERROR_NOT_SUPPORTED);
    return X_STATUS_TIMER_RESUME_IGNORED;
  }

  return X_STATUS_SUCCESS;
}

X_STATUS XTimer::Cancel(uint32_t current_state_ptr) {
  uint32_t thread_handle = 0, apc_ptr = 0;
  {
    std::lock_guard<std::mutex> lock(timer_lock_);
    armed_ = false;
    due_time_ = TimerQueue::kUnscheduled;
    period_ms_ = 0;
    if (queue_) {
      queue_->Schedule(this, TimerQueue::kUnscheduled);
    }
    // 还排着没跑的 APC 撤掉：取消之后它不会再来（真机如此）。正在排的那一个
    // 由排它的线程自己撤，这里只换编号让它认出来。
    if (apc_ptr_) {
      thread_handle = callback_thread_handle_;
      apc_ptr = apc_ptr_;
      apc_ptr_ = 0;
    }
    if (apc_queuing_) {
      ++apc_id_;
    }
    // 只报告信号状态、不清：真机上取消时报 1 的定时器，下一次 NtSetTimerEx 的
    // PreviousState 还是 1（NT 的 KeCancelTimer 同样不动 SignalState，由 SetTimer 清）。
    const bool was_signaled = signaled_;
    if (current_state_ptr) {
      *memory()->TranslateVirtual<uint8_t*>(current_state_ptr) =
          was_signaled ? 1 : 0;
    }
  }
  if (apc_ptr) {
    ForgetQueuedApc(kernel_state(), thread_handle, apc_ptr);
  }
  return X_STATUS_SUCCESS;
}

bool XTimer::KeSetTimer(int64_t due_time, uint32_t period_ms, uint32_t dpc_ptr) {
  bool was_active = false;
  bool expired = false;
  uint64_t now_time = 0;
  auto* guest_timer = guest_object<X_KTIMER>();
  {
    std::lock_guard<std::mutex> lock(timer_lock_);
    // 返回值是表头的 Inserted：调用之前在不在表里。
    was_active = due_time_ != TimerQueue::kUnscheduled;
    armed_ = true;
    armed_due_time_ = due_time;
    armed_period_ms_ = period_ms;
    dpc_ptr_ = dpc_ptr;
    callback_routine_ = 0;
    callback_thread_handle_ = 0;

    now_time = Clock::QueryGuestInterruptTime();
    expired = Arm(due_time, period_ms, now_time);

    // 对象的状态在 guest 的 KTIMER 里，照着写。到期时间按中断时间记。
    guest_timer->dpc = dpc_ptr;
    guest_timer->period = period_ms;
    guest_timer->header.signal_state = 0;
    if (due_time_ != TimerQueue::kUnscheduled) {
      guest_timer->header.inserted = 1;
      guest_timer->due_time = due_time_;
    } else {
      guest_timer->header.inserted = 0;
    }
  }
  if (expired) {
    // 到期时间已经过去：当场到期，有 DPC 的在这次调用返回前跑完（真机如此）。
    Expire(now_time, true);
  }
  return was_active;
}

bool XTimer::KeCancelTimer() {
  std::lock_guard<std::mutex> lock(timer_lock_);
  const bool was_in_table = due_time_ != TimerQueue::kUnscheduled;
  armed_ = false;
  due_time_ = TimerQueue::kUnscheduled;
  period_ms_ = 0;
  if (queue_) {
    queue_->Schedule(this, TimerQueue::kUnscheduled);
  }
  // 只摘出表、不动信号（真机如此：K13 等超时之后信号已经没了，通知型的还留着）。
  // 排着没跑的 DPC 也不撤：它在 KDPC 自己的链上。
  guest_object<X_KTIMER>()->header.inserted = 0;
  return was_in_table;
}

void XTimer::WaitCallback() {
  // 同步定时器满足一次等待后回到无信号（宿主事件自己复位了）；通知定时器
  // 留着。
  if (timer_type_ == 1) {
    std::lock_guard<std::mutex> lock(timer_lock_);
    signaled_ = false;
    if (ke_timer_) {
      guest_object<X_KTIMER>()->header.signal_state = 0;
    }
  }
}

void XTimer::SyncFromGuest() {
  if (!ke_timer_) {
    return;
  }
  std::lock_guard<std::mutex> lock(timer_lock_);
  auto* guest_timer = guest_object<X_KTIMER>();
  const bool guest_signaled = guest_timer->header.signal_state ? true : false;
  if (guest_signaled == signaled_) {
    return;
  }
  signaled_ = guest_signaled;
  if (signaled_) {
    event_->Set();
  } else {
    event_->Reset();
  }
}

void XTimer::LastHandleClosed() {
  closed_.store(true, std::memory_order_release);
}

// Savestate: persist the timer setup; on restore the timer continues with
// the time it had left (the field that used to hold the guest's due time
// holds that as a relative time, so old saves load as before).
bool XTimer::Save(ByteStream* stream) {
  std::lock_guard<std::mutex> lock(timer_lock_);
  XELOGD("XTimer {:08X} (type {}, armed {})", handle(), timer_type_, armed_);
  SaveObject(stream);

  int64_t remaining = 0;
  if (armed_) {
    // 永不到期的照原样记成相对 INT64_MIN。
    remaining = INT64_MIN;
    const uint64_t now_time = Clock::QueryGuestInterruptTime();
    if (due_time_ != TimerQueue::kUnscheduled) {
      remaining = due_time_ > now_time
                      ? -int64_t(due_time_ - now_time)
                      : 0;
    }
  }

  stream->Write(timer_type_);
  stream->Write(armed_);
  stream->Write(remaining);
  stream->Write(armed_period_ms_);
  // Ke 定时器（KTIMER 在 guest 内存里）：线程句柄那一栏写一个句柄不会取的值
  // 当记号，例程那一栏写的是 KDPC 的地址。存档格式不变。
  stream->Write(ke_timer_ ? dpc_ptr_ : callback_routine_);
  stream->Write(callback_routine_arg_);
  // Handle of the thread that armed the timer (for APC delivery on restore).
  stream->Write(ke_timer_ ? kKeTimerTag : callback_thread_handle_);
  return true;
}

object_ref<XTimer> XTimer::Restore(KernelState* kernel_state,
                                   ByteStream* stream) {
  auto timer = new XTimer(nullptr);
  timer->kernel_state_ = kernel_state;

  timer->RestoreObject(stream);
  timer->timer_type_ = stream->Read<uint32_t>();
  const bool armed = stream->Read<bool>();
  const int64_t remaining = stream->Read<int64_t>();
  timer->armed_period_ms_ = stream->Read<uint32_t>();
  timer->callback_routine_ = stream->Read<uint32_t>();
  timer->callback_routine_arg_ = stream->Read<uint32_t>();
  timer->callback_thread_handle_ = stream->Read<uint32_t>();
  if (timer->callback_thread_handle_ == kKeTimerTag) {
    timer->ke_timer_ = true;
    timer->dpc_ptr_ = timer->callback_routine_;
    timer->callback_routine_ = 0;
    timer->callback_thread_handle_ = 0;
  }

  timer->Initialize(timer->timer_type_);
  if (!timer->event_) {
    XELOGE("XTimer::Restore: Initialize failed for type {}",
           timer->timer_type_);
    return nullptr;
  }
  if (timer->ke_timer_ && timer->dpc_ptr_) {
    // 它的 DPC 要有派发线程。
    kernel_state->EnsureDpcThread();
  }
  if (armed) {
    // Re-arm with the remembered fields directly: SetTimer would capture
    // GetCurrentThread() (the thread doing the restore).
    uint64_t now_time = 0;
    bool expired = false;
    {
      std::lock_guard<std::mutex> lock(timer->timer_lock_);
      timer->armed_ = true;
      timer->armed_due_time_ = remaining;
      now_time = Clock::QueryGuestInterruptTime();
      expired = timer->Arm(remaining, timer->armed_period_ms_, now_time);
    }
    if (expired) {
      timer->Expire(now_time);
    }
  }
  XELOGD("XTimer restored {:08X} (armed={})", timer->handle(), armed);
  return object_ref<XTimer>(timer);
}

}  // namespace kernel
}  // namespace xe
