// Port of AnyPS5 libSceAgc/Misc/src/Debug.cpp (GPL-2.0, @5507642): raises a GPU-debugger exception; with no GPU
// debugger attached (the native build never has one) it is logged and has no other effect, returning 0.
#include "prx/libSceAgc/Misc/include/Debug.hpp"

#include <cstdint>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

int APS5_VABI sceAgcDebugRaiseException(std::uint32_t exceptionId) {
    APS5_LOG_OUT("sceAgcDebugRaiseException exceptionId=0x%08x", static_cast<unsigned>(exceptionId));
    return 0;
}

}

APS5_EXPORT("T6xuVw0KUJo", sceAgcDebugRaiseException);
