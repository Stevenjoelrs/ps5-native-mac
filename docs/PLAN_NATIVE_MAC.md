# PLAN_NATIVE_MAC — design plan: PS5 titles, fully native on Apple Silicon

Status note: this is the original design plan, written for Silent Hill: The Short Message (PPSA10112) before any title
had run. The architecture is unchanged, but the plan is not a status report: see the README for what runs today, and
`docs/ARCHITECTURE.md` for the current overview. Work-item IDs below (`RC-…`, `PX-…`, `GX-…`, `SH-…`) are the tags
used in code comments. Ground rules: no translation at run time (no interpreter, no JIT), fail loudly instead of
guessing, no stub reported as complete, every component gets a review. AnyPS5 internals: `ARCH_NOTES.md`.

Companion design docs: `runtime/ABI_BRIDGE.md`, `runtime/PRX_AUDIT.md`, `gfx/GFX_ARCH.md`, `gfx/METAL_DESIGN.md`,
`difftest/abi/RUNNER_ABI.md`, `difftest/litmus/README.md`.

## 0. Target and shape

```
PPSA10112 eboot.bin + sce_module/*.prx           (x86-64, FreeBSD ABI, NID imports)
        │  recompc (AOT, build machine)                                        workstream A
        ▼
libgame.dylib — arm64 Mach-O: one native function per guest function, guest data segments,
                GuestAddressTable, PC maps, bridge thunks
        │ links against
        ▼
libSce*.dylib — AnyPS5 prx libraries rebuilt for macOS arm64 (AAPCS64)        workstream B
libSceAgcDriver.dylib → Metal backend + offline MSL/metallib shader cache       workstreams C, D
        ▼
ShortMessage.app (signed, arm64 only, no JIT entitlements)                      workstream E
```
Verification gates every step (workstream F). Nothing in the shipped app can execute x86 bytes: the guest image's
code pages are mapped as non-executable data (kept only because guest code reads its own bytes: jump tables in
.text, checksums).

## A. x86-64 → arm64 AOT static recompiler (`recomp/`, tool `recompc`)

### A.1 Front end: lift to C, compile with clang/LLVM (decided; the prototype proves it)
Options weighed:
* **remill-style** (instruction semantics as LLVM bitcode over a state struct): complete ISA coverage, but every
  register is a load/store on the struct; slow compile and slow code without heavy custom passes; big dependency.
* **rellume-style** custom lifter to LLVM IR (SSA registers, lazy flags, CFG-level lifting): best code, but
  hand-written IR builders are slower to iterate and debug than text.
* **Direct arm64 emission**: fastest compile, but we would re-implement register allocation, scheduling, constant
  folding, flag elimination and NEON selection that LLVM already does well. Rejected.
* **Chosen: structured C emission (the N64Recomp/XenonRecomp approach), compiled by clang.** Guest registers are
  function locals (SSA after mem2reg); flags are locals that LLVM dead-store-eliminates; one `goto` label per
  basic block; `musttail` for guest tail calls (verified: emits `b f_xxx`); `arm_neon.h` for SSE/AVX. LLVM gives
  register allocation, instruction selection, Mach-O output and debug info; the C is readable when a diff test
  fails. **Switch point**: if whole-eboot C breaks the compile budget (KILL-A2), the emitter moves to LLVM IR
  through the C++ API using the same per-instruction semantic templates (RC-IR-LLVM).

### A.2 Input handling
* RC-ELF-PS5: reuse AnyPS5 relinker parsing (`ElfReader`, `DT_OS_*` tags, `PT_SCE_DYNLIBDATA`, NID tables) as a
  library inside recompc. The main eboot and every `sce_module/*.prx` are recompiled; each becomes a dylib (or one
  combined dylib with per-module tables).
* RC-SELF: input is the user's decrypted ELF only (the no-decryption rule); recompc refuses SELF/encrypted input.

### A.3 Code discovery (find all code; nothing is discovered at run time)
Seeds, in priority order:
1. Entry, `DT_INIT/FINI`, `DT_INIT_ARRAY/FINI_ARRAY`, module start/stop.
2. `.eh_frame` FDEs (PC begin/range). UE titles are C++ with full unwind info, so this yields nearly every function
   boundary even in a stripped eboot (reuse AnyPS5 `EhFrameReader`) — RC-DISC-EH.
