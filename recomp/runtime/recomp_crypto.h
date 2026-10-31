/* recomp_crypto.h — AES-NI, PCLMULQDQ and SHA-NI semantics for recompiled code (item RC-SIMD-CRYPTO).
 * Zen 2 (PS5) implements all three (VEX.128 forms of AES/PCLMUL too; VAES/VPCLMULQDQ 256-bit are
 * Zen 3+ and are refused by the lifter).
 *  - AES maps onto the arm64 crypto extension when it is available at compile time (Apple M-series:
 *    always): x86 AESENC(s, k) = MixColumns(SubBytes(ShiftRows(s))) ^ k = AESMC(AESE(s, 0)) ^ k,
 *    AESENCLAST = AESE(s, 0) ^ k, AESDEC = AESIMC(AESD(s, 0)) ^ k, AESDECLAST = AESD(s, 0) ^ k,
 *    AESIMC = AESIMC. Byte order of the state is identical (byte 0 = row 0 of column 0).
 *  - PCLMULQDQ maps onto PMULL (vmull_p64).
 *  - SHA1RNDS4/SHA1NEXTE/SHA1MSG1/SHA1MSG2/SHA256RNDS2/SHA256MSG1/SHA256MSG2 follow the SDM
 *    pseudo-code directly (the x86 and arm64 SHA instructions split the rounds differently).
 * A portable implementation of everything is always compiled too (RECOMP_CRYPTO_PORTABLE=1 forces it)
 * and both are checked against qemu (tests: difftest_crypto). */
#ifndef RECOMP_CRYPTO_H
#define RECOMP_CRYPTO_H

#include "recomp_simd.h"

#ifndef RECOMP_CRYPTO_PORTABLE
#define RECOMP_CRYPTO_PORTABLE 0
#endif
#if defined(__aarch64__) && defined(__ARM_FEATURE_AES) && !RECOMP_CRYPTO_PORTABLE
#include <arm_neon.h>
#define RECOMP_ARM_AES 1
#else
#define RECOMP_ARM_AES 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- portable AES pieces ------------------------------------------------------------------ */
static const uint8_t recomp_aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
static const uint8_t recomp_aes_isbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d};
XS uint8_t aes_xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
XS uint8_t aes_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    while (y) { if (y & 1) r ^= x; x = aes_xt(x); y >>= 1; }
    return r;
}
XS RVu aes_shift_sub(RVu s, int inv) {
    RVu r;
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            const int src = inv ? 4 * ((c - row + 4) & 3) + row : 4 * ((c + row) & 3) + row;
            r.u8[4 * c + row] = inv ? recomp_aes_isbox[s.u8[src]] : recomp_aes_sbox[s.u8[src]];
        }
    return r;
}
XS RVu aes_mix(RVu s, int inv) {
    RVu r;
    for (int c = 0; c < 4; ++c) {
        const uint8_t* a = &s.u8[4 * c];
        for (int row = 0; row < 4; ++row) {
            if (!inv)
                r.u8[4 * c + row] = (uint8_t)(aes_mul(a[row], 2) ^ aes_mul(a[(row + 1) & 3], 3) ^ a[(row + 2) & 3] ^ a[(row + 3) & 3]);
            else
                r.u8[4 * c + row] = (uint8_t)(aes_mul(a[row], 14) ^ aes_mul(a[(row + 1) & 3], 11) ^ aes_mul(a[(row + 2) & 3], 13) ^
                                              aes_mul(a[(row + 3) & 3], 9));
        }
    }
    return r;
}
XS RV X_aesimc_p(RV B_) { return V(aes_mix(U(B_), 1)); }
XS RV X_aesenc_p(RV A_, RV K_) { return V(aes_mix(aes_shift_sub(U(A_), 0), 0)) ^ K_; }
XS RV X_aesenclast_p(RV A_, RV K_) { return V(aes_shift_sub(U(A_), 0)) ^ K_; }
XS RV X_aesdec_p(RV A_, RV K_) { return V(aes_mix(aes_shift_sub(U(A_), 1), 1)) ^ K_; }
XS RV X_aesdeclast_p(RV A_, RV K_) { return V(aes_shift_sub(U(A_), 1)) ^ K_; }

