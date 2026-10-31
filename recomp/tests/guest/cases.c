/* Guest test corpus: compiled for x86-64 (freestanding, no libc), then
 * recompiled to arm64. Every exported t_* function is called by the harness
 * with the same inputs on the x86 oracle and on the recompiled build. */
#include <stdint.h>

#define EXPORT __attribute__((noinline, used))

/* ---- integer ALU ---------------------------------------------------- */
EXPORT uint64_t t_gcd(uint64_t a, uint64_t b) {
    while (b) { uint64_t t = a % b; a = b; b = t; }
    return a;
}
EXPORT int64_t t_sdiv(int64_t a, int64_t b) { return b ? a / b + (a % b) * 1000 : -1; }
EXPORT uint32_t t_udiv32(uint32_t a, uint32_t b) { return b ? a / b * 7 + a % b : 0; }
EXPORT int32_t t_sdiv32(int32_t a, int32_t b) { return b ? a / b - a % b : 0; }
EXPORT uint64_t t_fib(uint64_t n) {
    uint64_t a = 0, b = 1;
    for (uint64_t i = 0; i < n; ++i) { uint64_t t = a + b; a = b; b = t; }
    return a;
}
EXPORT uint64_t t_collatz(uint64_t n) {
    uint64_t steps = 0;
    while (n > 1 && steps < 100000) { n = (n & 1) ? 3 * n + 1 : n >> 1; ++steps; }
    return steps;
}
EXPORT uint64_t t_mulhi(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64) ^ (a * b); }
EXPORT int64_t t_smulhi(int64_t a, int64_t b) { return (int64_t)(((__int128)a * b) >> 64); }
EXPORT uint64_t t_add128(uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    unsigned __int128 a = ((unsigned __int128)ahi << 64) | alo, b = ((unsigned __int128)bhi << 64) | blo;
    unsigned __int128 s = a + b, d = a - b;
    return (uint64_t)(s >> 64) ^ (uint64_t)s ^ (uint64_t)(d >> 64) * 3 ^ (uint64_t)d * 5;
}
EXPORT uint64_t t_shifts(uint64_t x, uint64_t n) {
    n &= 63;
    int64_t s = (int64_t)x;
    uint64_t r = (x << n) ^ (x >> n) ^ (uint64_t)(s >> n);
    r ^= (x << (64 - n) % 64);
    return r + ((x >> 3) | (x << 61));
}
EXPORT uint32_t t_rot32(uint32_t x, uint32_t n) { n &= 31; return ((x << n) | (x >> ((32 - n) & 31))) ^ ((x >> n) | (x << ((32 - n) & 31))); }
EXPORT uint64_t t_popcount_loop(uint64_t x) { uint64_t c = 0; while (x) { x &= x - 1; ++c; } return c; }
EXPORT uint64_t t_bitrev(uint64_t x) {
    uint64_t r = 0;
    for (int i = 0; i < 64; ++i) { r = (r << 1) | (x & 1); x >>= 1; }
    return r;
}
EXPORT int64_t t_signext(uint64_t x) {
    int8_t b = (int8_t)x; int16_t h = (int16_t)(x >> 8); int32_t w = (int32_t)(x >> 16);
    return (int64_t)b * 3 + (int64_t)h * 5 + (int64_t)w * 7;
}
EXPORT uint64_t t_zeroext(uint64_t x) {
    uint8_t b = (uint8_t)x; uint16_t h = (uint16_t)(x >> 8); uint32_t w = (uint32_t)(x >> 16);
    return (uint64_t)b * 3 + (uint64_t)h * 5 + (uint64_t)w * 7;
}
EXPORT int64_t t_minmax(int64_t a, int64_t b, int64_t c) {
    int64_t mn = a < b ? a : b; mn = mn < c ? mn : c;
    int64_t mx = a > b ? a : b; mx = mx > c ? mx : c;
    uint64_t umn = (uint64_t)a < (uint64_t)b ? (uint64_t)a : (uint64_t)b;
    return mx - mn + (int64_t)(umn >> 7);
}
EXPORT uint64_t t_setcc(int64_t a, int64_t b) {
    uint64_t r = 0;
    r |= (uint64_t)(a < b) << 0; r |= (uint64_t)(a <= b) << 1; r |= (uint64_t)(a > b) << 2; r |= (uint64_t)(a >= b) << 3;
    r |= (uint64_t)((uint64_t)a < (uint64_t)b) << 4; r |= (uint64_t)((uint64_t)a <= (uint64_t)b) << 5;
    r |= (uint64_t)((uint64_t)a > (uint64_t)b) << 6; r |= (uint64_t)((uint64_t)a >= (uint64_t)b) << 7;
    r |= (uint64_t)(a == b) << 8; r |= (uint64_t)(a != b) << 9;
    r |= (uint64_t)((int32_t)a < (int32_t)b) << 10; r |= (uint64_t)((int8_t)a < (int8_t)b) << 11;
    r |= (uint64_t)((uint16_t)a > (uint16_t)b) << 12;
    return r;
}
EXPORT uint64_t t_overflow(int64_t a, int64_t b) {
    int64_t s, m; uint64_t us;
    uint64_t r = (uint64_t)__builtin_add_overflow(a, b, &s);
    r |= (uint64_t)__builtin_mul_overflow(a, b, &m) << 1;
    r |= (uint64_t)__builtin_add_overflow((uint64_t)a, (uint64_t)b, &us) << 2;
    r |= (uint64_t)__builtin_sub_overflow(a, b, &s) << 3;
    int32_t s32;
    r |= (uint64_t)__builtin_add_overflow((int32_t)a, (int32_t)b, &s32) << 4;
    return r ^ (uint64_t)s ^ ((uint64_t)m << 1) ^ us;
}
EXPORT uint64_t t_bytes(uint64_t x) {
    uint8_t lo = (uint8_t)x, hi = (uint8_t)(x >> 8);
    uint8_t s = (uint8_t)(lo + hi); uint8_t d = (uint8_t)(lo - hi);
    uint16_t w = (uint16_t)((uint16_t)x * 3u + (uint16_t)(x >> 16));
    return ((uint64_t)s << 32) | ((uint64_t)d << 24) | w;
}
EXPORT uint64_t t_hash(uint64_t x) {  /* splitmix64 + murmur finaliser */
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    x ^= x >> 31;
    uint32_t h = (uint32_t)x;
    h ^= h >> 16; h *= 0x85ebca6bu; h ^= h >> 13; h *= 0xc2b2ae35u; h ^= h >> 16;
    return x ^ h;
}
EXPORT uint64_t t_bsf_bsr(uint64_t x) {
    if (!x) return 999;
    return (uint64_t)__builtin_ctzll(x) * 100 + (uint64_t)(63 - __builtin_clzll(x));
}
EXPORT uint64_t t_bswap(uint64_t x) { return __builtin_bswap64(x) ^ __builtin_bswap32((uint32_t)x); }