3. Symbols (exports, NID export tables).
4. Direct call targets, recursively (done).
5. Address-taken code: `R_X86_64_RELATIVE/64` relocation targets in executable ranges (vtables, function-pointer
   tables, `.init_array`), `lea reg,[rip+X]` into code, 32/64-bit immediates into code (done).
6. C++ vtable scan: runs of relocated code pointers in `.data.rel.ro` next to RTTI pointers — RC-DISC-VTBL.
7. Jump tables: PIC `lea base; movsxd idx,[base+idx*4]; add; jmp reg` and absolute `jmp [tbl+idx*8]`, bound from a
   `cmp idx,N; ja/jae` guard (done for linear predecessors). RC-DISC-JT2: dominator-based guard search,
   `movzx`-indexed byte tables, two-level tables, tables that sit in `.text`.
8. Tail calls: `jmp`/`jcc` to a known entry, fall-through into another entry (done).

Rules: overlapping instructions, or a jump into the middle of one, are build errors (done). An indirect `jmp` that
is not a recovered table becomes a tail dispatch through the GuestAddressTable (the target must be a function entry,
otherwise a fatal run-time error with guest PC and target). A table without a proven bound is a warning that must be
reviewed and whitelisted per site (`recomp/allow/*.txt`); a table is never silently truncated.
RC-DISC-COV coverage report: bytes of `.text` reached vs. total, every gap classified (`int3`/`nop` padding,
data-in-text, unreached). A gap that decodes as plausible code and is referenced from data is a build error.

### A.4 Control flow and calls
* One C function per guest entry: `void f(RecompCtx*)`.
* Guest `call`: push the guest return address on the **real guest stack**, spill, native call, reload. Guest `ret`:
  pop, compare with the expected return site; on mismatch dispatch through the GuestAddressTable (ABI_BRIDGE §1),
  and a miss is fatal (RC-CF-RETCHK; the prototype pops without the check yet).
* Indirect calls: binary search over the build-time table (done), later a perfect-hash table emitted at build time
  (RC-CF-PHT). Targets that are *library* addresses (a native function pointer the guest got from a library)
  resolve through the bridge registry (RC-CF-NATIVEPTR).
* RC-OPT-SPILL: spill/reload only registers live across the call per SysV (callee-saved are preserved by recompiled
  callees; after return only rax/rdx/xmm0-1 are live from the callee); keep full-spill mode for hand-written asm
  detected by ABI-violation analysis.
* `setjmp/longjmp`, C++ throw, `sceKernel*Context`: native libc/libkernel over the guest context plus host
  `__builtin_setjmp` on the host stack (RC-CF-SJLJ).

### A.5 Flags
Eager computation into locals, removed by LLVM DCE where dead; spilled to the context across calls (correct even for
hand-written asm). PF via popcount, AF computed for arithmetic (AF is not covered by the current differential tests:
RC-FLAGS-AF adds `lahf`/`pushfq`). RC-FLAGS-LIVE adds an explicit backward liveness pass to shrink the C (for
compile budget, not correctness).

### A.6 SIMD: SSE/AVX/AVX2 → NEON (RC-SIMD-*)
PS5 CPU (Zen 2): SSE–SSE4.2, AVX, AVX2, FMA3, F16C, BMI1/2, LZCNT, POPCNT, SSE4a, SHA, AES-NI, CLMUL.
* Register model: `ymm0–15` as two 128-bit halves in locals; xmm ops touch the low half; VEX-128 ops zero the
  upper half, legacy SSE ops preserve it (must match exactly).
* One C template per instruction using `arm_neon.h`; 256-bit = two NEON ops. Shuffles (`pshufb`, `vpermd`,
  `vperm2i128`, `shufps`, `palignr`) → `vqtbl1q/2q`; `pmovmskb/movmskps` → shift-narrow; `ptest` → `vmaxvq`;
  `pcmpestri/istri` out-of-line helpers.
