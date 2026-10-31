// SPDX-License-Identifier: GPL-2.0-only
//
// Bit-exact tests of src/softf64/anyps5_softf64.h (the soft-float library spliced into lowered MSL)
// against the host's IEEE double. Every non-NaN result must match bit for bit; a NaN result must
// be NaN, and for the operations with a fixed NaN rule (first NaN operand quieted, else the
// default NaN 0xFFF8000000000000) the payload is checked against that rule.
//
// Inputs: hand-picked edge cases (signed zeros, subnormals, extremes, ties, integers near 2^52,
// 2^31, 2^32, 2^63, 2^64, NaN payloads) crossed with each other, plus random bit patterns, random
// values with nearby exponents (cancellation), and fma cases built to cancel. Iterations per
// operation: ANYPS5_SOFTF64_ITERS (default 200000).
//
// Build flags matter: -ffp-contract=off and no fast-math, so the host reference is plain IEEE.

#include "softf64/anyps5_softf64.h"

#include <cfenv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {

using u64 = std::uint64_t;
using u32 = std::uint32_t;

u64 Bits(double d) { u64 b; std::memcpy(&b, &d, 8); return b; }
double Dbl(u64 b) { double d; std::memcpy(&d, &b, 8); return d; }
u32 FBits(float f) { u32 b; std::memcpy(&b, &f, 4); return b; }
float Flt(u32 b) { float f; std::memcpy(&f, &b, 4); return f; }
bool IsNan(u64 b) { return (b & 0x7fffffffffffffffull) > 0x7ff0000000000000ull; }
bool IsNanF(u32 b) { return (b & 0x7fffffffu) > 0x7f800000u; }

long g_checks = 0;
long g_failures = 0;
std::string g_op;

void Fail(const std::string& what) {
    if (g_failures < 40) std::fprintf(stderr, "FAIL %s: %s\n", g_op.c_str(), what.c_str());
    ++g_failures;
}

std::string Hex(u64 v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%016" PRIx64, v);
    return buf;
}

// Expected NaN for an operation with the library's rule.
u64 NanRule(std::initializer_list<u64> inputs) {
    for (u64 in : inputs) {
        if (IsNan(in)) return in | 0x0008000000000000ull;
    }
    return 0xfff8000000000000ull;
}

void CheckF64(u64 got, double ref, std::initializer_list<u64> inputs, bool payload, const std::string& args) {
    ++g_checks;
    const u64 want = Bits(ref);
    if (IsNan(want)) {
        if (!IsNan(got)) { Fail(args + " want NaN got " + Hex(got)); return; }
        if (payload && got != NanRule(inputs)) Fail(args + " NaN payload " + Hex(got) + " want " + Hex(NanRule(inputs)));
        return;
    }
    if (got != want) Fail(args + " got " + Hex(got) + " want " + Hex(want));
}

void CheckExact(u64 got, u64 want, const std::string& args) {
    ++g_checks;
    if (got != want) Fail(args + " got " + Hex(got) + " want " + Hex(want));
}

