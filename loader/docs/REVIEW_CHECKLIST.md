# Loader review checklist (PX-LOADER and friends)

For the independent reviewer the independent-review rule requires before any loader item is marked DONE. Read the code against
the specs named below, re-run the evidence yourself, and write the findings to `reviews/PX-LOADER.md`.
Fix bugs in their own commits, each with a regression test (rule 6b).

**Do not run game code** (rule 2). Parsing the game's files as data is allowed. So is reading `mac/imports.json` and
running the synthetic fixtures. Loading `eboot.bin` or any `.prx` from the game into a process is not allowed, and
neither is running a recompiled game module.

## 0. Scope and how to reproduce

Repository `loader` (git, branch master). The whole history is in scope (`git log --reverse`): the first
round is `c016aa1..d80001c`, round 2 is `cf77960..HEAD`.

```
cd loader
cmake -S . -B build/rv -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
ninja -C build/rv -j2                 # the sandbox has ~7 GB shared: keep -j2
(cd build/rv && ctest --output-on-failure)
```

Expected result: 6/6 tests pass.

| ctest | Checks | Count |
|---|---|---|
| bridge_abi | Bridge register and stack layout | 17 checks |
| bridge_reject | Signatures the bridge must refuse at compile time | 6 cases + 1 control |
| e2e | Fixtures → `tools/ldr/link_game.py` → `ps5link` → recompc → dylib → `test_loader`, plus the arm64-macOS link check | test_loader: 80 checks |
| ps5elf | `test_ps5elf` | 64 checks |
| ps5elf_vs_py | C++ reader against `mac/ps5elf.py` | 6 files |
| import_report_json | Report on a synthetic dump and on the real dump | — |

Other tools:
- `ninja -C build/rv prx_manifest game_import_coverage` regenerates `prx_manifest.tsv` and `GAME_IMPORT_COVERAGE.md`. It takes about 1 minute (libclang).
- recompc is taken from `LDR_RECOMPC` (default: `build/recomp-build/recompc`) and `LDR_RECOMP_RUNTIME` (default: `build/recomp-src/runtime`). That default is an untracked snapshot of the recomp `simd` branch taken around 16:48 on 2026-10-14. **Re-run e2e against current recomp master** (`-DLDR_RECOMPC=… -DLDR_RECOMP_RUNTIME=…`) and record which commit you used.

## 1. PS5 ELF reader — `src/ps5elf/Ps5Elf.{hpp,cpp}` (item MAC-PS5ELF-DYNLIB)

Specs:
- `mac/ps5elf.py`: the parser that produced `mac/imports.json` from the real files.
- `mac/IMPORT_COVERAGE.md` §Method and the eboot segment list.
- AnyPS5 `core/relinker/relinker/src/parsing/ElfReader.cpp` and `elfpatcher/src/general/SegmentFilter.cpp`.
- FreeBSD `rtld-elf/rtld.c` (digest_dynamic, the hash table).

**Containers**
- [ ] A plaintext fake-signed SELF (magic `4F 15 3D 1D`) is unwrapped exactly as `mac/unself.py` does it:
  - props bit 11 means the entry has blocks;
  - bit 1 (encrypted) and bit 3 (compressed) are refused;
  - the segment index is `(props >> 20) & 0xfff`;
  - the entry size must equal `p_filesz`.
- [ ] Nothing is ever decrypted. The PS5 magic `54 14 F5 EE` is refused (the no-decryption rule).
- [ ] Can a crafted SELF write outside the image? Check the bounds on `phoff`, `phnum`, the entry offset and the size, and the 1 TiB plausibility caps.
- [ ] A PT_LOAD with no carrying entry is an error. Is that right for every real file? `unself.py` reproduced the `.esbak` twins for all 41 prx, so every PT_LOAD should be carried.

**PS5 dynamic layout**
- [ ] A PT_LOAD with `p_flags == 0` is "dynlib data": it is excluded from `loads()`, `loadFor()`, `at()`, `imageLow()` and `imageHigh()`, and the loader never maps it.
  - AnyPS5's SegmentFilter does *not* skip flags-0 loads; it maps them PROT_NONE. Decide whether excluding them can break anything: guest code that reads its own dynamic section, or `sceKernelGetModuleInfo` segment lists. If either needs it, record a tracker item.
- [ ] Table tags are resolved through `fileAt()`, which also searches dynlib segments.
  - The real eboot's dynlib vaddr is not congruent to its offset mod 16 KiB (offset `0x7B40B70`, vaddr `0x7E54970`).
  - PT_DYNAMIC lies inside that segment, at its end.