* Floating point: MXCSR RC/FZ/DAZ → FPCR (FZ maps; DAZ-only needs explicit input flush); `ldmxcsr/vldmxcsr` update
  FPCR and a tracked mode. `minps/maxps` are not IEEE min/max: emit compare+select, never `fmin/fmax`.
  `cvtt*2si` overflow must give "integer indefinite" (0x80000000…), arm64 saturates: emit explicit checks.
  `rcpps/rsqrtps`: x86 ~12-bit vs `frecpe` ~8-bit → one Newton step; diff tests compare these with tolerance.
* AES/CLMUL/SHA → ARMv8 crypto (AES, PMULL, SHA1/2). FMA3 → `vfmaq`. F16C → `vcvt_f32_f16`.
* SSE4a (`extrq/insertq`) implemented directly (AnyPS5 only lowered it for Intel hosts).

### A.7 x87
UE5 and the PS5 SDK use SSE for float; x87 appears only in libc `long double` paths. RC-X87-AUDIT counts x87
instructions in PPSA10112 first. If only libc uses them, those functions are already HLE'd natively by
libSceLibcInternal and x87 elsewhere is a build error; otherwise implement x87 as an 80-bit soft-float stack in the
context (SoftFloat-3e extF80) with stack-top resolved per basic block.

### A.8 Memory ordering (TSO mode is reserved for Rosetta)
* Per guest memory access (done): loads followed by `dmb ishld`, stores preceded by `dmb ishst`. This restores
  x86's load→load, load→store and store→store order; store→load reordering is allowed by TSO as well.
  LOCK-prefixed ops, `xchg mem`, `cmpxchg*`, `mfence` → seq-cst atomics / `dmb ish` (done for xadd/cmpxchg/xchg).
* Stack fast path (done): `rsp`-based accesses, and `rbp`-based in frame-pointer functions, are plain.
* RC-MEM-ESC: escape analysis — slots reached only through non-escaping stack addresses, and loads from read-only
  data (`.rodata`, `.text`), need no barrier.
* RC-MEM-LDAPR: on M-series use `ldapr`/`stlr` (FEAT_LRCPC) for aligned 4/8-byte accesses if a Mac microbenchmark
  (a unit test, not the game) shows they beat `ldr+dmb`. Unaligned accesses keep `dmb` (verify LSE2 single-copy
  atomicity on M5 before relying on unaligned LDAPR).
* RC-MEM-LITMUS: `difftest/litmus` (15 TSO litmus tests with exhaustively computed allowed sets) recompiled by
  recompc: zero forbidden outcomes over ≥10M iterations each, on sandbox arm64 now and on the Mac later.

### A.9 TLS / FS / GS
`fs:[x]` → `ctx->fs_base + x`, `gs:` likewise (done). libkernel sets `fs_base` to the guest TCB per thread (variant
II: `[fs:0]` = TCB address, static TLS below). `R_X86_64_TPOFF64/DTPMOD64/DTPOFF64` are resolved by the native
module loader; `__tls_get_addr` is native and reads the guest context; `rdfsbase/wrfsbase` → the context field.
Context layout must converge with `runtime/bridge/include/rt/guest_context.h` (open item RC-CTX-UNIFY / runtime R-7).

### A.10 ABI bridge to native prx libraries (SysV x86 registers ↔ AAPCS64)
Per `runtime/ABI_BRIDGE.md`. Recompiler side:
* Import calls (PLT/GOT slots bound to NIDs) become direct calls to generated **guest→native thunks**:
  `rdi,rsi,rdx,rcx,r8,r9` → `x0–x5`, `xmm0–7` → `v0–v7`, stack args from `[guest rsp+8…]`, structs by value per SysV
  classification, returns in `rax/rdx/xmm0/xmm1`. Variadic functions get thunks that build the arguments from the
  guest register save area. Signatures come from the prx headers via a libclang tool (RC-BRIDGE-GEN); a NID without
  a signature is a build error.
* **native→guest thunks** for every guest function pointer a library may call (thread entries, callbacks):
  `rt_call_guest(fn, args…)` finds the native body, builds a guest frame on the calling thread's guest stack, runs
  it and returns `rax` (prototype has the integer-argument form, `recomp_guest_call`).

### A.11 C++ exceptions and unwinding
Guest exceptions run on AnyPS5's guest EH runtime (libc prx), which walks guest frames with the guest `.eh_frame`.
* Recompiled call sites spill guest registers before calls and keep guest return addresses on the guest stack, so a
  CFI walk over guest state finds guest frames exactly as on PS5.
