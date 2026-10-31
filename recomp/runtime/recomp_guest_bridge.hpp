/*
 * recomp_guest_bridge.hpp — native host/guest crossing for generated recompiler code.
 *
 * The runtime/prx libraries intentionally know only the small rt::guest::Bridge contract.  This
 * adapter supplies that contract from the AOT recompiler: one architectural state and one guest
 * stack range per host thread, with calls routed through recomp_guest_call() and the generated
 * RecompEntry table.  It does not interpret a missing entry and it does not manufacture a native
 * function pointer for a guest address.
 */
#ifndef RECOMP_GUEST_BRIDGE_HPP
#define RECOMP_GUEST_BRIDGE_HPP

#include <cstddef>
#include <cstdint>

/* C-facing spelling for launchers whose entry point is C. */
extern "C" void recomp_guest_bridge_install();
extern "C" int recomp_guest_bridge_register_static_tls(const void* init, std::size_t init_size, std::size_t mem_size,
                                                       std::size_t align, unsigned* module_index, std::uint64_t* tp_offset);

namespace recomp::guest_bridge {

/* Install the adapter in runtime/prx's rt::guest bridge registry.  This must run once, before any
 * guest thread calls a ported PRX entry point.  SetBridge retains the bridge function pointers,
 * so no caller-owned object is required. */
void Install();

/* One module's PT_TLS template (FreeBSD/PS5 amd64 TLS variant II). init/init_size is the .tdata image
 * (p_filesz bytes, must stay valid while guest threads are created), mem_size is p_memsz, align p_align. */
struct StaticTlsImage {
    const void* init;
    std::size_t init_size;
    std::size_t mem_size;
    std::size_t align;
};

/* Register a module's static TLS before the first guest thread enters. On success returns 0, stores the
 * module's DTV index (1-based) and its offset below the thread pointer (the block is at fs_base -
 * tp_offset; R_X86_64_TPOFF64 = S + A - tp_offset). Returns -1 with a diagnostic on bad arguments or
 * once the layout is frozen by the first thread_enter. Each guest thread gets its own block: fs:[0] =
 * TCB self-pointer, fs:[8] = DTV, static blocks initialised from .tdata and zero-filled to mem_size. */
int RegisterStaticTls(const StaticTlsImage& image, unsigned* module_index, std::uint64_t* tp_offset);

}  // namespace recomp::guest_bridge

#endif
