/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/base/atomic.h"
#include "xenia/base/clock.h"
#include "xenia/base/platform.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xsemaphore.h"
#include "xenia/kernel/xscheduler.h"
#include "xenia/kernel/xthread.h"
#include "xenia/kernel/xtimer.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

// r13 + 0x100: pointer to thread local state
// Thread local state:
//   0x058: kernel time
//   0x14C: thread id
//   0x150: if >0 then error states don't get set
//   0x160: last error

// GetCurrentThreadId:
// lwz       r11, 0x100(r13)
// lwz       r3, 0x14C(r11)

// RtlGetLastError:
// lwz r11, 0x150(r13)
// if (r11 == 0) {
//   lwz r11, 0x100(r13)
//   stw r3, 0x160(r11)
// }

// RtlSetLastError:
// lwz r11, 0x150(r13)
// if (r11 == 0) {
//   lwz r11, 0x100(r13)
//   stw r3, 0x160(r11)
// }

// RtlSetLastNTError:
// r3 = RtlNtStatusToDosError(r3)
// lwz r11, 0x150(r13)
// if (r11 == 0) {
//   lwz r11, 0x100(r13)
//   stw r3, 0x160(r11)
// }

template <typename T>
object_ref<T> LookupNamedObject(KernelState* kernel_state,
                                uint32_t obj_attributes_ptr) {
  // If the name exists and its type matches, we can return that (ref+1)
  // with a success of NAME_EXISTS.
  // If the name exists and its type doesn't match, we do NAME_COLLISION.
  // Otherwise, we add like normal.
  if (!obj_attributes_ptr) {
    return nullptr;
  }
  auto obj_attributes =
      kernel_state->memory()->TranslateVirtual<X_OBJECT_ATTRIBUTES*>(
          obj_attributes_ptr);
  assert_true(obj_attributes->name_ptr != 0);
  auto name = util::TranslateAnsiStringAddress(kernel_state->memory(),
                                               obj_attributes->name_ptr);
  if (!name.empty()) {
    X_HANDLE handle = X_INVALID_HANDLE_VALUE;
    X_RESULT result =
        kernel_state->object_table()->GetObjectByName(name, &handle);
    if (XSUCCEEDED(result)) {
      // Found something! It's been retained, so return.
      auto obj = kernel_state->object_table()->LookupObject<T>(handle);
      if (obj) {
        // The caller will do as it likes.
        obj->ReleaseHandle();
        return obj;
      }
    }
  }
  return nullptr;
}

inline const std::map<uint32_t, std::string> ex_thread_flag_map = {
    {ThreadInitiallySuspended, "Thread Initially Suspended"},
    {SystemThread, "Guest Created System Thread"},
    {TLSStatic, "TLS Static"},
    {PriorityClass1, "Thread Priority Class 1"},
    {PriorityClass2, "Thread Priority Class 2"},
    {ReturnKThreadPtr, "Return Kthread Ptr"},
    {TitleExecutionThread, "Title Execution Thread"},
    {Hidden, "Hide From Debug List"},
    {AffinityCpu0, "Thread Starts At Cpu 1"},
    {AffinityCpu1, "Thread Starts At Cpu 2"},
    {AffinityCpu2, "Thread Starts At Cpu 3"},
    {AffinityCpu3, "Thread Starts At Cpu 4"},
    {AffinityCpu4, "Thread Starts At Cpu 5"},
    {AffinityCpu5, "Thread Starts At Cpu 6"}};

uint32_t ExCreateThread(xe::be<uint32_t>* handle_ptr, uint32_t stack_size,
                        xe::be<uint32_t>* thread_id_ptr,
                        uint32_t xapi_thread_startup, uint32_t start_address,
                        uint32_t start_context, uint32_t creation_flags) {
  // Invalid Link
  // http://jafile.com/uploads/scoop/main.cpp.txt
  // DWORD
  // LPHANDLE Handle,
  // DWORD    StackSize,
  // LPDWORD  ThreadId,
  // LPVOID   XapiThreadStartup, ?? often 0
  // LPVOID   StartAddress,
  // LPVOID   StartContext,
  // DWORD    CreationFlags // 0x80?

  std::string summary = "ExCreateThread Active:";
  uint32_t unused_flag = creation_flags;

  for (const auto& entry : ex_thread_flag_map) {
    if (creation_flags & entry.first) {
      summary += fmt::format(" {},", entry.second);
      unused_flag &= ~entry.first;
    }
  }
  if (unused_flag) {
    summary += fmt::format(" Unk flag: {:08X}", unused_flag);
  }
  XELOGD("{}", summary);

  uint32_t thread_process = (creation_flags & SystemThread)
                                ? kernel_state()->GetSystemProcess()
                                : kernel_state()->GetTitleProcess();
  X_KPROCESS* target_process =
      kernel_state()->memory()->TranslateVirtual<X_KPROCESS*>(thread_process);
  // Inherit default stack size
  uint32_t actual_stack_size = stack_size;

  if (actual_stack_size == 0) {
    actual_stack_size = target_process->kernel_stack_size;
  }

  // Stack must be aligned to 16kb pages
  actual_stack_size =
      std::max((uint32_t)0x4000, ((actual_stack_size + 0xFFF) & 0xFFFFF000));

  auto thread = object_ref<XThread>(new XThread(
      kernel_state(), actual_stack_size, xapi_thread_startup, start_address,
      start_context, creation_flags, true, false, thread_process));

  X_STATUS result = thread->Create();
  if (XFAILED(result)) {
    // Failed!
    XELOGE("Thread creation failed: {:08X}", result);
    return result;
  }

  if (XSUCCEEDED(result)) {
    if (handle_ptr) {
      if (creation_flags & ReturnKThreadPtr) {
        *handle_ptr = thread->guest_object();
      } else {
        *handle_ptr = thread->handle();
      }
    }
    if (thread_id_ptr) {
      *thread_id_ptr = thread->thread_id();
    }
  }
  return result;
}

dword_result_t ExCreateThread_entry(lpdword_t handle_ptr, dword_t stack_size,
                                    lpdword_t thread_id_ptr,
                                    dword_t xapi_thread_startup,
                                    lpvoid_t start_address,
                                    lpvoid_t start_context,
                                    dword_t creation_flags) {
  return ExCreateThread(handle_ptr, stack_size, thread_id_ptr,
                        xapi_thread_startup, start_address, start_context,
                        creation_flags);
}
DECLARE_XBOXKRNL_EXPORT1(ExCreateThread, kThreading, kImplemented);

uint32_t ExTerminateThread(uint32_t exit_code) {
  XThread* thread = XThread::GetCurrentThread();

  // NOTE: this kills us right now. We won't return from it.
  return thread->Exit(exit_code);
}

dword_result_t ExTerminateThread_entry(dword_t exit_code) {
  return ExTerminateThread(exit_code);
}
DECLARE_XBOXKRNL_EXPORT1(ExTerminateThread, kThreading, kImplemented);

uint32_t NtResumeThread(uint32_t handle, uint32_t* suspend_count_ptr) {
  X_RESULT result = X_STATUS_INVALID_HANDLE;
  uint32_t suspend_count = 0;

  auto thread = kernel_state()->object_table()->LookupObject<XThread>(handle);

  if (thread) {
    if (thread->type() == XObject::Type::Thread) {
      result = thread->Resume(&suspend_count);
    } else {
      return X_STATUS_OBJECT_TYPE_MISMATCH;
    }
  } else {
    return X_STATUS_INVALID_HANDLE;
  }
  if (suspend_count_ptr) {
    *suspend_count_ptr = suspend_count;
  }

  return result;
}

dword_result_t NtResumeThread_entry(dword_t handle,
                                    lpdword_t suspend_count_ptr) {
  uint32_t suspend_count =
      suspend_count_ptr ? static_cast<uint32_t>(*suspend_count_ptr) : 0u;

  const X_RESULT result =
      NtResumeThread(handle, suspend_count_ptr ? &suspend_count : nullptr);

  if (suspend_count_ptr) {
    *suspend_count_ptr = suspend_count;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtResumeThread, kThreading, kImplemented);

dword_result_t KeResumeThread_entry(pointer_t<X_KTHREAD> thread_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  uint32_t previous_suspend_count = 0;
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);
  if (thread) {
    result = thread->Resume(&previous_suspend_count);
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  // 同 NtResumeThread：返回值是之前的挂起计数。
  return result == X_STATUS_SUCCESS ? previous_suspend_count : 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeResumeThread, kThreading, kImplemented);

dword_result_t NtSuspendThread_entry(dword_t handle,
                                     lpdword_t suspend_count_ptr,
                                     const ppc_context_t& context) {
  X_RESULT result = X_STATUS_SUCCESS;
  uint32_t suspend_count = 0;

  auto thread = kernel_state()->object_table()->LookupObject<XThread>(handle);

  if (thread) {
    if (thread->type() == XObject::Type::Thread) {
      if (!thread->guest_object<X_KTHREAD>()->terminated) {
        // 挂起调用线程会让它停靠到被恢复为止；这次调用不会返回。
        result = thread->Suspend(&suspend_count);
      } else {
        return X_STATUS_THREAD_IS_TERMINATING;
      }
    } else {
      return X_STATUS_OBJECT_TYPE_MISMATCH;
    }
  } else {
    return X_STATUS_INVALID_HANDLE;
  }

  if (suspend_count_ptr) {
    *suspend_count_ptr = suspend_count;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtSuspendThread, kThreading, kImplemented);

dword_result_t KeSuspendThread_entry(pointer_t<X_KTHREAD> kthread,
                                     const ppc_context_t& context) {
  auto thread = XObject::GetNativeObject<XThread>(context->kernel_state,
                                                  kthread, ThreadObject);
  uint32_t suspend_count_out = 0;

  if (thread) {
    suspend_count_out = thread->suspend_count();

    uint32_t discarded_new_suspend_count = 0;
    thread->Suspend(&discarded_new_suspend_count);
  }

  return suspend_count_out;
}
DECLARE_XBOXKRNL_EXPORT1(KeSuspendThread, kThreading, kImplemented);

void KeSetCurrentStackPointers_entry(lpvoid_t stack_ptr,
                                     pointer_t<X_KTHREAD> thread,
                                     lpvoid_t stack_alloc_base,
                                     lpvoid_t stack_base, lpvoid_t stack_limit,
                                     const ppc_context_t& context) {
  auto current_thread = XThread::GetCurrentThread();

  auto pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  // also supposed to load msr mask, and the current msr with that, and store
  thread->stack_alloc_base = stack_alloc_base.value();
  thread->stack_base = stack_base.value();
  thread->stack_limit = stack_limit.value();
  pcr->stack_base_ptr = stack_base.guest_address();
  pcr->stack_end_ptr = stack_limit.guest_address();
  context->r[1] = stack_ptr.guest_address();

  // If a fiber is set, and the thread matches, reenter to avoid issues with
  // host stack overflowing.
  if (thread->fiber_ptr &&
      current_thread->guest_object() == thread.guest_address()) {
    context->processor->backend()->PrepareForReentry(context.value());
    current_thread->Reenter(static_cast<uint32_t>(context->lr));
  }
}
DECLARE_XBOXKRNL_EXPORT2(KeSetCurrentStackPointers, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t KeSetAffinityThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                         dword_t affinity,
                                         lpdword_t previous_affinity_ptr) {
  // The Xbox 360, according to disassembly of KeSetAffinityThread, unlike
  // Windows NT, stores the previous affinity via the pointer provided as an
  // argument, not in the return value - the return value is used for the
  // result.
  if (xe::kernel::SchedulerTraceEnabled()) {
    XELOGI("sched: KeSetAffinityThread({:08X}, {:08X})", thread_ptr.guest_address(),
           affinity.value());
  }
  if (!affinity) {
    return X_STATUS_INVALID_PARAMETER;
  }
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);
  if (!thread) {
    XELOGW(
        "KeSetAffinityThread: guest thread pointer {:08X} did not resolve to "
        "an XThread; returning STATUS_INVALID_HANDLE",
        thread_ptr.guest_address());
    return X_STATUS_INVALID_HANDLE;
  }
  if (previous_affinity_ptr) {
    *previous_affinity_ptr = uint32_t(1) << thread->active_cpu();
  }
  thread->SetAffinity(affinity);
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetAffinityThread, kThreading, kImplemented);

dword_result_t KeQueryBasePriorityThread_entry(
    pointer_t<X_KTHREAD> thread_ptr) {
  int32_t increment = 0;

  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);
  if (thread) {
    increment = thread->QueryBasePriority();
  }

  return increment;
}
DECLARE_XBOXKRNL_EXPORT1(KeQueryBasePriorityThread, kThreading, kImplemented);

