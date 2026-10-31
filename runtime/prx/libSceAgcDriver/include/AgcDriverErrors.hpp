// libSceAgcDriver SCE error codes the port returns (GRAPHICS5 facility 0x8A6C).
// Where each value comes from (no SDK header is available, so every code is cited):
//  * 0x8A6C0009 and 0x8A6C0020: returned by the title's own SDK submit wrappers in the Silent Hill eboot
//    (static disassembly, nothing executed): 0x48ef9a9 returns 0x8A6C0009 for a submit mode other than 0 (Dcb)
//    / 1 (Agr), 0x48efa3b returns 0x8A6C0020 for an ACB longer than 0xFFFFF dwords. The port uses them for the
//    same classes of error inside the driver: a bad argument, and a command buffer size the packet field cannot
//    carry.
//  * 0x8A6C0033 and 0x8A6C0035: KytyPS5 src/libs/agc.cpp @16a7fe6 AgcDriverRegisterWorkloadStream
//    (GRAPHICS5_DRIVER_ERROR_INVALID_VALUE for a stream id outside 1..31 or an id already registered,
//    GRAPHICS5_DRIVER_ERROR_INVALID_ARGUMENT for a null stream descriptor); used by the workload-stream calls only.
//  * 0x8A6C1000: AnyPS5 libSceAgcDriver/Unimplemented.cpp DEBUG_UNAVAILABLE, the answer of the debug/validation
//    entry points on a console with no GPU debugger attached.
//  * 0x8A6C9018: AnyPS5 Resource/Registration.cpp SCE_AGC_ERROR_RESOURCE_REGISTRATION_UNAVAILABLE.
#ifndef PRX_LIBSCEAGCDRIVER_INCLUDE_AGCDRIVERERRORS_HPP
#define PRX_LIBSCEAGCDRIVER_INCLUDE_AGCDRIVERERRORS_HPP

namespace AgcDriver::Errors {

inline constexpr int InvalidArgument = static_cast<int>(0x8A6C0009u);
inline constexpr int DriverInvalidValue = static_cast<int>(0x8A6C0033u);
inline constexpr int DriverInvalidArgument = static_cast<int>(0x8A6C0035u);
inline constexpr int InvalidSize = static_cast<int>(0x8A6C0020u);
inline constexpr int DebugUnavailable = static_cast<int>(0x8A6C1000u);
inline constexpr int ResourceRegistrationUnavailable = static_cast<int>(0x8A6C9018u);

}  // namespace AgcDriver::Errors

#endif
