# Architecture overview

This is the current-state overview. [PLAN_NATIVE_MAC.md](PLAN_NATIVE_MAC.md) is the original design plan,
[../gfx/METAL_DESIGN.md](../gfx/METAL_DESIGN.md) and [../runtime/ABI_BRIDGE.md](../runtime/ABI_BRIDGE.md) hold the
detailed designs, and [notes/sons-of-sparta-bringup.md](notes/sons-of-sparta-bringup.md) records how the first title
was brought up.

## Principle

PS5 games are x86-64 ELF/PRX modules with FreeBSD-flavoured ABI and NID-named imports. This project never executes
those bytes. Everything that runs is arm64 code produced ahead of time, or host code in the runtime:

- no interpreter and no CPU emulator;
- no JIT, and no Rosetta (the guest JIT-memory APIs abort with a diagnostic: see
  `runtime/prx/libkernel/DirectMemory/Jit.cpp`);
- no Vulkan or MoltenVK at run time (Vulkan headers are vendored as value types only, and a link check
  `gfx/metal/scripts/check_no_vulkan_loader.py` enforces it).

Anything the lifter, loader or runtime cannot handle is a hard error with a diagnostic, not a silent fallback.

## Pipeline

```
eboot.bin + sce_module/*.prx  --ps5link-->  <module>.sysv.elf + seeds
        --recompc-->  C (sharded for big images)  --clang-->  <module>.dylib (arm64)
shader binaries (GCN/RDNA)  --agcharvest / shaderc-->  SPIR-V --> MSL --> .metallib + variants.json
shtsm-native (launcher) --dlopen--> dylibs, binds imports --> runtime/prx (SCE libs) + gfx/metal
```

### Lifter (`recomp/`)

`recompc` discovers code statically from seeds (entry points, init arrays, `.eh_frame` FDEs, exports, direct call
targets, relocated and `lea`-referenced addresses, jump tables) and emits one C function per guest function over the
`RecompCtx` register state in `shared/guest_state.h`. Guest registers and flags are C locals; memory accesses go to
guest addresses (`load_bias + link address`) with barriers that give x86-64 TSO ordering on arm64 (`RECOMP_TSO`).
SSE, AVX/AVX2/FMA, AES/CLMUL/SHA, MMX and x87 are lowered through `recomp_simd.*` and `recomp_x87.*`. Guest C++
exceptions work through landing-pad registration: `recomp_unwind_land` re-enters a recompiled frame at its catch
block (non-local transfers). If any instruction is unsupported, `recompc` exits non-zero and writes no output.
Details: `recomp/README.md`, `recomp/docs/`.

### Loader (`loader/`)

`src/ps5elf` parses PS5 images (plain ELF, unwrapping of fake-signed SELF files whose segments are plaintext; encrypted input is refused). `ps5link`
normalizes an image, runs `recompc`, and emits glue (segment data, relocations, imports classified host/guest/missing
by (library, NID), exports, TLS) which is compiled with the generated C into a dylib. At run time `src/rt` maps
modules, applies relocations, sets up TLS (variant II, `fs_base` in the guest context), binds imports guest-module
first, then host exports, and runs init/entry. `tools/shtsm_native.mm` is the launcher: the AppKit loop owns the main
thread, the guest runs on a worker. `tools/sos_stubs.cpp` holds launcher-side stubs for Sons of Sparta.

### Host runtime (`runtime/`)

`platform/` is the OS layer (Mach VM for guest memory, threads, sync, audio streams). `prx/` is one directory per SCE
library, ported from AnyPS5: libc, libkernel, libSceVideoOut (Cocoa display host), libScePad (GameController, rumble
through CoreHaptics), libSceAudioOut (CoreAudio), libSceSaveData and others. Exports keep their NIDs. Guest function
pointers are only called through `rt::guest::Call`; calls from guest into native code go through generated thunks that
convert SysV x86-64 argument registers to AAPCS64 (`runtime/ABI_BRIDGE.md`). Guest memory is 16 KiB aligned like on the
console, so Metal can wrap it without copies. A stop-the-world mechanism based on signals supports garbage-collected
guests (`docs/notes/sons-of-sparta-bringup.md`, section 13). Filesystem access is limited to configured mounts
(`app0`, `savedata`, `temp`, `download0` in `runtime.cfg`).

### Metal backend (`gfx/metal/`)

