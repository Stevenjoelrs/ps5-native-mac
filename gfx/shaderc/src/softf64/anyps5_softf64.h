// SPDX-License-Identifier: GPL-2.0-only
//
// anyps5_softf64.h -- IEEE 754 binary64 arithmetic on 64-bit integers, for GPUs without f64
// (Apple GPUs / Metal has no f64 type). Single source: the same text is spliced into every MSL module that the
// float64 lowering (gfx/shaderc/src/LowerFloat64.cpp) rewrote, and compiled as C++ by
// gfx/shaderc/tests/softf64_tests.cpp, which checks it bit for bit against the host's binary64 arithmetic.
//
// Semantics (all operations):
//   * values are the raw binary64 bit patterns in a 64-bit unsigned integer;
//   * round to nearest, ties to even; subnormal inputs and outputs are preserved (no flush);
//   * every result is correctly rounded (add, sub, mul, div, fma, sqrt, conversions, ldexp);
//   * NaN: if an operand is NaN, the result is the first NaN operand (in argument order) with the
//     quiet bit set; an invalid operation (inf-inf, 0*inf, 0/0, inf/inf, sqrt(<0)) returns the
//     default NaN 0xFFF8000000000000 (RDNA's and AnyPS5's default NaN).
//   * float -> integer conversions truncate toward zero and saturate; NaN converts to 0 (RDNA
//     V_CVT_*_F64 behaviour; SPIR-V leaves out-of-range conversions undefined).
//
// No 64-bit float is used anywhere, and no shift is ever by >= the operand width.
//
// The algorithms for add/sub/mul/fma/rounding follow the structure of Berkeley SoftFloat release
// 3e (John R. Hauser; BSD-3-Clause, GPL-compatible): Copyright 2011-2017 The Regents of the
// University of California. Division and square root are plain restoring (bit-serial) integer
// algorithms with an exact remainder for the sticky bit.

#ifndef ANYPS5_SOFTF64_H
#define ANYPS5_SOFTF64_H

#if defined(__METAL_VERSION__)
#define SF64_U64 ulong
#define SF64_I64 long
#define SF64_U32 uint
#define SF64_I32 int
#define SF64_FN static inline
#define SF64_F32_TO_BITS(x) as_type<uint>(x)
#define SF64_BITS_TO_F32(x) as_type<float>(x)
#define SF64_FMA32(x, y, z) fma((x), (y), (z))
#else
#include <cmath>
#include <cstdint>
#include <cstring>
#define SF64_U64 std::uint64_t
#define SF64_I64 std::int64_t
#define SF64_U32 std::uint32_t
#define SF64_I32 std::int32_t
#define SF64_FN static inline
static inline std::uint32_t anyps5_sf64_host_f32_bits(float x) { std::uint32_t b; std::memcpy(&b, &x, 4); return b; }
static inline float anyps5_sf64_host_bits_f32(std::uint32_t b) { float x; std::memcpy(&x, &b, 4); return x; }
#define SF64_F32_TO_BITS(x) anyps5_sf64_host_f32_bits(x)
#define SF64_BITS_TO_F32(x) anyps5_sf64_host_bits_f32(x)
#define SF64_FMA32(x, y, z) std::fmaf((x), (y), (z))
#endif

// No mul+add fusion inside the f32 emulation helpers below (their TwoSum/round-to-odd steps need separate roundings).
#if defined(__clang__)
#define SF64_NO_CONTRACT _Pragma("clang fp contract(off)")
#else
#define SF64_NO_CONTRACT
#endif

#define SF64_K(x) ((SF64_U64)(x##UL))
#define SF64_SIGN SF64_K(0x8000000000000000)
#define SF64_DEFAULT_NAN SF64_K(0xFFF8000000000000)
#define SF64_QUIET_BIT SF64_K(0x0008000000000000)
#define SF64_FRAC_MASK SF64_K(0x000FFFFFFFFFFFFF)
#define SF64_IMPLICIT SF64_K(0x0010000000000000)

struct anyps5_sf64_u128 {
    SF64_U64 hi;
    SF64_U64 lo;
};

// ---- internal helpers --------------------------------------------------------------------------

SF64_FN SF64_I32 anyps5_sf64i_exp(SF64_U64 a) { return (SF64_I32)((a >> 52) & SF64_K(0x7FF)); }
SF64_FN SF64_U64 anyps5_sf64i_frac(SF64_U64 a) { return a & SF64_FRAC_MASK; }
SF64_FN bool anyps5_sf64i_sign(SF64_U64 a) { return (a >> 63) != SF64_K(0); }
SF64_FN SF64_U64 anyps5_sf64i_pack(bool sign, SF64_I32 exp, SF64_U64 sig) {
    // sig may carry the implicit bit at bit 52, which then adds one to exp (SoftFloat convention).
    return (sign ? SF64_SIGN : SF64_K(0)) + ((SF64_U64)(SF64_I64)exp << 52) + sig;
}
SF64_FN bool anyps5_sf64i_is_nan(SF64_U64 a) { return (a & ~SF64_SIGN) > SF64_K(0x7FF0000000000000); }

SF64_FN SF64_I32 anyps5_sf64i_clz32(SF64_U32 x) {
    SF64_I32 n = 0;
    if (x == 0u) return 32;
    if ((x & 0xFFFF0000u) == 0u) { n += 16; x <<= 16; }
    if ((x & 0xFF000000u) == 0u) { n += 8; x <<= 8; }
    if ((x & 0xF0000000u) == 0u) { n += 4; x <<= 4; }
    if ((x & 0xC0000000u) == 0u) { n += 2; x <<= 2; }
    if ((x & 0x80000000u) == 0u) { n += 1; }
    return n;
}
SF64_FN SF64_I32 anyps5_sf64i_clz64(SF64_U64 x) {
    const SF64_U32 hi = (SF64_U32)(x >> 32);
    return hi != 0u ? anyps5_sf64i_clz32(hi) : 32 + anyps5_sf64i_clz32((SF64_U32)x);
}

// Shift right by dist >= 0; every bit shifted out is ORed into bit 0 ("jamming").
SF64_FN SF64_U64 anyps5_sf64i_shr_jam64(SF64_U64 a, SF64_I32 dist) {
    if (dist <= 0) return a;
    if (dist >= 63) return a != SF64_K(0) ? SF64_K(1) : SF64_K(0);
    return (a >> dist) | ((a << (64 - dist)) != SF64_K(0) ? SF64_K(1) : SF64_K(0));
}
SF64_FN SF64_U32 anyps5_sf64i_shr_jam32(SF64_U32 a, SF64_I32 dist) {
    if (dist <= 0) return a;
    if (dist >= 31) return a != 0u ? 1u : 0u;
    return (a >> dist) | ((a << (32 - dist)) != 0u ? 1u : 0u);
}

