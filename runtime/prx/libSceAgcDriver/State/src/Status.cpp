// libSceAgcDriver debugger/capture status. Base: AnyPS5 libSceAgcDriver/State/src/Status.cpp and Unimplemented.cpp
// (GPL-2.0, @5507642).
// The native build has no GPU debugger, trace or capture tool attached, so (console behaviour without a tool):
//  * IsCaptureInProgress / IsTraceInProgress / IsSubmitValidationEnabled answer false (AnyPS5);
//  * GetShaderDebuggingStatus answers 1 (AnyPS5's value);
//  * RequestCaptureStart / RequestCaptureStop / TriggerCapture fail with 0x8A6C1000, AnyPS5's DEBUG_UNAVAILABLE
//    for its other debug-tool entry points (port change: AnyPS5 aborted with NotImplemented here). The title's SDK
//    wrappers for them (eboot 0x48efbe0..0x48efc10) have no callers. TriggerCapture takes (mode, path): the wrapper
//    0x48efbf0 calls it as (0, path).
#include "prx/libSceAgcDriver/State/include/Status.hpp"
#include "prx/libSceAgcDriver/include/AgcDriverErrors.hpp"

#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

bool APS5_VABI sceAgcDriverIsCaptureInProgress(void) {
    return false;
}

bool APS5_VABI sceAgcDriverIsTraceInProgress(void) {
    return false;
}

bool APS5_VABI sceAgcDriverIsSubmitValidationEnabled(void) {
    return false;
}

int APS5_VABI sceAgcDriverGetShaderDebuggingStatus(void) {
    return 1;
}

int APS5_VABI sceAgcDriverRequestCaptureStart(const char* path) {
    (void)path;
    return AgcDriver::Errors::DebugUnavailable;
}

int APS5_VABI sceAgcDriverRequestCaptureStop(void) {
    return AgcDriver::Errors::DebugUnavailable;
}

int APS5_VABI sceAgcDriverTriggerCapture(uint32_t mode, const char* path) {
    (void)mode;
    (void)path;
    return AgcDriver::Errors::DebugUnavailable;
}

}

APS5_EXPORT("Ddwk4gLT5j0", sceAgcDriverIsCaptureInProgress);
APS5_EXPORT("+TN0oRTBxJQ", sceAgcDriverIsTraceInProgress);
APS5_EXPORT("qspAL8bgcBY", sceAgcDriverIsSubmitValidationEnabled);
APS5_EXPORT("rJUyMrDdxJg", sceAgcDriverGetShaderDebuggingStatus);
APS5_EXPORT("SAfhzJPcjuk", sceAgcDriverRequestCaptureStart);
APS5_EXPORT("FOwvmNlFLjM", sceAgcDriverRequestCaptureStop);
APS5_EXPORT("Xq5WmbwPTnQ", sceAgcDriverTriggerCapture);