The command processor (`cp/`) decodes AGC/PM4 packets from guest command buffers. The AnyPS5 driver sources compiled
into `anyps5_metal_driver` do draw/dispatch planning; `device/` (`MetalDevice`) replaces AnyPS5's Vulkan device. It
handles texture detiling (compute kernels in `kernels/`), render targets and their write-back, argument buffers,
occlusion queries, label and fence timelines, and presentation to a `CAMetalLayer`. Rect-list draws (full-screen
passes) run on a tessellated path. A draw whose shader variant is not in the manifest is skipped and its SPIR-V is
dumped for harvesting. With `APS5_LIVE_SHADERS=1` (GX-LIVE-SHADERS, off unless set; `scripts/sos-boot.sh` sets it) the
missing variant is also compiled once in the background (`anyps5-shaderc`, then `newLibraryWithSource` with the
offline flags) and drawn from then on, so a scene missing from the harvest no longer stays black for the session.

### Shaders (`gfx/shaderc/`)

`anyps5-shaderc` takes SPIR-V (produced by the AnyPS5 shader recompiler from GCN/RDNA code) through SPIRV-Cross
(pinned commit, with a small patch) to MSL, with a float64 soft-float lowering (Metal has no `double`; see `docs/F64_LOWERING.md`) and a syntax check.
`gfx/scripts/build_metallib.sh` builds `.metallib` files, and `gfx/tools/write_variant_manifest.py` writes
`variants.json`, mapping a variant key (FNV-1a over the SPIR-V words) to a library and function.

## Environment switches

Behaviour that is not part of the default contract is controlled by `APS5_*` environment variables, read with
`getenv` at the point of use (about 340 names exist). Patterns:

- `APS5_NO_<FEATURE>=1` is a kill switch for a feature that is on by default (for example `APS5_NO_BIND_CACHE`,
  `APS5_NO_DRAW_INDIRECT`). `APS5_<FEATURE>=0` does the same for some older switches.
- `APS5_TRACE_*` and `APS5_PROFILE_*` add logging or timing (`APS5_TRACE_FLIP`, `APS5_GPU_PASS_TIMING`,
  `APS5_PROFILE_GPU`, `APS5_TELEMETRY_FILE`).
- Test and harness hooks (`APS5_AUTO_CROSS_MS`, `APS5_AUTO_PAD_FILE`, `APS5_SKIP_MISSING_VARIANTS`) drive scripted
  input and shader harvesting.
- `APS5_SOS_RENDER_SCALE` (launcher, Sons of Sparta) scales the internal render resolution. The default 0.5 turns the
  console's 3840x2160 request into 1920x1080.
- `APS5_FP_EXACT=1` selects exact software floating point for guest SSE code. The default on hosts with FEAT_AFP is
  the native-float mode (`GX-FP-NATIVE`), which runs guest FP on the host FPCR and is faster but not bit-exact in every
  corner. `scripts/sos-boot.sh` sets `APS5_FP_EXACT=1` by default because the native mode broke string routines there.

## Verification

- `difftest/`: a corpus of 8,097 single-instruction test cases (15 categories), run on real x86-64 for golden results,
  then against the recompiled code with a masked comparator (GPRs, flags, MXCSR, YMM, x87, memory). It also holds 15
  TSO litmus tests. `recomp/tests/` runs the lifter against real x86 under Rosetta or QEMU where available and against
  stored golden output otherwise, at -O0/-O2 with TSO on and off, plus fail-loud, jump-table, multithreaded-atomics
  and runtime-fault tests.
- Rosetta is used only as a test oracle for our own synthetic snippets, never to run a game.
- Unit tests for the loader, runtime platform layer, PRX libraries and the Metal core run without any game files.
- Component review notes are in `*/reviews/`; the first review of each area is not a substitute for a second one.

## Known limitations

- Two titles only. Sons of Sparta is the reference; Silent Hill: The Short Message boots but runs at single-digit to low
  double-digit fps. Other titles will hit unimplemented imports and unsupported shader features.
- One test machine (Apple M5, 16 GB, macOS 26). Other chips and OS versions are untested.
- No network: the runtime presents an offline console (local sockets work, there is no connectivity) and the NP/PSN
  services are not functional.
- Recompiled modules are large (Unity's IL2CPP module is several GB of C) and take a long time to compile; the shard
  scheduler used for that is not in this repository.
- Shader variants are found by running the game and harvesting misses, so a new scene skips draws until its variants
  are converted (a fraction of a second with `APS5_LIVE_SHADERS=1`, otherwise until the next harvest).
- Exact versus native float modes differ in rare corner cases (see above).
- Some GPU features have no Metal equivalent (conservative rasterization, some float64 paths); such shaders fail at build
  time with a diagnostic rather than being approximated.