SF64_FN anyps5_sf64_u128 anyps5_sf64i_mul64x64(SF64_U64 a, SF64_U64 b) {
    const SF64_U64 a0 = a & SF64_K(0xFFFFFFFF), a1 = a >> 32;
    const SF64_U64 b0 = b & SF64_K(0xFFFFFFFF), b1 = b >> 32;
    const SF64_U64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const SF64_U64 mid = (p00 >> 32) + (p01 & SF64_K(0xFFFFFFFF)) + (p10 & SF64_K(0xFFFFFFFF));
    anyps5_sf64_u128 z;
    z.lo = (mid << 32) | (p00 & SF64_K(0xFFFFFFFF));
    z.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return z;
}
SF64_FN anyps5_sf64_u128 anyps5_sf64i_add128(anyps5_sf64_u128 a, anyps5_sf64_u128 b) {
    anyps5_sf64_u128 z;
    z.lo = a.lo + b.lo;
    z.hi = a.hi + b.hi + (z.lo < a.lo ? SF64_K(1) : SF64_K(0));
    return z;
}
SF64_FN anyps5_sf64_u128 anyps5_sf64i_sub128(anyps5_sf64_u128 a, anyps5_sf64_u128 b) {
    anyps5_sf64_u128 z;
    z.lo = a.lo - b.lo;
    z.hi = a.hi - b.hi - (a.lo < b.lo ? SF64_K(1) : SF64_K(0));
    return z;
}
SF64_FN anyps5_sf64_u128 anyps5_sf64i_shl128(anyps5_sf64_u128 a, SF64_I32 dist) {  // 0 <= dist <= 63
    if (dist <= 0) return a;
    anyps5_sf64_u128 z;
    z.hi = (a.hi << dist) | (a.lo >> (64 - dist));
    z.lo = a.lo << dist;
    return z;
}
SF64_FN anyps5_sf64_u128 anyps5_sf64i_shr_jam128(anyps5_sf64_u128 a, SF64_I32 dist) {  // dist >= 0
    anyps5_sf64_u128 z;
    if (dist <= 0) return a;
    if (dist < 64) {
        z.hi = a.hi >> dist;
        z.lo = (a.hi << (64 - dist)) | (a.lo >> dist) | ((a.lo << (64 - dist)) != SF64_K(0) ? SF64_K(1) : SF64_K(0));
        return z;
    }
    z.hi = SF64_K(0);
    if (dist == 64) {
        z.lo = a.hi | (a.lo != SF64_K(0) ? SF64_K(1) : SF64_K(0));
    } else if (dist < 128) {
        const SF64_I32 d = dist - 64;
        z.lo = (a.hi >> d) | (((a.hi << (64 - d)) | a.lo) != SF64_K(0) ? SF64_K(1) : SF64_K(0));
    } else {
        z.lo = (a.hi | a.lo) != SF64_K(0) ? SF64_K(1) : SF64_K(0);
    }
    return z;
}

// First NaN operand, quieted.
SF64_FN SF64_U64 anyps5_sf64i_nan2(SF64_U64 a, SF64_U64 b) {
    return (anyps5_sf64i_is_nan(a) ? a : b) | SF64_QUIET_BIT;
}
SF64_FN SF64_U64 anyps5_sf64i_nan3(SF64_U64 a, SF64_U64 b, SF64_U64 c) {
    return (anyps5_sf64i_is_nan(a) ? a : (anyps5_sf64i_is_nan(b) ? b : c)) | SF64_QUIET_BIT;
}

// Rounds and packs: sig has its leading one at bit 62 (or is subnormal-scaled) and 10 rounding
// bits below the 52-bit fraction; exp is the biased exponent minus one.
SF64_FN SF64_U64 anyps5_sf64i_round_pack(bool sign, SF64_I32 exp, SF64_U64 sig) {
    SF64_U64 roundBits = sig & SF64_K(0x3FF);
    if (exp < 0 || exp >= 0x7FD) {
        if (exp < 0) {
            sig = anyps5_sf64i_shr_jam64(sig, -exp);
            exp = 0;
            roundBits = sig & SF64_K(0x3FF);
        } else if (exp > 0x7FD || sig + SF64_K(0x200) >= SF64_K(0x8000000000000000)) {
            return anyps5_sf64i_pack(sign, 0x7FF, SF64_K(0));
        }
    }
    sig = (sig + SF64_K(0x200)) >> 10;
    if (roundBits == SF64_K(0x200)) sig &= ~SF64_K(1);
    if (sig == SF64_K(0)) exp = 0;
    return anyps5_sf64i_pack(sign, exp, sig);
}
SF64_FN SF64_U64 anyps5_sf64i_norm_round_pack(bool sign, SF64_I32 exp, SF64_U64 sig) {
    const SF64_I32 shift = anyps5_sf64i_clz64(sig) - 1;
    exp -= shift;
    if (shift >= 10 && exp >= 0 && exp < 0x7FD) {
        return anyps5_sf64i_pack(sign, sig != SF64_K(0) ? exp : 0, sig << (shift - 10));
    }
    return anyps5_sf64i_round_pack(sign, exp, shift > 0 ? sig << shift : sig);
}

struct anyps5_sf64_norm {
    SF64_I32 exp;
    SF64_U64 sig;
};
// Normalizes a nonzero subnormal fraction: leading one moved to bit 52, exponent 1 - shift.
SF64_FN anyps5_sf64_norm anyps5_sf64i_norm_subnormal(SF64_U64 frac) {
    const SF64_I32 shift = anyps5_sf64i_clz64(frac) - 11;
    anyps5_sf64_norm n;
    n.exp = 1 - shift;
    n.sig = frac << shift;
    return n;
}

// ---- classification ----------------------------------------------------------------------------

SF64_FN bool anyps5_sf64_isnan(SF64_U64 a) { return anyps5_sf64i_is_nan(a); }
SF64_FN bool anyps5_sf64_isinf(SF64_U64 a) { return (a & ~SF64_SIGN) == SF64_K(0x7FF0000000000000); }
SF64_FN SF64_U64 anyps5_sf64_neg(SF64_U64 a) { return a ^ SF64_SIGN; }
SF64_FN SF64_U64 anyps5_sf64_abs(SF64_U64 a) { return a & ~SF64_SIGN; }

// ---- add / sub ---------------------------------------------------------------------------------

