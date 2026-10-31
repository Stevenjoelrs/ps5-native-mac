// Bridge register/stack-layout tests without recompiled code: a hand-built guest state stands in for the
// crossing, so each SysV rule of ABI_BRIDGE §3/§5 the bridge implements is checked in isolation.
// The layouts asserted here are the ones clang -target x86_64-sie-ps5 produces (runtime/tests/abi/check_sysv_ps5.py
// pins the compiler side of every rule probed here).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "ldr/bridge.hpp"
#include "ldr/loader.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c)                                                                             \
    do {                                                                                     \
        if (c) ++g_pass;                                                                     \
        else { ++g_fail; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static std::vector<uint8_t> g_stack(1 << 16);

static rt_guest_state* fresh(std::vector<uint64_t> stackArgs = {}) {
    static rt_guest_state s;
    rt_gs_init(&s);
    uint64_t sp = (reinterpret_cast<uint64_t>(g_stack.data() + g_stack.size() - 256)) & ~uint64_t(15);
    sp -= 8 * stackArgs.size();
    for (size_t i = 0; i < stackArgs.size(); ++i) std::memcpy(reinterpret_cast<void*>(sp + 8 * i), &stackArgs[i], 8);
    sp -= 8;
    const uint64_t ra = 0x1234567;
    std::memcpy(reinterpret_cast<void*>(sp), &ra, 8);
    s.gpr[RT_GS_RSP] = sp;
    return &s;
}
static void setX(rt_guest_state* s, int i, double v) { std::memset(s->ymm[i], 0xAB, 32); std::memcpy(s->ymm[i], &v, 8); }
static void setXf(rt_guest_state* s, int i, float v) { std::memset(s->ymm[i], 0xAB, 32); std::memcpy(s->ymm[i], &v, 4); }

// ---- probes ----
static long seen_l[16];
static double seen_d[16];
long p_int8(long a, long b, long c, long d, long e, long f, long g, long h) {
    long v[] = {a, b, c, d, e, f, g, h};
    std::memcpy(seen_l, v, sizeof v);
    return -1;
}
// f(long x7, double x9, long h): 7th long +8, 9th double +16, h +24 (argument order across classes)
long p_cross(long a, long b, long c, long d, long e, long f, long g, double d0, double d1, double d2, double d3, double d4, double d5,
             double d6, double d7, double d8, long h) {
    seen_l[0] = g; seen_l[1] = h;
    seen_d[0] = d0; seen_d[7] = d7; seen_d[8] = d8;
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)d1; (void)d2; (void)d3; (void)d4; (void)d5; (void)d6;
    return 0;
}
int p_narrow(signed char a, unsigned char b, short c, unsigned short d, bool e, int f) { return a + b + c + d + e + f; }
signed char p_ret_sc() { return -3; }
unsigned short p_ret_us() { return 0xFFFE; }
bool p_ret_b() { return true; }
float p_ret_f(float a, float b) { return a * b; }
unsigned p_ret_u32() { return 0x80000000u; }
int p_ret_i32() { return -2; }
enum class E8 : signed char { A = -7 };
E8 p_enum(E8 e) { return e; }
int g_refTarget = 0;
void p_ref(int& r) { r = 77; }

int main() {
    ldr_config cfg{};
    if (ldr_init(&cfg) != 0) { std::fprintf(stderr, "init: %s\n", ldr_last_error()); return 1; }

    {  // 6 regs + 2 stack, and `ret` pops the return address
        auto* s = fresh({70, 80});
        const int regs[] = {RT_GS_RDI, RT_GS_RSI, RT_GS_RDX, RT_GS_RCX, RT_GS_R8, RT_GS_R9};
        for (int i = 0; i < 6; ++i) s->gpr[regs[i]] = uint64_t(10 * (i + 1));
        const uint64_t rsp = s->gpr[RT_GS_RSP];
        ldr::HostThunk<&p_int8>(s);
        CHECK(seen_l[0] == 10 && seen_l[5] == 60 && seen_l[6] == 70 && seen_l[7] == 80);
        CHECK(s->gpr[RT_GS_RAX] == ~uint64_t(0));          // long -1 widened
        CHECK(s->gpr[RT_GS_RSP] == rsp + 8);              // callee popped the guest return address
        CHECK(s->rip == 0x1234567);                        // crossing PC recorded
    }
    {  // stack slots in argument order across classes
        auto* s = fresh({7, 0, 99});
        double nine = 9.5;
        std::memcpy(reinterpret_cast<void*>(s->gpr[RT_GS_RSP] + 16), &nine, 8);
        for (int i = 0; i < 6; ++i) s->gpr[(int[]){RT_GS_RDI, RT_GS_RSI, RT_GS_RDX, RT_GS_RCX, RT_GS_R8, RT_GS_R9}[i]] = 1;
        for (int i = 0; i < 8; ++i) setX(s, i, i + 0.5);
        ldr::HostThunk<&p_cross>(s);
        CHECK(seen_l[0] == 7 && seen_l[1] == 99);
        CHECK(seen_d[0] == 0.5 && seen_d[7] == 7.5 && seen_d[8] == 9.5);
    }
    {  // narrow args: upper garbage must be ignored (truncate to declared type)
        auto* s = fresh();
        s->gpr[RT_GS_RDI] = 0xDEADBEEF000000FFull;  // (signed char) -1
        s->gpr[RT_GS_RSI] = 0x12345678000001FEull;  // (unsigned char) 0xFE
        s->gpr[RT_GS_RDX] = 0xFFFF0000FFFF8000ull;  // (short) -32768
        s->gpr[RT_GS_RCX] = 0x00000000AAAA0001ull;  // (unsigned short) 1
        s->gpr[RT_GS_R8] = 0xFFFFFFFFFFFFFF00ull;   // (bool) low byte 0 -> false
        s->gpr[RT_GS_R9] = 0x7777777700000005ull;   // (int) 5
        ldr::HostThunk<&p_narrow>(s);
        CHECK(int(s->gpr[RT_GS_RAX]) == -1 + 0xFE - 32768 + 1 + 0 + 5);
        CHECK(s->gpr[RT_GS_RAX] == uint64_t(int64_t(-1 + 0xFE - 32768 + 1 + 5)));  // int result sign-extended
    }
    {  // results widened by their own signedness
        auto* s = fresh(); ldr::HostThunk<&p_ret_sc>(s); CHECK(s->gpr[RT_GS_RAX] == ~uint64_t(2));
        s = fresh(); ldr::HostThunk<&p_ret_us>(s); CHECK(s->gpr[RT_GS_RAX] == 0xFFFE);
        s = fresh(); ldr::HostThunk<&p_ret_b>(s); CHECK(s->gpr[RT_GS_RAX] == 1);
        s = fresh(); ldr::HostThunk<&p_ret_u32>(s); CHECK(s->gpr[RT_GS_RAX] == 0x80000000ull);
        s = fresh(); ldr::HostThunk<&p_ret_i32>(s); CHECK(s->gpr[RT_GS_RAX] == ~uint64_t(1));
        s = fresh(); s->gpr[RT_GS_RDI] = 0xF9; ldr::HostThunk<&p_enum>(s); CHECK(s->gpr[RT_GS_RAX] == uint64_t(int64_t(-7)));
    }
    {  // float args from xmm low 4 bytes, float result in xmm0 with bytes 4..15 zero
        auto* s = fresh();
        setXf(s, 0, 1.5f);
        setXf(s, 1, 4.0f);
        ldr::HostThunk<&p_ret_f>(s);
        float r;
        std::memcpy(&r, s->ymm[0], 4);
        CHECK(r == 6.0f);
        bool zero = true;
        for (int i = 4; i < 16; ++i) zero &= s->ymm[0][i] == 0;
        CHECK(zero);
    }
    {  // lvalue reference travels as a pointer
        auto* s = fresh();
        s->gpr[RT_GS_RDI] = reinterpret_cast<uint64_t>(&g_refTarget);
        ldr::HostThunk<&p_ref>(s);
        CHECK(g_refTarget == 77);
    }
    std::printf("test_bridge_abi: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
