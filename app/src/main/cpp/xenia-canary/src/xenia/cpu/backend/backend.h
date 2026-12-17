/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_CPU_BACKEND_BACKEND_H_
#define XENIA_CPU_BACKEND_BACKEND_H_

#include <atomic>
#include <cstddef>
#include <memory>

#include "xenia/cpu/backend/machine_info.h"
#include "xenia/cpu/thread_debug_info.h"

namespace xe {
namespace cpu {
class Breakpoint;
class Function;
class GuestFunction;
class Module;
class Processor;
}  // namespace cpu
}  // namespace xe

namespace xe {
namespace cpu {
namespace backend {
static constexpr uint32_t MAX_GUEST_PSEUDO_STACKTRACE_ENTRIES = 32;

struct GuestPseudoStackTrace {
  uint32_t count;
  uint32_t truncated_flag;  // set to 1 if there were more than
                            // MAX_GUEST_PSEUDO_STACKTRACE_ENTRIES entries.
  uint32_t return_addrs[MAX_GUEST_PSEUDO_STACKTRACE_ENTRIES];
};
// JIT 为一个 guest 线程回调内核的原因。
enum class GuestHookReason : uint32_t {
  // 在 guest 安全点（函数入口、导出调用入口或返回）发现该线程的
  // 调度器旗标置位。
  kSchedCheck = 0,
  // 线程正要为 savestate 冻结停靠自己。
  kFreezePark = 1,
  // 线程从那次停靠被恢复。
  kFreezeResume = 2,
};
using GuestHook = void (*)(void* guest_ctx, uint32_t reason);

// JIT 为 guest 线程调用的宿主回调（见 GuestHookReason）。由内核安装；
// 冻结类原因只会在它装好之后给出，且从不给后端不调度的线程。
void SetGuestHook(GuestHook hook);
void RunGuestHook(void* guest_ctx, uint32_t reason);

class Assembler;
class CodeCache;
using GuestTrampolineProc = void (*)(ppc::PPCContext* context, void* userarg1,
                                     void* userarg2);
using SimpleGuestTrampolineProc = void (*)(ppc::PPCContext*);

// Savestate 协作停靠的线程侧状态(经 Backend 虚接口暴露,emulator/
// xthread 的冻结编排对后端无关)。所有指针指向该线程 BackendContext 内的
// 字段;saved_gprs/saved_vecs 是 guest->host thunk 每次转换时溢出的活跃
// JIT 寄存器(恢复时重载)。
struct BackendSavestateThread {
  std::atomic<uint32_t>* parked = nullptr;      // 1 = 停靠在 SavestateParkHost
  uint32_t* host_call_depth = nullptr;          // >0 = 经 thunk 进入宿主代码中
  uint32_t* park_kind = nullptr;                // 1 = thunk 停靠, 2 = 函数入口
  uint32_t* replay_pc = nullptr;                // 恢复时重入的 guest PC
  uint64_t* saved_host_lr = nullptr;            // thunk 返回地址(映射回 guest)
  void** park_flag_addr = nullptr;              // null = 该线程永不停靠(宿主 worker)
  uint32_t* restore_pending = nullptr;          // 恢复后首次进 guest 时重载寄存器
  uint64_t* saved_gprs = nullptr;               // 7 个
  uint8_t* saved_vecs = nullptr;                // saved_vec_count * 16
  size_t saved_vec_count = 0;
};

class Backend {
 public:
  explicit Backend();
  virtual ~Backend();

  Processor* processor() const { return processor_; }
  const MachineInfo* machine_info() const { return &machine_info_; }
  CodeCache* code_cache() const { return code_cache_; }

  // Savestate 协作停靠支持(A64 与 X64 实现)。不支持时冻结编排回退
  // 到旧的挂起+步进路径。
  virtual bool supports_savestate_park() const { return false; }
  virtual std::atomic<uint32_t>* savestate_park_flag() { return nullptr; }
  virtual std::atomic<uint32_t>* savestate_park_gen() { return nullptr; }
  // 取某线程后端上下文里的停靠字段;guest_ctx 是 PPCContext*。
  virtual BackendSavestateThread savestate_thread(void* guest_ctx) {
    return {};
  }
  // 允许该 guest 线程停靠(设置 park_flag_addr;宿主 worker 保持 null)。
  virtual void savestate_thread_set_parkable(void* guest_ctx) {}
  // JIT 在 guest 安全点检查的每线程字：非零就调用 guest 安全点钩子。
  // 没有安全点的后端里为空。
  virtual std::atomic<uint32_t>* guest_sched_flag(void* guest_ctx) {
    return nullptr;
  }
  // 把 thunk 捕获的宿主返回地址映射回 guest PC(0 = 无法解析)。
  virtual uint32_t savestate_host_lr_to_guest_pc(uint64_t host_lr) {
    return 0;
  }