* RC-EH-RESUME: recompc registers every landing pad (guest PC → native resume block). `_Unwind_RaiseException`
  (native) picks the target guest frame, then `__builtin_longjmp`s to the host frame of the recompiled function that
  owns it and restores the guest context. Host frames skipped are recompiled functions only (no host destructors);
  native library frames in between (callbacks) are handled by a host-side catch in each native→guest thunk.
* RC-DBG-LINES: DWARF line info mapping native PCs to guest PCs for debugging/profiling.

### A.12 Output: arm64 Mach-O dylib
* recompc emits C shards (sized for parallel builds), the GuestAddressTable, the guest data image, relocations,
  the import-thunk table and PC maps (RC-OUT-SHARD, RC-OUT-PCMAP).
* Link with `clang -target arm64-apple-macos26 -dynamiclib`; the launcher maps the guest image at a base ≥ 4 GiB,
  applies relocations, sets `recomp_load_bias`. Verified in sandbox: generated C → arm64 Mach-O object and dylib.
* Size control (KILL-A2): the prototype emits 125–210 bytes of C per guest instruction. RC-OPT-SIZE: liveness-based
  spills, flag liveness, compressed operand macros, sharding, build on the Mac's performance cores.

### A.13 Recompiler work order (each step merges only after diff tests and independent review)
1. Done (awaiting review): skeleton — ELF, capstone, discovery, integer lifter, jump tables, tail calls, TSO
   barriers, load bias, fail-loud, differential suites.
2. RC-CF-RETCHK, RC-DISC-EH, RC-ELF-PS5, RC-DISC-COV, RC-CTX-UNIFY, plug into difftest runner (VF-DT-RUNNER).
3. Full GPR ISA: string ops (`rep movs/stos/cmps/scas`, DF), `shld/shrd`, `adcx/adox`, BMI1/2 (`andn`, `bextr`,
   `blsi`, `blsr`, `pdep`, `pext`, `rorx`, `sarx/shlx/shrx`, `mulx`), `movbe`, `cmpxchg8b/16b`, 8/16-bit div,
   bit-string `bt mem,reg`, register-destination `xadd/cmpxchg`, `rdtsc/rdtscp` (→ `cntvct_el0` scaled to the PS5 TSC
   rate), `cpuid` (constant PS5 Zen 2 leaves), `xgetbv`, segment forms other than FS/GS refused.
4. SSE/SSE2 → SSE4.2 → AVX/AVX2/FMA/F16C → AES/CLMUL/SHA/SSE4a, MXCSR model.
5. x87 audit, then implementation if needed.
6. Bridge thunks (with runtime), EH resume, TLS hookup, PC maps.
7. AnyPS5 test ELFs (compile + diff only), then the full PPSA10112 eboot + modules: **zero unliftable instructions,
   zero unexplained gaps, zero unbounded tables** (gate G3).

## B. AnyPS5 prx libraries on macOS arm64 (`runtime/`)
Audit: `runtime/PRX_AUDIT.md` (126 dirs, ~154k LOC, 3,748 exports). Work items:
* PX-PLAT: platform layer (memory, threads, sync, time, files) — first cut.
* PX-VM: DirectMemory on Mach VM: `mach_vm_allocate/mach_vm_map` with `VM_FLAGS_FIXED` at guest VAs,
  `mach_make_memory_entry_64` for the physical backing (aliasing = direct memory mapped twice), 16 KiB pages (same
  as PS5), `mach_vm_protect`, write watch via `EXC_BAD_ACCESS`/SIGBUS (GuestWriteWatch already has a Mach path).
  All guest allocations 16 KiB-aligned so Metal can wrap them without copies.
* PX-THREAD: pthread guest threads: guest stack (guest mapping) + host stack, TCB/`fs_base` setup, priorities →
  QoS classes, affinity ignored with a log line, FreeBSD cancellation semantics kept.
* PX-SYNC: SyncOnAddress via `os_sync_wait_on_address` (macOS 14.4+), EventFlag/Equeue on pthread cond + kqueue.
* PX-FILE: `/app0`, `/savedata0`, `/temp0` → bundle Resources / `~/Library/Application Support/...`; case handling;
  PlayGo chunks reported installed.
