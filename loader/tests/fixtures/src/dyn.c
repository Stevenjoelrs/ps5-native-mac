/* libLdrTestDyn.prx: loaded at run time through the dynlib table (sceKernelLoadStartModule path):
 * general-dynamic TLS only (dynamic TLS block), module_start/module_stop, FINI_ARRAY order. */
#include "host_api.h"

__thread long dyn_tls = 1000;
long dyn_started;

long dyn_tls_next(void) { return ++dyn_tls; }
long dyn_get_started(void) { return dyn_started; }
int module_start(unsigned long args, const void* argp, void* fn) { dyn_started = (long)args; return 0; }
int module_stop(unsigned long args, const void* argp, void* fn) { ldr_test_record(-30); return 77; }
static void dyn_dtor(void) { ldr_test_record(-10); }
static void dyn_dtor2(void) { ldr_test_record(-20); }
__attribute__((used, section(".fini_array"))) static void (*const dyn_fini_array[])(void) = {dyn_dtor, dyn_dtor2};