dword_result_t KeSetBasePriorityThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                             dword_t increment) {
  int32_t previous_increment = 0;
  auto thread = XObject::GetNativeObject<XThread>(kernel_state(), thread_ptr,
                                                  ThreadObject);

  if (thread) {
    previous_increment =
        thread->SetBasePriority(static_cast<int32_t>(uint32_t(increment)));
  }

  return previous_increment;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetBasePriorityThread, kThreading, kImplemented);

dword_result_t KeSetDisableBoostThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                             dword_t disabled) {
  // supposed to acquire dispatcher lock + a prcb lock, all just to exchange
  // this char there is no other special behavior going on in this function,
  // just acquiring locks to do this exchange
  auto old_boost_disabled =
      reinterpret_cast<std::atomic_uint8_t*>(&thread_ptr->boost_disabled)
          ->exchange(static_cast<uint8_t>(disabled));

  return old_boost_disabled;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetDisableBoostThread, kThreading, kImplemented);

uint32_t xeKeGetCurrentProcessType(cpu::ppc::PPCContext* context) {
  auto pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);

  if (!pcr->prcb_data.dpc_active) {
    return context->TranslateVirtual(pcr->prcb_data.current_thread)
        ->process_type;
  }
  return pcr->processtype_value_in_dpc;
}
void xeKeSetCurrentProcessType(uint32_t type, cpu::ppc::PPCContext* context) {
  auto pcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  if (pcr->prcb_data.dpc_active) {
    pcr->processtype_value_in_dpc = type;
  }
}

dword_result_t KeGetCurrentProcessType_entry(const ppc_context_t& context) {
  return xeKeGetCurrentProcessType(context);
}
DECLARE_XBOXKRNL_EXPORT2(KeGetCurrentProcessType, kThreading, kImplemented,
                         kHighFrequency);

void KeSetCurrentProcessType_entry(dword_t type, const ppc_context_t& context) {
  xeKeSetCurrentProcessType(type, context);
}
DECLARE_XBOXKRNL_EXPORT1(KeSetCurrentProcessType, kThreading, kImplemented);

dword_result_t KeQueryPerformanceFrequency_entry() {
  uint64_t result = Clock::guest_tick_frequency();
  return static_cast<uint32_t>(result);
}
DECLARE_XBOXKRNL_EXPORT2(KeQueryPerformanceFrequency, kThreading, kImplemented,
                         kHighFrequency);

uint32_t KeDelayExecutionThread(uint32_t processor_mode, uint32_t alertable,
                                uint64_t* interval_ptr,
                                cpu::ppc::PPCContext* ctx) {
  XThread* thread = XThread::GetCurrentThread();

  if (alertable) {
    // 延迟开始前先投递挂起的 APC：内核 APC 不论请求的是哪种模式都投递，
    // 用户 APC 只在用户模式的延迟里投递。
    X_STATUS stat = xeDeliverApcs(ctx, processor_mode);
    if (stat == X_STATUS_USER_APC) {
      return stat;
    }
  }
  X_STATUS result = thread->Delay(processor_mode, alertable, *interval_ptr);

  if (result == X_STATUS_USER_APC) {
    xeProcessUserApcs(ctx);
  }

  return result;
}

