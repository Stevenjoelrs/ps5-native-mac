// Port of AnyPS5 libSceAgcDriver/Eq/src/Query.cpp (GPL-2.0, @5507642).
// Decoding of a delivered graphics event (filter -14, EVFILT_GRAPHICS_CORE): its ident is the queue id the event
// was added for (sceAgcDriverAddEqEvent), which is both the context id and the event type.
// Port change: AnyPS5 threw std::runtime_error for a null or misaligned event and for out-of-range values (a host
// exception across the guest boundary). The port returns SCE_KERNEL_ERROR_EINVAL (0x80020016) instead, the
// libkernel argument error; both functions return it as their (int / uint32_t) result.
#include "prx/libSceAgcDriver/Eq/include/Query.hpp"

#include <cstdint>
#include <cstddef>
#include <limits>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/KernelErrors.hpp"

namespace {

constexpr std::int16_t EvfiltGraphicsCore = -14;

bool ValidEvent(const KernelEvent* ev) {
    return ev != nullptr && reinterpret_cast<std::uintptr_t>(ev) % alignof(KernelEvent) == 0;
}

}

extern "C" {

uint32_t APS5_VABI sceAgcDriverGetEqContextId(const KernelEvent* ev) {
    if (!ValidEvent(ev) || ev->filter != EvfiltGraphicsCore || ev->ident > std::numeric_limits<uint32_t>::max()) {
        return static_cast<uint32_t>(SCE_KERNEL_ERROR_EINVAL);
    }
    return static_cast<uint32_t>(ev->ident);
}

int APS5_VABI sceAgcDriverGetEqEventType(const KernelEvent* ev) {
    if (!ValidEvent(ev)) return SCE_KERNEL_ERROR_EINVAL;
    if (ev->filter == EvfiltGraphicsCore) {
        if (ev->ident > static_cast<std::uintptr_t>(std::numeric_limits<int>::max())) return SCE_KERNEL_ERROR_EINVAL;
        return static_cast<int>(ev->ident);
    }
    if (ev->data < std::numeric_limits<int>::min() || ev->data > std::numeric_limits<int>::max()) return SCE_KERNEL_ERROR_EINVAL;
    return static_cast<int>(ev->data);
}

}

APS5_EXPORT("Zw7uUVPulbw", sceAgcDriverGetEqContextId);
APS5_EXPORT("5CdQTZIQPxM", sceAgcDriverGetEqEventType);