SF64_FN SF64_U64 anyps5_sf64i_add_mags(SF64_U64 a, SF64_U64 b, bool signZ) {
    SF64_I32 expA = anyps5_sf64i_exp(a), expB = anyps5_sf64i_exp(b);
    SF64_U64 sigA = anyps5_sf64i_frac(a), sigB = anyps5_sf64i_frac(b);
    const SF64_I32 expDiff = expA - expB;
    SF64_I32 expZ;
    SF64_U64 sigZ;
    if (expDiff == 0) {
        if (expA == 0) return a + sigB;  // both subnormal or zero: exact, a carry makes it normal
        if (expA == 0x7FF) return (sigA | sigB) != SF64_K(0) ? anyps5_sf64i_nan2(a, b) : a;
        expZ = expA;
        sigZ = (SF64_K(0x0020000000000000) + sigA + sigB) << 9;
    } else {
        sigA <<= 9;
        sigB <<= 9;
        if (expDiff < 0) {
            if (expB == 0x7FF) return sigB != SF64_K(0) ? anyps5_sf64i_nan2(a, b) : anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0));
            expZ = expB;
            sigA = expA != 0 ? sigA + SF64_K(0x2000000000000000) : sigA << 1;
            sigA = anyps5_sf64i_shr_jam64(sigA, -expDiff);
        } else {
            if (expA == 0x7FF) return sigA != SF64_K(0) ? anyps5_sf64i_nan2(a, b) : a;
            expZ = expA;
            sigB = expB != 0 ? sigB + SF64_K(0x2000000000000000) : sigB << 1;
            sigB = anyps5_sf64i_shr_jam64(sigB, expDiff);
        }
        sigZ = SF64_K(0x2000000000000000) + sigA + sigB;
        if (sigZ < SF64_K(0x4000000000000000)) {
            --expZ;
            sigZ <<= 1;
        }
    }
    return anyps5_sf64i_round_pack(signZ, expZ, sigZ);
}

SF64_FN SF64_U64 anyps5_sf64i_sub_mags(SF64_U64 a, SF64_U64 b, bool signZ) {
    SF64_I32 expA = anyps5_sf64i_exp(a), expB = anyps5_sf64i_exp(b);
    SF64_U64 sigA = anyps5_sf64i_frac(a), sigB = anyps5_sf64i_frac(b);
    const SF64_I32 expDiff = expA - expB;
    if (expDiff == 0) {
        if (expA == 0x7FF) return (sigA | sigB) != SF64_K(0) ? anyps5_sf64i_nan2(a, b) : SF64_DEFAULT_NAN;
        if (sigA == sigB) return SF64_K(0);  // exact cancellation: +0 when rounding to nearest
        if (expA != 0) --expA;
        SF64_U64 sigDiff;
        if (sigA < sigB) {
            signZ = !signZ;
            sigDiff = sigB - sigA;
        } else {
            sigDiff = sigA - sigB;
        }
        SF64_I32 shift = anyps5_sf64i_clz64(sigDiff) - 11;
        SF64_I32 expZ = expA - shift;
        if (expZ < 0) {
            shift = expA;
            expZ = 0;
        }
        return anyps5_sf64i_pack(signZ, expZ, sigDiff << shift);
    }
    sigA <<= 10;
    sigB <<= 10;
    SF64_I32 expZ;
    SF64_U64 sigZ;
    if (expDiff < 0) {
        signZ = !signZ;
        if (expB == 0x7FF) return sigB != SF64_K(0) ? anyps5_sf64i_nan2(a, b) : anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0));
        sigA += expA != 0 ? SF64_K(0x4000000000000000) : sigA;
        sigA = anyps5_sf64i_shr_jam64(sigA, -expDiff);
        sigB |= SF64_K(0x4000000000000000);
        expZ = expB;
        sigZ = sigB - sigA;
    } else {
        if (expA == 0x7FF) return sigA != SF64_K(0) ? anyps5_sf64i_nan2(a, b) : a;
        sigB += expB != 0 ? SF64_K(0x4000000000000000) : sigB;
        sigB = anyps5_sf64i_shr_jam64(sigB, expDiff);
        sigA |= SF64_K(0x4000000000000000);
        expZ = expA;
        sigZ = sigA - sigB;
    }
    return anyps5_sf64i_norm_round_pack(signZ, expZ - 1, sigZ);
}

SF64_FN SF64_U64 anyps5_sf64_add(SF64_U64 a, SF64_U64 b) {
    const bool signA = anyps5_sf64i_sign(a);
    return signA == anyps5_sf64i_sign(b) ? anyps5_sf64i_add_mags(a, b, signA) : anyps5_sf64i_sub_mags(a, b, signA);
}
SF64_FN SF64_U64 anyps5_sf64_sub(SF64_U64 a, SF64_U64 b) {
    const bool signA = anyps5_sf64i_sign(a);
    return signA == anyps5_sf64i_sign(b) ? anyps5_sf64i_sub_mags(a, b, signA) : anyps5_sf64i_add_mags(a, b, signA);
}

// ---- mul ---------------------------------------------------------------------------------------

SF64_FN SF64_U64 anyps5_sf64_mul(SF64_U64 a, SF64_U64 b) {
    const bool signZ = anyps5_sf64i_sign(a) != anyps5_sf64i_sign(b);
    SF64_I32 expA = anyps5_sf64i_exp(a), expB = anyps5_sf64i_exp(b);
    SF64_U64 sigA = anyps5_sf64i_frac(a), sigB = anyps5_sf64i_frac(b);
    if (expA == 0x7FF) {
        if (sigA != SF64_K(0) || anyps5_sf64i_is_nan(b)) return anyps5_sf64i_nan2(a, b);
        return (SF64_U64)expB | sigB ? anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0)) : SF64_DEFAULT_NAN;
    }
    if (expB == 0x7FF) {
        if (sigB != SF64_K(0)) return anyps5_sf64i_nan2(a, b);
        return (SF64_U64)expA | sigA ? anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0)) : SF64_DEFAULT_NAN;
    }
    if (expA == 0) {
        if (sigA == SF64_K(0)) return anyps5_sf64i_pack(signZ, 0, SF64_K(0));
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigA);
        expA = n.exp;
        sigA = n.sig;
    }
    if (expB == 0) {
        if (sigB == SF64_K(0)) return anyps5_sf64i_pack(signZ, 0, SF64_K(0));
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigB);
        expB = n.exp;
        sigB = n.sig;
    }
    SF64_I32 expZ = expA + expB - 0x3FF;
    sigA = (sigA | SF64_IMPLICIT) << 10;
    sigB = (sigB | SF64_IMPLICIT) << 11;
    const anyps5_sf64_u128 p = anyps5_sf64i_mul64x64(sigA, sigB);
    SF64_U64 sigZ = p.hi | (p.lo != SF64_K(0) ? SF64_K(1) : SF64_K(0));
    if (sigZ < SF64_K(0x4000000000000000)) {
        --expZ;
        sigZ <<= 1;
    }
    return anyps5_sf64i_round_pack(signZ, expZ, sigZ);
}