std::vector<u64> EdgeValues() {
    std::vector<u64> v = {
        0x0000000000000000ull, 0x0000000000000001ull, 0x0000000000000002ull, 0x0000000000000003ull,
        0x000fffffffffffffull, 0x0008000000000000ull, 0x0007ffffffffffffull, 0x0000000080000000ull,
        0x0010000000000000ull, 0x0010000000000001ull, 0x001fffffffffffffull, 0x0020000000000000ull,
        0x3fe0000000000000ull, 0x3fe0000000000001ull, 0x3fdfffffffffffffull, 0x3ff0000000000000ull,
        0x3ff0000000000001ull, 0x3fefffffffffffffull, 0x3ff8000000000000ull, 0x4000000000000000ull,
        0x4004000000000000ull, 0x400c000000000000ull, 0x3fd5555555555555ull, 0x3fb999999999999aull,
        0x4330000000000000ull, 0x4330000000000001ull, 0x432fffffffffffffull, 0x4340000000000000ull,
        0x433fffffffffffffull, 0x4338000000000000ull, 0x41dfffffffc00000ull, 0x41dfffffffe00000ull,
        0x41e0000000000000ull, 0x41e0000000100000ull, 0x41efffffffe00000ull, 0x41f0000000000000ull,
        0x43dfffffffffffffull, 0x43e0000000000000ull, 0x43efffffffffffffull, 0x43f0000000000000ull,
        0x7fefffffffffffffull, 0x7fe0000000000000ull, 0x7fdfffffffffffffull, 0x7ff0000000000000ull,
        0x7ff8000000000000ull, 0x7ff0000000000001ull, 0x7ff4000000000000ull, 0x7ffc0000deadbeefull,
        0x47efffffe0000000ull, 0x47efffffefffffffull, 0x47effffff0000000ull, 0x47f0000000000000ull,
        0x3810000000000000ull, 0x380fffffffffffffull, 0x3800000000000000ull, 0x36a0000000000000ull,
        0x3690000000000000ull, 0x3690000000000001ull, 0x369fffffffffffffull, 0x37a0000000000000ull,
        0x3c90000000000000ull, 0x3ca0000000000000ull, 0x3cb0000000000000ull, 0x0350000000000000ull,
        0x7c90000000000000ull, 0x0360000000000000ull, 0x4060000000000000ull, 0xbff0000000000000ull,
    };
    const std::size_t n = v.size();
    for (std::size_t i = 0; i < n; ++i) v.push_back(v[i] ^ 0x8000000000000000ull);
    return v;
}

struct Gen {
    std::mt19937_64 rng{0x5f3759df12345678ull};
    u64 Raw() { return rng(); }
    // Biased towards interesting exponents: zero/subnormal, around 1, extremes, specials.
    u64 Value() {
        const u64 r = rng();
        const u64 sign = (r >> 63) << 63;
        u64 frac = rng() & 0x000fffffffffffffull;
        switch ((r >> 56) & 7) {
            case 0: frac >>= (r >> 40) & 63; break;  // sparse fractions
            case 1: frac |= 0x000fffffffffff00ull; break;
            default: break;
        }
        u64 exp;
        switch ((r >> 48) & 15) {
            case 0: exp = 0; break;
            case 1: exp = 0x7ff; break;
            case 2: exp = 1 + ((r >> 8) & 63); break;
            case 3: exp = 0x7fe - ((r >> 8) & 63); break;
            case 4: case 5: case 6: exp = 0x3ff - 32 + ((r >> 8) & 63); break;
            default: exp = (r >> 8) & 0x7ff; break;
        }
        return sign | (exp << 52) | frac;
    }
    // A value whose exponent is within `spread` of b's (for add/sub cancellation and alignment).
    u64 Near(u64 b, int spread) {
        const int exp = int((b >> 52) & 0x7ff);
        int e = exp + int(rng() % (2 * spread + 1)) - spread;
        if (e < 0) e = 0;
        if (e > 0x7fe) e = 0x7fe;
        u64 frac = rng() & 0x000fffffffffffffull;
        if (rng() & 1) frac = (b & 0x000fffffffffffffull) ^ (rng() & ((1ull << (rng() % 53)) - 1));
        return (rng() << 63) | (u64(e) << 52) | frac;
    }
};

long Iterations() {
    const char* env = std::getenv("ANYPS5_SOFTF64_ITERS");
    return env ? std::atol(env) : 200000;
}

template<typename F>
void ForPairs(Gen& gen, F&& f) {
    const auto edges = EdgeValues();
    for (u64 a : edges) for (u64 b : edges) f(a, b);
    const long n = Iterations();
    for (long i = 0; i < n; ++i) {
        f(gen.Raw(), gen.Raw());
        const u64 a = gen.Value();
        f(a, gen.Value());
        f(a, gen.Near(a, 3));
        f(a, gen.Near(a, 60));
    }
}

template<typename F>
void ForSingles(Gen& gen, F&& f) {
    for (u64 a : EdgeValues()) f(a);
    const long n = Iterations() * 4;
    for (long i = 0; i < n; ++i) {
        f(gen.Raw());
        f(gen.Value());
    }
    // Integers and half-integers around the rounding boundaries.
    for (long k = -300; k <= 300; ++k) {
        f(Bits(double(k) * 0.5));
        f(Bits(double(k) * 0.5 + 0x1p-40));
        f(Bits(double(k) * 0.5 - 0x1p-40));
    }
}

