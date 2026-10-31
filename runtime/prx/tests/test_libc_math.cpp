// libc Math.cpp: guest errno for the explicit EDOM/ERANGE paths, GuestLongDouble *l functions, guest
// fegetenv from the guest state, PS5 rand sequence.
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "rt/guest_call.hpp"
#include "rt/guest_long_double.hpp"

struct GuestFenv { std::uint32_t control, status, tag; unsigned char other[16]; std::uint32_t mxcsr; };
extern "C" {
int* __error_nid_postfix();
float sinhf_nid_postfix(float);
float atanhf_nid_postfix(float);
double pow_nid_postfix(double, double);
float powf_nid_postfix(float, float);
void sincosf_nid_postfix(float, float*, float*);
double fmod_nid_postfix(double, double);
int __isfinite_nid_postfix(double);
int __signbit_nid_postfix(double);
float _FSinh_nid_postfix(float, float);
GuestLongDouble asinl_nid_postfix(GuestLongDouble);
GuestLongDouble sinl_nid_postfix(GuestLongDouble);
GuestLongDouble frexpl_nid_postfix(GuestLongDouble, int*);
int __signbitl_nid_postfix(GuestLongDouble);
std::int64_t llroundl_nid_postfix(GuestLongDouble);
int rand_nid_postfix();
int rand_r_nid_postfix(unsigned*);
void srand_nid_postfix(unsigned);
int fegetenv_nid_postfix(GuestFenv*);
}

TEST(libc_math_guest_errno_paths) {
    *__error_nid_postfix() = 0;
    CHECK(std::isinf(sinhf_nid_postfix(100.0f)) && *__error_nid_postfix() == 34);
    *__error_nid_postfix() = 0;
    CHECK(std::isnan(atanhf_nid_postfix(2.0f)) && *__error_nid_postfix() == 33);
    *__error_nid_postfix() = 0;
    CHECK(std::isinf(atanhf_nid_postfix(1.0f)) && *__error_nid_postfix() == 34);
    *__error_nid_postfix() = 5;
    CHECK(std::isnan(fmod_nid_postfix(1.0, 0.0)) && *__error_nid_postfix() == 5);  // host libm errno never leaks
}

TEST(libc_math_double_float) {
    CHECK(pow_nid_postfix(2.0, 10.0) == 1024.0);
    CHECK(powf_nid_postfix(1.0f, NAN) == 1.0f);
    float s = 0, c = 0;
    sincosf_nid_postfix(0.0f, &s, &c);
    CHECK(s == 0.0f && c == 1.0f);
    CHECK(__isfinite_nid_postfix(1.0) == 1 && __isfinite_nid_postfix(INFINITY) == 0);
    CHECK(__signbit_nid_postfix(-0.0) == 1);
    CHECK(std::fabs(_FSinh_nid_postfix(1.0f, 2.0f) - 2.0f * std::sinh(1.0f)) < 1e-6f);
}

TEST(libc_math_long_double_is_guest_x87) {
    using namespace rt::longdouble;
    CHECK(ToDouble(asinl_nid_postfix(FromDouble(1.0))) == std::asin(1.0));
    *__error_nid_postfix() = 0;
    CHECK(IsNan(asinl_nid_postfix(FromDouble(2.0))) && *__error_nid_postfix() == 33);
    CHECK(ToDouble(sinl_nid_postfix(FromDouble(0.5))) == std::sin(0.5));
    int e = 0;
    CHECK(ToDouble(frexpl_nid_postfix(FromDouble(8.0), &e)) == 0.5 && e == 4);
    CHECK(__signbitl_nid_postfix(FromDouble(-3.0)) == 1 && __signbitl_nid_postfix(FromDouble(3.0)) == 0);
    CHECK(llroundl_nid_postfix(FromDouble(2.5)) == 3);
}

TEST(libc_rand_is_the_ps5_park_miller_sequence) {
    srand_nid_postfix(1);
    const int a = rand_nid_postfix();
    const int b = rand_nid_postfix();
    srand_nid_postfix(1);
    CHECK(rand_nid_postfix() == a && rand_nid_postfix() == b);
    CHECK(a == 33613);  // FreeBSD do_rand: x = (1 % 0x7ffffffe) + 1 = 2; 16807 * 2 = 33614; returns x - 1
    CHECK(b == 564950497);  // x = 33613 + 1; 16807 * 33614 - 1
    // AnyPS5 GuestMath.cpp reference values; rand_r follows the same sequence as rand.
    unsigned state = 1;
    CHECK(rand_r_nid_postfix(&state) == 33613 && state == 33613u);
    state = 0;
    CHECK(rand_r_nid_postfix(&state) == 16806 && state == 16806u);
    for (const unsigned seed : {0u, 1u, 12345u, 0x7ffffffeu, 0xffffffffu}) {
        srand_nid_postfix(seed);
        state = seed;
        for (int step = 0; step < 8; ++step) CHECK(rand_r_nid_postfix(&state) == rand_nid_postfix());
    }
}

TEST(libc_fegetenv_reads_guest_state) {
    prxtest::EnsureNativeBridge();
    rt::guest::State* s = rt::guest::CurrentState("test");
    CHECK(s != nullptr);
    const auto saved = *s;
    s->fcw = 0x037f;
    s->fsw = static_cast<std::uint16_t>(6u << 11);  // TOP = 6
    s->ftw = 0x40;                                   // physical 6 = ST(0) in use
    const std::uint64_t one = 0x8000000000000000ull;
    const std::uint16_t oneExp = 0x3fff;
    std::memset(s->st, 0, sizeof(s->st));
    std::memcpy(s->st[0], &one, 8);
    std::memcpy(s->st[0] + 8, &oneExp, 2);
    s->mxcsr = 0x1f80 | 0x20;
    s->fop = 0x1d9;
    s->fip = 0x123456789ull;
    GuestFenv env{};
    CHECK(fegetenv_nid_postfix(&env) == 0);
    CHECK((env.control & 0xffff) == 0x037f && ((env.status >> 11) & 7) == 6);
    CHECK((env.tag & 0xffff) == 0xcfff);  // physical 6 valid (00), all others empty (11)
    CHECK(env.mxcsr == (0x1f80u | 0x20u));
    std::uint32_t fip = 0, csop = 0;
    std::memcpy(&fip, env.other, 4);
    std::memcpy(&csop, env.other + 4, 4);
    CHECK(fip == 0x23456789u && (csop >> 16) == 0x1d9);
    *s = saved;
}
