// Guest `long double` for the native Mac port (port addition; ABI_BRIDGE.md §3.1).
//
// On the PS5 (x86-64 SysV) `long double` is the x87 80-bit extended format stored in a 16-byte slot
// (64-bit significand with an explicit integer bit, 15-bit exponent, sign; bytes 10..15 unused). On Apple
// arm64 host `long double` is IEEE double, and on Linux aarch64 (the sandbox) it is IEEE quad, so no export
// may use the host type for a guest value. Exports take and return GuestLongDouble; the thunk layer moves it
// through the guest argument area and x87 st(0).
//
// Conversions:
//  * FromDouble: exact (every double is representable).
//  * ToDouble: IEEE round-to-nearest-even, overflow -> inf, gradual underflow, NaN payload kept (quieted),
//    unnormal / pseudo-NaN / pseudo-infinity encodings (invalid operands on a 387+) -> the x87 default
//    quiet NaN ("real indefinite", negative).
#ifndef PRX_COMMON_RT_GUEST_LONG_DOUBLE_HPP
#define PRX_COMMON_RT_GUEST_LONG_DOUBLE_HPP

#include <bit>
#include <cstdint>

struct GuestLongDouble {
    std::uint64_t significand;   // bit 63 = explicit integer bit
    std::uint16_t signExponent;  // bit 15 = sign, bits 14..0 = biased exponent (bias 16383)
    std::uint16_t unused[3];
};
static_assert(sizeof(GuestLongDouble) == 16);

namespace rt::longdouble {

inline GuestLongDouble FromDouble(double value) {
    const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 48) & 0x8000u);
    const unsigned exponent = static_cast<unsigned>((bits >> 52) & 0x7ffu);
    const std::uint64_t fraction = bits & 0x000fffffffffffffull;
    GuestLongDouble out{};
    if (exponent == 0x7ffu) {
        out.signExponent = sign | 0x7fffu;
        out.significand = 0x8000000000000000ull | (fraction << 11);
    } else if (exponent == 0) {
        out.signExponent = sign;
        if (fraction != 0) {
            const int lz = std::countl_zero(fraction);           // >= 12
            const int top = 63 - lz;                             // value = 1.x * 2^(top - 1074)
            out.significand = fraction << lz;
            out.signExponent = static_cast<std::uint16_t>(sign | (top - 1074 + 16383));
        }
    } else {
        out.signExponent = static_cast<std::uint16_t>(sign | (exponent - 1023 + 16383));
        out.significand = 0x8000000000000000ull | (fraction << 11);
    }
    return out;
}

inline double ToDouble(const GuestLongDouble& value) {
    const std::uint64_t sign = static_cast<std::uint64_t>(value.signExponent & 0x8000u) << 48;
    const int exponent = value.signExponent & 0x7fff;
    std::uint64_t m = value.significand;
    const bool integerBit = (m >> 63) != 0;
    constexpr std::uint64_t indefinite = 0xfff8000000000000ull;
    if (exponent == 0x7fff) {
        if (!integerBit) return std::bit_cast<double>(indefinite);              // pseudo-NaN / pseudo-inf
        if ((m << 1) == 0) return std::bit_cast<double>(sign | 0x7ff0000000000000ull);
        return std::bit_cast<double>(sign | 0x7ff8000000000000ull | ((m << 1) >> 12));
    }
    if (exponent != 0 && !integerBit) return std::bit_cast<double>(indefinite);  // unnormal
    if (m == 0) return std::bit_cast<double>(sign);
    const int lz = std::countl_zero(m);
    m <<= lz;
    int e = (exponent == 0 ? 1 : exponent) - 16383 - lz;  // value = 1.f * 2^e, m bit 63 set
    if (e > 1023) return std::bit_cast<double>(sign | 0x7ff0000000000000ull);
    int shift = 11;
    if (e < -1022) shift += -1022 - e;
    if (shift > 64) return std::bit_cast<double>(sign);  // below half the smallest subnormal
    const unsigned __int128 wide = m;
    std::uint64_t kept = static_cast<std::uint64_t>(wide >> shift);
    const unsigned __int128 rem = wide & ((static_cast<unsigned __int128>(1) << shift) - 1);
    const unsigned __int128 half = static_cast<unsigned __int128>(1) << (shift - 1);
    if (rem > half || (rem == half && (kept & 1))) ++kept;
    if (e < -1022) return std::bit_cast<double>(sign | kept);  // subnormal; a carry into 2^52 is the min normal
    if (kept == (1ull << 53)) { kept >>= 1; ++e; }
    if (e > 1023) return std::bit_cast<double>(sign | 0x7ff0000000000000ull);
    return std::bit_cast<double>(sign | (static_cast<std::uint64_t>(e + 1023) << 52) | (kept & 0x000fffffffffffffull));
}

inline bool IsNan(const GuestLongDouble& value) {
    return (value.signExponent & 0x7fff) == 0x7fff && (value.significand << 1) != 0;
}

}  // namespace rt::longdouble

#endif