std::string Args(u64 a) { return "(" + Hex(a) + ")"; }
std::string Args(u64 a, u64 b) { return "(" + Hex(a) + ", " + Hex(b) + ")"; }
std::string Args(u64 a, u64 b, u64 c) { return "(" + Hex(a) + ", " + Hex(b) + ", " + Hex(c) + ")"; }

// Host references, kept out of line so nothing is folded or contracted.
__attribute__((noinline)) double HAdd(double a, double b) { return a + b; }
__attribute__((noinline)) double HSub(double a, double b) { return a - b; }
__attribute__((noinline)) double HMul(double a, double b) { return a * b; }
__attribute__((noinline)) double HDiv(double a, double b) { return a / b; }

void TestArithmetic() {
    Gen gen;
    g_op = "add";
    ForPairs(gen, [](u64 a, u64 b) { CheckF64(anyps5_sf64_add(a, b), HAdd(Dbl(a), Dbl(b)), {a, b}, true, Args(a, b)); });
    g_op = "sub";
    ForPairs(gen, [](u64 a, u64 b) { CheckF64(anyps5_sf64_sub(a, b), HSub(Dbl(a), Dbl(b)), {a, b}, true, Args(a, b)); });
    g_op = "mul";
    ForPairs(gen, [](u64 a, u64 b) { CheckF64(anyps5_sf64_mul(a, b), HMul(Dbl(a), Dbl(b)), {a, b}, true, Args(a, b)); });
    g_op = "div";
    ForPairs(gen, [](u64 a, u64 b) { CheckF64(anyps5_sf64_div(a, b), HDiv(Dbl(a), Dbl(b)), {a, b}, true, Args(a, b)); });
    // Exact quotients and products land on the tie paths.
    for (long i = 1; i < 4000; ++i) {
        for (long j = 1; j < 40; ++j) {
            const u64 a = Bits(double(i * j)), b = Bits(double(j));
            CheckF64(anyps5_sf64_div(a, b), HDiv(Dbl(a), Dbl(b)), {a, b}, true, Args(a, b));
        }
    }
}

void TestFma() {
    Gen gen;
    g_op = "fma";
    const auto check = [](u64 a, u64 b, u64 c) {
        CheckF64(anyps5_sf64_fma(a, b, c), std::fma(Dbl(a), Dbl(b), Dbl(c)), {a, b, c}, true, Args(a, b, c));
    };
    const auto edges = EdgeValues();
    for (u64 a : edges) for (u64 b : edges) for (std::size_t k = 0; k < edges.size(); k += 3) check(a, b, edges[k]);
    const long n = Iterations();
    for (long i = 0; i < n; ++i) {
        check(gen.Raw(), gen.Raw(), gen.Raw());
        const u64 a = gen.Value(), b = gen.Value();
        check(a, b, gen.Value());
        // c close to -a*b: massive cancellation, the result is the rounding error of a*b.
        const double p = HMul(Dbl(a), Dbl(b));
        if (std::isfinite(p)) {
            const u64 c = Bits(-p) + (gen.Raw() % 5) - 2;
            check(a, b, c);
            check(a, b, Bits(-p));
            check(a, b, gen.Near(Bits(p), 60));
        }
        // Small exponents: products and sums in the subnormal range.
        const u64 sa = (gen.Raw() & 0x800fffffffffffffull) | (u64(0x1c0 + gen.Raw() % 128) << 52);
        const u64 sb = (gen.Raw() & 0x800fffffffffffffull) | (u64(0x1c0 + gen.Raw() % 128) << 52);
        check(sa, sb, gen.Raw() & 0x800fffffffffffffull);
    }
}

void TestSqrt() {
    Gen gen;
    g_op = "sqrt";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_sqrt(a), std::sqrt(Dbl(a)), {a}, true, Args(a)); });
    for (u64 k = 1; k < 200000; ++k) {  // perfect squares and their neighbours
        const u64 sq = Bits(double(k) * double(k));
        for (u64 a : {sq, sq + 1, sq - 1}) CheckF64(anyps5_sf64_sqrt(a), std::sqrt(Dbl(a)), {a}, true, Args(a));
    }
    g_op = "rcp";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_rcp(a), HDiv(1.0, Dbl(a)), {a}, true, Args(a)); });
    g_op = "rsq";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_rsq(a), HDiv(1.0, std::sqrt(Dbl(a))), {a}, true, Args(a)); });
}

