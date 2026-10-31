// GX-VIDEOOUT-FLIP contract point (4) enforced on the runtime side of the driver boundary: gpuReady(context) is
// called exactly once per PresentBuffer/PresentClear, before the call returns, and not at all if the call throws.
// AnyPS5's Driver::Present (compiled unchanged by gfx, Execution/src/Driver/Presentation.cpp @5507642) calls
// gpuReady and then still runs code that can throw (reportPresents under APS5_PROFILE_DRAW, CheckFailure, the
// catch(...) rethrow), so a caller could see gpuReady fire and the call fail (gfx note 6296288).
// These wrappers hand the driver a recording shim instead of the caller's callback and call the real one only
// after the driver call returned normally:
//  * driver returns, shim called once        -> gpuReady(context) once, then return;
//  * driver throws (before or after the shim) -> exception propagates, gpuReady never called;
//  * driver returns, shim called 0 or >1 times -> std::logic_error "[GX-VIDEOOUT-FLIP] ...", gpuReady never called.
// Presentation.hpp (the binding contract header) is unchanged; libSceVideoOut presents only through these.
#ifndef PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_PRESENTCONTRACT_HPP
#define PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_PRESENTCONTRACT_HPP

#include "prx/libSceAgcDriver/Execution/include/DisplayBuffer.hpp"
#include "prx/libSceAgcDriver/Execution/include/Presentation.hpp"

namespace AgcDriver {

void PresentBufferOnce(const PresentationWindow& window, const DisplayBuffer& buffer, void (*gpuReady)(void*), void* context);
void PresentClearOnce(const PresentationWindow& window, bool opaque, void (*gpuReady)(void*), void* context);

}  // namespace AgcDriver

#endif