/* ---- control flow --------------------------------------------------- */
EXPORT int64_t t_switch(int64_t k, int64_t v) {
    switch (k) {
        case 0: return v + 1;
        case 1: return v * 3;
        case 2: return v - 17;
        case 3: return v ^ 0x5555;
        case 4: return v << 2;
        case 5: return -v;
        case 6: return v / 3;
        case 7: return v % 11;
        case 8: return v & 0xff;
        case 9: return ~v;
        default: return 424242;
    }
}
EXPORT uint64_t t_ackermann(uint64_t m, uint64_t n) {
    if (m == 0) return n + 1;
    if (n == 0) return t_ackermann(m - 1, 1);
    return t_ackermann(m - 1, t_ackermann(m, n - 1));
}
static uint64_t op_add(uint64_t a, uint64_t b) { return a + b; }
static uint64_t op_sub(uint64_t a, uint64_t b) { return a - b; }
static uint64_t op_mul(uint64_t a, uint64_t b) { return a * b; }
static uint64_t op_xor(uint64_t a, uint64_t b) { return a ^ b; }
typedef uint64_t (*binop)(uint64_t, uint64_t);
binop const g_ops[4] = {op_add, op_sub, op_mul, op_xor};   /* address-taken via data */
volatile binop g_hook = op_mul;
EXPORT uint64_t t_indirect(uint64_t sel, uint64_t a, uint64_t b) {
    uint64_t r = g_ops[sel & 3](a, b);
    return r + g_hook(r, 3);
}
EXPORT uint64_t t_tail(uint64_t x) { return x > 100 ? t_gcd(x, 36) : t_fib(x & 31); }

/* ---- memory ----------------------------------------------------------- */
uint64_t g_counter = 7;
uint32_t g_table[16] = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3};
EXPORT uint64_t t_globals(uint64_t x) {
    g_counter = g_counter * 31 + x;
    uint64_t s = 0;
    for (int i = 0; i < 16; ++i) s += (uint64_t)g_table[i] * (uint64_t)(i + 1);
    g_table[x & 15] ^= (uint32_t)x;
    return s ^ g_counter;
}
EXPORT void t_sort(int32_t* a, uint64_t n) {
    for (uint64_t i = 1; i < n; ++i) {
        int32_t v = a[i]; uint64_t j = i;
        while (j > 0 && a[j - 1] > v) { a[j] = a[j - 1]; --j; }
        a[j] = v;
    }
}
EXPORT uint64_t t_strlen(const char* s) { uint64_t n = 0; while (s[n]) ++n; return n; }
EXPORT void t_memxor(uint8_t* dst, const uint8_t* src, uint64_t n, uint8_t k) {
    for (uint64_t i = 0; i < n; ++i) dst[i] = (uint8_t)(src[i] ^ k ^ (uint8_t)i);
}
struct Rec { uint8_t tag; uint16_t w; uint32_t d; uint64_t q; int8_t sb; };
EXPORT uint64_t t_struct(struct Rec* r, uint64_t n) {
    uint64_t acc = 0;
    for (uint64_t i = 0; i < n; ++i) {
        r[i].w = (uint16_t)(r[i].w + r[i].tag);
        r[i].d ^= (uint32_t)(r[i].q >> 7);
        r[i].q += (uint64_t)(int64_t)r[i].sb;
        acc = acc * 131 + r[i].w + r[i].d + r[i].q;
    }
    return acc;
}
EXPORT uint64_t t_atomic(uint64_t* p, uint64_t v) {
    uint64_t old = __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
    uint64_t expect = old + v;
    _Bool ok = __atomic_compare_exchange_n(p, &expect, expect * 2, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old ^ (*p << 1) ^ (uint64_t)ok;
}