dword_result_t KeDelayExecutionThread_entry(dword_t processor_mode,
                                            dword_t alertable,
                                            lpqword_t interval_ptr,
                                            const ppc_context_t& context) {
  uint64_t interval = interval_ptr ? static_cast<uint64_t>(*interval_ptr) : 0u;
  return KeDelayExecutionThread(processor_mode, alertable,
                                interval_ptr ? &interval : nullptr, context);
}
DECLARE_XBOXKRNL_EXPORT3(KeDelayExecutionThread, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

dword_result_t NtYieldExecution_entry() {
  XThread::GetCurrentThread()->YieldExecution();
  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(NtYieldExecution, kThreading, kImplemented,
                         kHighFrequency);

void KeQuerySystemTime_entry(lpqword_t time_ptr, const ppc_context_t& ctx) {
  if (time_ptr) {
    // update the timestamp bundle to the time we queried.
    // this is a race, but i don't of any sw that requires it, it just seems
    // like we ought to keep it consistent with ketimestampbundle in case
    // something uses this function, but also reads it directly
    uint32_t ts_bundle = ctx->kernel_state->GetKeTimestampBundle();
    uint64_t time = Clock::QueryGuestSystemTime();
    // todo: cmpxchg?
    xe::store_and_swap<uint64_t>(
        &ctx->TranslateVirtual<X_TIME_STAMP_BUNDLE*>(ts_bundle)->system_time,
        time);
    *time_ptr = time;
  }
}
DECLARE_XBOXKRNL_EXPORT1(KeQuerySystemTime, kThreading, kImplemented);

// https://msdn.microsoft.com/en-us/library/ms686801
dword_result_t KeTlsAlloc_entry(const ppc_context_t& context) {
  uint32_t slot = kernel_state()->AllocateTLS(context);
  XThread::GetCurrentThread()->SetTLSValue(slot, 0);

  return slot;
}
DECLARE_XBOXKRNL_EXPORT1(KeTlsAlloc, kThreading, kImplemented);

// https://msdn.microsoft.com/en-us/library/ms686804
dword_result_t KeTlsFree_entry(dword_t tls_index,
                               const ppc_context_t& context) {
  if (tls_index == X_TLS_OUT_OF_INDEXES) {
    return 0;
  }

  kernel_state()->FreeTLS(context, tls_index);
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(KeTlsFree, kThreading, kImplemented);

// https://msdn.microsoft.com/en-us/library/ms686812
dword_result_t KeTlsGetValue_entry(dword_t tls_index) {
  // xboxkrnl doesn't actually have an error branch - it always succeeds, even
  // if it overflows the TLS.
  uint32_t value = 0;
  if (XThread::GetCurrentThread()->GetTLSValue(tls_index, &value)) {
    return value;
  }

  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(KeTlsGetValue, kThreading, kImplemented,
                         kHighFrequency);

// https://msdn.microsoft.com/en-us/library/ms686818
dword_result_t KeTlsSetValue_entry(dword_t tls_index, dword_t tls_value) {
  // xboxkrnl doesn't actually have an error branch - it always succeeds, even
  // if it overflows the TLS.
  if (XThread::GetCurrentThread()->SetTLSValue(tls_index, tls_value)) {
    return 1;
  }

  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeTlsSetValue, kThreading, kImplemented);

void KeInitializeEvent_entry(pointer_t<X_KEVENT> event_ptr, dword_t event_type,
                             dword_t initial_state) {
  event_ptr.Zero();
  event_ptr->header.type = static_cast<X_OBJECT_TYPES>(event_type.value());
  event_ptr->header.signal_state = initial_state.value();
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return;
  }
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeEvent, kThreading, kImplemented);

uint32_t xeKeSetEvent(X_KEVENT* event_ptr, uint32_t increment, uint32_t wait) {
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return 0;
  }

  return ev->Set(increment, !!wait);
}

dword_result_t KeSetEvent_entry(pointer_t<X_KEVENT> event_ptr,
                                dword_t increment, dword_t wait) {
  return xeKeSetEvent(event_ptr, increment, wait);
}
DECLARE_XBOXKRNL_EXPORT2(KeSetEvent, kThreading, kImplemented, kHighFrequency);

dword_result_t KePulseEvent_entry(pointer_t<X_KEVENT> event_ptr,
                                  dword_t increment, dword_t wait) {
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return 0;
  }

  return ev->Pulse(increment, !!wait);
}
DECLARE_XBOXKRNL_EXPORT2(KePulseEvent, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t KeResetEvent_entry(pointer_t<X_KEVENT> event_ptr) {
  auto ev = XObject::GetNativeObject<XEvent>(kernel_state(), event_ptr,
                                             event_ptr->header.type);
  if (!ev) {
    assert_always();
    return 0;
  }

  return ev->Reset();
}
DECLARE_XBOXKRNL_EXPORT1(KeResetEvent, kThreading, kImplemented);

dword_result_t NtCreateEvent_entry(
    lpdword_t handle_ptr, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes_ptr,
    dword_t event_type, dword_t initial_state) {
  // Check for an existing timer with the same name.
  auto existing_object =
      LookupNamedObject<XEvent>(kernel_state(), obj_attributes_ptr);
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Event) {
      if (handle_ptr) {
        existing_object->RetainHandle();
        *handle_ptr = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto ev = object_ref<XEvent>(new XEvent(kernel_state()));
  ev->Initialize(!event_type, !!initial_state);

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes_ptr) {
    ev->SetAttributes(obj_attributes_ptr);
  }

  if (handle_ptr) {
    *handle_ptr = ev->handle();
  }
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateEvent, kThreading, kImplemented);

uint32_t xeNtSetEvent(uint32_t handle, xe::be<uint32_t>* previous_state_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    // d3 ros does this
    if (ev->type() != XObject::Type::Event) {
      return X_STATUS_OBJECT_TYPE_MISMATCH;
    }
    int32_t was_signalled = ev->Set(0, false);
    if (previous_state_ptr) {
      *previous_state_ptr = static_cast<uint32_t>(was_signalled);
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

dword_result_t NtSetEvent_entry(dword_t handle, lpdword_t previous_state_ptr) {
  return xeNtSetEvent(handle, previous_state_ptr);
}
DECLARE_XBOXKRNL_EXPORT2(NtSetEvent, kThreading, kImplemented, kHighFrequency);

dword_result_t NtPulseEvent_entry(dword_t handle,
                                  lpdword_t previous_state_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    int32_t was_signalled = ev->Pulse(0, false);
    if (previous_state_ptr) {
      *previous_state_ptr = static_cast<uint32_t>(was_signalled);
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT2(NtPulseEvent, kThreading, kImplemented,
                         kHighFrequency);
dword_result_t NtQueryEvent_entry(dword_t handle, lpdword_t out_struc) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    uint32_t type_tmp, state_tmp;

    ev->Query(&type_tmp, &state_tmp);

    out_struc[0] = type_tmp;
    out_struc[1] = state_tmp;
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT2(NtQueryEvent, kThreading, kImplemented,
                         kHighFrequency);
uint32_t xeNtClearEvent(uint32_t handle) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto ev = kernel_state()->object_table()->LookupObject<XEvent>(handle);
  if (ev) {
    ev->Reset();
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

dword_result_t NtClearEvent_entry(dword_t handle) {
  return xeNtClearEvent(handle);
}
DECLARE_XBOXKRNL_EXPORT2(NtClearEvent, kThreading, kImplemented,
                         kHighFrequency);

// https://msdn.microsoft.com/en-us/library/windows/hardware/ff552150(v=vs.85).aspx
void KeInitializeSemaphore_entry(pointer_t<X_KSEMAPHORE> semaphore_ptr,
                                 dword_t count, dword_t limit) {
  semaphore_ptr->header.type = SemaphoreObject;
  semaphore_ptr->header.signal_state = (uint32_t)count;
  semaphore_ptr->limit = (uint32_t)limit;

  auto sem = XObject::GetNativeObject<XSemaphore>(kernel_state(), semaphore_ptr,
                                                  SemaphoreObject);
  if (!sem) {
    assert_always();
    return;
  }
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeSemaphore, kThreading, kImplemented);

uint32_t xeKeReleaseSemaphore(X_KSEMAPHORE* semaphore_ptr, uint32_t increment,
                              uint32_t adjustment, uint32_t wait) {
  auto sem = XObject::GetNativeObject<XSemaphore>(kernel_state(), semaphore_ptr,
                                                  SemaphoreObject);
  if (!sem) {
    assert_always();
    return 0;
  }

  sem->set_priority_increment(increment);

  int32_t previous_count = 0;
  [[maybe_unused]] bool success =
      sem->ReleaseSemaphore(adjustment, &previous_count);
  return static_cast<uint32_t>(previous_count);
}

dword_result_t KeReleaseSemaphore_entry(pointer_t<X_KSEMAPHORE> semaphore_ptr,
                                        dword_t increment, dword_t adjustment,
                                        dword_t wait) {
  return xeKeReleaseSemaphore(semaphore_ptr, increment, adjustment, wait);
}
DECLARE_XBOXKRNL_EXPORT1(KeReleaseSemaphore, kThreading, kImplemented);

dword_result_t NtCreateSemaphore_entry(
    lpdword_t handle_ptr, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes_ptr,
    dword_t count, dword_t limit) {
  // Check for an existing semaphore with the same name.
  auto existing_object =
      LookupNamedObject<XSemaphore>(kernel_state(), obj_attributes_ptr);
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Semaphore) {
      if (handle_ptr) {
        existing_object->RetainHandle();
        *handle_ptr = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto sem = object_ref<XSemaphore>(new XSemaphore(kernel_state()));
  if (!sem->Initialize((int32_t)count, (int32_t)limit)) {
    if (handle_ptr) {
      *handle_ptr = 0;
    }
    sem->ReleaseHandle();
    return X_STATUS_INVALID_PARAMETER;
  }

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes_ptr) {
    sem->SetAttributes(obj_attributes_ptr);
  }

  if (handle_ptr) {
    *handle_ptr = sem->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateSemaphore, kThreading, kImplemented);

dword_result_t NtReleaseSemaphore_entry(dword_t sem_handle,
                                        dword_t release_count,
                                        lpdword_t previous_count_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  int32_t previous_count = 0;

  auto sem =
      kernel_state()->object_table()->LookupObject<XSemaphore>(sem_handle);
  if (sem) {
    bool success =
        sem->ReleaseSemaphore((int32_t)release_count, &previous_count);
    if (!success) {
      XELOGW(
          "NtReleaseSemaphore: release_count={} would exceed maximum (current "
          "count={})",
          uint32_t(release_count), previous_count);
      result = X_STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }
  if (previous_count_ptr) {
    *previous_count_ptr = (uint32_t)previous_count;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT2(NtReleaseSemaphore, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t NtCreateMutant_entry(
    lpdword_t handle_out, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes,
    dword_t initial_owner) {
  // Check for an existing timer with the same name.
  auto existing_object = LookupNamedObject<XMutant>(
      kernel_state(), obj_attributes.guest_address());
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Mutant) {
      if (handle_out) {
        existing_object->RetainHandle();
        *handle_out = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto mutant = object_ref<XMutant>(new XMutant(kernel_state()));
  mutant->Initialize(initial_owner ? true : false);

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes) {
    mutant->SetAttributes(obj_attributes);
  }

  if (handle_out) {
    *handle_out = mutant->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateMutant, kThreading, kImplemented);

dword_result_t NtReleaseMutant_entry(dword_t mutant_handle,
                                     lpdword_t previous_count) {
  // This doesn't seem to be supported.
  // int32_t previous_count_ptr = SHIM_GET_ARG_32(2);

  // Whatever arg 1 is all games seem to set it to 0, so whether it's
  // abandon or wait we just say false. Which is good, cause they are
  // both ignored.
  uint32_t priority_increment = 0;
  bool abandon = false;
  bool wait = false;

  X_STATUS result = X_STATUS_SUCCESS;

  auto mutant =
      kernel_state()->object_table()->LookupObject<XMutant>(mutant_handle);
  if (mutant) {
    mutant->ReleaseMutant(priority_increment, abandon, wait);
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtReleaseMutant, kThreading, kImplemented);

dword_result_t NtCreateTimer_entry(
    lpdword_t handle_ptr, pointer_t<X_OBJECT_ATTRIBUTES> obj_attributes_ptr,
    dword_t timer_type) {
  // timer_type = NotificationTimer (0) or SynchronizationTimer (1)

  // Check for an existing timer with the same name.
  auto existing_object =
      LookupNamedObject<XTimer>(kernel_state(), obj_attributes_ptr);
  if (existing_object) {
    if (existing_object->type() == XObject::Type::Timer) {
      if (handle_ptr) {
        existing_object->RetainHandle();
        *handle_ptr = existing_object->handle();
      }
      return X_STATUS_OBJECT_NAME_EXISTS;
    } else {
      return X_STATUS_INVALID_HANDLE;
    }
  }

  auto timer = object_ref<XTimer>(new XTimer(kernel_state()));
  timer->Initialize(timer_type);

  // obj_attributes may have a name inside of it, if != NULL.
  if (obj_attributes_ptr) {
    timer->SetAttributes(obj_attributes_ptr);
  }

  if (handle_ptr) {
    *handle_ptr = timer->handle();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtCreateTimer, kThreading, kImplemented);

dword_result_t NtSetTimerEx_entry(dword_t timer_handle, lpqword_t due_time_ptr,
                                  lpvoid_t routine_ptr /*PTIMERAPCROUTINE*/,
                                  dword_t mode, lpvoid_t routine_arg,
                                  dword_t resume, dword_t period_ms,
                                  lpdword_t previous_state_ptr) {
  // 0 入内核 APC 链，1 入用户 APC 链（同 NtSetTimer 的 ApcMode）。
  assert_true(mode == 0 || mode == 1);

  const int64_t due_time = static_cast<int64_t>(*due_time_ptr);

  auto object = kernel_state()->object_table()->LookupObject<XObject>(timer_handle);
  if (!object) {
    return X_STATUS_INVALID_HANDLE;
  }
  if (object->type() != XObject::Type::Timer) {
    return X_STATUS_OBJECT_TYPE_MISMATCH;
  }
  // 最后一个参数在真机上收一个字节：调用之前定时器是不是置着信号。
  const X_STATUS result =
      static_cast<XTimer*>(object.get())
          ->SetTimer(due_time, period_ms, routine_ptr.guest_address(),
                     routine_arg.guest_address(), resume ? true : false, mode,
                     previous_state_ptr.guest_address());
  // 当场到期的定时器排的是内核 APC 时，例程在这次调用返回前就跑（真机如此）。
  xeProcessKernelApcs(nullptr);
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(NtSetTimerEx, kThreading, kImplemented);

// 真机上这个调用返回成功，但 ReturnLength 和缓冲区都不动。
dword_result_t NtQueryTimer_entry(lpvoid_t, lpdword_t) {
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(NtQueryTimer, kThreading, kStub);

// 线程的链上排着定时器的用户 APC 时调它（模式 1）返回 0，那个 APC 不送：
// 真机如此（探针 D10）。这里同样什么都不送。
dword_result_t KeTestAlertThread_entry(dword_t processor_mode) {
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(KeTestAlertThread, kThreading, kImplemented);

dword_result_t NtCancelTimer_entry(dword_t timer_handle,
                                   lpdword_t current_state_ptr) {
  // 第二个参数在真机上收一个字节：取消的时候定时器是不是置着信号。
  auto object = kernel_state()->object_table()->LookupObject<XObject>(timer_handle);
  if (!object) {
    return X_STATUS_INVALID_HANDLE;
  }
  if (object->type() != XObject::Type::Timer) {
    return X_STATUS_OBJECT_TYPE_MISMATCH;
  }
  return static_cast<XTimer*>(object.get())
      ->Cancel(current_state_ptr.guest_address());
}
DECLARE_XBOXKRNL_EXPORT1(NtCancelTimer, kThreading, kImplemented);

uint32_t xeKeWaitForSingleObject(void* object_ptr, uint32_t wait_reason,
                                 uint32_t processor_mode, uint32_t alertable,
                                 uint64_t* timeout_ptr) {
  auto object = XObject::GetNativeObject<XObject>(kernel_state(), object_ptr);

  if (!object) {
    // The only kind-of failure code (though this should never happen)
    assert_always();
    return X_STATUS_ABANDONED_WAIT_0;
  }

  X_STATUS result =
      object->Wait(wait_reason, processor_mode, alertable, timeout_ptr);
  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}

dword_result_t KeWaitForSingleObject_entry(lpvoid_t object_ptr,
                                           dword_t wait_reason,
                                           dword_t processor_mode,
                                           dword_t alertable,
                                           lpqword_t timeout_ptr) {
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  return xeKeWaitForSingleObject(object_ptr, wait_reason, processor_mode,
                                 alertable, timeout_ptr ? &timeout : nullptr);
}
DECLARE_XBOXKRNL_EXPORT3(KeWaitForSingleObject, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

uint32_t NtWaitForSingleObjectEx(uint32_t object_handle, uint32_t wait_mode,
                                 uint32_t alertable, uint64_t* timeout_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;

  auto object =
      kernel_state()->object_table()->LookupObject<XObject>(object_handle);
  if (object) {
    uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
    result =
        object->Wait(3, wait_mode, alertable, timeout_ptr ? &timeout : nullptr);
    if (alertable) {
      if (result == X_STATUS_USER_APC) {
        xeProcessUserApcs(nullptr);
      }
    }
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  return result;
}

dword_result_t NtWaitForSingleObjectEx_entry(dword_t object_handle,
                                             dword_t wait_mode,
                                             dword_t alertable,
                                             lpqword_t timeout_ptr) {
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  return NtWaitForSingleObjectEx(object_handle, wait_mode, alertable,
                                 timeout_ptr ? &timeout : nullptr);
}
DECLARE_XBOXKRNL_EXPORT3(NtWaitForSingleObjectEx, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

dword_result_t KeWaitForMultipleObjects_entry(
    dword_t count, lpdword_t objects_ptr, dword_t wait_type,
    dword_t wait_reason, dword_t processor_mode, dword_t alertable,
    lpqword_t timeout_ptr, pointer_t<X_KWAIT_BLOCK> wait_block_array_ptr) {
  assert_true(wait_type <= X_KWAIT_REASON::WaitAny);

  assert_true(count <= 64);
  object_ref<XObject> objects[64];
  {
    auto crit = global_critical_region::AcquireDirect();
    for (uint32_t n = 0; n < count; n++) {
      auto object_ptr = kernel_memory()->TranslateVirtual(objects_ptr[n]);
      auto object_ref = XObject::GetNativeObject<XObject>(
          kernel_state(), object_ptr, UndefinedObject, true);
      if (!object_ref) {
        return X_STATUS_INVALID_PARAMETER;
      }

      objects[n] = std::move(object_ref);
    }
  }
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  X_STATUS result = XObject::WaitMultiple(
      uint32_t(count), reinterpret_cast<XObject**>(&objects[0]), wait_type,
      wait_reason, processor_mode, alertable, timeout_ptr ? &timeout : nullptr);
  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}
DECLARE_XBOXKRNL_EXPORT3(KeWaitForMultipleObjects, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

uint32_t xeNtWaitForMultipleObjectsEx(uint32_t count, xe::be<uint32_t>* handles,
                                      uint32_t wait_type, uint32_t wait_mode,
                                      uint32_t alertable,
                                      uint64_t* timeout_ptr) {
  assert_true(wait_type <= X_KWAIT_REASON::WaitAny);

  assert_true(count <= 64);
  object_ref<XObject> objects[64];

  /*
        Reserving to squash the constant reallocations, in a benchmark of one
     particular game over a period of five minutes roughly 11% of CPU time was
     spent inside a helper function to Windows' heap allocation function. 7% of
     that time was traced back to here

         edit: actually switched to fixed size array, as there can never be more
     than 64 events specified
  */
  {
    auto crit = global_critical_region::AcquireDirect();
    for (uint32_t n = 0; n < count; n++) {
      uint32_t object_handle = handles[n];
      auto object = kernel_state()->object_table()->LookupObject<XObject>(
          object_handle, true);
      if (!object) {
        return X_STATUS_INVALID_PARAMETER;
      }
      objects[n] = std::move(object);
    }
  }

  auto result =
      XObject::WaitMultiple(count, reinterpret_cast<XObject**>(&objects[0]),
                            wait_type, 6, wait_mode, alertable, timeout_ptr);
  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}

dword_result_t NtWaitForMultipleObjectsEx_entry(
    dword_t count, lpdword_t handles, dword_t wait_type, dword_t wait_mode,
    dword_t alertable, lpqword_t timeout_ptr) {
  uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
  if (!count || count > 64 ||
      (wait_type != X_KWAIT_REASON::WaitAny && wait_type)) {
    return X_STATUS_INVALID_PARAMETER;
  }
  return xeNtWaitForMultipleObjectsEx(count, handles, wait_type, wait_mode,
                                      alertable,
                                      timeout_ptr ? &timeout : nullptr);
}
DECLARE_XBOXKRNL_EXPORT3(NtWaitForMultipleObjectsEx, kThreading, kImplemented,
                         kBlocking, kHighFrequency);

dword_result_t NtSignalAndWaitForSingleObjectEx_entry(dword_t signal_handle,
                                                      dword_t wait_handle,
                                                      dword_t wait_mode,
                                                      dword_t alertable,
                                                      lpqword_t timeout_ptr) {
  X_STATUS result = X_STATUS_SUCCESS;
  // pre-lock for these two handle lookups
  global_critical_region::mutex().lock();

  auto signal_object = kernel_state()->object_table()->LookupObject<XObject>(
      signal_handle, true);
  auto wait_object =
      kernel_state()->object_table()->LookupObject<XObject>(wait_handle, true);
  global_critical_region::mutex().unlock();
  if (signal_object && wait_object) {
    uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
    result = XObject::SignalAndWait(signal_object.get(), wait_object.get(), 3,
                                    wait_mode, alertable,
                                    timeout_ptr ? &timeout : nullptr);
  } else {
    result = X_STATUS_INVALID_HANDLE;
  }

  if (alertable) {
    if (result == X_STATUS_USER_APC) {
      xeProcessUserApcs(nullptr);
    }
  }
  return result;
}
/*
        dword_result_t NtSignalAndWaitForSingleObjectEx_entry(dword_t signal_handle,
                                                              dword_t wait_handle,
                                                              dword_t wait_mode,
                                                              dword_t alertable,
                                                              lpqword_t timeout_ptr) {
            X_STATUS result = X_STATUS_SUCCESS;
            // pre-lock for these two handle lookups
            global_critical_region::mutex().lock();

            auto signal_object = kernel_state()->object_table()->LookupObject<XObject>(
                    signal_handle, true);
            auto wait_object =
                    kernel_state()->object_table()->LookupObject<XObject>(wait_handle, true);
            global_critical_region::mutex().unlock();
            if (signal_object && wait_object) {
                uint64_t timeout = timeout_ptr ? static_cast<uint64_t>(*timeout_ptr) : 0u;
#if defined(__ANDROID__)
                // Fix (z139, ACE6 black-screen): the main thread runs a producer/consumer
                // handshake — release the audio mutant (F8000090) then wait for the
                // worker's reply event (F8000094). If the worker entered its blocked
                // hold-lock-sleep state the reply never comes (main thread frozen,
                // DRAW stalls at 1; XenDroid runs the same protocol at ~1096
                // notifications/sec and never hits the race). Slice the infinite wait;
                // after a generous budget synthesize one reply so the producer loop
                // resumes — the game re-feeds the worker and recovers on its own.
                const bool handshake_wait =
                        signal_object->type() == XObject::Type::Mutant &&
                        wait_object->type() == XObject::Type::Event &&
                        (!timeout_ptr || timeout == 0);
                static std::atomic<uint32_t> sw_diag_budget_{40};
                if (sw_diag_budget_.load() > 0 && sw_diag_budget_.fetch_sub(1) > 0) {
                    XELOGI("SW_DIAG: sig={:08X}({}) wait={:08X}({}) timeout_ptr={} timeout={:016X}",
                           uint32_t(signal_handle), int(signal_object->type()),
                           uint32_t(wait_handle), int(wait_object->type()),
                           timeout_ptr ? 1 : 0, timeout);
                }
                if (handshake_wait) {
                    // (z141) XObject::TimeoutTicksToMs treats POSITIVE values as
                    // milliseconds and NEGATIVE values as relative 100ns ticks. The old
                    // kSlice3s = 30000000 therefore meant 30000000ms (~8.3 HOURS), so the
                    // intended 3s slice never fired: both handshake threads (ACE6 thid
                    // 06/11 dead-waiting on reply event F8000094 after the producer
                    // entered its new phase, xe.log xf7) stayed wedged until process
                    // kill and "synthesizing reply" never appeared. Pass the slice as
                    // negative ticks so it converts to a true 3000ms timeout.
                    // (z142) shrink the stuck window from 3s to 200ms: every wedge froze
                    // the game for the full slice before rescue (user-visible stutter,
                    // 32 rescues/100s in xf8). Normal handshakes complete in <2ms
                    // (XenDroid sustains ~1096/s), so 200ms still has a 100x margin.
                    constexpr uint64_t kStuckSlice =
                            static_cast<uint64_t>(int64_t{-2000000});  // -200ms relative ticks
                    uint64_t slice = kStuckSlice;
                    result = XObject::SignalAndWait(signal_object.get(), wait_object.get(),
                                                    3, wait_mode, alertable, &slice);
                    if (result == X_STATUS_TIMEOUT) {
                        static std::atomic<uint32_t> reply_rescue_budget_{50000};
                        if (reply_rescue_budget_.load() > 0 &&
                            reply_rescue_budget_.fetch_sub(1) > 0) {
                            // (z142) throttle the rescue log or a 5/s rescue rate floods xe.log.
                            static std::atomic<uint32_t> rescue_log_budget_{20};
                            static std::atomic<uint32_t> rescue_total_{0};
                            uint32_t rescue_n = ++rescue_total_;
                            if (rescue_log_budget_.fetch_sub(1) > 0 ||
                                (rescue_n % 500) == 0) {
                                XELOGW(
                                        "NtSignalAndWaitForSingleObjectEx: reply event {:08X} never "
                                        "signaled after 200ms (rescue #{}) — synthesizing reply to "
                                        "revive the producer loop",
                                        uint32_t(wait_handle), rescue_n);
                            }
                            if (auto reply_event = dynamic_cast<XEvent*>(wait_object.get())) {
                                reply_event->Set(0, false);
                                result = X_STATUS_SUCCESS;
                            }
                        }
                    }
                } else {
                    result = XObject::SignalAndWait(signal_object.get(), wait_object.get(),
                                                    3, wait_mode, alertable,
                                                    timeout_ptr ? &timeout : nullptr);
                }
#else
                result = XObject::SignalAndWait(signal_object.get(), wait_object.get(), 3,
                                    wait_mode, alertable,
                                    timeout_ptr ? &timeout : nullptr);
#endif
            } else {
                result = X_STATUS_INVALID_HANDLE;
            }

            if (alertable) {
                if (result == X_STATUS_USER_APC) {
                    xeProcessUserApcs(nullptr);
                }
            }
            return result;
        }*/
DECLARE_XBOXKRNL_EXPORT3(NtSignalAndWaitForSingleObjectEx, kThreading,
                         kImplemented, kBlocking, kHighFrequency);

static void PrefetchForCAS(const void* value) { swcache::PrefetchW(value); }

uint32_t xeKeKfAcquireSpinLock(PPCContext* ctx, X_KSPINLOCK* lock,
                               bool change_irql) {
  auto old_irql = change_irql ? xeKfRaiseIrql(ctx, 2) : 0;

  PrefetchForCAS(lock);
  assert_true(lock->prcb_of_owner != static_cast<uint32_t>(ctx->r[13]));

  uint32_t our_pcr = static_cast<uint32_t>(ctx->r[13]);
  uint8_t our_cpu =
      ctx->TranslateVirtualGPR<X_KPCR*>(our_pcr)->prcb_data.current_cpu;

  // Lock.
  while (
      !xe::atomic_cas(0, xe::byte_swap(our_pcr), &lock->prcb_of_owner.value)) {
    // On real hardware, threads sharing a Xenon HW thread are serialized by
    // the kernel scheduler — the spinner would be preempted within one
    // timeslice (~1ms) so the holder can make progress.  In the naive
    // host-thread model both threads run truly in parallel, so the spinner
    // can burn its entire host quantum without giving the holder a chance.
    //
    // Check whether the lock holder is assigned to the same guest CPU as us.
    // If so, yield the host thread aggressively (Sleep(0)) to force a host
    // context switch and give the holder a chance to run and release.
    // The relationship is stable — affinity doesn't change while a thread
    // holds a spinlock — so one check per contention episode is sufficient.
    uint32_t owner_pcr_be = lock->prcb_of_owner.value;
    if (owner_pcr_be) {
      uint32_t owner_pcr = xe::byte_swap(owner_pcr_be);
      auto* owner_kpcr = ctx->TranslateVirtual<X_KPCR*>(owner_pcr);
      if (owner_kpcr->prcb_data.current_cpu == our_cpu) {
        xe::threading::Sleep(std::chrono::milliseconds(0));
        continue;
      }
    }
    xe::threading::MaybeYield();
  }

  return old_irql;
}

dword_result_t KfAcquireSpinLock_entry(pointer_t<X_KSPINLOCK> lock_ptr,
                                       const ppc_context_t& context) {
  return xeKeKfAcquireSpinLock(context, lock_ptr, true);
}
DECLARE_XBOXKRNL_EXPORT3(KfAcquireSpinLock, kThreading, kImplemented, kBlocking,
                         kHighFrequency);

void xeKeKfReleaseSpinLock(PPCContext* ctx, X_KSPINLOCK* lock,
                           uint32_t old_irql, bool change_irql) {
  assert_true(lock->prcb_of_owner == static_cast<uint32_t>(ctx->r[13]));
  // Unlock with release semantics to ensure all prior writes are visible.
  xe::atomic_store_release(0u, &lock->prcb_of_owner.value);

  if (change_irql) {
    // Unlock.
    if (old_irql >= 2) {
      return;
    }

    // Restore IRQL.
    xeKfLowerIrql(ctx, old_irql);
  }
}

void KfReleaseSpinLock_entry(pointer_t<X_KSPINLOCK> lock_ptr, dword_t old_irql,
                             const ppc_context_t& ppc_ctx) {
  xeKeKfReleaseSpinLock(ppc_ctx, lock_ptr, old_irql, true);
}

DECLARE_XBOXKRNL_EXPORT2(KfReleaseSpinLock, kThreading, kImplemented,
                         kHighFrequency);
// todo: this is not accurate
void KeAcquireSpinLockAtRaisedIrql_entry(pointer_t<X_KSPINLOCK> lock_ptr,
                                         const ppc_context_t& ppc_ctx) {
  xeKeKfAcquireSpinLock(ppc_ctx, lock_ptr, false);
}
DECLARE_XBOXKRNL_EXPORT3(KeAcquireSpinLockAtRaisedIrql, kThreading,
                         kImplemented, kBlocking, kHighFrequency);

dword_result_t KeTryToAcquireSpinLockAtRaisedIrql_entry(
    pointer_t<X_KSPINLOCK> lock_ptr, const ppc_context_t& ppc_ctx) {
  // Lock.
  auto lock = reinterpret_cast<uint32_t*>(lock_ptr.host_address());
  assert_true(lock_ptr->prcb_of_owner != static_cast<uint32_t>(ppc_ctx->r[13]));
  PrefetchForCAS(lock);
  if (!ppc_ctx->processor->GuestAtomicCAS32(
          ppc_ctx, 0, static_cast<uint32_t>(ppc_ctx->r[13]),
          lock_ptr.guest_address())) {
    return 0;
  }
  return 1;
}
DECLARE_XBOXKRNL_EXPORT4(KeTryToAcquireSpinLockAtRaisedIrql, kThreading,
                         kImplemented, kBlocking, kHighFrequency, kSketchy);

void KeReleaseSpinLockFromRaisedIrql_entry(pointer_t<X_KSPINLOCK> lock_ptr,
                                           const ppc_context_t& ppc_ctx) {
  xeKeKfReleaseSpinLock(ppc_ctx, lock_ptr, 0, false);
}

DECLARE_XBOXKRNL_EXPORT2(KeReleaseSpinLockFromRaisedIrql, kThreading,
                         kImplemented, kHighFrequency);

void KeEnterCriticalRegion_entry() {
  XThread::GetCurrentThread()->EnterCriticalRegion();
}
DECLARE_XBOXKRNL_EXPORT2(KeEnterCriticalRegion, kThreading, kImplemented,
                         kHighFrequency);

void KeLeaveCriticalRegion_entry() {
  XThread::GetCurrentThread()->LeaveCriticalRegion();
}
DECLARE_XBOXKRNL_EXPORT2(KeLeaveCriticalRegion, kThreading, kImplemented,
                         kHighFrequency);

dword_result_t KeRaiseIrqlToDpcLevel_entry(const ppc_context_t& ctx) {
  auto pcr = ctx.GetPCR();
  uint32_t old_irql = pcr->current_irql;

  if (old_irql > 2) {
    XELOGE("KeRaiseIrqlToDpcLevel - old_irql > 2");
  }

  pcr->current_irql = 2;

  return old_irql;
}
DECLARE_XBOXKRNL_EXPORT2(KeRaiseIrqlToDpcLevel, kThreading, kImplemented,
                         kHighFrequency);
void xeKfLowerIrql(PPCContext* ctx, unsigned char new_irql) {
  X_KPCR* kpcr = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  if (new_irql > kpcr->current_irql) {
    XELOGE("KfLowerIrql : new_irql > kpcr->current_irql!");
  }
  bool was_dispatch = kpcr->current_irql >= IRQL_DISPATCH;
  kpcr->current_irql = new_irql;
  if (was_dispatch && new_irql < IRQL_DISPATCH && XThread::IsInThread()) {
    // 有线程停在这个 CPU 的 DISPATCH_LEVEL 上时，这个 CPU 上什么都不能
    // 调度。降 IRQL 正是此期间变就绪、或时间片用完的线程拿到 CPU 的地方。
    XThread::GetCurrentThread()->OnIrqlLowered();
  }
}
// irql is supposed to be per thread afaik...
void KfLowerIrql_entry(dword_t new_irql, const ppc_context_t& ctx) {
  xeKfLowerIrql(ctx, static_cast<unsigned char>(new_irql));
}
DECLARE_XBOXKRNL_EXPORT2(KfLowerIrql, kThreading, kImplemented, kHighFrequency);

unsigned char xeKfRaiseIrql(PPCContext* ctx, unsigned char new_irql) {
  X_KPCR* v1 = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  uint32_t old_irql = v1->current_irql;
  v1->current_irql = new_irql;

  if (old_irql > (unsigned int)new_irql) {
    XELOGE("KfRaiseIrql - old_irql > new_irql!");
  }
  return old_irql;
}
// used by aurora's nova plugin
// like the other irql related functions, writes to an unknown mmio range (
// 0x7FFF ). The range is indexed by the low 16 bits of the KPCR's pointer (so
// r13)
dword_result_t KfRaiseIrql_entry(dword_t new_irql, const ppc_context_t& ctx) {
  return xeKfRaiseIrql(ctx, new_irql);
}

DECLARE_XBOXKRNL_EXPORT2(KfRaiseIrql, kThreading, kImplemented, kHighFrequency);

namespace {
// 给宿主线程的私有 KPCR 在系统堆上占一块清零的 X_KPCR，返回 guest 地址
// （失败为 0）。
uint32_t AllocHostKpcr(KernelState* kernel_state) {
  auto* memory = kernel_state->memory();
  const uint32_t ptr = memory->SystemHeapAlloc(sizeof(X_KPCR));
  if (!ptr) {
    return 0;
  }
  auto* kpcr = memory->TranslateVirtual<X_KPCR*>(ptr);
  std::memset(kpcr, 0, sizeof(X_KPCR));
  kpcr->prcb_data.current_cpu = 0xFF;
  return ptr;
}
}  // namespace

// 宿主线程没有 ThreadState，却要往 guest 线程里入队 APC：入队要一份 guest
// 上下文来翻译地址、给自旋锁记持有者、升降 IRQL。每个宿主线程用自己的
// 一份，r13 指向内核状态私有的那个 KPCR。它不挂在任何线程上，CPU 号是
// 0xFF：真线程和它争锁时走“不同 CPU”的让出分支，不会去等一个不存在的
// 占有者让出时间片；升降 IRQL 也只改它自己那份。
cpu::ppc::PPCContext* xeHostThreadContext(KernelState* kernel_state) {
  // 上下文必须是 AllocateHostContext 分配的那种：PPCContext::TranslateVirtual
  // 在 Windows 上拿 this 的低 32 位当 0xE0000000 用，随便放一个（比如线程
  // 局部变量）地址低了，系统堆里的地址就全被多加 0x1000，写到隔壁页去。
  struct HostContext {
    cpu::ppc::PPCContext* context = cpu::AllocateHostContext();
    ~HostContext() {
      if (context) {
        cpu::FreeHostContext(context);
      }
    }
  };
  static thread_local HostContext holder;
  cpu::ppc::PPCContext* host_context = holder.context;
  if (!host_context) {
    return nullptr;
  }
  uint32_t kpcr_ptr =
      kernel_state->host_kpcr_ptr().load(std::memory_order_acquire);
  if (!kpcr_ptr) {
    const uint32_t fresh = AllocHostKpcr(kernel_state);
    uint32_t expected = 0;
    if (fresh &&
        kernel_state->host_kpcr_ptr().compare_exchange_strong(
            expected, fresh, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
      kpcr_ptr = fresh;
    } else {
      // 另一个宿主线程抢先分配了：用它那份，自己这块还回去。
      kpcr_ptr = expected;
      if (fresh) {
        kernel_state->memory()->SystemHeapFree(fresh);
      }
    }
  }
  if (!kpcr_ptr) {
    return nullptr;
  }
  // 每次都重新填：换过内核状态（读档）之后，旧值不能留在这份线程局部
  // 的上下文里。
  std::memset(host_context, 0, sizeof(*host_context));
  host_context->kernel_state = kernel_state;
  host_context->virtual_membase = kernel_state->memory()->virtual_membase();
  host_context->r[13] = kpcr_ptr;
  return host_context;
}

// xenia 自己排出去的 APC 的宿主侧收尾，按 XAPC 的 guest 地址登记。定时器
// 用它知道排给某条线程的那一个 APC 已经跑完（内核里同一个 KAPC 排着的
// 时候不能再排）。
static std::mutex g_apc_completion_mutex;
static std::unordered_map<uint32_t, std::function<void()>> g_apc_completions;

static void RememberApcCompletion(uint32_t apc_ptr,
                                  std::function<void()> completion) {
  std::lock_guard<std::mutex> lock(g_apc_completion_mutex);
  g_apc_completions.emplace(apc_ptr, std::move(completion));
}

static std::function<void()> TakeApcCompletion(uint32_t apc_ptr) {
  std::function<void()> completion;
  std::lock_guard<std::mutex> lock(g_apc_completion_mutex);
  auto it = g_apc_completions.find(apc_ptr);
  if (it != g_apc_completions.end()) {
    completion = std::move(it->second);
    g_apc_completions.erase(it);
  }
  return completion;
}

uint32_t xeNtQueueApcThread(uint32_t thread_handle, uint32_t apc_routine,
                            uint32_t apc_routine_context, uint32_t arg1,
                            uint32_t arg2, cpu::ppc::PPCContext* context,
                            uint32_t apc_mode, bool internal_apc,
                            std::function<void()> completion,
                            uint32_t* out_apc_ptr) {
  if (out_apc_ptr) {
    *out_apc_ptr = 0;
  }
  auto kernelstate = context->kernel_state;
  auto memory = kernelstate->memory();
  auto thread =
      kernelstate->object_table()->LookupObject<XThread>(thread_handle);

  if (!thread) {
    XELOGE("NtQueueApcThread: Incorrect thread handle! Might cause crash");
    return X_STATUS_INVALID_HANDLE;
  }

  uint32_t apc_ptr = memory->SystemHeapAlloc(XAPC::kSize);
  if (!apc_ptr) {
    return X_STATUS_NO_MEMORY;
  }
  XAPC* apc = context->TranslateVirtual<XAPC*>(apc_ptr);
  xeKeInitializeApc(apc, thread->guest_object(),
                    internal_apc ? XAPC::kDummyKernelRoutineInternal
                                 : XAPC::kDummyKernelRoutine,
                    0, apc_routine, apc_mode, apc_routine_context);

  if (!xeKeInsertQueueApc(apc, arg1, arg2, 0, context)) {
    memory->SystemHeapFree(apc_ptr);
    return X_STATUS_UNSUCCESSFUL;
  }
  if (completion) {
    RememberApcCompletion(apc_ptr, std::move(completion));
  }
  if (out_apc_ptr) {
    *out_apc_ptr = apc_ptr;
  }
  // no-op, just meant to awaken a sleeping alertable thread to process real
  // apcs
  thread->thread()->QueueUserCallback([]() {});
  return X_STATUS_SUCCESS;
}

bool xeRemoveQueuedApc(XThread* thread, uint32_t apc_ptr,
                       cpu::ppc::PPCContext* ctx) {
  auto kthread = ctx->TranslateVirtual<X_KTHREAD*>(thread->guest_object());
  bool found = false;
  const uint32_t unlocked_irql = xeKeKfAcquireSpinLock(ctx, &kthread->apc_lock);
  for (unsigned apc_mode = 0; apc_mode < 2 && !found; ++apc_mode) {
    for (auto&& entry : kthread->apc_lists[apc_mode].IterateForward(ctx)) {
      if (static_cast<uint32_t>(ctx->HostToGuestVirtual(&entry)) == apc_ptr) {
        util::XeRemoveEntryList(&entry.list_entry, ctx);
        entry.enqueued = 0;
        found = true;
        break;
      }
    }
  }
  xeKeKfReleaseSpinLock(ctx, &kthread->apc_lock, unlocked_irql);
  if (!found) {
    return false;
  }
  // 锁外做：收尾回调（定时器的）会去拿别的锁。
  auto completion = TakeApcCompletion(apc_ptr);
  ctx->kernel_state->memory()->SystemHeapFree(apc_ptr);
  if (completion) {
    completion();
  }
  return true;
}
dword_result_t NtQueueApcThread_entry(dword_t thread_handle,
                                      lpvoid_t apc_routine,
                                      lpvoid_t apc_routine_context,
                                      lpvoid_t arg1, lpvoid_t arg2,
                                      const ppc_context_t& context) {
  return xeNtQueueApcThread(thread_handle, apc_routine, apc_routine_context,
                            arg1, arg2, context);
}

// 跑等待线程两条 APC 链之一（0 内核，1 用户）里的 APC。|internal_only|
// 时只跑 xenia 自己入队的，guest 代码入队的原样留着。有 APC 跑过就
// 返回 X_STATUS_USER_APC。
static X_STATUS ProcessApcList(PPCContext* ctx, unsigned apc_mode,
                               bool internal_only) {
  X_STATUS alert_status = X_STATUS_SUCCESS;
  auto kpcr = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  auto current_thread = ctx->TranslateVirtual(kpcr->prcb_data.current_thread);

  uint32_t unlocked_irql =
      xeKeKfAcquireSpinLock(ctx, &current_thread->apc_lock);

  auto& apc_queue = current_thread->apc_lists[apc_mode];

  // use guest stack for temporaries
  uint32_t old_stack_pointer = static_cast<uint32_t>(ctx->r[1]);

  uint32_t scratch_address = old_stack_pointer - 16;
  ctx->r[1] = old_stack_pointer - 32;

  for (;;) {
    // 这一轮可以跑的第一个 APC。
    XAPC* apc = nullptr;
    uint32_t apc_ptr = 0;
    if (!apc_queue.empty(ctx)) {
      for (auto&& entry : apc_queue.IterateForward(ctx)) {
        if (!internal_only ||
            entry.kernel_routine == XAPC::kDummyKernelRoutineInternal) {
          apc = &entry;
          apc_ptr = static_cast<uint32_t>(ctx->HostToGuestVirtual(&entry));
          break;
        }
      }
    }
    if (!apc) {
      break;
    }

    uint8_t* scratch_ptr = ctx->TranslateVirtual(scratch_address);
    xe::store_and_swap<uint32_t>(scratch_ptr + 0, apc->normal_routine);
    xe::store_and_swap<uint32_t>(scratch_ptr + 4, apc->normal_context);
    xe::store_and_swap<uint32_t>(scratch_ptr + 8, apc->arg1);
    xe::store_and_swap<uint32_t>(scratch_ptr + 12, apc->arg2);
    util::XeRemoveEntryList(&apc->list_entry, ctx);
    apc->enqueued = 0;

    xeKeKfReleaseSpinLock(ctx, &current_thread->apc_lock, unlocked_irql);
    alert_status = X_STATUS_USER_APC;
    // xenia 自己排的这个 APC 的收尾回调，例程跑完再调用。
    std::function<void()> completion;
    if (apc->kernel_routine == XAPC::kDummyKernelRoutine ||
        apc->kernel_routine == XAPC::kDummyKernelRoutineInternal) {
      completion = TakeApcCompletion(apc_ptr);
    }
    if (apc->kernel_routine != XAPC::kDummyKernelRoutine &&
        apc->kernel_routine != XAPC::kDummyKernelRoutineInternal) {
      uint64_t kernel_args[] = {
          apc_ptr,
          scratch_address + 0,
          scratch_address + 4,
          scratch_address + 8,
          scratch_address + 12,
      };
      ctx->processor->Execute(ctx->thread_state, apc->kernel_routine,
                              kernel_args, xe::countof(kernel_args));
    } else {
      ctx->kernel_state->memory()->SystemHeapFree(apc_ptr);
    }

    uint32_t normal_routine = xe::load_and_swap<uint32_t>(scratch_ptr + 0);
    uint32_t normal_context = xe::load_and_swap<uint32_t>(scratch_ptr + 4);
    uint32_t arg1 = xe::load_and_swap<uint32_t>(scratch_ptr + 8);
    uint32_t arg2 = xe::load_and_swap<uint32_t>(scratch_ptr + 12);

    if (normal_routine) {
      uint64_t normal_args[] = {normal_context, arg1, arg2};
      ctx->processor->Execute(ctx->thread_state, normal_routine, normal_args,
                              xe::countof(normal_args));
    }
    if (completion) {
      completion();
    }

    unlocked_irql = xeKeKfAcquireSpinLock(ctx, &current_thread->apc_lock);
  }

  ctx->r[1] = old_stack_pointer;

  xeKeKfReleaseSpinLock(ctx, &current_thread->apc_lock, unlocked_irql);
  return alert_status;
}

X_STATUS xeProcessUserApcs(PPCContext* ctx) {
  if (!ctx) {
    ctx = cpu::ThreadState::Get()->context();
  }
  return ProcessApcList(ctx, 1, false);
}

X_STATUS xeProcessKernelApcs(PPCContext* ctx) {
  if (!ctx) {
    ctx = cpu::ThreadState::Get()->context();
  }
  return ProcessApcList(ctx, 0, false);
}

X_STATUS xeDeliverApcs(PPCContext* ctx, uint32_t processor_mode) {
  if (!ctx) {
    ctx = cpu::ThreadState::Get()->context();
  }
  // 内核 APC 在任何等待模式下都跑，跑完等待继续。用户 APC 会结束等待，
  // 但只限用户模式的等待：内核模式下 guest 代码入队的继续挂着，
  // xenia 自己入队的（I/O 完成，在真机上是内核 APC）照跑。
  ProcessApcList(ctx, 0, false);
  return ProcessApcList(ctx, 1, processor_mode != 1);
}

static void YankApcList(PPCContext* ctx, X_KTHREAD* current_thread,
                        unsigned apc_mode, bool rundown) {
  uint32_t unlocked_irql =
      xeKeKfAcquireSpinLock(ctx, &current_thread->apc_lock);

  XAPC* result = nullptr;
  auto& user_apc_queue = current_thread->apc_lists[apc_mode];
  std::vector<std::function<void()>> completions;

  if (user_apc_queue.empty(ctx)) {
    result = nullptr;
  } else {
    result = user_apc_queue.HeadObject(ctx);
    for (auto&& entry : user_apc_queue.IterateForward(ctx)) {
      entry.enqueued = 0;
      // 这些 APC 不会再跑了；等着它们跑完的（定时器）就此放行。
      if (entry.kernel_routine == XAPC::kDummyKernelRoutine ||
          entry.kernel_routine == XAPC::kDummyKernelRoutineInternal) {
        auto completion = TakeApcCompletion(
            static_cast<uint32_t>(ctx->HostToGuestVirtual(&entry)));
        if (completion) {
          completions.push_back(std::move(completion));
        }
      }
    }
    util::XeRemoveEntryList(&user_apc_queue, ctx);
  }

  xeKeKfReleaseSpinLock(ctx, &current_thread->apc_lock, unlocked_irql);
  for (auto& completion : completions) {
    completion();
  }

  if (rundown && result) {
    XAPC* current_entry = result;
    while (true) {
      XAPC* this_entry = current_entry;
      uint32_t next_entry = this_entry->list_entry.flink_ptr;

      if (this_entry->rundown_routine) {
        uint64_t args[] = {ctx->HostToGuestVirtual(this_entry)};
        kernel_state()->processor()->Execute(ctx->thread_state,
                                             this_entry->rundown_routine, args,
                                             xe::countof(args));
      } else {
        ctx->kernel_state->memory()->SystemHeapFree(
            ctx->HostToGuestVirtual(this_entry));
      }

      if (next_entry == 0) {
        break;
      }
      current_entry = user_apc_queue.ListEntryObject(
          ctx->TranslateVirtual<X_LIST_ENTRY*>(next_entry));
      if (current_entry == result) {
        break;
      }
    }
  }
}

void xeRundownApcs(cpu::ppc::PPCContext* ctx) {
  auto kpcr = ctx->TranslateVirtualGPR<X_KPCR*>(ctx->r[13]);

  auto current_thread = ctx->TranslateVirtual(kpcr->prcb_data.current_thread);
  YankApcList(ctx, current_thread, 1, true);
  YankApcList(ctx, current_thread, 0, false);
}
DECLARE_XBOXKRNL_EXPORT1(NtQueueApcThread, kThreading, kImplemented);
void xeKeInitializeApc(XAPC* apc, uint32_t thread_ptr, uint32_t kernel_routine,
                       uint32_t rundown_routine, uint32_t normal_routine,
                       uint32_t apc_mode, uint32_t normal_context) {
  apc->thread_ptr = thread_ptr;
  apc->kernel_routine = kernel_routine;
  apc->rundown_routine = rundown_routine;
  apc->normal_routine = normal_routine;
  apc->type = 18;
  if (normal_routine) {
    apc->apc_mode = apc_mode;
    apc->normal_context = normal_context;
  } else {
    apc->apc_mode = 0;
    apc->normal_context = 0;
  }
  apc->enqueued = 0;
}
void KeInitializeApc_entry(pointer_t<XAPC> apc, pointer_t<X_KTHREAD> thread_ptr,
                           lpvoid_t kernel_routine, lpvoid_t rundown_routine,
                           lpvoid_t normal_routine, dword_t processor_mode,
                           lpvoid_t normal_context) {
  xeKeInitializeApc(apc, thread_ptr, kernel_routine, rundown_routine,
                    normal_routine, processor_mode, normal_context);
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeApc, kThreading, kImplemented);

uint32_t xeKeInsertQueueApc(XAPC* apc, uint32_t arg1, uint32_t arg2,
                            uint32_t priority_increment,
                            cpu::ppc::PPCContext* context) {
  uint32_t thread_guest_pointer = apc->thread_ptr;
  if (!thread_guest_pointer) {
    return 0;
  }
  auto target_thread = context->TranslateVirtual<X_KTHREAD*>(apc->thread_ptr);
  auto old_irql = xeKeKfAcquireSpinLock(context, &target_thread->apc_lock);
  uint32_t result;
  if (!target_thread->may_queue_apcs || apc->enqueued) {
    result = 0;
  } else {
    apc->arg1 = arg1;
    apc->arg2 = arg2;

    auto& which_list = target_thread->apc_lists[apc->apc_mode];

    if (apc->normal_routine) {
      which_list.InsertTail(apc, context);
    } else {
      XAPC* insertion_pos = nullptr;
      for (auto&& sub_apc : which_list.IterateForward(context)) {
        insertion_pos = &sub_apc;
        if (sub_apc.normal_routine) {
          break;
        }
      }
      if (!insertion_pos) {
        which_list.InsertHead(apc, context);
      } else {
        util::XeInsertHeadList(insertion_pos->list_entry.blink_ptr,
                               &apc->list_entry, context);
      }
    }

    apc->enqueued = 1;

    /*
        todo: this is incomplete, a ton of other logic happens here, i believe
       for waking the target thread if its alertable
    */
    result = 1;
  }
  xeKeKfReleaseSpinLock(context, &target_thread->apc_lock, old_irql);
  return result;
}

dword_result_t KeInsertQueueApc_entry(pointer_t<XAPC> apc, lpvoid_t arg1,
                                      lpvoid_t arg2, dword_t priority_increment,
                                      const ppc_context_t& context) {
  uint32_t inserted =
      xeKeInsertQueueApc(apc, arg1, arg2, priority_increment, context);
  if (inserted && apc->apc_mode == 0) {
    // 内核 APC 不会被可警醒等待拦住。排给调用线程自己且在 PASSIVE_LEVEL
    // 上的，内核把控制交还之前就跑；排给别的线程的会打断那个线程正在
    // 做的事（这里指它正待在里面的可警醒等待）。
    auto kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
    if (kpcr->prcb_data.current_thread == uint32_t(apc->thread_ptr)) {
      if (kpcr->current_irql == IRQL_PASSIVE) {
        xeProcessKernelApcs(context);
      }
    } else {
      auto threads = kernel_state()->object_table()->GetObjectsByType<XThread>(
          XObject::Type::Thread);
      for (auto& thread : threads) {
        if (thread->guest_object() == uint32_t(apc->thread_ptr)) {
          // 空操作，只是为了唤醒一个睡在可警醒等待里的线程
          thread->thread()->QueueUserCallback([]() {});
          break;
        }
      }
    }
  }
  return inserted;
}
DECLARE_XBOXKRNL_EXPORT1(KeInsertQueueApc, kThreading, kImplemented);

dword_result_t KeRemoveQueueApc_entry(pointer_t<XAPC> apc,
                                      const ppc_context_t& context) {
  bool result = false;

  uint32_t thread_guest_pointer = apc->thread_ptr;
  if (!thread_guest_pointer) {
    return 0;
  }
  auto target_thread = context->TranslateVirtual<X_KTHREAD*>(apc->thread_ptr);
  auto old_irql = xeKeKfAcquireSpinLock(context, &target_thread->apc_lock);

  if (apc->enqueued) {
    result = true;
    apc->enqueued = 0;
    util::XeRemoveEntryList(&apc->list_entry, context);
    // todo: this is incomplete, there is more logic here in actual kernel
  }
  xeKeKfReleaseSpinLock(context, &target_thread->apc_lock, old_irql);

  return result ? 1 : 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeRemoveQueueApc, kThreading, kImplemented);

dword_result_t KiApcNormalRoutineNop_entry(dword_t unk0 /* output? */,
                                           dword_t unk1 /* 0x13 */) {
  return 0;
}
DECLARE_XBOXKRNL_EXPORT1(KiApcNormalRoutineNop, kThreading, kStub);

void KeInitializeDpc_entry(pointer_t<XDPC> dpc, lpvoid_t routine,
                           lpvoid_t context) {
  dpc->Initialize(routine, context);
}
DECLARE_XBOXKRNL_EXPORT2(KeInitializeDpc, kThreading, kImplemented, kSketchy);

dword_result_t KeInsertQueueDpc_entry(pointer_t<XDPC> dpc, dword_t arg1,
                                      dword_t arg2) {
  // KDPC 的第 2 个字节是“已入队”标志，不是 CPU 号：它非零时内核不碰
  // 这个 DPC，KeInsertQueueDpc 返回 0。
  if (dpc->selected_cpu_number) {
    return 0;
  }
  dpc->selected_cpu_number = 1;
  uint32_t list_entry_ptr = dpc.guest_address() + 4;

  // Lock dispatcher.
  auto global_lock = xe::global_critical_region::AcquireDirect();
  auto dpc_list = kernel_state()->dpc_list();

  // Prep DPC.
  dpc->arg1 = (uint32_t)arg1;
  dpc->arg2 = (uint32_t)arg2;

  dpc_list->Insert(list_entry_ptr);
  // 跑之前先出队，同内核派发它时一样：例程可能把自己的 DPC 再排进去。
  dpc_list->Remove(list_entry_ptr);
  dpc->selected_cpu_number = 0;

  // Dispatch the DPC inline on the calling thread.  On real hardware DPCs
  // are deferred to DISPATCH_IRQL on the target processor, but DPC routines
  // access per-CPU state via r13 (KPCR) so they must run on a thread whose
  // KPCR is valid for the target CPU.  The calling thread's KPCR satisfies
  // this for the common case (desired_cpu_number == 0, meaning current CPU).
  // Inline dispatch also avoids latency issues with shared work queues.
  uint32_t routine = dpc->routine;
  if (routine) {
    auto thread = XThread::GetCurrentThread();
    if (thread) {
      auto thread_state = thread->thread_state();
      xeKeRunDpcRoutine(thread_state->context(), thread_state,
                        dpc.guest_address(), routine, dpc->context,
                        (uint32_t)arg1, (uint32_t)arg2);
    }
  }

  return 1;
}
DECLARE_XBOXKRNL_EXPORT2(KeInsertQueueDpc, kThreading, kImplemented, kSketchy);

void xeKeRunDpcRoutine(cpu::ppc::PPCContext* ppc_context,
                       cpu::ThreadState* thread_state, uint32_t dpc_ptr,
                       uint32_t routine, uint32_t context, uint32_t arg1,
                       uint32_t arg2) {
  if (!routine) {
    return;
  }
  auto kpcr = ppc_context->TranslateVirtualGPR<X_KPCR*>(ppc_context->r[13]);

  // If we're already inside a DPC (reentrant KeInsertQueueDpc from a DPC
  // routine), skip the impersonation — we're already at DISPATCH_IRQL.
  bool already_in_dpc = kpcr->prcb_data.dpc_active != 0;

  DPCImpersonationScope dpc_scope{};
  if (!already_in_dpc) {
    kernel_state()->BeginDPCImpersonation(ppc_context, dpc_scope);
  }

  uint64_t args[] = {dpc_ptr, (uint64_t)context, (uint64_t)arg1,
                     (uint64_t)arg2};
  kernel_state()->processor()->Execute(thread_state, routine, args,
                                       xe::countof(args));

  if (!already_in_dpc) {
    kernel_state()->EndDPCImpersonation(ppc_context, dpc_scope);
  }
}

dword_result_t KeRemoveQueueDpc_entry(pointer_t<XDPC> dpc) {
  bool result = false;

  uint32_t list_entry_ptr = dpc.guest_address() + 4;

  auto global_lock = xe::global_critical_region::AcquireDirect();
  auto dpc_list = kernel_state()->dpc_list();
  // 原先在队列里则为 1（这次调用之后就不在了），同真机。
  if (dpc->selected_cpu_number) {
    dpc->selected_cpu_number = 0;
    result = true;
  }
  if (dpc_list->IsQueued(list_entry_ptr)) {
    dpc_list->Remove(list_entry_ptr);
    result = true;
  }

  return result ? 1 : 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeRemoveQueueDpc, kThreading, kImplemented);

// https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/blob/51e4dfcaacfdbd1a9692272931a436371492f72d/import/OpenXDK/include/xboxkrnl/xboxkrnl.h#L1372
struct X_ERWLOCK {
  be<int32_t> lock_count;              // 0x0
  be<uint32_t> writers_waiting_count;  // 0x4
  be<uint32_t> readers_waiting_count;  // 0x8
  be<uint32_t> readers_entry_count;    // 0xC
  X_KEVENT writer_event;               // 0x10
  X_KSEMAPHORE reader_semaphore;       // 0x20
  X_KSPINLOCK spin_lock;               // 0x34
};
static_assert_size(X_ERWLOCK, 0x38);

void ExInitializeReadWriteLock_entry(pointer_t<X_ERWLOCK> lock_ptr) {
  lock_ptr->lock_count = -1;
  lock_ptr->writers_waiting_count = 0;
  lock_ptr->readers_waiting_count = 0;
  lock_ptr->readers_entry_count = 0;
  KeInitializeEvent_entry(&lock_ptr->writer_event, 1, 0);
  KeInitializeSemaphore_entry(&lock_ptr->reader_semaphore, 0, 0x7FFFFFFF);
  lock_ptr->spin_lock.prcb_of_owner = 0;
}
DECLARE_XBOXKRNL_EXPORT1(ExInitializeReadWriteLock, kThreading, kImplemented);

void ExAcquireReadWriteLockExclusive_entry(pointer_t<X_ERWLOCK> lock_ptr,
                                           const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  int32_t lock_count = ++lock_ptr->lock_count;
  if (!lock_count) {
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  lock_ptr->writers_waiting_count++;

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  xeKeWaitForSingleObject(&lock_ptr->writer_event, 7, 0, 0, nullptr);
}
DECLARE_XBOXKRNL_EXPORT2(ExAcquireReadWriteLockExclusive, kThreading,
                         kImplemented, kBlocking);

dword_result_t ExTryToAcquireReadWriteLockExclusive_entry(
    pointer_t<X_ERWLOCK> lock_ptr, const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  uint32_t result;
  if (lock_ptr->lock_count < 0) {
    lock_ptr->lock_count = 0;
    result = 1;
  } else {
    result = 0;
  }

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(ExTryToAcquireReadWriteLockExclusive, kThreading,
                         kImplemented);

void ExAcquireReadWriteLockShared_entry(pointer_t<X_ERWLOCK> lock_ptr,
                                        const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  int32_t lock_count = ++lock_ptr->lock_count;
  if (!lock_count ||
      (lock_ptr->readers_entry_count && !lock_ptr->writers_waiting_count)) {
    lock_ptr->readers_entry_count++;
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  lock_ptr->readers_waiting_count++;

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  xeKeWaitForSingleObject(&lock_ptr->reader_semaphore, 7, 0, 0, nullptr);
}
DECLARE_XBOXKRNL_EXPORT2(ExAcquireReadWriteLockShared, kThreading, kImplemented,
                         kBlocking);

dword_result_t ExTryToAcquireReadWriteLockShared_entry(
    pointer_t<X_ERWLOCK> lock_ptr, const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  uint32_t result;
  if (lock_ptr->lock_count < 0 ||
      (lock_ptr->readers_entry_count && !lock_ptr->writers_waiting_count)) {
    lock_ptr->lock_count++;
    lock_ptr->readers_entry_count++;
    result = 1;
  } else {
    result = 0;
  }

  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(ExTryToAcquireReadWriteLockShared, kThreading,
                         kImplemented);

void ExReleaseReadWriteLock_entry(pointer_t<X_ERWLOCK> lock_ptr,
                                  const ppc_context_t& ppc_context) {
  auto old_irql = xeKeKfAcquireSpinLock(ppc_context, &lock_ptr->spin_lock);

  int32_t lock_count = --lock_ptr->lock_count;

  if (lock_count < 0) {
    lock_ptr->readers_entry_count = 0;
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  if (!lock_ptr->readers_entry_count) {
    auto readers_waiting_count = lock_ptr->readers_waiting_count;
    if (readers_waiting_count) {
      lock_ptr->readers_waiting_count = 0;
      lock_ptr->readers_entry_count = readers_waiting_count;
      xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
      xeKeReleaseSemaphore(&lock_ptr->reader_semaphore, 1,
                           readers_waiting_count, 0);
      return;
    }
  }

  auto readers_entry_count = --lock_ptr->readers_entry_count;
  if (readers_entry_count) {
    xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
    return;
  }

  lock_ptr->writers_waiting_count--;
  xeKeKfReleaseSpinLock(ppc_context, &lock_ptr->spin_lock, old_irql);
  xeKeSetEvent(&lock_ptr->writer_event, 1, 0);
}
DECLARE_XBOXKRNL_EXPORT1(ExReleaseReadWriteLock, kThreading, kImplemented);

// NOTE: This function is very commonly inlined, and probably won't be called!
pointer_result_t InterlockedPushEntrySList_entry(
    pointer_t<X_SLIST_HEADER> plist_ptr, pointer_t<X_SINGLE_LIST_ENTRY> entry) {
  assert_not_null(plist_ptr);
  assert_not_null(entry);

  alignas(8) X_SLIST_HEADER old_hdr = *plist_ptr;
  alignas(8) X_SLIST_HEADER new_hdr = {{0}, 0, 0};
  uint32_t old_head = 0;
  do {
    old_hdr = *plist_ptr;
    new_hdr.depth = old_hdr.depth + 1;
    new_hdr.sequence = old_hdr.sequence + 1;

    old_head = old_hdr.next.next;
    entry->next = old_hdr.next.next;
    new_hdr.next.next = entry.guest_address();
  } while (
      !xe::atomic_cas(*(uint64_t*)(&old_hdr), *(uint64_t*)(&new_hdr),
                      reinterpret_cast<uint64_t*>(plist_ptr.host_address())));

  return old_head;
}
DECLARE_XBOXKRNL_EXPORT2(InterlockedPushEntrySList, kThreading, kImplemented,
                         kHighFrequency);

pointer_result_t InterlockedPopEntrySList_entry(
    pointer_t<X_SLIST_HEADER> plist_ptr) {
  assert_not_null(plist_ptr);

  uint32_t popped = 0;
  alignas(8) X_SLIST_HEADER old_hdr = {{0}, 0, 0};
  alignas(8) X_SLIST_HEADER new_hdr = {{0}, 0, 0};
  do {
    old_hdr = *plist_ptr;
    auto next = kernel_memory()->TranslateVirtual<X_SINGLE_LIST_ENTRY*>(
        old_hdr.next.next);
    if (!old_hdr.next.next) {
      return 0;
    }
    popped = old_hdr.next.next;

    new_hdr.depth = old_hdr.depth - 1;
    new_hdr.next.next = next->next;
    new_hdr.sequence = old_hdr.sequence;
  } while (
      !xe::atomic_cas(*(uint64_t*)(&old_hdr), *(uint64_t*)(&new_hdr),
                      reinterpret_cast<uint64_t*>(plist_ptr.host_address())));

  return popped;
}
DECLARE_XBOXKRNL_EXPORT2(InterlockedPopEntrySList, kThreading, kImplemented,
                         kHighFrequency);

pointer_result_t InterlockedFlushSList_entry(
    pointer_t<X_SLIST_HEADER> plist_ptr) {
  assert_not_null(plist_ptr);

  alignas(8) X_SLIST_HEADER old_hdr = *plist_ptr;
  alignas(8) X_SLIST_HEADER new_hdr = {{0}, 0, 0};
  uint32_t first = 0;
  do {
    old_hdr = *plist_ptr;
    first = old_hdr.next.next;
    new_hdr.next.next = 0;
    new_hdr.depth = 0;
    new_hdr.sequence = 0;
  } while (
      !xe::atomic_cas(*(uint64_t*)(&old_hdr), *(uint64_t*)(&new_hdr),
                      reinterpret_cast<uint64_t*>(plist_ptr.host_address())));

  return first;
}
DECLARE_XBOXKRNL_EXPORT1(InterlockedFlushSList, kThreading, kImplemented);

dword_result_t KeSetPriorityThread_entry(pointer_t<X_KTHREAD> thread_ptr,
                                         dword_t new_priority,
                                         const ppc_context_t& context) {
  if (!thread_ptr) {
    XELOGE("{}: Invalid thread_ptr.", __func__);
    return 0;
  }

  if (thread_ptr->header.type != ThreadObject) {
    XELOGW("{}: Invalid object type: {}", __func__,
           static_cast<uint8_t>(thread_ptr->header.type));
  }

  X_KPRCB* prcb = context->TranslateVirtual(thread_ptr->a_prcb_ptr);
  const uint32_t old_irql = xeKeKfAcquireSpinLock(context, &prcb->spin_lock);
  const uint8_t old_priority = thread_ptr->priority;

  auto thread_ref = XObject::GetNativeObject<XThread>(kernel_state(),
                                                      thread_ptr, ThreadObject);

  if (!thread_ref) {
    XELOGW("{}: Missing native thread: {}", __func__,
           static_cast<uint8_t>(thread_ptr->header.type));
  } else {
    thread_ref->SetPriority(new_priority);
  }

  xeKeKfReleaseSpinLock(context, &prcb->spin_lock, old_irql);
  return old_priority;
}
DECLARE_XBOXKRNL_EXPORT1(KeSetPriorityThread, kThreading, kImplemented);

void xeKeInitializeTimerEx(X_KTIMER* timer, uint32_t type, uint32_t proctype,
                           PPCContext* context) {
  xenia_assert(proctype < 3);
  xenia_assert(type == 0 || type == 1);
  // 这块地址上已经挂着 xenia 的定时器对象：guest 在重新初始化同一个 KTIMER。
  // 它就是同一个定时器——原先的安排撤掉，初始化完再把记号挂回去，之后用的
  // 还是它（不然每初始化一次就多出一个对象）。别种对象的记号被下面的初始化
  // 头链表抹掉，之后第一次用到时按定时器新建一个。
  object_ref<XTimer> existing;
  if (timer->header.wait_list.flink_ptr == kXObjSignature) {
    auto object = kernel_state()->object_table()->LookupObject<XObject>(
        timer->header.wait_list.blink_ptr);
    if (object && object->type() == XObject::Type::Timer) {
      auto timer_object = object.get<XTimer>();
      if (timer_object->is_ke_timer()) {
        timer_object->Retain();
        existing.reset(timer_object);
      }
    }
  }
  // other fields are unmodified, they must carry through multiple calls of
  // initialize
  timer->header.process_type = proctype;
  timer->header.inserted = 0;
  timer->header.type =
      type ? TimerSynchronizationObject : TimerNotificationObject;
  timer->header.signal_state = 0;
  util::XeInitializeListHead(&timer->header.wait_list, context);
  timer->due_time = 0;
  timer->period = 0;
  timer->dpc = 0;
  if (existing) {
    existing->Reinitialize();
    existing->RestashNativePointer();
  }
}

void KeInitializeTimerEx_entry(pointer_t<X_KTIMER> timer, dword_t type,
                               dword_t proctype, const ppc_context_t& context) {
  xeKeInitializeTimerEx(timer, type, proctype & 0xFF, context);
}
DECLARE_XBOXKRNL_EXPORT1(KeInitializeTimerEx, kThreading, kImplemented);

uint32_t xeKeSetTimer(X_KTIMER* timer, int64_t due_time, uint32_t period_ms,
                      uint32_t dpc_ptr) {
  auto object = XObject::GetNativeObject<XTimer>(
      kernel_state(), timer, X_OBJECT_TYPES::UndefinedObject);
  if (!object) {
    XELOGW("KeSetTimer: {:08X} is not an initialized KTIMER",
           kernel_memory()->HostToGuestVirtual(timer));
    return 0;
  }
  if (dpc_ptr) {
    kernel_state()->EnsureDpcThread();
  }
  return object->KeSetTimer(due_time, period_ms, dpc_ptr) ? 1 : 0;
}

// DueTime 整个 64 位在 r4 里（内核用的是 64 位寄存器传参，不占 r4/r5 一
// 对），KeSetTimer 的 Dpc 在 r5；KeSetTimerEx 的 Period 在 r5、Dpc 在 r6（真机
// 实测，tmr_probe 的 K 组）。导出框架的参数解码只取每个寄存器的低 32 位，
// 所以直接从上下文里取。
dword_result_t KeSetTimer_entry(pointer_t<X_KTIMER> timer,
                                const ppc_context_t& ctx) {
  return xeKeSetTimer(timer, int64_t(ctx->r[4]), 0, uint32_t(ctx->r[5]));
}
DECLARE_XBOXKRNL_EXPORT1(KeSetTimer, kThreading, kImplemented);

dword_result_t KeSetTimerEx_entry(pointer_t<X_KTIMER> timer,
                                  const ppc_context_t& ctx) {
  return xeKeSetTimer(timer, int64_t(ctx->r[4]), uint32_t(ctx->r[5]),
                      uint32_t(ctx->r[6]));
}
DECLARE_XBOXKRNL_EXPORT1(KeSetTimerEx, kThreading, kImplemented);

dword_result_t KeCancelTimer_entry(pointer_t<X_KTIMER> timer) {
  auto object = XObject::GetNativeObject<XTimer>(
      kernel_state(), timer, X_OBJECT_TYPES::UndefinedObject);
  if (!object) {
    XELOGW("KeCancelTimer: {:08X} is not an initialized KTIMER",
           kernel_memory()->HostToGuestVirtual(timer));
    return 0;
  }
  // 原先在定时器表里为 1（这次调用之后就不在了），已经到期或者没设定过为 0。
  return object->KeCancelTimer() ? 1 : 0;
}
DECLARE_XBOXKRNL_EXPORT1(KeCancelTimer, kThreading, kImplemented);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Threading);
