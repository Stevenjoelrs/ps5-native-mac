/* Host exports the fixtures import (implemented natively by tests/unit/host_exports.cpp, listed in
 * tests/fixtures/test_manifest.tsv as "libkernel" exports). */
#pragma once
int ldr_test_twice(int x);
long ldr_test_many(long a, long b, long c, long d, long e, long f, long g, long h);
double ldr_test_fma(double a, double b, double c);
double ldr_test_mixed(int a, double b, long c, float d, char e, double f, double g, double h, double i, double j, double k, double l, long m, long n, long o, unsigned short p);
unsigned char ldr_test_narrow(unsigned char a, signed char b, short c, _Bool d);
long ldr_test_call_back(long (*fn)(long, long), long a, long b);
double ldr_test_call_back_d(double (*fn)(double, int), double a, int b);
void ldr_test_record(long v);
void ldr_test_exit(int code) __attribute__((noreturn));
extern long ldr_test_host_data;   /* a host data export */
int ldr_test_missing(int x);      /* deliberately not exported by anything */
/* provided by the libc.prx fixture (guest) and, for two of them, also by the host */
int ldr_test_shadowed(int x);
int ldr_test_jmp(int x);
int ldr_test_internal(int x);
int ldr_test_internal2(int x);
