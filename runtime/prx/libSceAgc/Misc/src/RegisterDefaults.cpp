#include "prx/libSceAgc/Command/include/RegisterDefaults.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"
#include "prx/libSceAgc/Misc/include/RegisterDefaults.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

extern "C" {

void* APS5_VABI sceAgcGetRegisterDefaults() {
    // The legacy API has no version argument; use the baseline public table.
    return Agc::Command::GetRegisterDefaults(0, false, __func__);
}

void* APS5_VABI sceAgcGetRegisterDefaultsInternal() {
    return Agc::Command::GetRegisterDefaults(0, true, __func__);
}

void* APS5_VABI sceAgcGetRegisterDefaults2(std::uint32_t version) {
    return Agc::Command::GetRegisterDefaults(version, false, __func__);
}

void* APS5_VABI sceAgcGetRegisterDefaults2Internal(std::uint32_t version) {
    return Agc::Command::GetRegisterDefaults(version, true, __func__);
}

}

// NID exports (port): NID = sha1-NID of the AnyPS5 function name (evidence/tools/nid.py).
APS5_EXPORT("Wi82ArQtAwg", sceAgcGetRegisterDefaults);
APS5_EXPORT("uIwxsqDlHRc", sceAgcGetRegisterDefaultsInternal);
APS5_EXPORT("2JtWUUiYBXs", sceAgcGetRegisterDefaults2);
APS5_EXPORT("wRbq6ZjNop4", sceAgcGetRegisterDefaults2Internal);

// sceAgcGetDefaultCxStateFlat(out, first, end, state) - our reconstruction (AnyPS5 aborted, "unknown signature").
// Signature and use from the title (static disassembly of the Silent Hill eboot, nothing executed): its SDK
// wrapper at 0x48efbb0 checks first <= 0x3FF, end <= 0x400, first < end (else returns 0x8A6C0044) and passes the
// sceAgcInit_0090 state word as the 4th argument; its callers (0x49b22e0, 0x49b2340) pass a 0x400-dword buffer with
// first = 0, end = 0x400, and otherwise fill that buffer with 0xDEADBEEF themselves. So the result is the flat
// default context state: out[i - first] = default of context register 0xA000 + i for every i in [first, end).
// Values: the public context-register defaults (bank 0 of GetRegisterDefaults2) of the version the title passed
// to sceAgcInit_0090 (13, the newest table, before any init); a register with no default there is 0, its
// CLEAR_STATE reset value; the first entry wins if the table lists a register twice. Invalid ranges or a null
// buffer return 0x8A6C0044 (the wrapper's code); the state word is not needed to compute the table.
extern "C" int APS5_VABI sceAgcGetDefaultCxStateFlat(std::uint32_t* out, std::uint32_t first, std::uint32_t end, std::uint32_t state) {
    (void)state;
    constexpr int InvalidRange = static_cast<int>(0x8A6C0044u);
    if (out == nullptr || first > 0x3ffu || end > 0x400u || first >= end) return InvalidRange;
    std::uint32_t count = 0;
    const ShaderRegister* defaults = Agc::Command::ContextRegisterDefaults(Agc::Command::InitVersion(13), count);
    std::array<bool, 0x400> seen{};
    std::fill_n(out, end - first, 0u);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto offset = defaults[i].offset;
        if (offset >= 0x400u || seen[offset]) continue;
        seen[offset] = true;
        if (offset >= first && offset < end) out[offset - first] = defaults[i].value;
    }
    return 0;
}

APS5_EXPORT("AAeX-U5-P3M", sceAgcGetDefaultCxStateFlat);
