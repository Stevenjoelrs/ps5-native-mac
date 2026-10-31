# anyps5-agc-harvest — offline game-shader harvest (SH-SCAN)

Describes the **offline** workflow for turning Silent Hill's UE4.26/4.27 PS5 shader archives into SPIR-V for
Metal: header parsing, RDNA2 decoding and AnyPS5's recompiler only. No guest code is executed. This README is
workflow documentation, not a claim that the game corpus has been harvested.

Pipeline (all on the Mac; extracted game bytecode never leaves it and is never committed):
1. `mac/shx/sh_extract.py PAK OUT` writes the archive entries and `index.json`.
2. `anyps5-agc-harvest -o SPV --summary H.jsonl LIST` (this tool; `mac/shx/run_harvest.sh` can shard it):
   LZ4 → UE payload → AGC header (`"1234"`, v0x18) + code → `sceAgcCreateShader` fix-ups (relative header
   pointers, program address at fake guest addresses) → the RecompileRequest AnyPS5's `PlanRegistered`
   builds from a header (ShaderRegistry.cpp rev 7181fe9) with the **Metal SpirvTarget** → SPIR-V.
3. `anyps5-shaderc --no-syntax-check -o MSL SPV` → MSL; `scripts/build_metallib.sh --compile-only` → `xcrun metal`.

UE payload layout: `[UE PS5 prefix][u64 headerSize][u64 codeSize][AGC header][code][UE optional data][i32 size]`.

## Current validation coverage

The checked-in coverage is **synthetic and minimal**, not a full game-shader corpus. `agcharvest_tests` uses a
hand-authored registered compute payload to exercise payload parsing, registration planning, AnyPS5 recompile,
SPIR-V validation, the reserved program-address refusal, and the explicit unsupported-type refusal. It does not
read extracted game assets or claim results for the archive entries.

The following categories remain explicitly unharvested and must stay loud in the summary: NGG/mesh and
tessellation programs (types 4/6/7 and VS with NGG routing need `Graphics::DecodeShaderStages` over draw state),
AGC type 8 (`Fs`), and ray-tracing entries.
