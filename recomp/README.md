# recomp — x86-64 → arm64 AOT static recompiler (recompc)

Part of the native-Mac port (see ../docs/PLAN_NATIVE_MAC.md §A for the `RC-*` work-item ids).
`recompc guest.elf -o out.c` discovers all code (entry, symbols, call targets, jump tables, address-taken code),
lifts it to C over the contract in `runtime/recomp_rt.h`, and refuses (exit 2, no output) if any instruction is
outside coverage. The C is compiled by clang for arm64 (Linux ELF in the sandbox, Mach-O on macOS).

Build (sandbox, aarch64 Linux):
    cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=$PWD/tools/zigcc-musl -DCMAKE_CXX_COMPILER=$PWD/tools/zigcxx-musl \
          -DQEMU_X86_64=$PWD/../tools/qemu-x86_64
    cmake --build build && (cd build && ctest --output-on-failure)
Build (Mac): `cmake -S . -B build -G Ninja` (AppleClang; capstone is fetched; the x86 guest is cross-built with
`X86_CC`, default `tools/zigcc -target x86_64-linux-musl`, so zig must be installed; without qemu the oracle comes
from `tests/golden/*.txt.gz`). The non-PIE guest variant is Linux-only (below 4 GiB).

Tests: `difftest_cases` (program corpus, PIC + non-PIC guest), `difftest_snippets` (966 generated instruction
snippets × 12 register/memory states, defined flags only), each at -O0/-O2 × RECOMP_TSO=1/0;
`failloud_unsupported` (SSE + rep movs must be refused);
`mt_atomics` (LOCK-prefixed RMWs / xchg spinlocks on 4 host threads, no lost updates);
`liftchecks` (`tests/liftchecks/*.S`: expected diagnostics and generated-C shape — jump-table bounds,
stack-escape barriers, refused idioms); `rt_guests` (`tests/rt`: indirect tail-call chains, unknown
indirect targets must abort). Independent review: `../reviews/RC-0.md`.

The runtime supports a package launcher with more than one generated image. A translated eboot still
supplies the legacy `recomp_table`; each translated PRX can register its own sorted table with
`recomp_register_module(table, count, load_bias, name)` before guest threads start. Dispatch searches
the eboot table first, then registered modules, adding each module's load bias to its link-time guest
address. Registration is idempotent for the same table/count/bias, and `recomp_lookup_entry` exposes
the matched name for diagnostics. Registration is intentionally single-writer/pre-launch so lookups
remain lock-free while the title runs; unload uses `recomp_unregister_module` after all guest calls have
stopped. `module_registry_test` covers registration, runtime address lookup, guest calls, and unload.
Use `recompc ... --prefix prx_audio_` when emitting a PRX: function names and the table become
`prx_audio_f_*`, `prx_audio_recomp_table`, and `prx_audio_recomp_table_count`, plus a small
`prx_audio_recomp_register_module(load_bias, name)` wrapper that calls the registry API.
Generated function bodies materialize data and direct code addresses through
`recomp_ctx_load_bias(c)`. The context is populated automatically by
`recomp_guest_call` and indirect cross-module dispatch, while callers that
directly invoke a generated legacy entry retain the process-global
`recomp_load_bias` fallback. A launcher may also call
`recomp_ctx_set_load_bias` before entering a prefixed module when it invokes an
entry directly rather than through the runtime registry.

`recomp::LaunchSession` (`src/Launcher.hpp`) is the staging API for a native
package launcher. It loads an eboot, adds provider PRXs, applies complete-key
import relocations, registers the generated translation table with that image's
load bias, initializes a `RecompCtx` and guest stack, and enters the translated
entry through `recomp_guest_call`. It never executes original x86-64 bytes.
`launch_session_test` proves the path end to end with a small sectioned
ELF/provider pair, including an imported relocation and deterministic guest
return value.

For a real package, build `recomp_launch_inspect` and run
`python3 tools/launch_session_smoke.py --runner build-silent-mac/recomp_launch_inspect
--eboot /path/to/eboot.elf --package-root /path/to/PPSA10112-app
--output ../results/silent_hill_launch_session_smoke.json`. The command records
the provider count, mapped bytes, applied relocations, and unresolved import
count, then stops at the AOT boundary.
