# prx — AnyPS5 system libraries ported to native macOS arm64

Origin: AnyPS5 (github.com/boykopovar/AnyPS5, GPL-2.0, see `LICENSE.AnyPS5`), `core/libs/prx` at commit
`5507642361335c6270f2b7528fe565b6a89d7a08` (2026-10-14 15:02 +0200), reference clone in `runtime/anyps5-ref`.
Every file copied from AnyPS5 keeps its AnyPS5 path below `prx/` (e.g. `anyps5-ref/core/libs/prx/libkernel/Time/Time.cpp`
→ `prx/libkernel/Time/Time.cpp`), so `#include "prx/..."` lines are unchanged. Each library is committed twice: first
verbatim (`import(<lib>)`), then ported (`port(<lib>)`), so `git diff` of the second commit is the whole port.

## Port rules (workstream PRX-PORT)
* Build against `runtime/platform` only: no Linux-only or Win32 calls; Windows branches are removed.
* No x86 assumptions: `__rdtsc` → `platform::ReadCycleCounter`, `cpuid` → fixed PS5 (Zen 2) answers, x86 asm
  (setjmp/fibers/contexts) → arm64 or guest-context implementations.
* Exported names, NIDs and signatures are unchanged. `APS5_VABI` is empty (ABI_BRIDGE.md §4): guest x86 callers
  reach these AAPCS64 functions through generated thunks.
* Guest function pointers are never called directly: `rt::guest::Call` (common/include/rt/guest_call.hpp), which
  aborts until the bridge (R-5) registers itself.
* Unimplemented functions abort with their NID (`NotImplemented_nid_no_patch` is `[[noreturn]]` and aborts);
  every one can be listed with `prx/tools/list_unimplemented.py`.
* Guest errno is a separate thread-local (`__error_nid_postfix`), always FreeBSD-numbered.

## Layout
* `common/include/SceTypes.hpp`, `SceShaders.hpp` — AnyPS5 guest type definitions (verbatim; LP64 layouts agree).
* `common/include/rt/guest_call.hpp`, `common/src/support.cpp` — bridge hook, NotImplemented, guest errno.
* `libc/include/` — only the libc support headers the other libraries include (General.hpp etc.); not a libc port.
* `<lib>/...` — one directory per ported library.
* `common/include/rt/mounts.hpp`, `libc/src/GuestPaths.cpp` — the guest filesystem namespace: only mounts exist
  (/app0 read-only at the user's extracted game directory, /temp0, /download0, save-data aliases), configured by
  a `key = value` runtime config the launcher passes (`app0`, `savedata`, `temp`, optional `download0`); nothing
  is hard-coded and a path outside every mount is ENOENT.
* `tests/` — unit tests (minitest), run in the Linux sandbox on the platform layer's Linux implementation.
* `tools/build_and_test.sh [asan|tsan|clang|macos|all]` — incremental ninja build (`tools/gen_ninja.py`), sources in
  `tools/sources.sh` (one variable per ported area; `PRX_TESTS*` are test lists). `macos` cross-compiles with `zig c++ -target aarch64-macos -Werror` and links a Mach-O test
  binary that runs only on the Mac (R-3).
* `libSceVideoOut/src/mac/CocoaDisplayHost.mm` — macOS display host (NSWindow + CAMetalLayer), Objective-C++.
  Mac build: compile with `-fobjc-arc`, link `-framework AppKit -framework QuartzCore`; the launcher runs the
  AppKit loop on the main thread and registers `rt::display::CreateCocoaHost()`. In the sandbox it is only
  syntax-checked: `prx/tools/syntax_check_mm.py` (zig, aarch64-macos, stubs in `src/mac/syntax_stubs`).