* PX-AUDIO: AudioOut/Audio3d/Ngs2/Ajm → CoreAudio AudioUnit (HAL output), lock-free ring per port, 48 kHz,
  7.1 → device downmix; AJM codecs (ATRAC9 via AnyPS5's decoder, Opus/MP3 natively).
* PX-PAD: libScePad → GameController.framework (DualSense triggers/haptics via `GCDualSenseGamepad`), keyboard
  fallback.
* PX-VIDEOOUT: `CAMetalLayer` in an `NSWindow`, flip queue, vblank via `CADisplayLink`.
* PX-AVPLAYER/VDEC: AvPlayer/Videodec2 → VideoToolbox (H.264/HEVC) for FMV.
* PX-SAVE, PX-USER, PX-NP: save data on disk, one local user, NP services consistently "signed out".
* PX-EXC: libkernel signals/exceptions over the guest context (`UserContext` from RecompCtx).
* PX-BRIDGE: bridge registry + thunks (with A.10), `rt_call_guest`.
* PX-LOADER: macOS module loader: map recompiled dylibs + guest data, relocations, TLS, init arrays (replaces the
  relinker's Rosetta Mach-O path).
* PX-LIBC: libSceLibcInternal/libc prx audit for x86 assumptions (`va_list` layout, 80-bit `long double`,
  `jmp_buf`, `ucontext`).
Per library: `-Wall -Werror` for `arm64-apple-macos26`; unit tests under ASan/UBSan/TSan on the Linux arm64 sandbox;
Mach-O test binaries built (run on a Mac).

## C. Metal backend (`gfx/`, replaces `libSceAgcDriver/Graphics` Vulkan code)
Design: `gfx/METAL_DESIGN.md`. Work items:
* GX-DEVICE: device, queues, command buffers, `MTLResidencySet` for guest memory, shared-event timeline for PM4
  fences/labels.
* GX-MEM: zero copy: `newBufferWithBytesNoCopy` over 16 KiB-aligned guest allocations; textures over guest memory
  via linear buffer textures where the layout allows, otherwise detile/retile compute kernels (port
  `TextureDetiler`/`TextureTiling` equations to MSL compute).
* GX-PIPE: render/compute pipeline cache keyed like AnyPS5's GPL libraries; `MTLBinaryArchive` prebuilt offline.
* GX-RP: render-pass formation from PM4 state (load/store actions, MSAA resolve, depth/stencil).
* GX-SYNC: hazards (untracked heaps + fences for guest-wrapped memory), CPU readbacks (Unreal's eye-adaptation
  readback that blacked out the title menu in the Kyty work must work by design).
* GX-FIXED: rect lists, viewport/Y flip, depth bounds (shader discard), primitive restart, provoking vertex, custom
  border colors (shader path), conservative-raster gaps.
* GX-PRESENT: CAMetalLayer, 30/60 frame pacing, optional MetalFX upscaling.
* GX-BUDGET: accounting that proves the 16 GB fit (gate G4).

## D. Shader recompiler → MSL (`gfx/shaderc`)
* SH-S1: AnyPS5 RDNA → IR → SPIR-V (unchanged) → SPIRV-Cross MSL (MSL 3.2, argument buffers tier 2) →
  `xcrun metal` → `.metallib`, offline, from the game's shader binaries found by static scanning (no game run).
  Features MSL cannot express (some f64, geometry shaders, runtime descriptor arrays without tier 2, shader clock)
  fail per shader with a diagnostic.
* SH-WAVE: RDNA wave64 vs Apple 32-wide SIMD groups: explicit lowering of ballot/mbcnt/DPP/permlane for 64-wide waves
  (the bug class Kyty hit with LDS + wave64-on-subgroup-32), with unit kernels.
* SH-S2: direct IR → MSL emitter once stage 1 passes every PPSA10112 shader; optionally IR → AIR later.
* SH-CACHE: variant key = AnyPS5 CacheKey + Metal pipeline state; cache shipped in the app bundle.
* SH-VALID: every MSL compiles with `xcrun metal -Werror`; spirv-val on the SPIR-V; per-op numeric unit kernels vs a
  CPU reference.

## E. Build and packaging
* BP-FORK: the platform/library work builds on AnyPS5 (GPL-2.0); the `recomp/`, `runtime/`, `gfx/` and `difftest/` trees live together in this repository.
* BP-CMAKE: one superbuild: host tools (recompc, shaderc), libraries for `arm64-apple-macos26` only. The Linux arm64
  sandbox builds everything except Apple-framework code, which it compiles with `zig cc -target aarch64-macos` for
  syntax/link checks. Sandbox note: pass `-mcpu=generic` (zig's native CPU emits SVE, which this host lacks).
* BP-GAME: a pipeline from the user's own extracted game folder to a runnable build (see `scripts/` and `docs/notes/sons-of-sparta-bringup.md`).
* BP-SIGN: ad-hoc codesign, hardened runtime without `allow-jit`/`allow-unsigned-executable-memory` — the OS itself
  then guarantees no run-time code generation.
* BP-REPRO: deterministic outputs and a build manifest with input hashes.

## F. Verification ladder
1. Synthetic x86 (now, passing): recomp program corpus (10,556 checks, PIC + non-PIC guest) and 966 instruction
   snippets × 12 states (registers, memory, defined flags) vs qemu-x86_64 -cpu max, each at -O0/-O2 × TSO on/off.
   Next: recompc as a backend of the `difftest/` runner ABI (7,985 tests, 15 categories incl. SIMD, x87, atomics,
   faults) — VF-DT-RUNNER.
2. Litmus: zero forbidden outcomes for recompiled litmus binaries — VF-LITMUS.
3. AnyPS5 guest test fixtures recompiled and diffed (Linux arm64 vs x86 under qemu) — VF-ANYPS5.
4. Homebrew/simple title through the whole Mac pipeline; compile/validate in sandbox, first run — VF-HB.
5. Animal Well: full recompile + shader compile with zero errors; run — VF-AW (not pursued so far).
6. PPSA10112: eboot + modules with zero errors/gaps, all shaders compiled with zero refusals, memory-budget proof,
   then first run — VF-SHTSM.
Review: items are meant to be reviewed by someone other than the author against the spec (Intel SDM / AMD APM,
SysV and AAPCS64, AnyPS5 behaviour, Metal spec); review notes that exist are under `*/reviews/`.

## G. Risks and kill criteria
| ID | Risk | Mitigation | Kill / re-plan criterion |
|---|---|---|---|
| R1 | Incomplete code discovery | eh_frame + relocs + vtables + tables; coverage report | KILL-A1: unboundable indirect-jump sites that are not function-pointer calls exceed 0.1% of PPSA10112 sites → re-plan discovery (symbolic execution of table code) |
| R2 | Generated C too big/slow to compile | liveness spills, sharding, LLVM IR switch | KILL-A2: full-eboot C > 2 GB, or any shard needs > 8 GB RAM at -O2 → switch to LLVM IR emitter |
| R3 | TSO barrier cost | stack fast path, escape analysis, LDAPR/STLR | barrier mode > 2× slower than TSO=0 on engine-like microbenchmarks → prioritise RC-MEM-ESC; never ship TSO=0 |
| R4 | SIMD semantic drift (NaN, rounding, indefinite) | per-instruction diff tests with edge values | any SIMD diff failure blocks merge |
| R5 | Run-time code generation in the game/middleware | static scan for `mprotect(PROT_EXEC)`, JIT shared-memory imports | KILL-A3: if the title generates code at run time, stop and re-plan (no JIT) |
| R6 | C++ EH across recompiled frames | throw/catch diff tests through callbacks | any EH failure blocks VF-ANYPS5 |
| R7 | Metal feature gaps | refuse-list + per-feature emulation | KILL-D1: a needed shader feature with no emulation → design review |
| R8 | 16 GB memory | zero copy, budget accounting, pool sizing | KILL-C1: budget proof > 12 GB resident → re-plan (ASTC/BC on load, pool caps) |
| R9 | PS5-specific GPU/timing behaviour (e.g. exposure readback) | port known Kyty fixes as Metal design rules | tracked per bug |
| R10 | AnyPS5 upstream churn | pin `7181fe9`, rebase deliberately | — |
