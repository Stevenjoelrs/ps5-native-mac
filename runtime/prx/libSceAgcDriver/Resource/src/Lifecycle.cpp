// Port of AnyPS5 libSceAgcDriver/Resource/src/Lifecycle.cpp (GPL-2.0, @5507642).
// The registry (Registration.cpp) lives in the driver's own memory, so initialisation needs no user memory:
// Init answers 0 and the query reports AnyPS5's 16 KiB requirement for a caller that sizes a block anyway.
// Port change: a null output pointer returns 0x8A6C0009 (AgcDriverErrors.hpp); AnyPS5 returned 0x80020065.
// The title links both but never calls them (their SDK wrappers 0x49c5710 / 0x49c5720 have no callers).
#include "prx/libSceAgcDriver/Resource/include/Lifecycle.hpp"
#include "prx/libSceAgcDriver/include/AgcDriverErrors.hpp"

#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

uint32_t APS5_VABI sceAgcDriverInitResourceRegistration(void) {
    return 0;
}

uint32_t APS5_VABI sceAgcDriverQueryResourceRegistrationUserMemoryRequirements(uint64_t* size_in_bytes) {
    if (size_in_bytes == nullptr) return static_cast<uint32_t>(AgcDriver::Errors::InvalidArgument);
    *size_in_bytes = 0x4000ULL;
    return 0;
}

}

APS5_EXPORT("F0Y42t-3e18", sceAgcDriverInitResourceRegistration);
APS5_EXPORT("AOLcoIkQDgM", sceAgcDriverQueryResourceRegistrationUserMemoryRequirements);
