// SPDX-License-Identifier: GPL-2.0-only
//
// Just enough of MSL to compile and *run* the compute kernels shaderc emits for the f64 execution
// test on the host: scalar/vector types the test kernels use, as_type, and empty address-space /
// stage keywords. The soft-f64 library is compiled in its Metal configuration (__METAL_VERSION__).
#pragma once
#include <cstdint>
#include <cstring>

#define __METAL_VERSION__ 310
typedef std::uint32_t uint;
typedef std::uint64_t ulong;

struct uint2 {
    uint x, y;
    uint2() = default;
    constexpr uint2(uint a, uint b) : x(a), y(b) {}
};

template<typename T, typename F>
static inline T as_type(F from) {
    static_assert(sizeof(T) == sizeof(F), "as_type size mismatch");
    T to;
    std::memcpy(&to, &from, sizeof to);
    return to;
}

#define kernel
#define device
#define constant
#define thread
namespace metal {}
