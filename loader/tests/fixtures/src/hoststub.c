/* Link-time stand-in for the host exports (x86 shared object used only so ld.lld emits imports). */
#include "host_api.h"
int ldr_test_twice(int x) { return 0; }
long ldr_test_many(long a, long b, long c, long d, long e, long f, long g, long h) { return 0; }
double ldr_test_fma(double a, double b, double c) { return 0; }
double ldr_test_mixed(int a, double b, long c, float d, char e, double f, double g, double h, double i, double j, double k, double l, long m, long n, long o, unsigned short p) { return 0; }
unsigned char ldr_test_narrow(unsigned char a, signed char b, short c, _Bool d) { return 0; }
long ldr_test_call_back(long (*fn)(long, long), long a, long b) { return 0; }
double ldr_test_call_back_d(double (*fn)(double, int), double a, int b) { return 0; }
void ldr_test_record(long v) {}
void ldr_test_exit(int code) { for (;;) {} }
long ldr_test_host_data;
/* the TLS resolver is a libkernel export on the PS5 (NID vNe1w4diLCs); the loader provides it */
void* __tls_get_addr(void* ti) { return 0; }
int ldr_test_missing(int x) { return 0; }
/* stack protector: the canary is libkernel data the loader provides (NID f7uOxY9mM1U); __stack_chk_fail is an import
 * nobody in the fixture set provides (named abort thunk, reached only when a canary is smashed) */
long __stack_chk_guard[8];
void __stack_chk_fail(void) { for (;;) {} }
