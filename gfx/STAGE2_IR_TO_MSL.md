# STAGE2_IR_TO_MSL — direct AnyPS5 IR → MSL emitter (design, draft 1)

Status: design started 2026-10-14 by the gfx agent; not reviewed (the independent-review rule). tracker: SH-S2,
GFX-ATOMIC64. Nothing here is implemented yet.

## 1. Why a second path

Stage 1 (gfx/shaderc) is RDNA → AnyPS5 IR → SPIR-V → SPIRV-Cross → MSL 3.1. It works for most
modules (the 17 hand-written SPIR-V tests pass, refusal cases included; gfx/CORPUS_RESULTS.md has
the syntax-check corpus),
but SPIR-V and SPIRV-Cross put hard limits on what reaches Metal:

| Limitation | Evidence | Effect today |
|---|---|---|
| **No 64-bit atomics at all.** `CompilerMSL::emit_atomic_func_op` throws "MSL currently does not support 64-bit atomics." for any atomic whose pointee is 64 bits wide. | SPIRV-Cross 300681bb `spirv_msl.cpp` line 11656 | shaderc refuses every 64-bit atomic at build time (gaps `int64-atomic-*`, `int64-atomic-minmax-stage2`, `int64-atomic-minmax-result`; tests `atomic_u64_*.spvasm`). Any game shader using one cannot be built. |
| Argument-buffer layout is decided by SPIRV-Cross and recovered by parsing its MSL (`ParseArgumentStruct`), with a fix-up for the buffer-size table's id. | gfx/shaderc/src/ShaderPipeline.cpp | Fragile coupling to SPIRV-Cross text; the layout is only checked, not designed. |
| Readonly information is dropped: NonWritable storage buffers become `device`, not `const device` (descriptor-aliasing policy). | `get_type_address_space`, spirv_msl.cpp ~14805 | Lost aliasing/optimisation information; no compile-time check of writes. |
| BDA goes through `PhysicalStorageBuffer` pointer emulation, then back to MSL pointers. | AnyPS5 `SpirvBdaRead/SpirvBdaFault` | Extra code and casts for what MSL expresses directly (`device T*` from a `ulong`). |
| Wave64-on-32 (two guest lanes per invocation) is encoded in SPIR-V and decoded again. | GFX_ARCH.md §2.4 | Harder to emit good `simd_*` code; cross-lane ops outside the host subgroup are compile errors. |
| Features Metal has and SPIR-V→MSL does not map well: `raster_order_group` for pixel interlock, MSL 3.1 texture atomics on all supported texture kinds, quad shuffles for compute derivatives. | METAL_DESIGN.md §7.2 | Workarounds or refusals in stage 1. |

Stage 2 removes SPIR-V from the Metal path: the IR that AnyPS5's front and middle end already
produce (decode → structurize → translate → optimise, GFX_ARCH.md §2.2) is printed directly as MSL.
Stage 1 stays as the reference implementation and the differential oracle (§7).

## 2. Target hardware: the M5 is Apple10, and what that buys for 64-bit atomics

- **GPU family.** Apple's Metal Feature Set Tables (revision of May 21, 2026, page 2) list
  "M5-series — Metal 3 & 4 — Apple10" (A19-series is also Apple10; M3/M4 are Apple9).
  Source: https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf. Apple10 is a superset of
  Apple9, so `supportsFamily(.apple9)` is true on the M5 (to confirm on the Mac in GFX-MAC-XCRUN).
- **Feature table, 64-bit atomics.** Row "64-bit atomics" is marked from Apple9, with footnote 7:
  "GPU devices in the Apple8 family support 64-bit atomic minimum and maximum using ulong, on both
  buffers and textures, only on macOS. The full set of 64-bit atomic operations is supported on all
  platforms starting with Apple9." (same PDF, page 6).
- **Language spec, what can actually be written.** The Metal Shading Language Specification 4.1
  (dated 2026-06-04), §6.16.4.6 "Atomic Modify Functions (64 Bits)": Metal 2.4 and later declare only
  `void atomic_max_explicit(device|volatile device atomic_ulong*, ulong, memory_order)` and
  `atomic_min_explicit`, "the only supported value for order is memory_order_relaxed", "the
  function returns void". MSL 3.1 adds texture `atomic_min`/`atomic_max` for `ulong` colour types
  (void-returning) on 1D/1D-array/2D/2D-array/3D/buffer textures. Source:
  https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf.
