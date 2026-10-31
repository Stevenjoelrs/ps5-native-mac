#include "SceTypes.hpp"
#include "prx/libc/include/ApplicationHeap.hpp"
#include "prx/libkernel/Pthread/include/ThreadLifecycle.hpp"

// Darwin does not expose the ELF link-map API used by the portable RTLD port.
// The launcher owns every guest image, so lifecycle callbacks and allocator
// handoff remain meaningful without dladdr/dlclose bookkeeping.
extern "C" {
void APS5_VABI sceKernelRtldSetApplicationHeapAPI(void** api) { ApplicationHeapRegister_nid_no_patch(api); }
int APS5_VABI sceKernelRtldThreadAtexitDecrement(const void*) { return 0; }
int APS5_VABI sceKernelRtldThreadAtexitIncrement(const void*) { return 0; }
void APS5_VABI sceKernelSetThreadAtexitCount(get_thread_atexit_count_func_t callback) { ThreadLifecycle::SetThreadAtexitCount(callback); }
void APS5_VABI sceKernelSetThreadAtexitReport(thread_atexit_report_func_t callback) { ThreadLifecycle::SetThreadAtexitReport(callback); }
void APS5_VABI sceKernelSetThreadDtors(thread_dtors_func_t callback) { ThreadLifecycle::SetThreadDtors(callback); }
}
