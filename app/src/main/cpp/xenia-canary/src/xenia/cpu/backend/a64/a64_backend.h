/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_CPU_BACKEND_A64_A64_BACKEND_H_
#define XENIA_CPU_BACKEND_A64_A64_BACKEND_H_

#include <atomic>
#include <memory>

#include "xenia/base/bit_map.h"
#include "xenia/base/cvar.h"
#include "xenia/cpu/backend/backend.h"

namespace xe {
class Exception;
}  // namespace xe

namespace xe {
namespace cpu {
namespace backend {
namespace a64 {

class A64CodeCache;

typedef void* (*HostToGuestThunk)(void* target, void* arg0, void* arg1);
typedef void* (*GuestToHostThunk)(void* target, void* arg0, void* arg1);
typedef void (*ResolveFunctionThunk)();

// Place guest trampolines in an address range that the HV normally occupies.
static constexpr uint32_t GUEST_TRAMPOLINE_BASE = 0x80000000;
static constexpr uint32_t GUEST_TRAMPOLINE_END = 0x80040000;
static constexpr uint32_t GUEST_TRAMPOLINE_MIN_LEN = 8;
static constexpr uint32_t MAX_GUEST_TRAMPOLINES =
    (GUEST_TRAMPOLINE_END - GUEST_TRAMPOLINE_BASE) / GUEST_TRAMPOLINE_MIN_LEN;

#define A64_RESERVE_BLOCK_SHIFT 16
#define A64_RESERVE_NUM_ENTRIES \
  ((1024ULL * 1024ULL * 1024ULL * 4ULL) >> A64_RESERVE_BLOCK_SHIFT)

struct ReserveHelper {
  uint64_t blocks[A64_RESERVE_NUM_ENTRIES / 64];

  ReserveHelper() { memset(blocks, 0, sizeof(blocks)); }
};

struct A64BackendStackpoint {
  uint64_t host_stack_;
  unsigned guest_stack_;
  unsigned guest_return_address_;
};

enum : uint32_t {
  kA64BackendFPCRModeBit = 0,
  kA64BackendHasReserveBit = 1,
  kA64BackendNJMOn = 2,
  kA64BackendNonIEEEMode = 3,
};

// Located prior to the context register (x20) in memory.
struct A64BackendContext {
  // Scratch vectors for helper routines.
  // Using uint8_t[16] instead of NEON intrinsic types to avoid including
  // arm_neon.h in the header.
  alignas(16) uint8_t helper_scratch_v128s[4][16];
  union {
    uint64_t helper_scratch_u64s[8];
    uint32_t helper_scratch_u32s[16];
  };
  ReserveHelper* reserve_helper_;
  uint64_t cached_reserve_value_;
  uint64_t* guest_tick_count;
  A64BackendStackpoint* stackpoints;
  uint64_t cached_reserve_offset;
  uint32_t cached_reserve_bit;
  unsigned int current_stackpoint_depth;
  unsigned int fpcr_fpu;
  unsigned int fpcr_vmx;
  // bit 0 = 0 if fpcr is fpu, else it is vmx
  // bit 1 = got reserve
  unsigned int flags;
  unsigned int Ox1000;  // constant 0x1000
#if XE_PLATFORM_AX360E
  // Savestate register spill area. The guest-to-host thunk stores
  // the live JIT register state here on every transition so a savestate can
  // serialize threads without a host stack walker; the host-to-guest thunk
  // reloads it once after a restore (savestate_restore_pending).
  uint64_t saved_host_lr;
  uint64_t saved_thunk_args[3];  // x0(target), x1(arg0), x2(arg1) at entry
  uint32_t host_call_depth;
  std::atomic<uint32_t> savestate_parked;  // 1 while parked in host code
  uint32_t savestate_restore_pending;      // reload regs on next guest entry
  uint32_t savestate_replay_pc;            // guest PC to re-execute
  // Which safe point the thread parked at:
  //   1 = guest->host thunk (needs saved_gprs/saved_vecs reloaded on restore,
  //       replay PC derived from saved_host_lr),
  //   2 = guest function entry (guest state is fully synchronized into the
  //       PPCContext here, replay PC is savestate_replay_pc, no reg reload).
  uint32_t savestate_park_kind;
  // Pointer to A64Backend::g_savestate_park_flag, cached so the per-function
  // entry park check is a cheap x19-relative load instead of a 64-bit mov.
  void* savestate_park_flag_addr;
  // guest 调度器报到请求；见 Backend::guest_sched_flag。
  std::atomic<uint32_t> sched_flag;
  uint64_t saved_gprs[7];                  // x22..x28
  alignas(16) uint8_t saved_vecs[28][16];  // v4..v31
#endif
};

// Default FPCR for FPU mode (round to nearest, no flush to zero).
constexpr unsigned int DEFAULT_FPU_FPCR = 0;
// Default FPCR for VMX mode (flush to zero, preserve NaN payloads).
constexpr unsigned int DEFAULT_VMX_FPCR = (1 << 24);  // FZ

class A64Backend : public Backend {
 public:
  static constexpr uint32_t kForceReturnAddress = 0x9FFF0000u;