- **Measured compiler behaviour.** A public report measured on an M4 Max (Apple9), macOS 26.6.2:
  only 64-bit atomic min and max compile; 64-bit add, compare-exchange, load and store do not, "whatever
  language version is asked for" (Feedback FB24858110, 2026-09-20). Source:
  https://medium.com/data-arkaive/apples-gpu-has-no-64-bit-floats-i-made-it-sort-50-million-doubles-anyway-2e6ca000e7c9
  (one machine, one author; METAL_DESIGN.md cites the same project's APPLE_REPORTS.md).

**Design consequence.** The emitter assumes exactly what the spec declares: unsigned 64-bit atomic
min/max on `device atomic_ulong` and on `ulong` textures, void-returning, relaxed. Everything else is
emulated (§4). The "full set on Apple9+" in the feature table is treated as unconfirmed until a probe
kernel (§8, M0) compiles on the M5; if the M5 compiler accepts more, the emulations are swapped for
native calls behind one switch, and nothing else changes.

Side note from the same feature table (page 5): Apple10 adds depth-bounds testing and atomics on
cube/cube-array textures. Depth bounds was listed as a Metal gap in METAL_DESIGN.md; it should be
re-checked for the M5 (GX-FIXED).

## 3. Where the emitter sits

```
RdnaDecoder → ControlFlow (GraphBuilder, Structurizer) → Translation → IR → Optimization
                                                                          │
                     ┌────────────────────────────────────────────────────┴───────────────┐
                     ▼ stage 1 (exists)                                                   ▼ stage 2 (new)
               SpirvBackend (18.1 k lines) → shaderc (SPIRV-Cross)              MslBackend → .metal + reflection JSON
```

- New directory `core/shader/recompiler/MslBackend/` in the AnyPS5 fork (branch
  `mac-native-arm64`), same inputs as `SpirvBackend`: the optimised `IrProgram`, its metadata
  (resources, bindings from `DescriptorBindingBuilder`, stage info) and the Structurizer's structured
  form (SpirvFlowEmitter already walks it as selection/loop constructs; MSL takes the same shape as
  `if`/`while`/`break`/`continue`).
- Output contract identical to shaderc's: one `.metal` per variant + the reflection JSON with the
  same schema and `abi_version`, the same `MslAbi.hpp` (argument buffer N at `[[buffer(N)]]`, 8-byte
  tier-2 elements, dense `[[id]]`s, push constants at 4, buffer sizes at 5, ...). The runtime cannot
  tell which stage produced a variant, so the two can be mixed per shader during bring-up.
- The emitter writes the argument-buffer structs itself, from the binding plan, instead of parsing
  them back. `const device` is emitted for buffers the IR never writes (`BufferAccess`).
- Offline only, like stage 1 (the no-run-time-translation rule: no shader compilation at game run time). The
  `.metal` files go through scripts/build_metallib.sh on the Mac.
- Language level: MSL 3.1 to match stage 1. Because the target machine is fixed (M5, macOS 26),
  raising stage 2 to MSL 3.2 or 4.x is allowed if a feature needs it; that is a reviewed decision
  recorded here, not a default.

## 4. 64-bit atomics: IR opcode → MSL

AnyPS5 IR has 64-bit atomics in four families (`IrOpcode.hpp`, AnyPS5 7181fe9): `AddressAtomic*64`
(BDA/global), `BufferAtomic*64` (V#-addressed), `SharedAtomic*64` (LDS) and `ImageAtomic*64`, each
with Swap, CmpSwap, IAdd, ISub, S/UMin, S/UMax, And, Or, Xor, Inc, Dec, plus float FMin/FMax/FCmpSwap
(Address/Buffer/Shared) and LDS-only Rsub, Cmpst, Mskor. Whether an instruction's returned value is
used is known from the SSA use list.

| IR operation | Result used? | MSL | Exact? |
|---|---|---|---|
| `{Address,Buffer}AtomicUMin64/UMax64` | no | `atomic_min/max_explicit((device atomic_ulong*)p, v, memory_order_relaxed)` | yes, native |
| `ImageAtomicUMin64/UMax64` (1D/2D/3D/arrays/buffer) | no | `tex.atomic_min/max(coord, ulong4(v))` (MSL 3.1) | yes, native; cube/cube-array needs Apple10 (M5 has it) |
| `{Address,Buffer}AtomicSMin64/SMax64` | no | emulated (lock table, below); signed order cannot be expressed with `atomic_ulong` min/max on raw two's-complement bits | yes |
| `And64/Or64/Xor64` (all families) | no | two independent 32-bit atomics on the low and high words (`atomic_fetch_and/or/xor_explicit` on `atomic_uint`) | yes: bitwise ops act per bit, so the final 64-bit value is exact. Only the returned value would tear |
| `IAdd64/ISub64` | no | 32-bit add on the low word; carry/borrow applied to the high word with a second 32-bit atomic from the returned low value | final value exact; a concurrent 64-bit load can see a torn intermediate. Allowed only when the analysis shows no plain 64-bit load of that location in the same dispatch; otherwise lock table |
| everything with a used result; Swap64, CmpSwap64, Inc64/Dec64 (wrap semantics), float F*64, LDS Rsub/Cmpst/Mskor 64 | — | lock table (below) | yes |
| `SharedAtomic*64` (threadgroup memory) | — | MSL declares 64-bit atomics for `device` only, so LDS uses a threadgroup lock array (same scheme, `threadgroup atomic_uint` locks) or, for min/max/and/or/xor without result, the 32-bit split above | yes |

**Lock table (the general fallback).** A device buffer of `atomic_uint` locks (power-of-two size,
bound by the runtime like the buffer-size table), indexed by a hash of the 8-byte-aligned address
(or texel coordinate + texture slot). The critical section is written in the form that cannot
deadlock under SIMD lock-step on Apple GPUs:

```metal
bool done = false;
while (!done) {
    if (atomic_exchange_explicit(&locks[h], 1u, memory_order_relaxed) == 0u) {
        ulong old = *(volatile device ulong*)p;   // plain 64-bit access inside the lock
        *(volatile device ulong*)p = op(old, v);
        // release: ordering primitive to be confirmed (open question Q2)
        atomic_store_explicit(&locks[h], 0u, memory_order_relaxed);
        result = old;
        done = true;
    }
}
```

The winning lane leaves the loop; the others retry. Two lanes of one SIMD-group hashing to the same
lock are serialised, never deadlocked, because the lock holder finishes inside the same iteration.
Every access to a location that is ever touched by an emulated atomic must go through the same
table (including non-atomic 64-bit loads, which become locked loads); the IR's per-resource
`BufferAccess::Atomic` / `AddressAccess::Atomic` tracking gives the set at build time, and an
address-based (BDA) atomic whose target cannot be tied to a resource makes every 64-bit access in
that shader go through the table. Correctness never depends on hash collisions being rare.

**Refusals that remain.** A 64-bit atomic whose emulation is not proven safe (for example a BDA
atomic aliasing memory that another shader reads with plain loads in the same submission) stays a
build-time error with a diagnostic naming the shader and the instruction (the no-run-time-translation rule: fail
loudly, never fall back).

**Expected hot case.** Unreal Engine's software-raster and visibility-buffer passes write packed
depth+id values with 64-bit atomic max and do not use the result. That maps to the native row 1 /
row 2 path. Whether Silent Hill: The Short Message uses those passes is not known yet; SH-SCAN
(static extraction of the game's shaders) will give the per-opcode counts this table is checked
against.

## 5. Other lowering decisions (first pass)

| IR area | MSL | Note |
|---|---|---|
| ALU 32/16/8-bit, int64 | native (`int`, `half`, `short`, `char`, `long`/`ulong`) | `ulong` arithmetic is two 32-bit instructions on Apple GPUs; no change in semantics |
| Float64 | soft-float library header (correctly rounded add/sub/mul/div/sqrt, fma, conversions, compares) | Metal has no `double` (project rules: no approximation by float32). The `float64` gap stays in stage 1 |
| BDA (`Address*`) | `device T*` from a `ulong` via `reinterpret_cast`, range/fault guard reusing AnyPS5's `BdaAbi` fault words | no PhysicalStorageBuffer layer |
| Buffers (V#) | argument-buffer `device`/`const device` pointers + the buffer-size table for range checks | the GFX-BUFSIZE binding rule carries over |
| Images/samplers | `texture*<T, access>`, `sampler`, MSL 3.1 texture atomics; RDNA addressing quirks ported from `SpirvImageEmitter` | |
| Subgroup / wave64 | `simd_*`, `quad_*`; wave64 = two guest lanes per invocation as in stage 1 | SH-WAVE owns the semantics; the emitter only prints them |
| Compute derivatives | `quad_shuffle*` based gradients | replaces the `compute-derivatives` gap |
| Pixel interlock | `[[raster_order_group(0)]]` on the guarded resources | |
| Mesh / NGG | `[[mesh]]` functions writing `metal::mesh<>` directly | no threadgroup staging copy unless needed |
| Geometry, tessellation | not in stage 2's first milestones; stay refused as in stage 1 | |
| Shader clock | stays refused | |

## 6. What stage 2 does not change

- Front end, structurizer, translation and optimisation passes are shared with stage 1; a bug there
  is fixed once.
- The binding ABI (MslAbi.hpp) and the reflection schema.
- Offline-only compilation and fail-loud refusals.

## 7. Verification plan

1. **Compile gate (allowed now, the project run policy):** every stage-2 `.metal` through `xcrun metal
   -std=metal3.1` with `scripts/build_metallib.sh`, plus the sandbox syntax check as a pre-filter.
2. **Differential vs stage 1:** for every module stage 1 accepts, the same IR through both paths;
   reflection JSON must be identical (bindings, ids, offsets, function constants), and on the Mac the
   two compiled kernels are compared on synthetic inputs (unit kernels on hand-made buffers, never
   game data; this is a synthetic unit test under rule 2 and runs only once the Mac slot is free).
3. **Atomics:** per opcode × family × result-used, a synthetic kernel stress test on the M5 with many
   threadgroups hammering few addresses, checked against a CPU model of the final memory and of
   the set of returned values; the lock-table path additionally with forced collisions (lock table
   of size 1).
4. **Soft-f64:** bit-exact against the CPU over random and edge-case inputs (signed zeros,
   subnormals, NaN payloads, ties-to-even).
5. Independent reviewer pass on the emitter against the IR semantics and the MSL spec before any
   item goes to DONE.

## 8. Milestones (evidence-based, no dates)

- **M0 — probe.** One `.metal` per 64-bit atomic form (device buffer, threadgroup, texture kinds incl.
  cube; add, sub, and, or, xor, min, max signed/unsigned, exchange, compare-exchange, load, store;
  result used/unused) compiled on the M5 with `xcrun metal` at MSL 3.1, 3.2 and 4.x. Output: the
  table in §4 marked native/emulated from measurement, not from documents.
- **M1 — skeleton.** `MslBackend` for compute: ALU, buffers, structured control flow, argument
  buffers written from the binding plan, reflection JSON; differential reflection vs stage 1 on the
  17 spvasm-equivalent IR programs.
- **M2 — atomics.** §4 complete, stress tests green.
- **M3 — images and samplers**, texture atomics.
- **M4 — graphics stages** (vertex, fragment incl. interlock), then mesh/NGG.
- **M5 — parity.** Every Silent Hill shader variant extracted by SH-SCAN builds through stage 2 or
  through stage 1 with zero refusals; remaining refusals listed on tracker with their opcode.

## 9. Open questions

- **Q1.** Which 64-bit atomics the M5's shipping compiler accepts (M0). The feature table (full set
  from Apple9) and the MSL 4.1 spec plus the M4 Max report (min/max only) disagree.
- **Q2.** The release/acquire primitive for the lock-table critical section at MSL 3.1 (device-scope
  fence semantics for `atomic_*_explicit` with relaxed order, `threadgroup_barrier(mem_flags::
  mem_device)` scope, or a newer-MSL fence/coherence qualifier). Needs the spec section on the memory
  model read in full and a litmus kernel on the M5.
- **Q3.** Whether stage 2 should emit Metal IR (AIR) instead of MSL text. MSL text keeps
  `xcrun metal` as the validator and is what this draft assumes.
- **Q4.** How often the game's shaders use 64-bit atomics with a used result (cost of the lock
  table on the hot path). Needs SH-SCAN counts.
- **Q5.** Depth bounds on Apple10 (feature table page 5): if usable, METAL_DESIGN.md's depth-bounds
  emulation can go.