void TestRounding() {
    Gen gen;
    g_op = "trunc";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_trunc(a), std::trunc(Dbl(a)), {a}, true, Args(a)); });
    g_op = "floor";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_floor(a), std::floor(Dbl(a)), {a}, true, Args(a)); });
    g_op = "ceil";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_ceil(a), std::ceil(Dbl(a)), {a}, true, Args(a)); });
    g_op = "roundeven";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_roundeven(a), std::nearbyint(Dbl(a)), {a}, true, Args(a)); });
    g_op = "round";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_round(a), std::round(Dbl(a)), {a}, true, Args(a)); });
    g_op = "fract";
    ForSingles(gen, [](u64 a) { CheckF64(anyps5_sf64_fract(a), HSub(Dbl(a), std::floor(Dbl(a))), {a}, true, Args(a)); });
    g_op = "abs/neg/sign";
    ForSingles(gen, [](u64 a) {
        CheckExact(anyps5_sf64_abs(a), Bits(std::fabs(Dbl(a))), Args(a));
        CheckExact(anyps5_sf64_neg(a), a ^ 0x8000000000000000ull, Args(a));
        const double d = Dbl(a);
        const u64 want = IsNan(a) ? (a | 0x0008000000000000ull) : (d == 0.0 ? a : Bits(std::copysign(1.0, d)));
        CheckExact(anyps5_sf64_sign(a), want, Args(a));
    });
}

void TestLdexpFrexp() {
    Gen gen;
    g_op = "ldexp";
    std::mt19937 small(7);
    ForSingles(gen, [&](u64 a) {
        for (int n : {0, 1, -1, 52, -52, 1023, -1022, -1074, -1075, 1100, -1100, 2098, -2098, 5000, -5000,
                      int(small() % 2200) - 1100, int(small() % 120) - 60}) {
            CheckF64(anyps5_sf64_ldexp(a, n), std::ldexp(Dbl(a), n), {a}, true, Args(a) + " n=" + std::to_string(n));
        }
    });
    g_op = "frexp";
    ForSingles(gen, [](u64 a) {
        int e = 0;
        const double m = std::frexp(Dbl(a), &e);
        const bool special = IsNan(a) || std::isinf(Dbl(a));
        CheckF64(anyps5_sf64_frexp_mant(a), m, {a}, true, Args(a));
        ++g_checks;
        if (!special && anyps5_sf64_frexp_exp(a) != e) Fail(Args(a) + " exp " + std::to_string(anyps5_sf64_frexp_exp(a)) + " want " + std::to_string(e));
        if (special && anyps5_sf64_frexp_exp(a) != 0) Fail(Args(a) + " special exp not 0");
    });
}

