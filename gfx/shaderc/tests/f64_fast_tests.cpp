// SPDX-License-Identifier: GPL-2.0-only
//
// anyps5_sf64_interp_f16 (the f32-only replacement for AnyPS5's binary64 emulation of v_fma_mix_f16 / v_interp_p2_f16)
// against a host port of that emulation (SpirvAluEmitterFloat64.cpp: Interpolate with halfResult, round to nearest even,
// quiet NaNs) in IEEE binary64. Bit for bit on every sample except the documented class: the sign of a zero result when
// |a*b| < 2^-76 and |c| < 2^-76. Run on the host (full denormal support), so denormal operands are exercised too; on
// Apple GPUs (which flush f32 denormals) the GPU run of the same function was compared against the same oracle in the
// commit message of the change.
#include "softf64/anyps5_softf64.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>

namespace {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

u64 Bits(double d) { u64 b; std::memcpy(&b, &d, 8); return b; }
double Dbl(u64 b) { double d; std::memcpy(&d, &b, 8); return d; }

double AddRoundToOdd(double lhs, double rhs) {
    const double sum = lhs + rhs;
    const double rp = sum - lhs;
    const double lp = sum - rp;
    const double low = (lhs - lp) + (rhs - rp);
    const u64 r = Bits(sum), e = Bits(low);
    const bool awayFromZero = ((r ^ e) >> 63) != 0;
    const u64 truncated = awayFromZero ? r - 1 : r;
    return low != 0.0 ? Dbl(truncated | 1) : sum;
}

double RoundToPrecision(double value, int fractionBits, int smallestStep) {
    const u64 b = Bits(value);
    const int exponent = static_cast<int>((b >> 52) & 0x7ff);
    const int step = std::max(exponent - fractionBits, smallestStep);
    const u64 sign = b & (1ull << 63);
    const double magic = Dbl(sign | (static_cast<u64>(step + 52) << 52));
    const double rounded = (value + magic) - magic;
    return Dbl((Bits(rounded) & 0x7fffffffffffffffull) | sign);
}

u32 Oracle(u32 ab, u32 bb, u32 cb) {
    float a, b, c;
    std::memcpy(&a, &ab, 4); std::memcpy(&b, &bb, 4); std::memcpy(&c, &cb, 4);
    const double product = static_cast<double>(a) * static_cast<double>(b);
    const double sum = AddRoundToOdd(product, static_cast<double>(c));
    u64 r = Bits(RoundToPrecision(sum, 10, 999));
    u32 hi = static_cast<u32>(r >> 32);
    if ((hi & 0x7fffffffu) > 0x40f00000u) r = static_cast<u64>((hi & 0x80000000u) | 0x40f00000u) << 32;
    hi = static_cast<u32>(r >> 32);
    const u32 lo = static_cast<u32>(r), sign = hi & 0x80000000u, exponent = (hi >> 20) & 0x7ff;
    const u32 normal = ((exponent - 896u) << 23) | ((hi & 0xfffffu) << 3) | (lo >> 29);
    const u32 subnormal = static_cast<u32>(Dbl((static_cast<u64>(hi & 0x7fffffffu) << 32) | lo) * Dbl(0x4940000000000000ull));
    u32 result = exponent < 897u ? subnormal : normal;
    if (exponent >= 1151u) result = 0x7f800000u;
    const u32 finite = result | sign;
    const auto nonFinite = [](u32 x) { return (x & 0x7f800000u) == 0x7f800000u; };
    const auto nan = [](u32 x) { return (x & 0x7fffffffu) > 0x7f800000u; };
    const auto inf = [](u32 x) { return (x & 0x7fffffffu) == 0x7f800000u; };
    const auto zero = [](u32 x) { return (x & 0x7fffffffu) == 0u; };
    const double unbounded = product + static_cast<double>(c);
    u32 special = std::isnan(unbounded) ? 0xffc00000u : ((static_cast<u32>(Bits(unbounded) >> 32) & 0x80000000u) | 0x7f800000u);
    const bool invalid = (inf(ab) && zero(bb)) || (zero(ab) && inf(bb));
    if (nan(cb) && !invalid) special = cb | 0x400000u;
    if (nan(bb)) special = bb | 0x400000u;
    if (nan(ab)) special = ab | 0x400000u;
    return nonFinite(ab) || nonFinite(bb) || nonFinite(cb) ? special : finite;
}

struct Gen {
    std::mt19937_64 rng;
    explicit Gen(u64 seed) : rng(seed) {}
    static u32 Pack(float f) { u32 b; std::memcpy(&b, &f, 4); return b; }
    static float Unpack(u32 b) { float f; std::memcpy(&f, &b, 4); return f; }
    u32 One(int mode) {
        const u64 r = rng();
        switch (mode) {
            case 0: return static_cast<u32>(r);
            case 1: return Pack(std::ldexp(1.0f + static_cast<float>((r >> 8) % 2048) / 2048.0f, static_cast<int>(r % 40) - 24) * ((r >> 63) ? -1.0f : 1.0f));
            case 2: return (static_cast<u32>(r) & 0x807fffffu) | ((127u - 12u + static_cast<u32>((r >> 40) % 30)) << 23);
            case 3: return (static_cast<u32>(r) & 0x80000000u) | ((127u - 20u + static_cast<u32>((r >> 50) % 36)) << 23) | (static_cast<u32>((r >> 8) & 0xfff) << 11);
            default: {
                static const u32 special[] = {0u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u, 0x00000001u, 0x007fffffu,
                    0x00800000u, 0x477fe000u, 0x47800000u, 0x477ff000u, 0x33000000u, 0x33800000u, 0x7f7fffffu, 0xff7fffffu, 0x38800000u, 0x387fc000u};
                return special[r % (sizeof(special) / sizeof(special[0]))];
            }
        }
    }
    void Triple(u32 out[3]) {
        u32 a = One(static_cast<int>(rng() % 5)), b = One(static_cast<int>(rng() % 5)), c = One(static_cast<int>(rng() % 5));
        const auto kind = rng() % 6;
        if (kind == 0) {  // near total cancellation
            float p = Unpack(a) * Unpack(b);
            if (rng() % 2) p = std::nextafter(p, 0.0f);
            if (rng() % 4 == 0) p = std::nextafter(p, 1e30f);
            c = Pack(-p);
        } else if (kind == 1) {  // f16-like operands, sum within an ulp of a rounding midpoint
            a = One(1);
            b = One(1);
            float m = std::ldexp(1.0f + static_cast<float>(((rng() >> 5) % 4096) * 2 + 1) / 8192.0f, static_cast<int>(rng() % 30) - 20);
            if (rng() % 2) m = -m;
            float fc = m - Unpack(a) * Unpack(b);
            const auto k = rng() % 6;
            if (k == 1) fc = std::nextafter(fc, 1e30f);
            if (k == 2) fc = std::nextafter(fc, -1e30f);
            c = Pack(fc);
        }
        out[0] = a; out[1] = b; out[2] = c;
    }
};

}  // namespace