// ---- fma (single rounding) ---------------------------------------------------------------------

SF64_FN SF64_U64 anyps5_sf64_fma(SF64_U64 a, SF64_U64 b, SF64_U64 c) {
    bool signZ = anyps5_sf64i_sign(a) != anyps5_sf64i_sign(b);
    const bool signC = anyps5_sf64i_sign(c);
    SF64_I32 expA = anyps5_sf64i_exp(a), expB = anyps5_sf64i_exp(b), expC = anyps5_sf64i_exp(c);
    SF64_U64 sigA = anyps5_sf64i_frac(a), sigB = anyps5_sf64i_frac(b), sigC = anyps5_sf64i_frac(c);
    if (anyps5_sf64i_is_nan(a) || anyps5_sf64i_is_nan(b) || anyps5_sf64i_is_nan(c)) return anyps5_sf64i_nan3(a, b, c);
    const bool zeroA = expA == 0 && sigA == SF64_K(0);
    const bool zeroB = expB == 0 && sigB == SF64_K(0);
    if (expA == 0x7FF || expB == 0x7FF) {
        if (zeroA || zeroB) return SF64_DEFAULT_NAN;  // inf * 0
        if (expC == 0x7FF && signC != signZ) return SF64_DEFAULT_NAN;  // inf - inf
        return anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0));
    }
    if (expC == 0x7FF) return c;
    if (zeroA || zeroB) return anyps5_sf64_add(anyps5_sf64i_pack(signZ, 0, SF64_K(0)), c);  // exact zero product
    if (expA == 0) {
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigA);
        expA = n.exp;
        sigA = n.sig;
    }
    if (expB == 0) {
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigB);
        expB = n.exp;
        sigB = n.sig;
    }
    SF64_I32 expZ = expA + expB - 0x3FE;
    sigA = (sigA | SF64_IMPLICIT) << 10;
    sigB = (sigB | SF64_IMPLICIT) << 10;
    anyps5_sf64_u128 p = anyps5_sf64i_mul64x64(sigA, sigB);  // leading one at bit 124 or 125
    if (p.hi < SF64_K(0x2000000000000000)) {
        --expZ;
        p = anyps5_sf64i_add128(p, p);
    }
    SF64_U64 sigZ;
    if (expC == 0) {
        if (sigC == SF64_K(0)) {
            // c is a zero and the product is nonzero: the result is the rounded product.
            --expZ;
            sigZ = (p.hi << 1) | (p.lo != SF64_K(0) ? SF64_K(1) : SF64_K(0));
            return anyps5_sf64i_round_pack(signZ, expZ, sigZ);
        }
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigC);
        expC = n.exp;
        sigC = n.sig;
    }
    sigC = (sigC | SF64_IMPLICIT) << 9;
    const SF64_I32 expDiff = expZ - expC;
    anyps5_sf64_u128 c128;
    c128.hi = sigC;
    c128.lo = SF64_K(0);
    if (expDiff < 0) {
        expZ = expC;
        if (signZ == signC || expDiff < -1) {
            p.hi = anyps5_sf64i_shr_jam64(p.hi, -expDiff);
        } else {
            p = anyps5_sf64i_shr_jam128(p, 1);
        }
    } else if (expDiff > 0) {
        c128 = anyps5_sf64i_shr_jam128(c128, expDiff);
    }
    if (signZ == signC) {
        if (expDiff <= 0) {
            sigZ = (sigC + p.hi) | (p.lo != SF64_K(0) ? SF64_K(1) : SF64_K(0));
        } else {
            p = anyps5_sf64i_add128(p, c128);
            sigZ = p.hi | (p.lo != SF64_K(0) ? SF64_K(1) : SF64_K(0));
        }
        if (sigZ < SF64_K(0x4000000000000000)) {
            --expZ;
            sigZ <<= 1;
        }
    } else {
        if (expDiff < 0) {
            signZ = signC;
            anyps5_sf64_u128 cc;
            cc.hi = sigC;
            cc.lo = SF64_K(0);
            p = anyps5_sf64i_sub128(cc, p);
        } else if (expDiff == 0) {
            p.hi = p.hi - sigC;
            if ((p.hi | p.lo) == SF64_K(0)) return SF64_K(0);  // exact cancellation: +0
            if ((p.hi & SF64_SIGN) != SF64_K(0)) {
                signZ = !signZ;
                anyps5_sf64_u128 zero;
                zero.hi = SF64_K(0);
                zero.lo = SF64_K(0);
                p = anyps5_sf64i_sub128(zero, p);
            }
        } else {
            p = anyps5_sf64i_sub128(p, c128);
        }
        if (p.hi == SF64_K(0)) {
            expZ -= 64;
            p.hi = p.lo;
            p.lo = SF64_K(0);
        }
        const SF64_I32 shift = anyps5_sf64i_clz64(p.hi) - 1;
        expZ -= shift;
        if (shift < 0) {
            sigZ = anyps5_sf64i_shr_jam64(p.hi, -shift);
        } else {
            p = anyps5_sf64i_shl128(p, shift);
            sigZ = p.hi;
        }
        sigZ |= p.lo != SF64_K(0) ? SF64_K(1) : SF64_K(0);
    }
    return anyps5_sf64i_round_pack(signZ, expZ, sigZ);
}

// ---- div (restoring division, exact remainder for the sticky bit) ------------------------------

