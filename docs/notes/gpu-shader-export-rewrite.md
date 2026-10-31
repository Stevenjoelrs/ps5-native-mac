# gpu2: GPU-side savings for the Cyclops fight (10-31)

Status: the patch described here (`gfx/scripts/msl_rtz_rewrite.py`, `gfx/tools/gpubench`, a shader-rebuild script) is not part of this
tree; the note is kept as a record of the measurements and the reasoning.

Scope, after the user narrowed it: low-hanging, exact changes only, one A/B boot against fight-1
(`~/ps5-run/bench/fight-1-20261031-143543`: GPU 22.6-23.2 ms/frame, lighting rg11b10f 14.9-15.4 ms).
I did not boot the game. Every number here comes from standalone Metal probes on this M5, in
`gfx/tools/gpubench` (built into `build/gpu2-bench`).

## 1. Where the time goes (bench: 64 full-screen 1080p draws, rg11b10f, src-alpha blend, d32f test, min of 20)

| Variant of ps 75e0ed2daa0f609f (the hottest PS, 7.75 ms/frame est.) | ms per full-screen draw | vs base |
|---|---|---|
| as shipped (build/shaders-sos) | 0.351 | |
| trivial PS (sample x colour): the fill/blend floor | 0.045 | -87% |
| `-fmetal-math-mode=relaxed` (inexact) / `fast` / `-O3` / no `-fpreserve-invariance` | 0.345 / 0.351 / 0.351 / 0.351 | -1.5% / 0 / 0 / 0 |
| `const device` -> `constant` for shader_data and constant buffers | 0.351 | 0 |
| bounds checks on buffer loads removed (ablation) | 0.350 | 0 |
| image-kind `switch` reduced to the bound case (ablation; needs per-draw specialisation) | 0.328 | -6.5% |
| `discard_fragment` removed (ablation) | 0.334 | -5% |
| manual barycentric interpolation of identical copies removed (ablation) | -5.5% | |
| input denormal flush selects removed (ablation, inexact) | 0.321 | -8% |
| FTZ product check + RDNA NaN selection around each multiply removed (ablation, inexact) | 0.263 | -25% |
| integer RTZ f16 pack -> plain RTE `half2()` (ablation, inexact) | 0.261 | -26% |
| **integer RTZ f16 pack -> exact hardware peephole (shipped)** | **0.298** | **-15%** |

The hot shaders are ALU-bound on AnyPS5's exact-RDNA emulation code, not on blending or bandwidth.
Fixed-function and sampler candidates measured negligible:
- Anisotropy 16 vs 1 on a screen-aligned quad: 0.3507 vs 0.3507 ms (trivial PS: 0.0450 vs 0.0450).
  The runtime already follows the guest S# (MetalDevice.cpp SamplerFromWords: anisotropyEnable ? max : 1).
- Encoder splits (load and store of 1080p rg11b10f + d32f): 4 encoders vs 1 for 4 full-screen draws = 0.280 vs 0.194 ms,
  so about 0.03 ms per extra encoder. Lighting runs about 3.8 encoders, so DontCare or merging could save less than 0.1 ms.
- Scissor: the rasteriser already shades only the covered pixels of the sprite quads, so a tighter scissor gains nothing.

## 2. Shipped change: exact peephole for the RTZ f16 pack (gfx/scripts/msl_rtz_rewrite.py)

- **What it replaces.** AnyPS5 lowers `v_cvt_pkrtz_f16_f32` (the compressed colour export of nearly every PS) to about
  30 integer ops per channel. In SoS this is 4 channels per export, 356 sites in all 143 harvested files.
- **The replacement.** `half h = half(f)` (hardware RTE), then one ulp toward zero if `|float(h)| > |f|`. A NaN keeps the
  emulation's encoding, `sign | 0x7e00 | mant>>13`.
- **Where it runs.** `build_metallib.sh` applies it per file, beside the existing optnone patch. A file without the
  pattern, or whose S/E/M/B definitions do not all come from one source word, compiles unchanged. The report line
  `rtz rewrite (gpu2): N file(s), D of S site(s)` shows the count.
- **Kill switch.** It is applied at build time: `APS5_NO_MSL_RTZ_REWRITE=1`. At run time, boot without
  `SHADERS=.../shaders-sos-gpu2` (this falls back to build/shaders-sos).
- **Exactness.**
  1. `rtzcheck` compares the helper with the emulated expression for **all 2^32 inputs**: 0 mismatches under safe math.
     Two negative controls catch real bugs (no NaN path: 16.7M mismatches; no ulp fix: 2.2G).
  2. The rewriter's template string is identical to the reference expression the check uses.
  3. Unmodified rebuilds of all 7 harvest libraries are byte-identical to build/shaders-sos. The MSL dirs are therefore
     the true sources, and sos-gpu2-shaders.sh re-checks this before every rewrite.
  4. The gpu2 libraries export exactly the same function names, and every manifest entry resolves.
  5. End to end, 17 fragment shaders × 3 paths (kind 0/7, alpha cut, grey path), with raw rgba16f output and no blend,
     give bit-identical checksums (51/51).