void TestCompareMinMax() {
    Gen gen;
    g_op = "compare";
    ForPairs(gen, [](u64 ua, u64 ub) {
        const double a = Dbl(ua), b = Dbl(ub);
        const bool un = std::isnan(a) || std::isnan(b);
        const struct { bool got, want; const char* name; } r[] = {
            {anyps5_sf64_oeq(ua, ub), a == b, "oeq"}, {anyps5_sf64_one(ua, ub), !un && a != b, "one"},
            {anyps5_sf64_olt(ua, ub), a < b, "olt"}, {anyps5_sf64_ole(ua, ub), a <= b, "ole"},
            {anyps5_sf64_ogt(ua, ub), a > b, "ogt"}, {anyps5_sf64_oge(ua, ub), a >= b, "oge"},
            {anyps5_sf64_ueq(ua, ub), un || a == b, "ueq"}, {anyps5_sf64_une(ua, ub), a != b, "une"},
            {anyps5_sf64_ult(ua, ub), !(a >= b), "ult"}, {anyps5_sf64_ule(ua, ub), !(a > b), "ule"},
            {anyps5_sf64_ugt(ua, ub), !(a <= b), "ugt"}, {anyps5_sf64_uge(ua, ub), !(a < b), "uge"},
            {anyps5_sf64_ord(ua, ub), !un, "ord"}, {anyps5_sf64_uno(ua, ub), un, "uno"},
            {anyps5_sf64_isnan(ua), std::isnan(a), "isnan"}, {anyps5_sf64_isinf(ua), std::isinf(a), "isinf"},
        };
        for (const auto& c : r) {
            ++g_checks;
            if (c.got != c.want) Fail(std::string(c.name) + Args(ua, ub));
        }
    });
    g_op = "min/max";
    ForPairs(gen, [](u64 ua, u64 ub) {
        const double a = Dbl(ua), b = Dbl(ub);
        u64 wantMin, wantMax;
        if (std::isnan(a) && std::isnan(b)) wantMin = wantMax = ua | 0x0008000000000000ull;
        else if (std::isnan(a)) wantMin = wantMax = ub;
        else if (std::isnan(b)) wantMin = wantMax = ua;
        else if (a == 0.0 && b == 0.0) {  // -0 < +0
            wantMin = (ua >> 63) ? ua : ub;
            wantMax = (ua >> 63) ? ub : ua;
        } else {
            wantMin = a < b ? ua : ub;
            wantMax = a > b ? ua : ub;
            if (a == b) wantMin = wantMax = ub;  // equal nonzero values have equal bits
        }
        CheckExact(anyps5_sf64_min(ua, ub), wantMin, Args(ua, ub));
        CheckExact(anyps5_sf64_max(ua, ub), wantMax, Args(ua, ub));
        if (!std::isnan(a) && !std::isnan(b)) {
            CheckF64(anyps5_sf64_min(ua, ub), std::fmin(a, b) == 0.0 ? Dbl(wantMin) : std::fmin(a, b), {}, false, Args(ua, ub));
        }
    });
}

