/* SysV x86-64 calling-convention probes, compiled for the PS5 target (x86_64-sie-ps5) by
 * check_sysv_ps5.py, which asserts where the compiler puts each argument / result. Each probe pins one
 * rule ABI_BRIDGE.md §3 and §5 depend on, so a wrong rule in the design is caught by a test, not by
 * a crash on the first run. Never executed; only compiled to assembly. */
#include <stdarg.h>

typedef double v4d __attribute__((vector_size(32)));
struct S2 { long a, b; };
struct LD { long double v; };
struct F3 { float x, y, z; };
struct DL { double d; long l; };

/* Stack arguments are laid out in argument order regardless of class: an INTEGER arg after the
 * 9th SSE arg is the *third* stack slot, not the second "integer" slot. */
long stack_int_after_sse_overflow(long a, long b, long c, long d, long e, long f, long g, double x0, double x1,
                                  double x2, double x3, double x4, double x5, double x6, double x7, double x8,
                                  long h) { return h; }
double stack_sse_after_int_overflow(long a, long b, long c, long d, long e, long f, long g, double x0, double x1,
                                    double x2, double x3, double x4, double x5, double x6, double x7, double x8,
                                    long h) { return x8; }
/* long double (class X87) is always passed in memory, 16-byte aligned in the argument area. */
long double stack_long_double_aligned16(long a, long b, long c, long d, long e, long f, long g, long double x) {
    return x;
}
/* __int128 on the stack is 16-byte aligned too. */
__int128 stack_int128_aligned16(long a, long b, long c, long d, long e, long f, long g, __int128 x) { return x; }
/* _Complex long double result: st(0) real, st(1) imaginary. */
_Complex long double ret_complex_long_double(long double re) { return re + 2.0il; }
/* Narrow results: the callee leaves the bits above the declared width undefined (here: rax = rdi). */
signed char narrow_result_not_extended(long x) { return (signed char)x; }
/* A 32-byte vector on the stack is 32-byte aligned in the argument area (callee uses vmovaps). */
v4d stack_m256_aligned32(v4d a0, v4d a1, v4d a2, v4d a3, v4d a4, v4d a5, v4d a6, v4d a7, long g1, long g2,
                         long g3, long g4, long g5, long g6, long h, v4d y) { return y; }
/* A two-eightbyte struct that no longer fits in the remaining GPRs goes to the stack whole... */
long struct_not_split_goes_to_stack(long a1, long a2, long a3, long a4, long a5, struct S2 s, long z) {
    return s.b;
}
/* ...and the GPR it skipped is still used by the next INTEGER argument. */
long struct_skipped_register_reused(long a1, long a2, long a3, long a4, long a5, struct S2 s, long z) {
    return z;
}
/* Narrow integer args: the PS5 (clang) callee assumes the caller sign/zero-extended to 32 bits. */
int narrow_arg_callee_trusts_extension(signed char c) { return c; }
void narrow_sink(signed char);
void narrow_arg_caller_extends(signed char* p) { narrow_sink(*p); }
/* Results: struct{long double} in st(0); struct{float x,y,z} in xmm0:xmm1; struct{double,long} in xmm0+rax. */
struct LD ret_struct_long_double(long double x) { struct LD r = {x}; return r; }
struct F3 ret_float3(float a) { struct F3 r = {a, a + 1.0f, a + 2.0f}; return r; }
struct DL ret_mixed(double d, long l) { struct DL r = {d, l}; return r; }
/* Variadic callee: the register save area is 176 bytes, gp_offset starts at 8*named GPRs and
 * fp_offset at 48; AL only bounds how many XMM registers the prologue saves. */
double variadic_callee(int n, ...) {
    va_list ap;
    va_start(ap, n);
    double d = va_arg(ap, double);
    va_end(ap);
    return d;
}
void variadic_sink(int, ...);
void variadic_caller_sets_al(void) { variadic_sink(1, 2.0, 3.0); }
/* Leaf functions use the 128-byte red zone below rsp. */
long red_zone_leaf(long a) {
    volatile long x[4];
    x[0] = a;
    x[3] = a;
    return x[0] + x[3];
}
