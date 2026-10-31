// Guest JIT shared memory — port of AnyPS5 core/libs/prx/libkernel/DirectMemory/Jit.cpp (GPL-2.0, commit
// 5507642), decision for open item R-16.
//
// AnyPS5 backs sceKernelJit* with host memory the guest may map executable and run. The native Mac port
// forbids that outright (the no-run-time-translation rule: no JIT, no executing code that was not recompiled ahead of time;
// BP-SIGN: no JIT entitlement). A title that generates code at run time cannot work on this build, so each
// entry point aborts loudly with its NID instead of handing out writable+executable memory.
//
// Because no JIT shared-memory descriptor can ever be created, the descriptor bookkeeping hooks the file
// layer calls on close/dup (ForgetJitSharedMemory, DuplicateJitSharedMemory) have no object to update: they
// are correct as no-ops, not stubs.
#include <cstddef>

#include "prx/libc/include/General.hpp"
#include "prx/libkernel/DirectMemory/DirectMemory.hpp"

void ForgetJitSharedMemory(int) {}
void DuplicateJitSharedMemory(int, int) {}

extern "C" {

int APS5_VABI sceKernelJitCreateSharedMemory(const char*, std::size_t, int, int*) {
    NotImplemented_nid_no_patch("sceKernelJitCreateSharedMemory (avvJ3J0H0EY): guest JIT is forbidden on the native build (the no-run-time-translation rule, R-16)");
}

int APS5_VABI sceKernelJitCreateAliasOfSharedMemory(int, int, int*) {
    NotImplemented_nid_no_patch("sceKernelJitCreateAliasOfSharedMemory (MR221Mwo0Pc): guest JIT is forbidden on the native build (the no-run-time-translation rule, R-16)");
}

int APS5_VABI sceKernelJitMapSharedMemory(int, int, void**) {
    NotImplemented_nid_no_patch("sceKernelJitMapSharedMemory (YKT49TOLQWs): guest JIT is forbidden on the native build (the no-run-time-translation rule, R-16)");
}

}
