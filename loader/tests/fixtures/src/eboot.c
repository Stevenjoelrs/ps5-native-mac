/* eboot.bin: the executable fixture. */
#include "host_api.h"

extern int mod_add3(int);
extern long mod_counter;
extern __thread int mod_tls;
extern int mod_tls_get(void);

__thread long tls_local = 41;     /* local-exec (fs:-off) */
__thread long tls_local_bss;
static long table_calls;

static long op_add(long a, long b) { return a + b; }
static long op_mul(long a, long b) { return a * b; }
static long op_sub(long a, long b) { return a - b; }
/* function-pointer table: R_X86_64_RELATIVE relocations into code (address-taken discovery) */
long (*const ops[3])(long, long) = {op_add, op_mul, op_sub};

int t_host(int x) { return ldr_test_twice(x) + 1; }
long t_many(void) { return ldr_test_many(1, 2, 3, 4, 5, 6, 7, 8); }
double t_fma(double a, double b, double c) { return ldr_test_fma(a, b, c); }
double t_mixed(void) { return ldr_test_mixed(-3, 1.5, -40000000000L, 2.25f, 'A', 1, 2, 3, 4, 5, 6, 7, 11, 12, 13, 65535); }
int t_narrow(void) { return ldr_test_narrow(200, -5, -300, 1); }
int t_guest_import(int x) { return mod_add3(x); }
long t_guest_data(void) { return mod_counter; }
long t_host_data(void) { return ldr_test_host_data; }
long t_tls_local(void) { tls_local_bss += 2; return ++tls_local + tls_local_bss; }
int t_tls_ie(void) { return mod_tls; }            /* initial-exec: R_X86_64_TPOFF64 against the module */
int t_tls_mod_fn(void) { return mod_tls_get(); }  /* the module's own general-dynamic access */
long t_table(int i, long a, long b) { table_calls++; return ops[i](a, b); }
static long cb(long a, long b) { return a * 100 + b; }
long t_callback(long a, long b) { return ldr_test_call_back(cb, a, b); }
static double cbd(double a, int b) { return a * b; }
double t_callback_d(double a, int b) { return ldr_test_call_back_d(cbd, a, b); }
int t_missing(int x) { return ldr_test_missing(x); }
long t_nested(long a) { return ldr_test_call_back(op_add, t_host((int)a), 1); }
long t_add7(long a, long b, long c, long d, long e, long f, long g) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g; }
float t_fdiv(float a, float b) { return a / b; }
int t_shadowed(int x) { return ldr_test_shadowed(x); }   /* guest libc.prx wins over the host export */
int t_jmp(int x) { return ldr_test_jmp(x); }             /* libc.prx's second export library */
int t_internal(int x) { return ldr_test_internal(x); }
int t_internal2(int x) { return ldr_test_internal2(x); }  /* libSceLibcInternal, HLE miss -> guest libc (L0-LIBCINTERNAL-FALLBACK) */   /* libSceLibcInternal: host, never the guest's libc */

/* entry: the PS5 crt passes EntryParams* in rdi and the exit handler in rsi */
struct EntryParams { int argc; unsigned pad; const char* argv[]; };
void _start(struct EntryParams* p, void (*exit_handler)(void)) {
    long s = p->argc;
    for (int i = 0; i < p->argc; ++i) s += p->argv[i][0];
    ldr_test_record(s);
    ldr_test_exit((int)(s & 0x7f));
}
