/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/cpu/backend/backend.h"

#include <atomic>
#include <cstring>

namespace xe {
namespace cpu {
namespace backend {
namespace {
std::atomic<GuestHook> g_guest_hook{nullptr};
}  // namespace

void SetGuestHook(GuestHook hook) {
  g_guest_hook.store(hook, std::memory_order_release);
}

void RunGuestHook(void* guest_ctx, uint32_t reason) {
  auto hook = g_guest_hook.load(std::memory_order_acquire);
  if (hook) {
    hook(guest_ctx, reason);
  }
}

Backend::Backend() { std::memset(&machine_info_, 0, sizeof(machine_info_)); }
Backend::~Backend() = default;

bool Backend::Initialize(Processor* processor) {
  processor_ = processor;
  return true;
}

void* Backend::AllocThreadData() { return nullptr; }

void Backend::FreeThreadData(void* thread_data) {}

}  // namespace backend
}  // namespace cpu
}  // namespace xe