- [ ] DT_HASH nchain must agree with DT_SCE_SYMTABSZ, and DT_SCE_HASHSZ must agree with the hash header. Does the real eboot satisfy both? It has DT_HASH, 0x6100003d and 0x6100003f. Check on the Mac with `ldr-import-report <elf> --dump-json`. That is parsing only.
- [ ] Library ids share one space: imports are 0..n-1, then the export libraries (libc.prx exports `libc`=3 and `libc_setjmp`=4). Module ids are 0 for the module itself and 1..m for needed modules. The `_1` tag variants are used (0x61000041..49), and IMPORT_LIB_ATTR is 0x61000019 (not 0x6100004b).
- [ ] An all-zero PT_TLS means no TLS (NpCppWebApi has one). PT_SCE_PROCPARAM and PT_SCE_MODULE_PARAM are recorded and must lie inside a mapped load. Nothing reads their contents yet (see §6).
- [ ] Symbols, relocation targets, init/fini arrays and DT_INIT/DT_FINI may never point into the dynlib segment. Test: the "rela-in-dynlib" mutation in `test_ps5elf`.
- [ ] Every malformed input throws with an offset or value; nothing is guessed. Try your own mutations, such as an overlapping dynlib and image, or a duplicate PT_DYNAMIC.

**Fixture fidelity** (`tests/fixtures/mkps5.py --layout ps5`)

Compare it point by point with the real eboot, libc.prx and NpCppWebApi rows in `mac/imports.json`:
- [ ] segment order and types;
- [ ] the headers alone in page 0;
- [ ] the extra headers;
- [ ] the dynamic tag set and the version fields.

Then list what the fixtures still do not mimic. Known gaps:
- [ ] Execute-only text: the game's X segment has no R; the fixture's is RX.
- [ ] The X segment at vaddr 0: lld puts R first.
- [ ] 16 KiB segment alignment: lld uses 4 KiB.
- [ ] Real PROCPARAM contents.
- [ ] `ps5elf_vs_py` compares structure only, not relocation contents.

## 2. Build-time linker — `src/link/{ps5link.cpp,Normalize.cpp,Imports.cpp,Manifest.cpp}`, `tools/ldr/link_game.py`

- [ ] The SysV view handed to recompc (`Normalize.cpp`):
  - sections per mapped PT_LOAD only;
  - `.symtab` holds only executable-segment symbols;
  - RELATIVE records only for link-time-known pointers;
  - TLS symbols are never resolved to addresses;
  - seeds come from init/fini/arrays/.eh_frame_hdr.
- [ ] The glue (`ps5link.cpp`):
  - guest bytes are `.incbin`'d into `__DATA_CONST,__ldrguest` (never `__TEXT`);
  - `kSegs` excludes the dynlib segment;
  - relocations are verbatim;
  - one named abort thunk per MISSING or needs-R4 import;
  - the dylib exports nothing except `ldr_module_descriptor` (e2e checks this with llvm-nm on the macOS link).
- [ ] **Decision to scrutinise: guest binding is by (library, NID), with no NID-only fallback.**
  - Build time: `classifyImport`. Run time: `Loader.cpp findGuestExport`.
  - Reason: the PS5 loader binds an import to the library it names. The game's prx import 15–23 `libSceLibcInternal` NIDs each that `sce_module/libc.prx` exports as library `libc`. With the rule, those go to the HLE `libSceLibcInternal`.
  - Before round 2, both sides fell back to "any guest export with this NID", which would have bound them to the game's libc.
  - Check this against AnyPS5's resolution, e.g. `WindowsEntryStubBuilder.cpp` around the `libc.prx` provider order, and against FreeBSD/PS5 rtld symbol lookup. If AnyPS5 deliberately prefers the game's libc for those NIDs, say why and which is right.
- [ ] HLE fallback (`findHostExport` / `Manifest::resolve`) still accepts a unique NID from another library. Is that safe? NIDs are name hashes, but the same name in two libraries can differ in semantics.
- [ ] `link_game.py`:
  - each module is linked with all other `sce_module/*.prx` as guests, and never with itself (stat inode compare in ps5link);
  - `load_order.txt` is topological;
  - a cycle is a build error. Does the real `sce_module` set have none? From `mac/imports.json`: libSceFaceTracker → libSceFace → libc; everything else → libc only.
  - The runtime (`loadWithDepsLocked`) follows DT_SCE_NEEDED_MODULE, not `load_order.txt`. Check the two agree on the fixture tree and on the real set.
- [ ] The real-dump guest count is 1,167 for the eboot (942 NpCppWebApi + 225 libc), matching an independent computation over `imports.json` (JOURNAL 00:20).

## 3. Runtime — `src/rt/{Runtime,Loader,Tls,PrxBridge}.cpp`, `module_shim.c`, `include/ldr/*.h`

Specs: `runtime/ABI_BRIDGE.md` (§2 address model, §3/§5 SysV rules, §6.1 threads, §7 TLS); FreeBSD amd64 TLS variant II (`rtld-elf/rtld.c` calculate_tls_offset, allocate_tls); AnyPS5 libkernel Module/ModuleInfo.

- [ ] **Address table.** Modules are found by runtime range. Function tables must be strictly sorted. A miss is a fatal diagnostic naming module+offset+function, never a fallback. The import-slot window is never mapped. The return sentinel is a slot.
- [ ] **Placement.**
  - 16 KiB alignment and a guard gap;
  - the arena is reserved fixed-no-replace (R-9 macOS layout);
  - page protections never include execute for guest bytes;
  - RELRO is handled.