SF64_FN SF64_U64 anyps5_sf64_div(SF64_U64 a, SF64_U64 b) {
    const bool signZ = anyps5_sf64i_sign(a) != anyps5_sf64i_sign(b);
    SF64_I32 expA = anyps5_sf64i_exp(a), expB = anyps5_sf64i_exp(b);
    SF64_U64 sigA = anyps5_sf64i_frac(a), sigB = anyps5_sf64i_frac(b);
    if (anyps5_sf64i_is_nan(a) || anyps5_sf64i_is_nan(b)) return anyps5_sf64i_nan2(a, b);
    if (expA == 0x7FF) return expB == 0x7FF ? SF64_DEFAULT_NAN : anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0));
    if (expB == 0x7FF) return anyps5_sf64i_pack(signZ, 0, SF64_K(0));
    if (expB == 0) {
        if (sigB == SF64_K(0)) {
            if (expA == 0 && sigA == SF64_K(0)) return SF64_DEFAULT_NAN;  // 0 / 0
            return anyps5_sf64i_pack(signZ, 0x7FF, SF64_K(0));         // x / 0
        }
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigB);
        expB = n.exp;
        sigB = n.sig;
    }
    if (expA == 0) {
        if (sigA == SF64_K(0)) return anyps5_sf64i_pack(signZ, 0, SF64_K(0));
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigA);
        expA = n.exp;
        sigA = n.sig;
    }
    SF64_I32 expZ = expA - expB + 0x3FE;
    sigA |= SF64_IMPLICIT;
    sigB |= SF64_IMPLICIT;
    if (sigA < sigB) {
        --expZ;
        sigA <<= 1;
    }
    // sigB <= sigA < 2 * sigB: 63 quotient bits, the first one always set.
    SF64_U64 rem = sigA;
    SF64_U64 q = SF64_K(0);
    for (SF64_I32 i = 0; i < 63; ++i) {
        q <<= 1;
        if (rem >= sigB) {
            rem -= sigB;
            q |= SF64_K(1);
        }
        rem <<= 1;
    }
    q |= rem != SF64_K(0) ? SF64_K(1) : SF64_K(0);
    return anyps5_sf64i_round_pack(signZ, expZ, q);
}

// ---- sqrt (bit-serial integer square root, exact remainder) ------------------------------------

SF64_FN SF64_U64 anyps5_sf64_sqrt(SF64_U64 a) {
    const bool signA = anyps5_sf64i_sign(a);
    SF64_I32 expA = anyps5_sf64i_exp(a);
    SF64_U64 sigA = anyps5_sf64i_frac(a);
    if (expA == 0x7FF) {
        if (sigA != SF64_K(0)) return a | SF64_QUIET_BIT;
        return signA ? SF64_DEFAULT_NAN : a;
    }
    if (expA == 0 && sigA == SF64_K(0)) return a;  // +-0
    if (signA) return SF64_DEFAULT_NAN;
    if (expA == 0) {
        const anyps5_sf64_norm n = anyps5_sf64i_norm_subnormal(sigA);
        expA = n.exp;
        sigA = n.sig;
    }
    // value = m * 2^(e - 52) with m in [2^52, 2^53), e = expA - 1023. Make e even.
    const SF64_I32 e = expA - 0x3FF;
    SF64_U64 m = sigA | SF64_IMPLICIT;
    if ((e & 1) != 0) m <<= 1;                  // m in [2^52, 2^54)
    const SF64_I32 expZ = (e >> 1) + 0x3FE;      // floor(e / 2) + bias - 1
    // q = floor(sqrt(m * 2^54)), 54 bits; the radicand's 2-bit groups come from m, then zeros.
    SF64_U64 rem = SF64_K(0);
    SF64_U64 q = SF64_K(0);
    for (SF64_I32 i = 0; i < 54; ++i) {
        const SF64_U64 pair = i < 27 ? (m >> (52 - 2 * i)) & SF64_K(3) : SF64_K(0);
        rem = (rem << 2) | pair;
        const SF64_U64 trial = (q << 2) | SF64_K(1);
        q <<= 1;
        if (rem >= trial) {
            rem -= trial;
            q |= SF64_K(1);
        }
    }
    const SF64_U64 sigZ = (q << 9) | (rem != SF64_K(0) ? SF64_K(1) : SF64_K(0));
    return anyps5_sf64i_round_pack(false, expZ, sigZ);
}

SF64_FN SF64_U64 anyps5_sf64_rcp(SF64_U64 a) { return anyps5_sf64_div(SF64_K(0x3FF0000000000000), a); }
// 1 / sqrt(x) with two roundings: exactly what the SPIR-V the recompiler emits for V_RSQ_F64 and
// GLSL InverseSqrt computes on a device with native f64.
SF64_FN SF64_U64 anyps5_sf64_rsq(SF64_U64 a) { return anyps5_sf64_div(SF64_K(0x3FF0000000000000), anyps5_sf64_sqrt(a)); }

// ---- comparisons (IEEE: NaN is unordered, -0 == +0) --------------------------------------------

SF64_FN bool anyps5_sf64_ord(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64i_is_nan(a) && !anyps5_sf64i_is_nan(b); }
SF64_FN bool anyps5_sf64i_eq(SF64_U64 a, SF64_U64 b) { return a == b || ((a | b) << 1) == SF64_K(0); }
SF64_FN bool anyps5_sf64i_lt(SF64_U64 a, SF64_U64 b) {
    const bool signA = anyps5_sf64i_sign(a), signB = anyps5_sf64i_sign(b);
    if (signA != signB) return signA && ((a | b) << 1) != SF64_K(0);
    return a != b && (signA != (a < b));
}
SF64_FN bool anyps5_sf64i_le(SF64_U64 a, SF64_U64 b) {
    const bool signA = anyps5_sf64i_sign(a), signB = anyps5_sf64i_sign(b);
    if (signA != signB) return signA || ((a | b) << 1) == SF64_K(0);
    return a == b || (signA != (a < b));
}
SF64_FN bool anyps5_sf64_oeq(SF64_U64 a, SF64_U64 b) { return anyps5_sf64_ord(a, b) && anyps5_sf64i_eq(a, b); }
SF64_FN bool anyps5_sf64_one(SF64_U64 a, SF64_U64 b) { return anyps5_sf64_ord(a, b) && !anyps5_sf64i_eq(a, b); }
SF64_FN bool anyps5_sf64_olt(SF64_U64 a, SF64_U64 b) { return anyps5_sf64_ord(a, b) && anyps5_sf64i_lt(a, b); }
SF64_FN bool anyps5_sf64_ole(SF64_U64 a, SF64_U64 b) { return anyps5_sf64_ord(a, b) && anyps5_sf64i_le(a, b); }
SF64_FN bool anyps5_sf64_ogt(SF64_U64 a, SF64_U64 b) { return anyps5_sf64_ord(a, b) && anyps5_sf64i_lt(b, a); }
SF64_FN bool anyps5_sf64_oge(SF64_U64 a, SF64_U64 b) { return anyps5_sf64_ord(a, b) && anyps5_sf64i_le(b, a); }
SF64_FN bool anyps5_sf64_ueq(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_one(a, b); }
SF64_FN bool anyps5_sf64_une(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_oeq(a, b); }
SF64_FN bool anyps5_sf64_ult(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_oge(a, b); }
SF64_FN bool anyps5_sf64_ule(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_ogt(a, b); }
SF64_FN bool anyps5_sf64_ugt(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_ole(a, b); }
SF64_FN bool anyps5_sf64_uge(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_olt(a, b); }
SF64_FN bool anyps5_sf64_uno(SF64_U64 a, SF64_U64 b) { return !anyps5_sf64_ord(a, b); }