  virtual bool Initialize(Processor* processor);

  virtual void* AllocThreadData();
  virtual void FreeThreadData(void* thread_data);

  virtual void CommitExecutableRange(uint32_t guest_low,
                                     uint32_t guest_high) = 0;

  virtual std::unique_ptr<Assembler> CreateAssembler() = 0;

  virtual std::unique_ptr<GuestFunction> CreateGuestFunction(
      Module* module, uint32_t address) = 0;

  // Calculates the next host instruction based on the current thread state and
  // current PC. This will look for branches and other control flow
  // instructions.
  virtual uint64_t CalculateNextHostInstruction(ThreadDebugInfo* thread_info,
                                                uint64_t current_pc) = 0;

  virtual void InstallBreakpoint(Breakpoint* breakpoint) {}
  virtual void InstallBreakpoint(Breakpoint* breakpoint, Function* fn) {}
  virtual void UninstallBreakpoint(Breakpoint* breakpoint) {}
  // ctx points to the start of a ppccontext, ctx - page_allocation_granularity
  // up until the start of ctx may be used by the backend to store whatever data
  // they want
  virtual void InitializeBackendContext(void* ctx) {}

  /*
        Free any dynamically allocated data/resources that the backendcontext
     uses
  */
  virtual void DeinitializeBackendContext(void* ctx) {}
  virtual void SetGuestRoundingMode(void* ctx, unsigned int mode) {};
  /*
        called by KeSetCurrentStackPointers in xboxkrnl_threading.cc just prior
  to calling XThread::Reenter this is an opportunity for a backend to clear any
  data related to the guest stack

        in the case of the X64 backend, it means we reset the stackpoint index
  to 0, since its a new stack and all of our old entries are invalid now

  * */
  virtual void PrepareForReentry(void* ctx) {}

  // returns true if populated st
  virtual bool PopulatePseudoStacktrace(GuestPseudoStackTrace* st) {
    return false;
  }

  virtual uint32_t CreateGuestTrampoline(GuestTrampolineProc proc,
                                         void* userdata1, void* userdata2,
                                         bool long_term = false) {
    return 0;
  }
  uint32_t CreateGuestTrampoline(void (*func)(ppc::PPCContext*),
                                 bool long_term = false) {
    return CreateGuestTrampoline(
        reinterpret_cast<GuestTrampolineProc>(reinterpret_cast<void*>(func)),
        nullptr, nullptr);
  }
  // if long-term, allocate towards the back of bitset to make allocating short
  // term ones faster
  uint32_t CreateLongTermGuestTrampoline(void (*func)(ppc::PPCContext*)) {
    return CreateGuestTrampoline(
        reinterpret_cast<GuestTrampolineProc>(reinterpret_cast<void*>(func)),
        nullptr, nullptr, true);
  }
  virtual void FreeGuestTrampoline(uint32_t trampoline_addr) {}

 protected:
  Processor* processor_ = nullptr;
  MachineInfo machine_info_;
  CodeCache* code_cache_ = nullptr;
};
/*
 * a set of guest trampolines that all have shared ownership.
 */
struct GuestTrampolineGroup
    : public std::map<SimpleGuestTrampolineProc, uint32_t> {
  Backend* const m_backend;
  xe_mutex m_mutex;

  uint32_t _NewTrampoline(SimpleGuestTrampolineProc proc, bool longterm) {
    std::lock_guard<xe_mutex> lock(m_mutex);
    auto iter = this->find(proc);
    if (iter == this->end()) {
      uint32_t new_entry = longterm
                               ? m_backend->CreateLongTermGuestTrampoline(proc)
                               : m_backend->CreateGuestTrampoline(proc);
      this->emplace_hint(iter, proc, new_entry);
      return new_entry;
    }
    return iter->second;
  }

 public:
  GuestTrampolineGroup(Backend* backend) : m_backend(backend) {}
  ~GuestTrampolineGroup() {
    std::lock_guard<xe_mutex> lock(m_mutex);
    for (auto&& entry : *this) {
      m_backend->FreeGuestTrampoline(entry.second);
    }
  }

  uint32_t NewLongtermTrampoline(SimpleGuestTrampolineProc proc) {
    return _NewTrampoline(proc, true);
  }
  uint32_t NewTrampoline(SimpleGuestTrampolineProc proc) {
    return _NewTrampoline(proc, false);
  }
};

}  // namespace backend
}  // namespace cpu
}  // namespace xe

#endif  // XENIA_CPU_BACKEND_BACKEND_H_
