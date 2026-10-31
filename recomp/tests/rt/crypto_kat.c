/* Known-answer tests for the recompiled AES-NI / PCLMULQDQ / SHA-NI paths (review RC-2).
 * Freestanding x86-64 guest, built with -O2 -maes -mpclmul -msha -msse4.1 and recompiled by recompc.
 * Every exported function returns 1 on success, so the expected value never comes from an oracle:
 *   aes128_fips197  FIPS-197 Appendix C.1 (key 000102..0f, pt 00112233..ff -> 69c4e0d8..c55a), with the
 *                   key schedule expanded by AESKEYGENASSIST, decryption by AESDEC/AESDECLAST + AESIMC
 *   aes128_fips197b FIPS-197 Appendix B (key 2b7e1516.., pt 3243f6a8.. -> 3925841d..)
 *   sha256_abc      FIPS 180-4 example "abc" and the 2-block "abcdbcdecdefgh..." message
 *   clmul_ref       PCLMULQDQ (all 4 imm selections) vs a bitwise carry-less multiply, 4096 pseudo-random pairs
 */
#include <immintrin.h>
#include <stdint.h>

static int eq16(__m128i a, const uint8_t* b) {
    uint8_t t[16];
    _mm_storeu_si128((__m128i*)t, a);
    int ok = 1;
    for (int i = 0; i < 16; ++i) ok &= t[i] == b[i];
    return ok;
}

#define EXPAND(k, rc) expand(k, _mm_aeskeygenassist_si128(k, rc))
static __m128i expand(__m128i k, __m128i g) {
    g = _mm_shuffle_epi32(g, 0xff);
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
    return _mm_xor_si128(k, g);
}

static int aes128(const uint8_t* key, const uint8_t* pt, const uint8_t* ct) {
    __m128i ks[11], dk[11];
    ks[0] = _mm_loadu_si128((const __m128i*)key);
    ks[1] = EXPAND(ks[0], 0x01); ks[2] = EXPAND(ks[1], 0x02); ks[3] = EXPAND(ks[2], 0x04);
    ks[4] = EXPAND(ks[3], 0x08); ks[5] = EXPAND(ks[4], 0x10); ks[6] = EXPAND(ks[5], 0x20);
    ks[7] = EXPAND(ks[6], 0x40); ks[8] = EXPAND(ks[7], 0x80); ks[9] = EXPAND(ks[8], 0x1b);
    ks[10] = EXPAND(ks[9], 0x36);
    __m128i s = _mm_xor_si128(_mm_loadu_si128((const __m128i*)pt), ks[0]);
    for (int r = 1; r < 10; ++r) s = _mm_aesenc_si128(s, ks[r]);
    s = _mm_aesenclast_si128(s, ks[10]);
    int ok = eq16(s, ct);
    dk[0] = ks[10];
    for (int r = 1; r < 10; ++r) dk[r] = _mm_aesimc_si128(ks[10 - r]);
    dk[10] = ks[0];
    __m128i d = _mm_xor_si128(s, dk[0]);
    for (int r = 1; r < 10; ++r) d = _mm_aesdec_si128(d, dk[r]);
    d = _mm_aesdeclast_si128(d, dk[10]);
    return ok && eq16(d, pt);
}

int aes128_fips197(void) {
    static const uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    static const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    static const uint8_t ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    return aes128(key, pt, ct);
}

