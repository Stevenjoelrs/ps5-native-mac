# SPIRV-Cross MSL corpus — sandbox syntax-check results

What this measures: how often the sandbox MSL syntax check (`anyps5-shaderc --check-msl`: clang 19
`-x clcpp` with the generated Metal shim, `shaderc/shim/gen_shim.py`, plus the source pre-pass in
`shaderc/src/SyntaxCheck.cpp`) **wrongly rejects valid MSL**. Every corpus file is MSL that
SPIRV-Cross's own test suite produces and validates, so each rejection is a false positive of the
shim (or MSL the shim deliberately does not model). It does **not** measure whether the check catches
real errors; that is covered by `shaderc/tests/unit_tests.cpp` (e.g. the Debian SPIRV-Cross mesh
output with undeclared `gl_WorkGroupSize` is rejected) and, finally, by `xcrun metal` on the Mac.

## Corpus

- Source: `reference/shaders-msl/**` and `reference/shaders-ue4/**` of SPIRV-Cross at the pinned
  commit `300681bbcb8365a8d1eacdacdbdd0249bbf1d6b1` (verified byte-identical to the GitHub tarball
  for `spirv_msl.cpp`, `spirv_msl.hpp`, `spirv_cross.cpp`, `spirv_glsl.cpp`, `spirv_cross_c.cpp`).
- Excluded: all 72 tessellation-stage references (`*.tesc`, `*.tese`); shaderc refuses tessellation
  (`tessellation-not-configured` gap) until the Metal tessellation path exists.
- 453 files (442 shaders-msl, 11 shaders-ue4), flattened to `<dir>_<subdir>_<name>.metal`, sorted by
  name: batch 1 = files 1–150, batch 2 = 151–300, batch 3 = 301–453.
- Reproduce: `scripts/run_msl_corpus.sh --prepare <SPIRV-Cross checkout> all` (logs in
  `build/corpus{1,2,3}.log`).

## Results (2026-10-14, gfx HEAD 49389b1)

| Batch | Files | Accepted | Pass rate | Before shim fixes 5c565e9 + 49389b1 |
|---|---|---|---|---|
| 1 | 150 | 144 | 96.0 % | 144 |
| 2 | 150 | 142 | 94.7 % | 139 |
| 3 | 153 | 149 | 97.4 % | 133 |
| **All** | **453** | **435** | **96.0 %** | 416 (91.8 %) |

Batch 3 is complete: 20 rejections at the start of this pass, 4 left, all categorised below.

### After review G-0 (ternary pre-pass, `WrapTernaryOperands`)

Reviewer re-run of all three batches with the ternary rewrite (logs `build/review-g0/corpus{1,2,3}.log`,
`LOGDIR=build/review-g0 scripts/run_msl_corpus.sh --jobs 2 all`):

| Batch | Files | Accepted | Change |
|---|---|---|---|
| 1 | 150 | 146 | +2 (`asm_frag_depth-array-texture-lod…agx-cube-grad`, `comp_inverse`) |
| 2 | 150 | 142 | 0 |
| 3 | 153 | 151 | +2 (`frag_sampler-cube-grad.agx-cube-grad`, `vert_functions`) |
| **All** | **453** | **439 (96.9 %)** | the 4 ternary false positives of category A are gone; no new rejection |

A first version wrapped operands in a function call and rejected 6 files with `void` ternaries
(SPIRV-Cross discard checks: `c ? ((void)0) : tex.write(...)`); the final rewrite uses a comma
overload, which leaves void operands valid.

## The 18 rejections at 49389b1, by category (14 left after review G-0)