#if RECOMP_ARM_AES
XS uint8x16_t aes_q(RV v) { uint8x16_t q; memcpy(&q, &v, 16); return q; }
XS RV aes_v(uint8x16_t q) { RV v; memcpy(&v, &q, 16); return v; }
XS RV X_aesenc(RV A_, RV K_) { return aes_v(veorq_u8(vaesmcq_u8(vaeseq_u8(aes_q(A_), vdupq_n_u8(0))), aes_q(K_))); }
XS RV X_aesenclast(RV A_, RV K_) { return aes_v(veorq_u8(vaeseq_u8(aes_q(A_), vdupq_n_u8(0)), aes_q(K_))); }
XS RV X_aesdec(RV A_, RV K_) { return aes_v(veorq_u8(vaesimcq_u8(vaesdq_u8(aes_q(A_), vdupq_n_u8(0))), aes_q(K_))); }
XS RV X_aesdeclast(RV A_, RV K_) { return aes_v(veorq_u8(vaesdq_u8(aes_q(A_), vdupq_n_u8(0)), aes_q(K_))); }
XS RV X_aesimc(RV B_) { return aes_v(vaesimcq_u8(aes_q(B_))); }
#else
XS RV X_aesenc(RV A_, RV K_) { return X_aesenc_p(A_, K_); }
XS RV X_aesenclast(RV A_, RV K_) { return X_aesenclast_p(A_, K_); }
XS RV X_aesdec(RV A_, RV K_) { return X_aesdec_p(A_, K_); }
XS RV X_aesdeclast(RV A_, RV K_) { return X_aesdeclast_p(A_, K_); }
XS RV X_aesimc(RV B_) { return X_aesimc_p(B_); }
#endif

/* AESKEYGENASSIST: X3 = src[127:96], X1 = src[63:32]; dest = RotWord(SubWord(X3)) ^ rcon : SubWord(X3)
 * : RotWord(SubWord(X1)) ^ rcon : SubWord(X1) (high to low dword). */
XS uint32_t aes_subword(uint32_t w) {
    return (uint32_t)recomp_aes_sbox[w & 0xff] | ((uint32_t)recomp_aes_sbox[(w >> 8) & 0xff] << 8) |
           ((uint32_t)recomp_aes_sbox[(w >> 16) & 0xff] << 16) | ((uint32_t)recomp_aes_sbox[w >> 24] << 24);
}
XS RV X_aeskeygenassist(RV B_, int imm) {
    RVu b = U(B_), r;
    const uint32_t s1 = aes_subword(b.u32[1]), s3 = aes_subword(b.u32[3]), rc = (uint32_t)imm & 0xff;
    r.u32[0] = s1;
    r.u32[1] = ((s1 >> 8) | (s1 << 24)) ^ rc;
    r.u32[2] = s3;
    r.u32[3] = ((s3 >> 8) | (s3 << 24)) ^ rc;
    return V(r);
}

/* ---- PCLMULQDQ: imm[0] selects the qword of src1, imm[4] that of src2 ----------------------- */
XS RV X_pclmulqdq_p(RV A_, RV B_, int imm) {
    RVu a = U(A_), b = U(B_), r;
    const uint64_t x = a.u64[imm & 1], y = b.u64[(imm >> 4) & 1];
    uint64_t lo = 0, hi = 0;
    for (int i = 0; i < 64; ++i)
        if ((y >> i) & 1) { lo ^= x << i; if (i) hi ^= x >> (64 - i); }
    r.u64[0] = lo;
    r.u64[1] = hi;
    return V(r);
}
#if RECOMP_ARM_AES
XS RV X_pclmulqdq(RV A_, RV B_, int imm) {
    RVu a = U(A_), b = U(B_);
    poly128_t p = vmull_p64((poly64_t)a.u64[imm & 1], (poly64_t)b.u64[(imm >> 4) & 1]);
    RV v;
    memcpy(&v, &p, 16);
    return v;
}
#else
XS RV X_pclmulqdq(RV A_, RV B_, int imm) { return X_pclmulqdq_p(A_, B_, imm); }
#endif

