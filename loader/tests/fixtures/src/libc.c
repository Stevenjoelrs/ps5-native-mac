/* libc.prx: stands in for the game's own sce_module/libc.prx (module "libc", export libraries "libc" and
 * "libc_setjmp", no TLS). The eboot binds its libc imports here, guest module first, even where a host (HLE)
 * export with the same NID exists; an import naming another library (libSceLibcInternal) must NOT bind here. */
int ldr_test_shadowed(int x) { return x + 2000; }   /* also a host export (library libc): the guest wins */
int ldr_test_jmp(int x) { return x * 7; }           /* exported under library libc_setjmp */
int ldr_test_internal(int x) { return x + 5; }
int ldr_test_internal2(int x) { return x + 7; }   /* imported as libSceLibcInternal; no HLE export: AnyPS5 falls back to the game libc */      /* exported under library libc; imported as libSceLibcInternal */