int main(int argc, char** argv) {
    const long samples = argc > 1 ? std::atol(argv[1]) : 6000000;
    Gen gen(0xf16f16f16ULL);
    long bad = 0, zeroSignClass = 0, cancellations = 0;
    for (long i = 0; i < samples; ++i) {
        u32 t[3];
        gen.Triple(t);
        const u32 want = Oracle(t[0], t[1], t[2]), got = anyps5_sf64_interp_f16(t[0], t[1], t[2]);
        if (want == got) continue;
        const bool bothZero = (want & 0x7fffffffu) == 0u && (got & 0x7fffffffu) == 0u;
        const bool tiny = std::fabs(Gen::Unpack(t[0]) * Gen::Unpack(t[1])) < 0x1p-76f && std::fabs(Gen::Unpack(t[2])) < 0x1p-76f;
        if (bothZero && tiny) {
            ++zeroSignClass;
            continue;
        }
        if (bad++ < 20) std::printf("MISMATCH a=%08x b=%08x c=%08x want=%08x got=%08x\n", t[0], t[1], t[2], want, got);
    }
    // Hand-picked corners of the clamp / special-case table.
    static const u32 corners[][3] = {
        {0x3f800000u, 0x477fe000u, 0x00000000u}, {0x3f800000u, 0x477ff000u, 0x00000000u}, {0x3f800000u, 0x47800000u, 0x00000000u},
        {0x3f800000u, 0x7f7fffffu, 0x7f7fffffu}, {0x80000000u, 0x3f800000u, 0x80000000u}, {0x3f800000u, 0xbf800000u, 0x3f800000u},
        {0x7f800000u, 0x00000000u, 0x3f800000u}, {0x7f800000u, 0x3f800000u, 0xff800000u}, {0x7fc00001u, 0x3f800000u, 0x7f800000u},
    };
    for (const auto& t : corners) {
        const u32 want = Oracle(t[0], t[1], t[2]), got = anyps5_sf64_interp_f16(t[0], t[1], t[2]);
        if (want != got) {
            std::printf("CORNER MISMATCH a=%08x b=%08x c=%08x want=%08x got=%08x\n", t[0], t[1], t[2], want, got);
            ++bad;
        }
    }
    (void)cancellations;
    std::printf("interp_f16: %ld samples, %ld mismatches, %ld in the documented zero-sign class\n", samples, bad, zeroSignClass);
    return bad == 0 ? 0 : 1;
}
