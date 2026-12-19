/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2015 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XBOXKRNL_XBOXKRNL_THREADING_H_
#define XENIA_KERNEL_XBOXKRNL_XBOXKRNL_THREADING_H_

#include <functional>

#include "xenia/kernel/util/shim_utils.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
struct X_KEVENT;
struct X_KTIMER;

namespace xboxkrnl {

uint32_t xeNtSetEvent(uint32_t handle, xe::be<uint32_t>* previous_state_ptr);

uint32_t xeNtClearEvent(uint32_t handle);

uint32_t xeNtWaitForMultipleObjectsEx(uint32_t count, xe::be<uint32_t>* handles,
                                      uint32_t wait_type, uint32_t wait_mode,
                                      uint32_t alertable,
                                      uint64_t* timeout_ptr);

uint32_t xeKeWaitForSingleObject(void* object_ptr, uint32_t wait_reason,
                                 uint32_t processor_mode, uint32_t alertable,
                                 uint64_t* timeout_ptr);

uint32_t NtWaitForSingleObjectEx(uint32_t object_handle, uint32_t wait_mode,
                                 uint32_t alertable, uint64_t* timeout_ptr);

uint32_t xeKeSetEvent(X_KEVENT* event_ptr, uint32_t increment, uint32_t wait);

uint32_t KeDelayExecutionThread(uint32_t processor_mode, uint32_t alertable,
                                uint64_t* interval_ptr,
                                cpu::ppc::PPCContext* ctx);

uint32_t ExCreateThread(xe::be<uint32_t>* handle_ptr, uint32_t stack_size,
                        xe::be<uint32_t>* thread_id_ptr,
                        uint32_t xapi_thread_startup, uint32_t start_address,
                        uint32_t start_context, uint32_t creation_flags);

uint32_t ExTerminateThread(uint32_t exit_code);

uint32_t NtResumeThread(uint32_t handle, uint32_t* suspend_count_ptr);

uint32_t NtClose(uint32_t handle);
void xeKeInitializeApc(XAPC* apc, uint32_t thread_ptr, uint32_t kernel_routine,
                       uint32_t rundown_routine, uint32_t normal_routine,
                       uint32_t apc_mode, uint32_t normal_context);
uint32_t xeKeInsertQueueApc(XAPC* apc, uint32_t arg1, uint32_t arg2,
                            uint32_t priority_increment,
                            cpu::ppc::PPCContext* context);
// |apc_mode| 选 APC 链（0 内核，1 用户）。|internal_apc| 标记 xenia 自己
// 入队的 APC（I/O 完成）：xeDeliverApcs 允许它在两种模式下都结束等待，
// 正如它在真机上本来就是内核 APC。
// |completion| 非空时，这个 APC 的例程跑完之后（或者随线程的撤销一起
// 丢掉时）调用它一次。
uint32_t xeNtQueueApcThread(
    uint32_t thread_handle, uint32_t apc_routine, uint32_t apc_routine_context,
    uint32_t arg1, uint32_t arg2, cpu::ppc::PPCContext* context,
    uint32_t apc_mode = 1, bool internal_apc = false,
    std::function<void()> completion = nullptr,
    uint32_t* out_apc_ptr = nullptr);
// 把还排在 |thread| 的 APC 链上、没跑的那个 XAPC 摘掉：释放它、调它的收尾
// 回调。它已经不在链上（正在跑或者已经跑完）时什么也不做，返回 false。
bool xeRemoveQueuedApc(XThread* thread, uint32_t apc_ptr,
                       cpu::ppc::PPCContext* context);
// 没有 ThreadState 的宿主线程（POSIX 上定时器回调所在的定时器线程、I/O
// 完成线程）入队 APC 时借用的 guest 上下文；分配不出来时返回空。
cpu::ppc::PPCContext* xeHostThreadContext(KernelState* kernel_state);
void xeKfLowerIrql(PPCContext* ctx, unsigned char new_irql);
unsigned char xeKfRaiseIrql(PPCContext* ctx, unsigned char new_irql);

// 在调用线程上以 DISPATCH_LEVEL 跑一个 DPC 例程，参数同例程的原型：KDPC、
// DeferredContext、SystemArgument1、SystemArgument2。已经在 DPC 里（例程里
// 再入队、当场跑）就不再套一层。KeInsertQueueDpc 的当场执行和定时器 DPC
// 共用它。
void xeKeRunDpcRoutine(cpu::ppc::PPCContext* ppc_context,
                       cpu::ThreadState* thread_state, uint32_t dpc_ptr,
                       uint32_t routine, uint32_t context, uint32_t arg1,
                       uint32_t arg2);
// KeSetTimer / KeSetTimerEx：|due_time| 是整个 64 位的 DueTime（相对时间是负
// 的，按中断时间算；绝对时间是系统时间），|dpc_ptr| 可以是 0。返回调用之前
// 定时器是不是在表里。
uint32_t xeKeSetTimer(X_KTIMER* timer, int64_t due_time, uint32_t period_ms,
                      uint32_t dpc_ptr);

void xeKeKfReleaseSpinLock(PPCContext* ctx, X_KSPINLOCK* lock,
                           uint32_t old_irql, bool change_irql = true);
uint32_t xeKeKfAcquireSpinLock(PPCContext* ctx, X_KSPINLOCK* lock,
                               bool change_irql = true);

X_STATUS xeProcessUserApcs(PPCContext* ctx);
X_STATUS xeProcessKernelApcs(PPCContext* ctx);
// 跑调用线程的一次可警醒等待可以投递的东西：processor_mode 是线程请求
// 的等待模式。等待必须结束时返回 X_STATUS_USER_APC，等待继续时返回
// X_STATUS_SUCCESS（只跑了内核 APC，或这个等待模式什么都不投递）。
X_STATUS xeDeliverApcs(PPCContext* ctx, uint32_t processor_mode);

void xeRundownApcs(PPCContext* ctx);
uint32_t xeKeGetCurrentProcessType(PPCContext* context);
void xeKeSetCurrentProcessType(uint32_t type, PPCContext* context);

enum CreateThreadFlags : uint32_t {
  ThreadInitiallySuspended = 0x00000001,
  SystemThread = 0x00000002,
  TLSStatic = 0x00000008,
  PriorityClass1 = 0x00000020,
  PriorityClass2 = 0x00000040,
  ReturnKThreadPtr = 0x00000080,
  TitleExecutionThread = 0x00000100,
  Hidden = 0x00000400,
  AffinityCpu0 = 0x01000000,
  AffinityCpu1 = 0x02000000,
  AffinityCpu2 = 0x04000000,
  AffinityCpu3 = 0x08000000,
  AffinityCpu4 = 0x10000000,
  AffinityCpu5 = 0x20000000,
};

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XBOXKRNL_XBOXKRNL_THREADING_H_
