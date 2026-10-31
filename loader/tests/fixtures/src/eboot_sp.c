/* eboot.bin, compiled with -fstack-protector-all: the prologue/epilogue canary check loads __stack_chk_guard
 * through the GOT (a libkernel data import the loader provides) and calls __stack_chk_fail on mismatch. */
extern long __stack_chk_guard;
long t_guard(void) { return __stack_chk_guard; }
int t_canary(int n) {
    volatile char buf[64];
    for (int i = 0; i < 64; ++i) buf[i] = (char)(i * 3);
    return buf[n & 63];
}