// ---- min / max (IEEE 754-2008 minNum/maxNum: a NaN operand is ignored; -0 < +0) -----------------

SF64_FN SF64_U64 anyps5_sf64_min(SF64_U64 a, SF64_U64 b) {
    if (anyps5_sf64i_is_nan(a)) return anyps5_sf64i_is_nan(b) ? a | SF64_QUIET_BIT : b;
    if (anyps5_sf64i_is_nan(b)) return a;
    if (anyps5_sf64i_sign(a) != anyps5_sf64i_sign(b)) return anyps5_sf64i_sign(a) ? a : b;
    return anyps5_sf64i_lt(a, b) ? a : b;
}
SF64_FN SF64_U64 anyps5_sf64_max(SF64_U64 a, SF64_U64 b) {
    if (anyps5_sf64i_is_nan(a)) return anyps5_sf64i_is_nan(b) ? a | SF64_QUIET_BIT : b;
    if (anyps5_sf64i_is_nan(b)) return a;
    if (anyps5_sf64i_sign(a) != anyps5_sf64i_sign(b)) return anyps5_sf64i_sign(a) ? b : a;
    return anyps5_sf64i_lt(a, b) ? b : a;
}
SF64_FN SF64_U64 anyps5_sf64_clamp(SF64_U64 x, SF64_U64 lo, SF64_U64 hi) {
    return anyps5_sf64_min(anyps5_sf64_max(x, lo), hi);
}

// ---- rounding to integral values ---------------------------------------------------------------

SF64_FN SF64_U64 anyps5_sf64_trunc(SF64_U64 a) {
    const SF64_I32 exp = anyps5_sf64i_exp(a);
    if (exp >= 0x433) return anyps5_sf64i_is_nan(a) ? a | SF64_QUIET_BIT : a;  // integral, inf, NaN
    if (exp < 0x3FF) return a & SF64_SIGN;                                      // |a| < 1
    const SF64_U64 mask = (SF64_K(1) << (0x433 - exp)) - SF64_K(1);
    return a & ~mask;
}
// mode 0: to nearest, ties to even; 1: to nearest, ties away from zero.
SF64_FN SF64_U64 anyps5_sf64i_round_nearest(SF64_U64 a, bool tiesAway) {
    const SF64_I32 exp = anyps5_sf64i_exp(a);
    if (exp >= 0x433) return anyps5_sf64i_is_nan(a) ? a | SF64_QUIET_BIT : a;
    if (exp <= 0x3FE) {
        SF64_U64 z = a & SF64_SIGN;
        // 0.5 <= |a| < 1 rounds to 1, except an exact 0.5 with ties to even.
        if (exp == 0x3FE && (tiesAway || anyps5_sf64i_frac(a) != SF64_K(0))) z |= SF64_K(0x3FF0000000000000);
        return z;
    }
    const SF64_U64 lastBit = SF64_K(1) << (0x433 - exp);
    const SF64_U64 roundMask = lastBit - SF64_K(1);
    SF64_U64 z = a + (lastBit >> 1);
    if (!tiesAway && (z & roundMask) == SF64_K(0)) z &= ~lastBit;
    return z & ~roundMask;
}
SF64_FN SF64_U64 anyps5_sf64_roundeven(SF64_U64 a) { return anyps5_sf64i_round_nearest(a, false); }
SF64_FN SF64_U64 anyps5_sf64_round(SF64_U64 a) { return anyps5_sf64i_round_nearest(a, true); }
SF64_FN SF64_U64 anyps5_sf64_floor(SF64_U64 a) {
    const SF64_U64 t = anyps5_sf64_trunc(a);
    if (anyps5_sf64i_sign(a) && t != a && !anyps5_sf64i_is_nan(a)) return anyps5_sf64_sub(t, SF64_K(0x3FF0000000000000));
    return t;
}
SF64_FN SF64_U64 anyps5_sf64_ceil(SF64_U64 a) {
    const SF64_U64 t = anyps5_sf64_trunc(a);
    if (!anyps5_sf64i_sign(a) && t != a && !anyps5_sf64i_is_nan(a)) return anyps5_sf64_add(t, SF64_K(0x3FF0000000000000));
    return t;
}
// GLSL fract: x - floor(x) (inf gives NaN, as on a device with native f64).
SF64_FN SF64_U64 anyps5_sf64_fract(SF64_U64 a) { return anyps5_sf64_sub(a, anyps5_sf64_floor(a)); }
// GLSL sign: +-1.0, +-0 unchanged, NaN unchanged (quieted).
SF64_FN SF64_U64 anyps5_sf64_sign(SF64_U64 a) {
    if (anyps5_sf64i_is_nan(a)) return a | SF64_QUIET_BIT;
    if ((a << 1) == SF64_K(0)) return a;
    return (a & SF64_SIGN) | SF64_K(0x3FF0000000000000);
}

// ---- ldexp / frexp -----------------------------------------------------------------------------

SF64_FN SF64_U64 anyps5_sf64_ldexp(SF64_U64 a, SF64_I32 n) {
    SF64_I32 exp = anyps5_sf64i_exp(a);
    SF64_U64 sig = anyps5_sf64i_frac(a);
    if (exp == 0x7FF) return sig != SF64_K(0) ? a | SF64_QUIET_BIT : a;
    if (exp == 0) {
        if (sig == SF64_K(0)) return a;
        const anyps5_sf64_norm nn = anyps5_sf64i_norm_subnormal(sig);
        exp = nn.exp;
        sig = nn.sig;
    }
    const SF64_I32 scale = n < -2200 ? -2200 : (n > 2200 ? 2200 : n);
    return anyps5_sf64i_round_pack(anyps5_sf64i_sign(a), exp + scale - 1, (sig | SF64_IMPLICIT) << 10);
}
// frexp: a = mant * 2^exp with 0.5 <= |mant| < 1; zero, inf and NaN give mant = a (NaN quieted),
// exp = 0.
SF64_FN SF64_U64 anyps5_sf64_frexp_mant(SF64_U64 a) {
    SF64_I32 exp = anyps5_sf64i_exp(a);
    SF64_U64 sig = anyps5_sf64i_frac(a);
    if (exp == 0x7FF) return sig != SF64_K(0) ? a | SF64_QUIET_BIT : a;
    if (exp == 0) {
        if (sig == SF64_K(0)) return a;
        sig = anyps5_sf64i_norm_subnormal(sig).sig;
    }
    return (a & SF64_SIGN) | SF64_K(0x3FE0000000000000) | (sig & SF64_FRAC_MASK);
}
SF64_FN SF64_I32 anyps5_sf64_frexp_exp(SF64_U64 a) {
    SF64_I32 exp = anyps5_sf64i_exp(a);
    const SF64_U64 sig = anyps5_sf64i_frac(a);
    if (exp == 0x7FF) return 0;
    if (exp == 0) {
        if (sig == SF64_K(0)) return 0;
        exp = anyps5_sf64i_norm_subnormal(sig).exp;
    }
    return exp - 0x3FE;
}

