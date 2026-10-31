// Port helpers: guest errno translation (rt/guest_errno.hpp) and the x87 guest long double
// (rt/guest_long_double.hpp).
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>

#include "minitest.hpp"
#include "rt/guest_errno.hpp"
#include "rt/guest_long_double.hpp"

namespace {
GuestLongDouble Ld(std::uint16_t se, std::uint64_t m) { GuestLongDouble v{}; v.signExponent = se; v.significand = m; return v; }
std::uint64_t Bits(double d) { return std::bit_cast<std::uint64_t>(d); }
}

TEST(guest_errno_translates_host_numbers) {
    using namespace rt::guest_errno;
    CHECK(FromHost(EAGAIN) == 35);
    CHECK(FromHost(ETIMEDOUT) == 60);
    CHECK(FromHost(ENOTEMPTY) == 66);
    CHECK(FromHost(ENOSYS) == 78);
    CHECK(FromHost(EILSEQ) == 86);
    CHECK(FromHost(ERANGE) == 34);
    CHECK(FromHost(0) == 0);
}

TEST(guest_errno_host_call_sets_guest_only_when_host_set) {
    *__error_nid_postfix() = 7;
    errno = 99;
    char* end = nullptr;
    const long long v = rt::guest_errno::HostCall([&] { return std::strtoll("123", &end, 10); });
    CHECK(v == 123 && *__error_nid_postfix() == 7 && errno == 99);  // untouched; host errno restored
    rt::guest_errno::HostCall([&] { return std::strtoll("99999999999999999999999", &end, 10); });
    CHECK(*__error_nid_postfix() == 34);
}

TEST(guest_long_double_from_double_exact) {
    auto one = rt::longdouble::FromDouble(1.0);
    CHECK(one.signExponent == 0x3fff && one.significand == 0x8000000000000000ull);
    auto m2 = rt::longdouble::FromDouble(-2.0);
    CHECK(m2.signExponent == 0xc000 && m2.significand == 0x8000000000000000ull);
    auto z = rt::longdouble::FromDouble(-0.0);
    CHECK(z.signExponent == 0x8000 && z.significand == 0);
    auto inf = rt::longdouble::FromDouble(std::numeric_limits<double>::infinity());
    CHECK(inf.signExponent == 0x7fff && inf.significand == 0x8000000000000000ull);
    auto sub = rt::longdouble::FromDouble(std::numeric_limits<double>::denorm_min());  // 2^-1074
    CHECK(sub.signExponent == 16383 - 1074 && sub.significand == 0x8000000000000000ull);
    auto nan = rt::longdouble::FromDouble(std::bit_cast<double>(0x7ff8000000000123ull));
    CHECK(rt::longdouble::IsNan(nan) && nan.significand == (0xc000000000000000ull | (0x123ull << 11)));
}

TEST(guest_long_double_round_trips_doubles) {
    const double samples[] = {0.1, -3.5, 1e300, 1e-300, 2.2250738585072014e-308, 4.9e-324, 123456789.125,
                              std::numeric_limits<double>::max(), std::numeric_limits<double>::min() / 3};
    for (double d : samples) CHECK(Bits(rt::longdouble::ToDouble(rt::longdouble::FromDouble(d))) == Bits(d));
    const double nanIn = std::bit_cast<double>(0xfff8000000000456ull);
    CHECK(Bits(rt::longdouble::ToDouble(rt::longdouble::FromDouble(nanIn))) == 0xfff8000000000456ull);
}

TEST(guest_long_double_to_double_rounds_to_nearest_even) {
    // 1 + 2^-53 exactly halfway between 1 and nextafter(1): ties to even -> 1.0
    CHECK(rt::longdouble::ToDouble(Ld(0x3fff, 0x8000000000000400ull)) == 1.0);
    // 1 + 2^-53 + 2^-63: above halfway -> next double
    CHECK(rt::longdouble::ToDouble(Ld(0x3fff, 0x8000000000000401ull)) == std::nextafter(1.0, 2.0));
    // (1 + 2^-52) + 2^-53: halfway with odd kept -> rounds up to 1 + 2^-51
    CHECK(rt::longdouble::ToDouble(Ld(0x3fff, 0x8000000000000c00ull)) == 1.0 + std::ldexp(1.0, -51));
    // all ones significand rounds up into the next binade
    CHECK(rt::longdouble::ToDouble(Ld(0x3fff, 0xffffffffffffffffull)) == 2.0);
    // overflow and underflow
    CHECK(std::isinf(rt::longdouble::ToDouble(Ld(0x3fff + 1024, 0x8000000000000000ull))));
    CHECK(rt::longdouble::ToDouble(Ld(16383 - 1075, 0x8000000000000000ull)) == 0.0);           // exactly half min subnormal -> 0
    CHECK(rt::longdouble::ToDouble(Ld(16383 - 1075, 0x8000000000000001ull)) == 4.9e-324);      // just above -> min subnormal
    CHECK(rt::longdouble::ToDouble(Ld(16383 - 2000, 0x8000000000000000ull)) == 0.0);
    // largest finite double plus a bit less than half an ulp stays finite; plus half an ulp ties up to inf
    CHECK(rt::longdouble::ToDouble(Ld(0x3fff + 1023, 0xfffffffffffff800ull)) == std::numeric_limits<double>::max());
    CHECK(std::isinf(rt::longdouble::ToDouble(Ld(0x3fff + 1023, 0xfffffffffffffc00ull))));
}

TEST(guest_long_double_invalid_encodings_are_indefinite) {
    CHECK(Bits(rt::longdouble::ToDouble(Ld(0x3fff, 0x4000000000000000ull))) == 0xfff8000000000000ull);  // unnormal
    CHECK(Bits(rt::longdouble::ToDouble(Ld(0x7fff, 0x0000000000000000ull))) == 0xfff8000000000000ull);  // pseudo-inf
    // pseudo-denormal (exponent 0, integer bit set) = same value as exponent 1
    CHECK(rt::longdouble::ToDouble(Ld(0x0000, 0x8000000000000000ull)) == rt::longdouble::ToDouble(Ld(0x0001, 0x8000000000000000ull)));
}
