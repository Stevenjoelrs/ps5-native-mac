// Result type shared by the platform layer. No exceptions cross this interface: callers (libkernel)
// translate Err into SCE / POSIX error codes, and abort on states they cannot handle.
#pragma once

#include <cstdint>

namespace rt::platform {

enum class Err : std::uint8_t {
    Ok = 0,
    Invalid,      // bad argument (null, zero size, unknown flag)
    Unaligned,    // address/size/alignment not a multiple of the host page or not a power of two
    NoSpace,      // requested fixed range is (partly) occupied, or no free range of that size
    NoMemory,     // the OS could not back the request
    NotFound,     // address not mapped
    Timeout,      // timed wait expired
    Interrupted,  // wait interrupted (signal); caller re-checks its condition
    Unsupported,  // the host cannot do this (e.g. hard CPU affinity on Apple Silicon)
    Os,           // other OS failure; Status::os_code holds errno / kern_return_t
};

struct Status {
    Err err = Err::Ok;
    int os_code = 0;

    constexpr bool ok() const { return err == Err::Ok; }
    constexpr explicit operator bool() const { return ok(); }
    static constexpr Status Ok() { return {}; }
    static constexpr Status Fail(Err e, int code = 0) { return {e, code}; }
};

const char* ErrName(Err e);

}  // namespace rt::platform