int aes128_fips197b(void) {
    static const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    static const uint8_t pt[16] = {0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d, 0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07, 0x34};
    static const uint8_t ct[16] = {0x39, 0x25, 0x84, 0x1d, 0x02, 0xdc, 0x09, 0xfb, 0xdc, 0x11, 0x85, 0x97, 0x19, 0x6a, 0x0b, 0x32};
    return aes128(key, pt, ct);
}

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static void sha256_block(uint32_t st[8], const uint8_t* blk) {
    const __m128i bswap = _mm_set_epi64x(0x0c0d0e0f08090a0bll, 0x0405060700010203ll);
    __m128i t = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)&st[0]), 0xb1);
    __m128i s1 = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i*)&st[4]), 0x1b);
    __m128i s0 = _mm_alignr_epi8(t, s1, 8);
    s1 = _mm_blend_epi16(s1, t, 0xf0);
    const __m128i a0 = s0, a1 = s1;
    __m128i m[4];
    for (int i = 0; i < 4; ++i) m[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(blk + 16 * i)), bswap);
    for (int r = 0; r < 16; ++r) {
        __m128i msg = _mm_add_epi32(m[r & 3], _mm_loadu_si128((const __m128i*)&K256[4 * r]));
        s1 = _mm_sha256rnds2_epu32(s1, s0, msg);
        s0 = _mm_sha256rnds2_epu32(s0, s1, _mm_shuffle_epi32(msg, 0x0e));
        if (r < 12) {
            __m128i w = _mm_sha256msg1_epu32(m[r & 3], m[(r + 1) & 3]);
            w = _mm_add_epi32(w, _mm_alignr_epi8(m[(r + 3) & 3], m[(r + 2) & 3], 4));
            m[r & 3] = _mm_sha256msg2_epu32(w, m[(r + 3) & 3]);
        }
    }
    s0 = _mm_add_epi32(s0, a0);
    s1 = _mm_add_epi32(s1, a1);
    t = _mm_shuffle_epi32(s0, 0x1b);
    s1 = _mm_shuffle_epi32(s1, 0xb1);
    s0 = _mm_blend_epi16(t, s1, 0xf0);
    s1 = _mm_alignr_epi8(s1, t, 8);
    _mm_storeu_si128((__m128i*)&st[0], s0);
    _mm_storeu_si128((__m128i*)&st[4], s1);
}

static int sha256_msg(const char* msg, unsigned len, const uint32_t want[8]) {
    uint32_t st[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buf[128];
    for (unsigned i = 0; i < 128; ++i) buf[i] = 0;
    for (unsigned i = 0; i < len; ++i) buf[i] = (uint8_t)msg[i];
    buf[len] = 0x80;
    const unsigned nb = len + 9 <= 64 ? 1 : 2;
    const uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; ++i) buf[64 * nb - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (unsigned b = 0; b < nb; ++b) sha256_block(st, buf + 64 * b);
    int ok = 1;
    for (int i = 0; i < 8; ++i) ok &= st[i] == want[i];
    return ok;
}

int sha256_abc(void) {
    static const uint32_t w1[8] = {0xba7816bf, 0x8f01cfea, 0x414140de, 0x5dae2223, 0xb00361a3, 0x96177a9c, 0xb410ff61, 0xf20015ad};
    static const uint32_t w2[8] = {0x248d6a61, 0xd20638b8, 0xe5c02693, 0x0c3e6039, 0xa33ce459, 0x64ff2167, 0xf6ecedd4, 0x19db06c1};
    return sha256_msg("abc", 3, w1) && sha256_msg("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56, w2);
}

static void clmul_bits(uint64_t x, uint64_t y, uint64_t* lo, uint64_t* hi) {
    uint64_t l = 0, h = 0;
    for (int i = 0; i < 64; ++i)
        if ((y >> i) & 1) { l ^= x << i; if (i) h ^= x >> (64 - i); }
    *lo = l; *hi = h;
}

int clmul_ref(void) {
    uint64_t s = 0x9e3779b97f4a7c15ull;
    for (int n = 0; n < 4096; ++n) {
        uint64_t v[4];
        for (int i = 0; i < 4; ++i) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; v[i] = s; }
        if (n < 4) { v[0] = n & 1 ? ~0ull : 0; v[3] = n & 2 ? ~0ull : 1; }
        const __m128i a = _mm_set_epi64x((long long)v[1], (long long)v[0]), b = _mm_set_epi64x((long long)v[3], (long long)v[2]);
        __m128i r[4] = {_mm_clmulepi64_si128(a, b, 0x00), _mm_clmulepi64_si128(a, b, 0x01), _mm_clmulepi64_si128(a, b, 0x10),
                        _mm_clmulepi64_si128(a, b, 0x11)};
        for (int k = 0; k < 4; ++k) {
            uint64_t lo, hi, out[2];
            clmul_bits(v[k & 1], v[2 + (k >> 1)], &lo, &hi);
            _mm_storeu_si128((__m128i*)out, r[k]);
            if (out[0] != lo || out[1] != hi) return 0;
        }
    }
    return 1;
}