void TestConversions() {
    Gen gen;
    g_op = "f32->f64";
    std::mt19937 r32(11);
    const auto f2d = [](u32 f) {
        const u64 got = anyps5_sf64_from_f32(Flt(f));
        if (IsNanF(f)) {
            CheckExact(got, (u64(f >> 31) << 63) | 0x7ff8000000000000ull | (u64(f & 0x7fffffu) << 29), "(" + Hex(f) + ")");
        } else {
            CheckExact(got, Bits(double(Flt(f))), "(" + Hex(f) + ")");
        }
    };
    for (u32 f : {0u, 1u, 2u, 0x7fffffu, 0x800000u, 0x3f800000u, 0x7f7fffffu, 0x7f800000u, 0x7fc00000u, 0x7f800001u, 0x7fbfffffu, 0x00400000u}) {
        f2d(f);
        f2d(f | 0x80000000u);
    }
    for (long i = 0; i < Iterations() * 4; ++i) f2d(u32(r32()));
    for (u32 f = 0; f < 0x01000000u; f += 7) f2d(f);  // every exponent-0/1 pattern step

    g_op = "f64->f32";
    ForSingles(gen, [](u64 a) {
        const u32 got = FBits(anyps5_sf64_to_f32(a));
        ++g_checks;
        if (IsNan(a)) {
            const u32 want = (u32(a >> 63) << 31) | 0x7fc00000u | u32((a & 0x000fffffffffffffull) >> 29);
            if (got != want) Fail(Args(a) + " NaN got " + Hex(got) + " want " + Hex(want));
            return;
        }
        const u32 want = FBits(float(Dbl(a)));
        if (got != want) Fail(Args(a) + " got " + Hex(got) + " want " + Hex(want));
    });
    // Values near f32 rounding boundaries and the f32 subnormal range.
    for (long i = 0; i < Iterations(); ++i) {
        const u32 f = u32(r32());
        const u64 d = Bits(double(Flt(f)));
        if (IsNan(d)) continue;
        for (u64 a : std::initializer_list<u64>{d, d + 1, d - 1, d + (u64(1) << 28), d + (u64(1) << 28) + 1, d + (u64(1) << 28) - 1}) {
            ++g_checks;
            const u32 got = FBits(anyps5_sf64_to_f32(a)), want = FBits(float(Dbl(a)));
            if (!IsNan(a) && got != want) Fail(Args(a) + " got " + Hex(got) + " want " + Hex(want));
        }
    }

    g_op = "int->f64";
    for (long i = 0; i < Iterations() * 4; ++i) {
        const u64 r = gen.Raw();
        const u64 v = r >> (r & 63);
        CheckExact(anyps5_sf64_from_u32(u32(v)), Bits(double(u32(v))), "u32 " + Hex(v));
        CheckExact(anyps5_sf64_from_i32(u32(v)), Bits(double(std::int32_t(u32(v)))), "i32 " + Hex(v));
        CheckExact(anyps5_sf64_from_u64(v), Bits(double(v)), "u64 " + Hex(v));
        CheckExact(anyps5_sf64_from_i64(v), Bits(double(std::int64_t(v))), "i64 " + Hex(v));
        CheckExact(anyps5_sf64_from_u64(r), Bits(double(r)), "u64 " + Hex(r));
        CheckExact(anyps5_sf64_from_i64(r), Bits(double(std::int64_t(r))), "i64 " + Hex(r));
    }
    for (u64 v : std::initializer_list<u64>{0ull, 1ull, 0x7fffffffull, 0x80000000ull, 0xffffffffull, 0x8000000000000000ull, 0xffffffffffffffffull,
                  0x7fffffffffffffffull, 0x0020000000000001ull, 0x0020000000000003ull, 0x8000000000000400ull, 0x8000000000000c00ull}) {
        CheckExact(anyps5_sf64_from_u64(v), Bits(double(v)), "u64 " + Hex(v));
        CheckExact(anyps5_sf64_from_i64(v), Bits(double(std::int64_t(v))), "i64 " + Hex(v));
        CheckExact(anyps5_sf64_from_i32(u32(v)), Bits(double(std::int32_t(u32(v)))), "i32 " + Hex(v));
    }

    g_op = "f64->int";
    ForSingles(gen, [](u64 a) {
        const double d = Dbl(a);
        const double t = std::trunc(d);
        const auto sat = [&](double lo, double hi) { return std::isnan(d) ? 0.0 : (t < lo ? lo : (t > hi ? hi : t)); };
        const std::int32_t wi32 = std::int32_t(sat(-2147483648.0, 2147483647.0));
        const u32 wu32 = u32(sat(0.0, 4294967295.0));
        std::int64_t wi64;
        if (std::isnan(d)) wi64 = 0;
        else if (t >= 0x1p63) wi64 = std::numeric_limits<std::int64_t>::max();
        else if (t <= -0x1p63) wi64 = std::numeric_limits<std::int64_t>::min();
        else wi64 = std::int64_t(t);
        u64 wu64;
        if (std::isnan(d) || t <= 0.0) wu64 = 0;
        else if (t >= 0x1p64) wu64 = ~0ull;
        else wu64 = u64(t);
        CheckExact(anyps5_sf64_to_i32(a), u32(wi32), "i32" + Args(a));
        CheckExact(anyps5_sf64_to_u32(a), wu32, "u32" + Args(a));
        CheckExact(anyps5_sf64_to_i64(a), u64(wi64), "i64" + Args(a));
        CheckExact(anyps5_sf64_to_u64(a), wu64, "u64" + Args(a));
    });
}

void TestClamp() {
    Gen gen;
    g_op = "clamp";
    for (long i = 0; i < Iterations(); ++i) {
        const u64 x = gen.Value(), lo = gen.Value(), hi = gen.Value();
        CheckExact(anyps5_sf64_clamp(x, lo, hi), anyps5_sf64_min(anyps5_sf64_max(x, lo), hi), Args(x, lo, hi));
    }
}

}

int main() {
    if (std::fegetround() != FE_TONEAREST) {
        std::fprintf(stderr, "host rounding mode is not to-nearest\n");
        return 2;
    }
    if (Dbl(0x0000000000000001ull) * 1.0 == 0.0) {
        std::fprintf(stderr, "host flushes subnormals; reference unusable\n");
        return 2;
    }
    TestArithmetic();
    TestFma();
    TestSqrt();
    TestRounding();
    TestLdexpFrexp();
    TestCompareMinMax();
    TestConversions();
    TestClamp();
    std::printf("softf64: %ld checks, %ld failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
