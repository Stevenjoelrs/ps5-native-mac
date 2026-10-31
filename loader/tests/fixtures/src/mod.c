/* libLdrTestMod.prx: a guest module (exports function/data/TLS, has DT_INIT, INIT_ARRAY, FINI_ARRAY). */
#include "host_api.h"

__thread int mod_tls = 7;
__thread long mod_tls_bss;
long mod_counter = 100;
long mod_inits;

int mod_add3(int x) { return ldr_test_twice(x) + 3; }
long mod_get_counter(void) { return mod_counter; }
int mod_tls_get(void) { return mod_tls; }
int mod_tls_bump(void) { return ++mod_tls; }

/* DT_INIT (linked with -init=module_start): the PS5 module_start(args, argp, func) convention */
int module_start(unsigned long args, const void* argp, void* fn) { mod_inits += 1000 + (long)args; return 0; }
int module_stop(unsigned long args, const void* argp, void* fn) { ldr_test_record(-1); return 5; }
/* clang's x86_64-sie-ps5 target drops __attribute__((constructor)); place the pointers explicitly */
static void mod_ctor(void) { mod_inits += 1; mod_counter += 1; }
static void mod_ctor2(void) { mod_inits *= 10; }
static void mod_dtor(void) { ldr_test_record(mod_inits); }
static void mod_dtor2(void) { ldr_test_record(-2); }
__attribute__((used, section(".init_array"))) static void (*const mod_init_array[])(void) = {mod_ctor, mod_ctor2};
__attribute__((used, section(".fini_array"))) static void (*const mod_fini_array[])(void) = {mod_dtor, mod_dtor2};
long mod_get_inits(void) { return mod_inits; }
/* an undefined weak reference with an addend: R_X86_64_64 is S + A with S = 0 (x86-64 psABI; glibc and FreeBSD rtld
   agree), so the pointer is A (16), not 0. Non-const so the value is read from the relocated word. */
extern long ldr_test_weak_absent[] __attribute__((weak));
long* mod_weak_ptr = &ldr_test_weak_absent[2];
long mod_weak_off(void) { return (long)mod_weak_ptr; }