// ---- conversions -------------------------------------------------------------------------------

SF64_FN SF64_U64 anyps5_sf64_from_f32(float f) {
    const SF64_U32 bits = SF64_F32_TO_BITS(f);
    const SF64_U64 sign = (SF64_U64)(bits >> 31) << 63;
    const SF64_U32 exp = (bits >> 23) & 0xFFu;
    SF64_U32 frac = bits & 0x7FFFFFu;
    if (exp == 0xFFu) {
        if (frac != 0u) return sign | SF64_K(0x7FF8000000000000) | ((SF64_U64)frac << 29);  // quiet, payload kept
        return sign | SF64_K(0x7FF0000000000000);
    }
    if (exp == 0u) {
        if (frac == 0u) return sign;
        const SF64_I32 shift = anyps5_sf64i_clz32(frac) - 8;
        frac = (frac << shift) & 0x7FFFFFu;
        return sign | ((SF64_U64)(SF64_U32)(0x380 + 1 - shift) << 52) | ((SF64_U64)frac << 29);
    }
    return sign | ((SF64_U64)(exp + 0x380u) << 52) | ((SF64_U64)frac << 29);
}

SF64_FN float anyps5_sf64_to_f32(SF64_U64 a) {
    const SF64_U32 sign = (SF64_U32)(a >> 63) << 31;
    const SF64_I32 exp = anyps5_sf64i_exp(a);
    const SF64_U64 frac = anyps5_sf64i_frac(a);
    if (exp == 0x7FF) {
        if (frac != SF64_K(0)) return SF64_BITS_TO_F32(sign | 0x7FC00000u | (SF64_U32)(frac >> 29));
        return SF64_BITS_TO_F32(sign | 0x7F800000u);
    }
    // 30 significant bits with jamming (frac >> 22, sticky).
    SF64_U32 sig = (SF64_U32)(frac >> 22) | ((frac & SF64_K(0x3FFFFF)) != SF64_K(0) ? 1u : 0u);
    if (exp == 0 && sig == 0u) return SF64_BITS_TO_F32(sign);
    SF64_I32 e = exp - 0x381;
    sig |= 0x40000000u;
    SF64_U32 roundBits = sig & 0x7Fu;
    if (e < 0 || e >= 0xFD) {
        if (e < 0) {
            sig = anyps5_sf64i_shr_jam32(sig, -e);
            e = 0;
            roundBits = sig & 0x7Fu;
        } else if (e > 0xFD || sig + 0x40u >= 0x80000000u) {
            return SF64_BITS_TO_F32(sign | 0x7F800000u);
        }
    }
    sig = (sig + 0x40u) >> 7;
    if (roundBits == 0x40u) sig &= ~1u;
    if (sig == 0u) e = 0;
    return SF64_BITS_TO_F32(sign + ((SF64_U32)e << 23) + sig);
}

SF64_FN SF64_U64 anyps5_sf64_from_u64(SF64_U64 a) {
    if (a == SF64_K(0)) return SF64_K(0);
    if ((a & SF64_SIGN) != SF64_K(0)) {
        return anyps5_sf64i_round_pack(false, 0x43D, (a >> 1) | (a & SF64_K(1)));
    }
    return anyps5_sf64i_norm_round_pack(false, 0x43C, a);
}
SF64_FN SF64_U64 anyps5_sf64_from_i64(SF64_U64 bits) {
    const bool sign = (bits & SF64_SIGN) != SF64_K(0);
    const SF64_U64 mag = sign ? SF64_K(0) - bits : bits;
    const SF64_U64 z = anyps5_sf64_from_u64(mag);
    return sign ? z | SF64_SIGN : z;
}
// 32-bit sources are exact.
SF64_FN SF64_U64 anyps5_sf64_from_u32(SF64_U32 a) { return anyps5_sf64_from_u64((SF64_U64)a); }
SF64_FN SF64_U64 anyps5_sf64_from_i32(SF64_U32 bits) {
    return anyps5_sf64_from_i64((SF64_U64)(SF64_I64)(SF64_I32)bits);
}

// Truncating, saturating conversions to integers; NaN gives 0. Results are raw bit patterns.
// |trunc(a)| as an integer, saturated to 2^64 - 1 (exponents >= 64).
SF64_FN SF64_U64 anyps5_sf64i_trunc_mag(SF64_U64 a) {
    const SF64_I32 exp = anyps5_sf64i_exp(a);
    if (exp < 0x3FF) return SF64_K(0);
    if (exp >= 0x3FF + 64) return ~SF64_K(0);
    const SF64_U64 sig = anyps5_sf64i_frac(a) | SF64_IMPLICIT;
    return exp >= 0x433 ? sig << (exp - 0x433) : sig >> (0x433 - exp);
}
SF64_FN SF64_U64 anyps5_sf64_to_u64(SF64_U64 a) {
    if (anyps5_sf64i_is_nan(a) || anyps5_sf64i_sign(a)) return SF64_K(0);
    return anyps5_sf64i_trunc_mag(a);
}
SF64_FN SF64_U64 anyps5_sf64_to_i64(SF64_U64 a) {
    if (anyps5_sf64i_is_nan(a)) return SF64_K(0);
    const SF64_U64 mag = anyps5_sf64i_trunc_mag(a);
    if (anyps5_sf64i_sign(a)) return mag >= SF64_SIGN ? SF64_SIGN : SF64_K(0) - mag;
    return mag >= SF64_SIGN ? SF64_K(0x7FFFFFFFFFFFFFFF) : mag;
}
SF64_FN SF64_U32 anyps5_sf64_to_u32(SF64_U64 a) {
    const SF64_U64 v = anyps5_sf64_to_u64(a);
    return v > SF64_K(0xFFFFFFFF) ? 0xFFFFFFFFu : (SF64_U32)v;
}
SF64_FN SF64_U32 anyps5_sf64_to_i32(SF64_U64 a) {
    const SF64_I64 v = (SF64_I64)anyps5_sf64_to_i64(a);
    const SF64_I64 lo = -(SF64_I64)SF64_K(0x80000000);
    const SF64_I64 hi = (SF64_I64)SF64_K(0x7FFFFFFF);
    return (SF64_U32)(SF64_U64)(v < lo ? lo : (v > hi ? hi : v));
}

