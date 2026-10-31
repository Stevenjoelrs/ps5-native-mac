# F64 lowering for Metal (branch wip/f64-msl) — WIP, paused 2026-10-16 23:12 IST

Metal has no double. shaderc (gfx/shaderc) now lowers 64-bit float SPIR-V before SPIRV-Cross:
f64 types become ulong; every f64 op becomes a call into `src/softf64/anyps5_softf64.h`
(integer soft-float, correctly rounded, RNE, denormals kept, no float-float approximation), which
is spliced into the emitted MSL. Unlowerable ops fail loudly with gap `float64-unlowered`.
Float-float was rejected: f32 exponent range and 48-bit precision would break AnyPS5's exact
TwoSum/TwoProduct/round-to-odd emulations built on doubles (v_interp_*_f16, v_fma_mix, v_dot2, FMA).

## Done (sandbox, all ctest green: 5/5)
- Library: add/sub/mul/div/fma/sqrt/rcp/rsq, ordered+unordered compares, isnan/isinf, min/max/clamp,
  trunc/floor/ceil/round/roundeven/fract/sign/abs/neg, ldexp, frexp, f32<->f64, i32/u32/i64/u64<->f64
  (saturating, NaN->0). Host test: ~100M checks bit-exact vs host double (`shaderc_softf64`).
- SPIR-V pass `LowerFloat64` + `SpliceSoftF64`, wired in `CompileToMsl`, lowered module re-validated.
  Covers FAdd/FSub/FMul/FDiv/FNegate, all FOrd/FUnord compares, FConvert f32/f16->f64, f64->f32,
  S/UToF, FToS/U, GLSL FAbs/FSign/Round/RoundEven/Trunc/Floor/Ceil/Fract/Sqrt/InverseSqrt/
  F|N Min/Max/Clamp/Fma/Ldexp/Frexp/FrexpStruct/Pack|UnpackDouble2x32, f64 function signatures.
- Tests: 6 spvasm cases (ok + refusals), unit tests, host execution of emitted MSL (600k runs, 0 fail).
- Metal SpirvTarget advertises Float64 (test updated; compiled only against a stand-in Recompiler.hpp).
- Found: pinned SPIRV-Cross forwards pure call results without arguments' load dependencies
  (re-reads buffer after a store). Worked around (stubs impure). Same hazard may hit AnyPS5's own
  pure helper functions (e.g. dot2_f32_f16_exact) — not fixed.

## Not done
- Never compiled by `xcrun metal` or run on an M5 GPU (no Mac access by design). Needs GFX-MAC-XCRUN.
- gfx/metal build with the real AnyPS5 fork not tried (fork not on GitHub).
- Not refused-but-unlowered: vector f64 math, FRem/FMod, Modf, f64 spec constants, f64->f16, f64 atomics/subgroup ops.
- V_TRIG_PREOP/DIV_SCALE/DIV_FMAS/DIV_FIXUP are lowered via the SPIR-V ops AnyPS5 emits; not separately tested.
- Performance: soft-f64 in hot pixel paths (v_interp_*_f16, v_fma_mix) will be slow; better fix is an
  f32-FMA-based path in the AnyPS5 fork. Unmeasured.
- No independent reviewer pass yet.

## FastInterpolate (2026-10-21): v_fma_mix_f16 / v_interp_p2_f16 without soft-f64

Every f64 op in the Silent Hill menu shaders (764ebc1f ps, 5fe7e037 cs, 4 more in the fz sets, 460 sites total) comes from one
recompiler emission: `FPInterpolateF16` (SpirvAluEmitterFloat64.cpp `Interpolate`, halfResult), produced by
`v_mad_mixlo/hi_f16` (VMadMixloF16/VMadMixhiF16 -> `float16Ternary(mix=true)`) and `v_interp_p2_f16`. It computes a single-rounded
f16 fma exactly in binary64 (exact product, TwoSum with round-to-odd, add-magic rounding at step >= 2^-24, clamp to 65536, NaN/Inf
table): ~233 SPIR-V instructions per guest instruction, ~hundreds of soft-f64 calls once lowered (80 sites = 481 mul, 403 sub,
323 add, 321 from_u32 ... in 764ebc1f).

`LowerFloat64.cpp: Lowerer::FastInterpolate` finds each instance (anchor `SMax x 999` -> root f32 bitcast -> backward cone, pure ops
only, <= 3 f32 inputs), proves the cone numerically against `anyps5_sf64_interp_f16` (softf64 header; f32 fma + TwoSum + round-to-odd)
on 8000 random/special operand triples per distinct cone shape and role assignment, replaces it by one call, and dead-code-eliminates
the cone. Anything that does not prove (other rounding modes, different emitter) stays on the soft-f64 path. Kill switch
`ANYPS5_NO_F64_FAST=1`; `ANYPS5_F64_FAST_TRACE=1` prints why a site was not replaced.

Exactness: bit-identical to the binary64 emulation for all finite/non-finite inputs except (a) the sign of a zero result when
|a*b| < 2^-76 and |c| < 2^-76, (b) f32 denormal operands (Apple GPUs flush them; the rest of the shader's f32 math already does).
Tests: `shaderc_f64_fast` (host oracle, 6M samples), `float64_interp_f16.spvasm`.