- **Speed (per full-screen 1080p draw, old -> new).**

| Shader | Old | New | Change |
|---|---|---|---|
| 75e0 | 0.351 | 0.298 | -15% |
| 1b4c | 0.369 | 0.319 | -14% |
| 4dba | 0.340 | 0.296 | -13% |
| 0d5f | | | -14% |
| 24ce | | | -12% |
| 7dbc | | | -16% |
| 7faa | | | -25% |
| 50c7 | | | -8% |

  Each saves about **0.05 ms per full-screen-equivalent of colour-exporting fragments**.
- **Fight estimate.** About 22 full-screen equivalents for 75e0 (7.75/0.35), plus about 15 for the rest, so
  **about 2 ms/frame** (range 1.5-2.5). Expect GPU around 21 ms instead of 23, and lighting rg11b10f about -13%.
- **Files.**
  - Patch: `build/gpu2-patch/gpu2.patch`. It contains gfx/scripts/{build_metallib.sh, msl_rtz_rewrite.py,
    tests/test_msl_rtz_rewrite.py}, gfx/tools/gpubench/* and build/run/sos-gpu2-shaders.sh. It applies to HEAD and
    touches no file the other session edited.
  - Shader set: `build/shaders-sos-gpu2/` (same variants.json, 91 variants).
  - Launcher: `build/sos-launcher-gpu2/` is a byte-identical copy of the ghost binary, because the change needs no
    runtime code (provenance.sha1).
  - After every sos-harvest round, rerun `bash build/run/sos-gpu2-shaders.sh`. The boot command below does it
    automatically when the manifests differ.
  - If the patch goes into <sos>/gfx, sos-harvest.sh rewrites by default.
- **Tests.**
  - `python3 -I gfx/scripts/tests/test_msl_rtz_rewrite.py`: 7 PASS.
  - `gfx/scripts/tests/test_build_metallib.sh build/sos-shaderc/anyps5-shaderc`: 0 failures.

## 3. The A/B boot (compare with fight-1)

```
cd <workdir>/<sos> && W=$PWD && { cmp -s build/shaders-sos/variants.json build/shaders-sos-gpu2/variants.json || bash build/run/sos-gpu2-shaders.sh; } && MOD=$W/build/sos-mod/launch3 BIN=$W/build/sos-launcher-gpu2/shtsm-native SHADERS=$W/build/shaders-sos-gpu2/variants.json SAMPLE_AT=96 SAMPLE_S=12 bash scripts/sos-boot.sh fight-gpu2 120 APS5_FP_EXACT=0 APS5_FP_AH=0 APS5_GPU_PASS_TIMING=1
```
Proof lines:
- `meta.txt`:
  - `APS5_METAL_SHADERS=.../shaders-sos-gpu2/variants.json`
  - `shader misses: 2`, the same as fight-1. If there are more misses, the gpu2 set is stale: rerun the script.
- The `[gpu-pass]` blocks in the fight windows:

| Metric | fight-1 | gpu2 expected |
|---|---|---|
| `R lighting 1920x1080 rg11b10f +d32f` group (ms/frame ÷ acq/f) | 14.93/148.7, 15.43/148.3 = 0.100-0.104 ms/acq | about 0.087-0.090 |
| `vs 44b83bd5… ps 75e0ed2d…` | 7.59/78.2, 7.75/78.2 = 0.097-0.099 ms/acq | about 0.084 |
| `render` | 21.6-22.2 ms/frame | about 20 |
| `GPU busy` | 22.6-23.2 | about 20.5-21 |

  The per-acquisition figures are the robust comparison, because the fight scene varies between runs.
- Screens should match fight-1 (exact change).

## 4. Later (gains measured, but they are not low-hanging or not exact)

1. **Multiply emulation** (FTZ product check plus RDNA NaN selection), the RDNA float emulation of AnyPS5's mul/add:
   **-25%**, and -33% with the input-flush selects. It is exact only if the Apple fp32 FTZ and tininess behaviour is
   proven to match. That needs a targeted hardware study, or a mode in the GCN->SPIR-V translator, which changes the
   keys and needs a re-harvest.
2. **NaN-relaxed RTZ helper** (hardware NaN 0x7e00): a further -10% on 75e0 (0.270 vs 0.298). Only NaN payload bits differ.
3. **Per-draw specialisation of the image-kind switch** (function constants from the bound T# kinds): -6.5%.
   This means a pipeline-key change.
4. **SPIRV-Cross per-vertex copies.** It fills in_param[0..2] with one interpolant and re-interpolates by barycentrics:
   -5.5%. Fixing it is not exact for -0 and inf, and is best fixed in shaderc.
5. **Rect-list clears** (vs 059b5665 / ps 6e878483: 3 per frame on the tessellation path) could become LoadActionClear.
   The URP LUT bake (`post 1024x32`, 0.19 ms) could be cached.