// ---------------------------------------------------------------------------------------------------------------
// anyps5_sf64_interp_f16: the 32-bit-float replacement for AnyPS5's FPInterpolateF16 emulation (v_fma_mixlo/hi_f16
// and v_interp_p2_f16 in round-to-nearest-even mode, quiet-NaN flavour).
//
// The recompiler emits that instruction as: exact product of two f32 in binary64, sum with the third f32 rounded to
// odd in binary64 (TwoSum), then rounding to 10 fraction bits (smallest step 2^-24) by the add-magic trick, a clamp
// of the magnitude to 65536, and the f32 bit pattern of the result, i.e. result = RN_f16grid(a*b + c) computed
// from the exact value with a single rounding. That is what this function computes, without binary64:
//
//   p = RN(a*b), e = fma(a, b, -p)                   exact product  a*b = p + e              (Dekker/fma)
//   (th, tl) = TwoSum(c, p)                          c + p = th + tl exactly
//   v = RO(tl + e)                                   round-to-odd sum of the two error terms
//   w = RO(th + v)                                   round-to-odd (Boldo-Melquiond) of the exact a*b + c
//   result = RN_{10 fraction bits, step >= 2^-24}(w) by (w + magic) - magic, clamped to 65536
//
// w has 24 bits and carries the correct sticky bit, so rounding it to 11 bits is the same as rounding the exact
// value (no second rounding error can occur: 24 >= 11 + 2). Everything is IEEE single precision with the denormal range
// of f32 kept; no contraction (SF64_NO_CONTRACT) and the only fused operation is the product-error fma.
//
// Exactly the recompiler's result for every input except (documented, never seen in guest data): the sign of a zero
// result when |a*b| < 2^-76 and |c| < 2^-76 as well (the error term of the product is not representable), and f32 denormal
// operands, which the GPU flushes (the recompiler's FLOAT_MODE flush of its inputs already makes them zero when the guest
// flushes; with denormals preserved, a denormal operand of a v_fma_mix is not representable on Apple GPUs).
// NaN/Inf inputs follow the recompiler's special-case table (NaN payload of the first NaN operand quieted, default
// NaN 0xffc00000 for invalid operations, signed infinity otherwise).
// ---------------------------------------------------------------------------------------------------------------
SF64_FN float anyps5_sf64i_ro_add32(float x, float y) {
    SF64_NO_CONTRACT
    const float s = x + y;
    const float bb = s - x;
    const float err = (x - (s - bb)) + (y - bb);  // TwoSum: exact error of the rounded sum
    const SF64_U32 sb = SF64_F32_TO_BITS(s);
    const bool away = ((SF64_F32_TO_BITS(err) ^ sb) & 0x80000000u) == 0u;
    const SF64_U32 odd = away ? sb + 1u : sb - 1u;
    return (err != 0.0f && (sb & 1u) == 0u) ? SF64_BITS_TO_F32(odd) : s;
}
SF64_FN SF64_U32 anyps5_sf64_interp_f16(SF64_U32 abits, SF64_U32 bbits, SF64_U32 cbits) {
    SF64_NO_CONTRACT
    const float a = SF64_BITS_TO_F32(abits);
    const float b = SF64_BITS_TO_F32(bbits);
    const float c = SF64_BITS_TO_F32(cbits);
    const SF64_U32 am = abits & 0x7fffffffu, bm = bbits & 0x7fffffffu, cm = cbits & 0x7fffffffu;
    const SF64_U32 sign = 0x80000000u;

    // ---- finite inputs
    float p = a * b;
    float e = SF64_FMA32(a, b, -p);
    // The product error e is only exact (and not flushed: Apple GPUs flush f32 denormals) for |p| >= 2^-76: below that keep
    // only the sign of a*b as a sticky (2^-110).
    const SF64_U32 pm = SF64_F32_TO_BITS(p) & 0x7fffffffu;
    const bool tiny = pm < 0x19800000u && am != 0u && bm != 0u;  // |p| < 2^-76
    p = tiny ? SF64_BITS_TO_F32(((abits ^ bbits) & sign) | 0x08800000u) : p;
    e = tiny ? 0.0f : e;
    const float th = c + p;
    const float bb = th - c;
    const float tl = (c - (th - bb)) + (p - bb);
    const float v = anyps5_sf64i_ro_add32(tl, e);
    const float w = anyps5_sf64i_ro_add32(th, v);
    const SF64_U32 wb = SF64_F32_TO_BITS(w);
    const SF64_U32 wm = wb & 0x7fffffffu;
    const SF64_U32 thb = SF64_F32_TO_BITS(th);
    const SF64_U32 sgn = (wm == 0u || wm >= 0x7f800000u) ? (thb & sign) : (wb & sign);
    const SF64_I32 stepRaw = (SF64_I32)(wm >> 23) - 137;
    const SF64_I32 step = stepRaw < -24 ? -24 : stepRaw;
    const float magic = SF64_BITS_TO_F32((SF64_U32)(step + 150) << 23);
    const float aw = SF64_BITS_TO_F32(wm);
    const float r = (aw + magic) - magic;
    const SF64_U32 rb = wm > 0x47800000u ? 0x47800000u : SF64_F32_TO_BITS(r);
    const SF64_U32 finite = rb | sgn;

    // ---- non-finite inputs
    const bool nonFinite = am >= 0x7f800000u || bm >= 0x7f800000u || cm >= 0x7f800000u;
    const bool aNan = am > 0x7f800000u, bNan = bm > 0x7f800000u, cNan = cm > 0x7f800000u;
    const bool aInf = am == 0x7f800000u, bInf = bm == 0x7f800000u, cInf = cm == 0x7f800000u;
    const bool invalid = (aInf && bm == 0u) || (am == 0u && bInf);
    const bool productInf = (aInf || bInf) && !invalid;
    const SF64_U32 productSign = (abits ^ bbits) & sign;
    // unbounded = a*b + c as binary64 would give it, decided on the bit patterns (a flushed denormal must not turn
    // inf * denormal into inf * 0).
    const bool unboundedNan = invalid || (productInf && cInf && ((cbits ^ productSign) & sign) != 0u);
    SF64_U32 special = unboundedNan ? 0xffc00000u : ((productInf ? productSign : (cbits & sign)) | 0x7f800000u);
    special = (cNan && !invalid) ? (cbits | 0x00400000u) : special;
    special = bNan ? (bbits | 0x00400000u) : special;
    special = aNan ? (abits | 0x00400000u) : special;
    return nonFinite ? special : finite;
}

#endif  // ANYPS5_SOFTF64_H