| # | Category | Files | Relevance to the Silent Hill pipeline |
|---|---|---|---|
| A | **clang C++-for-OpenCL address-space bug with class prvalues.** *Ternary cases fixed by review G-0 (pre-pass rewrites `c ? a : b` to `c ? (__anyps5_prv{}, a) : (__anyps5_prv{}, b)`); 6 non-ternary files remain.* clang 19 (`clc++1.0` and `clc++2021`) cannot form a common type / conversion between a `__private T` lvalue and a `T` prvalue of class type, even for a trivial struct (reduced repro: `struct V{float a;}; V mk(); c ? mk() : p` → "incompatible operand types ('V' and '__private V')"). Hits ternaries on vectors/matrices, `spvStorageMatrix(m)` built from a thread matrix, `operator[]` on a returned `spvUnsafeArray`, a returned texture bound to `const thread Tex&`. | 10: `asm_frag_depth-array-texture-lod…agx-cube-grad`, `comp_inverse`, `frag_sampler-cube-grad.agx-cube-grad`, `vert_functions` (ternary); `comp_shared-matrix-array-of-array`, `-cast`, `-nested-struct-array`, `-nested-struct` (spvStorageMatrix); `vert_return-array` (prvalue array); `frag_gather-compare-const-offsets` (prvalue texture) | **High.** `cond ? vecA : vecB` is common in UE shaders, so real modules will hit false positives. Ternaries are now rewritten by the check's pre-pass (SyntaxCheck.hpp `WrapTernaryOperands`). Left: spvStorageMatrix from a thread matrix prvalue (4), `operator[]` on a returned spvUnsafeArray (1), prvalue texture bound to `const thread Tex&` (1). tracked as an open item (GFX-SHIM-PRVALUE). |
| B | `volatile` / coherent device struct member assignment: the shim's `vec` has no `volatile` assignment operator. | 2: `comp_coherent-block`, `comp_coherent-image` | Medium: SPIRV-Cross emits `volatile device` for `Coherent`/`Volatile` storage buffers; whether AnyPS5's recompiler emits those decorations is not yet checked. Fixable in the shim. |
| C | MSL 3.2 `coherent` qualifier (`coherent device T*`). | 2: `comp_coherent.msl32`, `comp_coherent.msl32.argument` | None at MSL 3.1 (shaderc's target). |
| D | Ray tracing (`metal_raytracing`, `intersection_params`, `raytracing::` types) not modelled. | 3: `comp_ray-query…invalid`, `frag_ray-query-object-in-function`, `frag_runtime_array_as_argument_buffer.msl3.argument-tier-1.rich-descriptor` (includes the RT header) | None for stage 1 (no ray queries in the AnyPS5 SPIR-V path). |
| E | `reinterpret_cast` between aliased argument-buffer pointer arrays casts away `const` (device-argument-buffer aliasing with `constant` mapped to `__global`). | 1: `comp_overlapping-bindings.msl31…device-argument-buffer` | Low (shaderc does not enable device argument buffers). |

## Fixed in this pass (for the record)

- 5c565e9: `constant`/`object_data` as `__global` + overload de-dup pre-pass, `std::initializer_list`,
  type traits, by-value library parameters, `interpolant`, LOD queries, `mesh_grid_properties`,
  `simd_is_helper_thread`, `metal_raytracing`/`metal_imageblocks`/`metal_tensor` headers.
- 762a7d7: de-dup regex no longer blanks repeated `if`/`else` statements (a false *negative*: code
  hidden from the check; found by a unit test, not by the corpus).
- 49389b1: program-scope scalar constants are `const` (spec-constant array sizes / workgroup size),
  float-only `sign` (SPIRV-Cross integer `sign` helper), `METAL_CONST_ARG`, template-head-aware
  de-dup (`spvGatherConstOffsets`).

## Known blind spots (accepted MSL that `xcrun metal` would reject)

- Writes through `constant` pointers/references are not caught (constant is modelled as
  `__global`); program-scope scalar constants are the exception (made `const`).
- Library functions are lenient (mixed vector/scalar arguments, variadic texture method argument
  lists); Metal attribute validity, resource limits and address-space rules per stage are not
  modelled. All of this is left to `xcrun metal` on the Mac (`scripts/build_metallib.sh`).