/* ---- SHA-NI (SDM Vol.2 pseudo-code; dword 3 = bits 127:96) --------------------------------- */
XS uint32_t sha_rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
XS uint32_t sha_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
XS RV X_sha1rnds4(RV A_, RV B_, int imm) {
    RVu s = U(A_), w = U(B_), r;
    uint32_t A = s.u32[3], B = s.u32[2], C = s.u32[1], D = s.u32[0], E = 0;
    const uint32_t W[4] = {w.u32[3], w.u32[2], w.u32[1], w.u32[0]};
    static const uint32_t K[4] = {0x5A827999u, 0x6ED9EBA1u, 0x8F1BBCDCu, 0xCA62C1D6u};
    const int fsel = imm & 3;
    for (int i = 0; i < 4; ++i) {
        uint32_t f = fsel == 0 ? ((B & C) ^ (~B & D)) : fsel == 2 ? ((B & C) ^ (B & D) ^ (C & D)) : (B ^ C ^ D);
        uint32_t An = f + sha_rol(A, 5) + W[i] + E + K[fsel];
        E = D; D = C; C = sha_rol(B, 30); B = A; A = An;
    }
    r.u32[3] = A; r.u32[2] = B; r.u32[1] = C; r.u32[0] = D;
    return V(r);
}
XS RV X_sha1nexte(RV A_, RV B_) { RVu a = U(A_), r = U(B_); r.u32[3] += sha_rol(a.u32[3], 30); return V(r); }
XS RV X_sha1msg1(RV A_, RV B_) {
    RVu a = U(A_), b = U(B_), r;
    const uint32_t W0 = a.u32[3], W1 = a.u32[2], W2 = a.u32[1], W3 = a.u32[0], W4 = b.u32[3], W5 = b.u32[2];
    r.u32[3] = W2 ^ W0; r.u32[2] = W3 ^ W1; r.u32[1] = W4 ^ W2; r.u32[0] = W5 ^ W3;
    return V(r);
}
XS RV X_sha1msg2(RV A_, RV B_) {
    RVu a = U(A_), b = U(B_), r;
    const uint32_t W13 = b.u32[2], W14 = b.u32[1], W15 = b.u32[0];
    const uint32_t W16 = sha_rol(a.u32[3] ^ W13, 1), W17 = sha_rol(a.u32[2] ^ W14, 1), W18 = sha_rol(a.u32[1] ^ W15, 1),
                   W19 = sha_rol(a.u32[0] ^ W16, 1);
    r.u32[3] = W16; r.u32[2] = W17; r.u32[1] = W18; r.u32[0] = W19;
    return V(r);
}
XS uint32_t sha_S0(uint32_t x) { return sha_ror(x, 2) ^ sha_ror(x, 13) ^ sha_ror(x, 22); }
XS uint32_t sha_S1(uint32_t x) { return sha_ror(x, 6) ^ sha_ror(x, 11) ^ sha_ror(x, 25); }
XS uint32_t sha_s0(uint32_t x) { return sha_ror(x, 7) ^ sha_ror(x, 18) ^ (x >> 3); }
XS uint32_t sha_s1(uint32_t x) { return sha_ror(x, 17) ^ sha_ror(x, 19) ^ (x >> 10); }
XS RV X_sha256rnds2(RV A_, RV B_, RV K_) {
    RVu s1 = U(A_), s2 = U(B_), k = U(K_), r;
    uint32_t A = s2.u32[3], B = s2.u32[2], C = s1.u32[3], D = s1.u32[2], E = s2.u32[1], F = s2.u32[0], G = s1.u32[1], H = s1.u32[0];
    for (int i = 0; i < 2; ++i) {
        const uint32_t ch = (E & F) ^ (~E & G), maj = (A & B) ^ (A & C) ^ (B & C);
        const uint32_t t = ch + sha_S1(E) + k.u32[i] + H;
        const uint32_t An = t + maj + sha_S0(A), En = t + D;
        H = G; G = F; F = E; E = En; D = C; C = B; B = A; A = An;
    }
    r.u32[3] = A; r.u32[2] = B; r.u32[1] = E; r.u32[0] = F;
    return V(r);
}
XS RV X_sha256msg1(RV A_, RV B_) {
    RVu a = U(A_), b = U(B_), r;
    const uint32_t W4 = b.u32[0], W3 = a.u32[3], W2 = a.u32[2], W1 = a.u32[1], W0 = a.u32[0];
    r.u32[3] = W3 + sha_s0(W4); r.u32[2] = W2 + sha_s0(W3); r.u32[1] = W1 + sha_s0(W2); r.u32[0] = W0 + sha_s0(W1);
    return V(r);
}
XS RV X_sha256msg2(RV A_, RV B_) {
    RVu a = U(A_), b = U(B_), r;
    const uint32_t W14 = b.u32[2], W15 = b.u32[3];
    const uint32_t W16 = a.u32[0] + sha_s1(W14), W17 = a.u32[1] + sha_s1(W15), W18 = a.u32[2] + sha_s1(W16), W19 = a.u32[3] + sha_s1(W17);
    r.u32[3] = W19; r.u32[2] = W18; r.u32[1] = W17; r.u32[0] = W16;
    return V(r);
}

#ifdef __cplusplus
}
#endif
#endif