- [ ] **Relocations.**
  - RELATIVE / 64 / GLOB_DAT / JUMP_SLOT / DTPMOD64 / DTPOFF64 / TPOFF64 semantics (addends; GLOB_DAT/JUMP_SLOT with a non-zero addend refused);
  - weak unresolved imports become 0;
  - a missing function import gets a named abort thunk slot;
  - a missing data import is an error unless `allow_missing_data` is set.
- [ ] **`__stack_chk_guard`.**
  - It is a loader built-in data export (`f7uOxY9mM1U`, libkernel): 64 bytes (FreeBSD `long[8]`), from `getentropy` once in `ldr_init`, word 0 never 0, never rewritten.
  - Check that no prx library will also register it. `registerExportsLocked` refuses a second (library, NID) with a different target, which would make `ldr_register_host_exports` fail loudly, but prx-port must know: item PX-LOADER notes. AnyPS5 defines it as a raw libc symbol initialised to a constant.
  - Is a random canary acceptable for determinism and replay? The answer belongs in the review.
- [ ] **TLS.**
  - The static offsets equal lld's for the executable;
  - the surplus applies only to late initial-exec modules;
  - dynamic blocks are allocated lazily;
  - the DTV layout is FreeBSD's;
  - TCB word 0 is the self pointer.
  - Two-thread test in `test_loader`. Data race review: `tableLock`/`loadLock` ordering, and `__tls_get_addr` against a concurrent dlopen.
- [ ] **Init/fini order.** AnyPS5 order is DT_INIT, then INIT_ARRAY, where FreeBSD order would be the reverse. Confirm that against AnyPS5 `Module.cpp`. Also check: preinit only for the executable, fini in reverse, and that DT_FINI and the fini array run once.
- [ ] **Bridge (`include/ldr/bridge.hpp`).** Check every SysV rule exercised by `test_bridge_abi` against `runtime/tests/abi/check_sysv_ps5.py`:
  - argument order across classes on the stack;
  - truncation and widening;
  - red zone;
  - 16-byte entry alignment;
  - the result in xmm0 with the upper bytes zero.
  - The reject list must cover everything `prx_manifest.py` marks needs-R4: the type rules in `classify_type` must equal `supportedArg`/`supportedRet`.
- [ ] **Entry.** `ldr_run_entry` builds EntryParams {argc, pad, argv[]} and passes the exit handler in rsi.

## 4. Tools

- [ ] **`tools/ldr/prx_manifest.py`.**
  - It scans exactly the sources `runtime/prx/tools/sources.sh` builds (PRX_* except PRX_TESTS*).
  - Export rules: `*_nid_postfix`, APS5_VABI functions, and `APS5_EXPORT("nid", fn)`.
  - Compare its NID set with `mac/coverage.py`'s "our port" set for the same runtime commit. Every difference needs a reason.
  - Errors confined to system headers are tolerated (ParamJsonParser.cpp under libclang-19 + libstdc++-14). Confirm the file's own declarations still parse.
  - status=abort means a body that is only a NotImplemented call. Verify the 6 aborts (sceKernelJit*, shm_*, GuestWriteWatchRegister).
- [ ] **`ldr-import-report --imports-json`.**
  - It reuses `classifyImport` exactly (no second rule set).
  - A module never binds to itself.
  - The md/tsv output is consistent with the text output.
  - The JSON reader (`src/report/Json.hpp`) is strict: surrogates, control characters, trailing data, numbers.
- [ ] **`ldr-import-report --dump-json`** emits the keys `check_ps5elf_py.py` compares, and nothing it invents.

## 5. Placeholders and open items to verify are tracked (rule 3)

- [ ] **Missing imports.** They become named abort thunks by design (reported in every build report, never silent). The current real totals are in `docs/GAME_IMPORT_COVERAGE.md`: MISSING 969 imports across 42 modules, eboot 718. They are the prx-port backlog, not loader placeholders.
- [ ] **R-4 thunk generator.** Exports that need it are bound to abort thunks: the eboot's `fcntl` (libScePosix, varargs) and one prx's `_open` (libkernel, varargs); 2 in total.
- [ ] **PROCPARAM.** `sceKernelGetProcParam` (P-25 contract) is not implemented by the loader yet. It is recorded, not served.
- [ ] **DESIGN.md.** `Runtime.cpp` line 2 cites `loader/DESIGN.md`, which does not exist. Either write it or fix the reference.
- [ ] **Mac runs.** Nothing here has run on the Mac. The macOS dylibs are link-checked only (e2e `macos` mode, zig cc aarch64-macos). R-3 must run `test_loader` natively on the Mac. That is a synthetic fixture, not game code, so it is allowed.

## 6. Verdict format

For each section, give PASS, PASS WITH NOTES or CHANGES REQUIRED. For each finding, give file:line, the spec it
contradicts, a minimal reproducer (fixture or mutation), and the fix commit. Update the tracker rows for PX-LOADER, PX-LOADER-PS5DYN, PX-LOADER-GUESTMOD, PX-LOADER-STACKGUARD, PX-IMPORT-REPORT and MAC-PS5ELF-DYNLIB with the verdict.
