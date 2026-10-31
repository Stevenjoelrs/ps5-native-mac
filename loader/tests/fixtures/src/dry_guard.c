/* Synthetic lifecycle guard: dry-run must load this descriptor without calling DT_INIT. */
int module_start(unsigned long args, const void* argp, void* fn) {
    (void)args;
    (void)argp;
    (void)fn;
    *(volatile unsigned*)0xdeadbeefull = 1; /* deterministic fault if guest lifecycle runs. */
    return 0;
}
