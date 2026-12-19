/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_CLOCK_H_
#define XENIA_BASE_CLOCK_H_

#include <chrono>
#include <cstdint>

#include "xenia/base/cvar.h"
#include "xenia/base/platform.h"

#if XE_ARCH_AMD64 || XE_ARCH_ARM64
#define XE_CLOCK_RAW_AVAILABLE 1
#endif

DECLARE_bool(clock_no_scaling);
DECLARE_bool(clock_source_raw);

namespace xe {

// chrono APIs in xenia/base/chrono.h are preferred

class Clock {
 public:
  // 真机时钟中断的周期，按真机的时基测得（睡 16 拍用了 15.958ms）。
  // 内核每拍给 interrupt time 加 1ms；睡眠和等待超时都在拍边界结束；
  // 调度器按拍扣 quantum。
  static constexpr uint64_t kGuestClockTickNs = 997350;

  // Host ticks-per-second. Generally QueryHostTickFrequency should be used.
  // Either from platform suplied time source or from hardware directly.
  static uint64_t host_tick_frequency_platform();
#if XE_CLOCK_RAW_AVAILABLE
  XE_NOINLINE
  static uint64_t host_tick_frequency_raw();
#endif
  // Host tick count. Generally QueryHostTickCount() should be used.
  static uint64_t host_tick_count_platform();
#if XE_CLOCK_RAW_AVAILABLE
  // chrispy: the way msvc was ordering the branches was causing rdtsc to be
  // speculatively executed each time the branch history was lost
  XE_NOINLINE
  static uint64_t host_tick_count_raw();
#endif

  // Queries the host tick frequency.
  static uint64_t QueryHostTickFrequency();
  // Queries the current host tick count.
  static uint64_t QueryHostTickCount();
  // Host time, in FILETIME format.
  static uint64_t QueryHostSystemTime();
  // 同上，但取自不会旧到一整个宿主定时器节拍的时钟源。
  static uint64_t QueryHostSystemTimePrecise();
  // Queries the milliseconds since the host began.
  static uint64_t QueryHostUptimeMillis();

  static uint64_t QueryHostInterruptTime();

  // Guest time scalar.
  static double guest_time_scalar();
  // Sets the guest time scalar, adjusting tick and wall clock speed.
  // Ex: 1x=normal, 2x=double speed, 1/2x=half speed.
  static void set_guest_time_scalar(double scalar);

  // Freezes the guest wall/interrupt clock accumulation (the guest
  // experiences a pause as zero elapsed time). Without this a menu pause
  // makes the guest clock jump by the pause duration, breaking FMV A/V
  // sync and time-based game logic after the resume.
  static void PauseGuestClock();
  static void ResumeGuestClock();
  // 客户机时钟正停着（两次调用之间）。靠自己的线程按客户机时间到期的东西
  // 在这期间什么都不能推进。
  static bool guest_clock_paused();
  // Savestate support: capture the accumulated guest tick counter
  // and the guest interrupt time, and rewind both on restore, so time-based
  // guest state (deadlines, fence watchdogs, animation clocks) resumes from
  // the save-time instant instead of jumping forward by the whole save->
  // load play session. Returns false when the clock runs unscaled/host-
  // driven and cannot be rewound.
  static bool SaveGuestClockTicks(uint64_t* out_ticks,
                                  uint64_t* out_interrupt_time);
  static bool RestoreGuestClockTicks(uint64_t ticks, uint64_t interrupt_time);
  // Get the tick ration between host and guest including time scaling if set.
  static std::pair<uint64_t, uint64_t> guest_tick_ratio();
  // Guest ticks-per-second.
  static uint64_t guest_tick_frequency();
  // Sets the guest ticks-per-second.
  static void set_guest_tick_frequency(uint64_t frequency);
  // Time based used for the guest system time.
  static uint64_t guest_system_time_base();
  // Sets the guest time base, used for computing the system time.
  // By default this is the current system time.
  static void set_guest_system_time_base(uint64_t time_base);

  // Queries the current guest tick count, accounting for frequency adjustment
  // and scaling.
  static uint64_t QueryGuestTickCount();

  static uint64_t* GetGuestTickCountPointer();
  // Queries the guest time, in FILETIME format, accounting for scaling.
  static uint64_t QueryGuestSystemTime();
  // Queries the milliseconds since the guest began, accounting for scaling.
  static uint32_t QueryGuestUptimeMillis();

  static uint64_t QueryGuestInterruptTime();
  // KeQueryInterruptTime 一拍走 10000（1ms），这是此刻的拍号。
  static uint64_t QueryGuestInterruptTickCount() {
    return QueryGuestInterruptTime() / 10000;
  }
  // 中断时间第一次报出第 |tick_index| 拍的宿主时刻（steady clock 纳秒）。
  // 时钟停着时它不会到来。
  static uint64_t GuestInterruptTickTimeNs(uint64_t tick_index);

  // Sets the system time of the guest.
  static void SetGuestSystemTime(uint64_t system_time);

  // Scales a time duration in milliseconds, from guest time.
  static uint32_t ScaleGuestDurationMillis(uint32_t guest_ms);
  // Scales a time duration in 100ns ticks like FILETIME, from guest time.
  static int64_t ScaleGuestDurationFileTime(int64_t guest_file_time);
  // Scales a time duration represented as a timeval, from guest time.
  static void ScaleGuestDurationTimeval(int32_t* tv_sec, int32_t* tv_usec);
};

}  // namespace xe

#endif  // XENIA_BASE_CLOCK_H_