  explicit A64Backend();
  ~A64Backend() override;

  A64CodeCache* code_cache() const { return code_cache_.get(); }
  uintptr_t emitter_data() const { return emitter_data_; }

  HostToGuestThunk host_to_guest_thunk() const { return host_to_guest_thunk_; }
  GuestToHostThunk guest_to_host_thunk() const { return guest_to_host_thunk_; }
  ResolveFunctionThunk resolve_function_thunk() const {
    return resolve_function_thunk_;
  }
  void* synchronize_guest_and_host_stack_helper() const {
    return synchronize_guest_and_host_stack_helper_;
  }

  bool Initialize(Processor* processor) override;

  void CommitExecutableRange(uint32_t guest_low, uint32_t guest_high) override;

  std::unique_ptr<Assembler> CreateAssembler() override;

  std::unique_ptr<GuestFunction> CreateGuestFunction(Module* module,
                                                     uint32_t address) override;

  uint64_t CalculateNextHostInstruction(ThreadDebugInfo* thread_info,
                                        uint64_t current_pc) override;

  void InstallBreakpoint(Breakpoint* breakpoint) override;
  void InstallBreakpoint(Breakpoint* breakpoint, Function* fn) override;
  void UninstallBreakpoint(Breakpoint* breakpoint) override;
  void InitializeBackendContext(void* ctx) override;
  void DeinitializeBackendContext(void* ctx) override;
  void PrepareForReentry(void* ctx) override;

  A64BackendContext* BackendContextForGuestContext(void* ctx) {
    return reinterpret_cast<A64BackendContext*>(
        reinterpret_cast<intptr_t>(ctx) - sizeof(A64BackendContext));
  }

  uint32_t CreateGuestTrampoline(GuestTrampolineProc proc, void* userdata1,
                                 void* userdata2, bool long_term) override;
  void FreeGuestTrampoline(uint32_t trampoline_addr) override;
  void SetGuestRoundingMode(void* ctx, unsigned int mode) override;
  bool PopulatePseudoStacktrace(GuestPseudoStackTrace* st) override;

  void RecordMMIOExceptionForGuestInstruction(void* host_address);

#if XE_PLATFORM_AX360E
  // Savestate support: set to request every guest thread to park at
  // its next guest-to-host thunk entry (see SavestateParkHost).
  static std::atomic<uint32_t> g_savestate_park_flag;
  // Generation of the current freeze. Incremented when the park flag
  // is set and again when it is cleared; a thread that read flag=1 of an old
  // generation and reaches SavestateParkHost after the thaw returns
  // immediately instead of stranding itself.
  static std::atomic<uint32_t> g_savestate_park_gen;
  // 停靠旗标或每线程调度器旗标置位时，JIT 在 guest 安全点上调用
  // （x0 = PPCContext*）：把线程标记为已停靠并挂起它直到被恢复，
  // 然后执行调度器报到。
  static void SavestateParkHost(void* raw_context, uint32_t seen_gen);
  // 导出调用返回 guest 代码处的 guest 调度器报到。
  static void SchedCheckHost(void* raw_context);
  // 内核通过 Backend 接口读这几项。
  std::atomic<uint32_t>* savestate_park_flag() override {
    return &g_savestate_park_flag;
  }
  std::atomic<uint32_t>* savestate_park_gen() override {
    return &g_savestate_park_gen;
  }
  std::atomic<uint32_t>* guest_sched_flag(void* guest_ctx) override {
    return &BackendContextForGuestContext(guest_ctx)->sched_flag;
  }
  BackendSavestateThread savestate_thread(void* guest_ctx) override;
  // Maps a host LR captured at a guest-to-host transition back to the guest
  // PC to replay on restore; 0 if it cannot be resolved.
  uint32_t SavestateHostLrToGuestPc(uint64_t host_lr);
#endif

 private:
  static bool ExceptionCallbackThunk(Exception* ex, void* data);
  bool ExceptionCallback(Exception* ex);

  uintptr_t capstone_handle_ = 0;

  std::unique_ptr<A64CodeCache> code_cache_;
  uintptr_t emitter_data_ = 0;

  HostToGuestThunk host_to_guest_thunk_ = nullptr;
  GuestToHostThunk guest_to_host_thunk_ = nullptr;
  ResolveFunctionThunk resolve_function_thunk_ = nullptr;
  void* synchronize_guest_and_host_stack_helper_ = nullptr;

 public:
  void* try_acquire_reservation_helper_ = nullptr;
  void* reserved_store_32_helper = nullptr;
  void* reserved_store_64_helper = nullptr;

 private:
  alignas(64) ReserveHelper reserve_helper_;
  BitMap guest_trampoline_address_bitmap_;
  uint8_t* guest_trampoline_memory_ = nullptr;
};

}  // namespace a64
}  // namespace backend
}  // namespace cpu
}  // namespace xe

#endif  // XENIA_CPU_BACKEND_A64_A64_BACKEND_H_
