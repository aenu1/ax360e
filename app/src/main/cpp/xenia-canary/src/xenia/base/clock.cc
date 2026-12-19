/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2019 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>

#include "xenia/base/clock.h"

#include <mutex>

#include "xenia/base/assert.h"
#include "xenia/base/math.h"
#include "xenia/base/mutex.h"
#include "xenia/base/threading.h"

#if defined(_WIN32)

#include "xenia/base/platform_win.h"

#endif

DEFINE_bool(clock_no_scaling, false,
            "Disable scaling code. Time management and locking is bypassed. "
            "Guest system time is directly pulled from host.",
            "CPU");
DEFINE_bool(clock_source_raw, false,
            "On x64, Use the RDTSC instruction as the time source. Requires "
            "invariant TSC. "
            "On a64, Use the CNTVCT_EL0 register as the time source",
            "CPU");

namespace xe {

// Time scalar applied to all time operations.
double guest_time_scalar_ = 1.0;
// Tick frequency of guest.
uint64_t guest_tick_frequency_ = Clock::host_tick_frequency_platform();
// Base FILETIME of the guest system from app start.
uint64_t guest_system_time_base_ = Clock::QueryHostSystemTime();

// Guest clock freeze (menu pause): see Clock::PauseGuestClock.
static std::atomic<bool> guest_clock_paused_{false};
// Guest interrupt time = host interrupt time minus this offset.
// The offset absorbs (a) host time elapsed while the guest clock is paused
// (menu pause / savestate freezes - folded in on resume) and (b) savestate
// rewinds, so KeQueryInterruptTime-based guest deadlines (the XDK D3D GPU
// hang watchdog among them) never see the freeze or the save->load gap.
static std::atomic<uint64_t> guest_interrupt_offset_{0};
// Host interrupt time captured when the pause began (pause-fold anchor).
static uint64_t guest_interrupt_pause_start_ = 0;

std::pair<uint64_t, uint64_t> guest_system_time_ratio_ =
    []() -> std::pair<uint64_t, uint64_t> {
  std::pair<uint64_t, uint64_t> frac(uint64_t(10000000), guest_tick_frequency_);
  reduce_fraction(frac);
  return frac;
}();

// Combined time and frequency ratio between host and guest.
// Split in numerator (first) and denominator (second).
// Computed by RecomputeGuestTickScalar.
std::pair<uint64_t, uint64_t> guest_tick_ratio_ = std::make_pair(1, 1);

// Native guest ticks.
uint64_t last_guest_tick_count_ = 0;
// 宿主 tick 换算成 guest tick 时没除尽的余数（下一次接着算）。
uint64_t guest_tick_remainder_ = 0;
// Last sampled host tick count.
uint64_t last_host_tick_count_ = Clock::QueryHostTickCount();

using tick_mutex_type = std::mutex;

// Mutex to ensure last_host_tick_count_ and last_guest_tick_count_ are in sync
// std::mutex tick_mutex_;
static tick_mutex_type tick_mutex_;

static void RecomputeGuestSystemTimeRatio() {
  std::pair<uint64_t, uint64_t> frac(uint64_t(10000000), guest_tick_frequency_);
  reduce_fraction(frac);
  std::lock_guard<tick_mutex_type> lock(tick_mutex_);
  guest_system_time_ratio_ = frac;
}

void RecomputeGuestTickScalar() {
  // Create a rational number with numerator (first) and denominator (second)
  auto frac =
      std::make_pair(guest_tick_frequency_, Clock::QueryHostTickFrequency());
  // Doing it this way ensures we don't mess up our frequency scaling and
  // precisely controls the precision the guest_time_scalar_ can have.
  if (guest_time_scalar_ > 1.0) {
    frac.first *= static_cast<uint64_t>(guest_time_scalar_ * 10.0);
    frac.second *= 10;
  } else {
    frac.first *= 10;
    frac.second *= static_cast<uint64_t>(10.0 / guest_time_scalar_);
  }
  // Keep this a rational calculation and reduce the fraction
  reduce_fraction(frac);

  std::lock_guard<tick_mutex_type> lock(tick_mutex_);
  guest_tick_ratio_ = frac;
}

// Update the guest timer for all threads.
// Return a copy of the value so locking is reduced.
uint64_t UpdateGuestClock() {
  uint64_t host_tick_count = Clock::QueryHostTickCount();

  if (cvars::clock_no_scaling) {
    // Nothing to update, calculate on the fly
    return host_tick_count * guest_tick_ratio_.first / guest_tick_ratio_.second;
  }

  std::unique_lock<tick_mutex_type> lock(tick_mutex_, std::defer_lock);
  if (lock.try_lock()) {
    // Translate host tick count to guest tick count.
    uint64_t host_tick_delta = host_tick_count > last_host_tick_count_
                                   ? host_tick_count - last_host_tick_count_
                                   : 0;
    last_host_tick_count_ = host_tick_count;
    // While the guest clock is paused (menu pause), discard the
    // elapsed host time so the guest clock does not jump on resume.
    if (guest_clock_paused_.load(std::memory_order_relaxed)) {
      return last_guest_tick_count_;
    }
    // 余数留给下一次：每次调用都截断的话，时基读得越频繁 guest 时钟走得
    // 越慢（几条线程盯着时基自旋时能慢百分之几）。
    const uint64_t scaled =
        host_tick_delta * guest_tick_ratio_.first + guest_tick_remainder_;
    guest_tick_remainder_ = scaled % guest_tick_ratio_.second;
    last_guest_tick_count_ += scaled / guest_tick_ratio_.second;
    return last_guest_tick_count_;
  } else {
    // Wait until another thread has finished updating the clock.
    lock.lock();
    return last_guest_tick_count_;
  }
}

static uint64_t HostInterruptTimePrecise();

// Offset of the current guest system file time relative to the guest base time.
inline uint64_t QueryGuestSystemTimeOffset() {
  if (cvars::clock_no_scaling) {
    return Clock::QueryHostSystemTime() - guest_system_time_base_;
  }

  auto guest_tick_count = UpdateGuestClock();

  const uint64_t continuous = guest_tick_count * guest_system_time_ratio_.first /
                              guest_system_time_ratio_.second;
  if (guest_time_scalar_ == 1.0) {
    // 真机上系统时间和中断时间在同一个时钟中断里一起走（实测 64 拍里两者
    // 各涨 640000，差值始终是常数），所以系统时间也是整拍步进的。不缩放
    // 时两者的连续值本来就相同，直接取整拍的中断时间即可。
    // 时钟停着的时候中断时间要到 ResumeGuestClock 才把这一段折进 offset，
    // 这里先扣掉，系统时间照旧停在暂停的那一刻。
    uint64_t elapsed_100ns;
    if (guest_clock_paused_.load(std::memory_order_relaxed)) {
      const uint64_t paused_at = guest_interrupt_pause_start_;
      const uint64_t offset = guest_interrupt_offset_.load(std::memory_order_relaxed);
      elapsed_100ns = paused_at > offset ? paused_at - offset : 0;
    } else {
      elapsed_100ns = HostInterruptTimePrecise() -
                      guest_interrupt_offset_.load(std::memory_order_relaxed);
    }
    return elapsed_100ns * 100 / Clock::kGuestClockTickNs * 10000;
  }
  // 缩放时两者的速率不同，只能各自按拍步进。
  return continuous / Clock::kGuestClockTickNs * 10000;
}
uint64_t Clock::QueryHostTickFrequency() {
#if XE_CLOCK_RAW_AVAILABLE
  if (cvars::clock_source_raw) {
    return host_tick_frequency_raw();
  }
#endif
  return host_tick_frequency_platform();
}
uint64_t Clock::QueryHostTickCount() {
#if XE_CLOCK_RAW_AVAILABLE
  if (cvars::clock_source_raw) {
    return host_tick_count_raw();
  }
#endif
  return host_tick_count_platform();
}

double Clock::guest_time_scalar() { return guest_time_scalar_; }

// 宿主开机以来的 100ns 计数，取自 tick 计数背后的同一个计数器：精度
// 足以区分 guest 的时钟拍。（Windows 上的共享 interrupt time 只在宿主
// 定时器节拍上才变。）
static uint64_t HostInterruptTimePrecise() {
  const uint64_t ticks = Clock::QueryHostTickCount();
  const uint64_t frequency = Clock::QueryHostTickFrequency();
  return ticks / frequency * 10000000ull +
         (ticks % frequency) * 10000000ull / frequency;
}

bool Clock::guest_clock_paused() {
  return guest_clock_paused_.load(std::memory_order_relaxed);
}

void Clock::PauseGuestClock() {
  guest_interrupt_pause_start_ = HostInterruptTimePrecise();
  guest_clock_paused_.store(true);
}

bool Clock::SaveGuestClockTicks(uint64_t* out_ticks, uint64_t* out_irq) {
  if (cvars::clock_no_scaling) {
    // Host-driven; nothing accumulated to rewind.
    return false;
  }
  {
    std::lock_guard<tick_mutex_type> lock(tick_mutex_);
    *out_ticks = last_guest_tick_count_;
  }
  *out_irq = Clock::QueryGuestInterruptTime();
  return true;
}

bool Clock::RestoreGuestClockTicks(uint64_t ticks, uint64_t interrupt_time) {
  if (cvars::clock_no_scaling) {
    return false;
  }
  // Rewind the accumulated guest ticks and the interrupt-time base to the
  // save-time values; reset the host baselines so the next update continues
  // smoothly from there (no jump in either direction). Callers hold the
  // guests frozen (and the clock paused) while this runs.
  {
    std::lock_guard<tick_mutex_type> lock(tick_mutex_);
    last_guest_tick_count_ = ticks;
    last_host_tick_count_ = Clock::QueryHostTickCount();
    guest_tick_remainder_ = 0;
  }
  guest_interrupt_offset_.store(
      HostInterruptTimePrecise() - interrupt_time,
      std::memory_order_relaxed);
  // The resume path folds (now - pause_start) into the offset; re-anchor the
  // pause so the freeze duration spent before this rewind is not folded in.
  guest_interrupt_pause_start_ = HostInterruptTimePrecise();
  return true;
}

void Clock::ResumeGuestClock() {
  // Discard the host time elapsed while the clock was paused.
  // While the guests are frozen NOTHING calls UpdateGuestClock, so the
  // stored host baseline goes stale, and the first post-resume update would
  // otherwise jump the guest clock forward by the entire pause duration.
  // Games see that as a time skip: audio pipelines in particular spend tens
  // of seconds re-aligning at a fraction of the normal rate afterwards
  // (observed: post-resume vblank cadence 21Hz for ~70s, then self-heal).
  {
    std::lock_guard<tick_mutex_type> lock(tick_mutex_);
    last_host_tick_count_ = Clock::QueryHostTickCount();
  }
  // Fold the host interrupt time elapsed during the pause into the offset,
  // so KeQueryInterruptTime consumers also skip the pause.
  if (guest_clock_paused_.load(std::memory_order_relaxed)) {
    const uint64_t folded =
        HostInterruptTimePrecise() - guest_interrupt_pause_start_;
    guest_interrupt_offset_.fetch_add(folded, std::memory_order_relaxed);
  }
  guest_clock_paused_.store(false);
}

void Clock::set_guest_time_scalar(double scalar) {
  if (cvars::clock_no_scaling) {
    return;
  }

  guest_time_scalar_ = scalar;
  RecomputeGuestTickScalar();
}

std::pair<uint64_t, uint64_t> Clock::guest_tick_ratio() {
  std::lock_guard<tick_mutex_type> lock(tick_mutex_);
  return guest_tick_ratio_;
}

uint64_t Clock::guest_tick_frequency() { return guest_tick_frequency_; }

void Clock::set_guest_tick_frequency(uint64_t frequency) {
  guest_tick_frequency_ = frequency;
  RecomputeGuestSystemTimeRatio();
  RecomputeGuestTickScalar();
}

uint64_t Clock::guest_system_time_base() { return guest_system_time_base_; }

void Clock::set_guest_system_time_base(uint64_t time_base) {
  guest_system_time_base_ = time_base;
}

uint64_t Clock::QueryGuestTickCount() {
  auto guest_tick_count = UpdateGuestClock();
  return guest_tick_count;
}

uint64_t* Clock::GetGuestTickCountPointer() { return &last_guest_tick_count_; }
uint64_t Clock::QueryGuestSystemTime() {
  if (cvars::clock_no_scaling) {
    return Clock::QueryHostSystemTime();
  }

  auto guest_system_time_offset = QueryGuestSystemTimeOffset();
  return guest_system_time_base_ + guest_system_time_offset;
}

uint64_t Clock::QueryGuestInterruptTime() {
  const uint64_t elapsed =
      HostInterruptTimePrecise() -
      guest_interrupt_offset_.load(std::memory_order_relaxed);
  // 每个时钟中断走一步 1ms，guest 读到的值里不会出现半拍。
  return elapsed * 100 / kGuestClockTickNs * 10000;
}

uint64_t Clock::GuestInterruptTickTimeNs(uint64_t tick_index) {
  const uint64_t frequency = QueryHostTickFrequency();
  const uint64_t now_ticks = QueryHostTickCount();
  // QueryGuestInterruptTime 在 (宿主 tick 换算的 100ns 数 − offset) 达到
  // tick_index * kGuestClockTickNs / 100 的那一拍报出第 tick_index 拍。
  const uint64_t offset = guest_interrupt_offset_.load(std::memory_order_relaxed);
  const uint64_t target_100ns =
      offset + (tick_index * kGuestClockTickNs + 99) / 100;
  // 最小的宿主 tick 数 ticks：ticks * 10000000 / frequency >= target_100ns，
  // 也就是 ticks >= ceil(target_100ns * frequency / 10000000)。先拆出整秒
  // 再乘，免得 64 位溢出。
  const uint64_t whole = target_100ns / 10000000ull;
  const uint64_t part = target_100ns % 10000000ull;
  uint64_t due_ticks = whole * frequency + part * frequency / 10000000ull;
  if (part * frequency % 10000000ull) {
    ++due_ticks;
  }
  // 两个计数器各自取当前的差值换算成纳秒，不依赖它们的原点对齐。
  int64_t delta_ns = 0;
  if (due_ticks > now_ticks) {
    const uint64_t d = due_ticks - now_ticks;
    delta_ns = int64_t((d / frequency) * 1000000000ull +
                       (d % frequency) * 1000000000ull / frequency);
  } else {
    const uint64_t d = now_ticks - due_ticks;
    delta_ns = -int64_t((d / frequency) * 1000000000ull +
                        (d % frequency) * 1000000000ull / frequency);
  }
  return uint64_t(int64_t(threading::SteadyNowNs()) + delta_ns);
}

uint32_t Clock::QueryGuestUptimeMillis() {
  return static_cast<uint32_t>(
      std::min<uint64_t>(QueryGuestSystemTimeOffset() / 10000,
                         std::numeric_limits<uint32_t>::max()));
}

void Clock::SetGuestSystemTime(uint64_t system_time) {
  if (cvars::clock_no_scaling) {
    // Time is fixed to host time.
    return;
  }

  // Query the filetime offset to calculate a new base time.
  auto guest_system_time_offset = QueryGuestSystemTimeOffset();
  guest_system_time_base_ = system_time - guest_system_time_offset;
}

uint32_t Clock::ScaleGuestDurationMillis(uint32_t guest_ms) {
  if (cvars::clock_no_scaling) {
    return guest_ms;
  }

  constexpr uint64_t max = std::numeric_limits<uint32_t>::max();

  if (guest_ms >= max) {
    return max;
  } else if (!guest_ms) {
    return 0;
  }
  uint64_t scaled_ms = static_cast<uint64_t>(
      (static_cast<uint64_t>(guest_ms) * guest_time_scalar_));
  return static_cast<uint32_t>(std::min(scaled_ms, max));
}

int64_t Clock::ScaleGuestDurationFileTime(int64_t guest_file_time) {
  if (cvars::clock_no_scaling) {
    return static_cast<uint64_t>(guest_file_time);
  }

  if (!guest_file_time) {
    return 0;
  } else if (guest_file_time > 0) {
    // Absolute time.
    uint64_t guest_time = Clock::QueryGuestSystemTime();
    int64_t relative_time = guest_file_time - static_cast<int64_t>(guest_time);
    int64_t scaled_time =
        static_cast<int64_t>(relative_time * guest_time_scalar_);
    return static_cast<int64_t>(guest_time) + scaled_time;
  } else {
    // Relative time.
    uint64_t scaled_file_time = static_cast<uint64_t>(
        (static_cast<uint64_t>(guest_file_time) * guest_time_scalar_));
    // TODO(benvanik): check for overflow?
    return scaled_file_time;
  }
}

void Clock::ScaleGuestDurationTimeval(int32_t* tv_sec, int32_t* tv_usec) {
  if (cvars::clock_no_scaling) {
    return;
  }

  uint64_t scaled_sec = static_cast<uint64_t>(static_cast<uint64_t>(*tv_sec) *
                                              guest_time_scalar_);
  uint64_t scaled_usec = static_cast<uint64_t>(static_cast<uint64_t>(*tv_usec) *
                                               guest_time_scalar_);
  if (scaled_usec > std::numeric_limits<uint32_t>::max()) {
    uint64_t overflow_sec = scaled_usec / 1000000;
    scaled_usec -= overflow_sec * 1000000;
    scaled_sec += overflow_sec;
  }
  *tv_sec = int32_t(scaled_sec);
  *tv_usec = int32_t(scaled_usec);
}

}  // namespace xe
