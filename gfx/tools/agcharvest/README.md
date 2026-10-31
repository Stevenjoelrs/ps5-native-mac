# anyps5-agc-harvest — offline game-shader harvest (SH-SCAN)

Turns the PS5 shaders stored in Silent Hill's UE4.26/4.27 shader archives into SPIR-V for the Metal backend,
**offline**: header parsing, RDNA2 decoding and AnyPS5's recompiler only. No guest code is executed.

Pipeline (all on the Mac; extracted game bytecode never leaves it and is never committed):
1. `mac/shx/sh_extract.py PAK OUT` — writes every stored entry of `ShaderArchive-Shpc_Chunk0-SF_PS5` and
   `ShaderArchive-Global-SF_PS5` (11,850) plus `index.json`. Entries are **LZ4 block** compressed (codec
   confirmed on all 11,850: closes item MAC-SHADERS-CODEC).
2. `anyps5-agc-harvest -o SPV --summary H.jsonl LIST` (this tool; `mac/shx/run_harvest.sh` shards it 8-way):
   LZ4 → UE payload → AGC header (`"1234"`, v0x18) + code → `sceAgcCreateShader` fix-ups (relative header
   pointers, program address at fake guest addresses) → the RecompileRequest AnyPS5's `PlanRegistered`
   builds from a header (ShaderRegistry.cpp rev 7181fe9) with the **Metal SpirvTarget** → SPIR-V.
3. `anyps5-shaderc --no-syntax-check -o MSL SPV` → MSL; `scripts/build_metallib.sh --compile-only` → `xcrun metal`.

UE payload layout: `[UE PS5 prefix][u64 headerSize][u64 codeSize][AGC header][code][UE optional data][i32 size]`.

Not harvested yet (reported in the summary, not hidden): NGG/mesh and tessellation programs (types 4/6/7 and
VS with NGG routing need `Graphics::DecodeShaderStages` over draw state), AGC type 8 (`Fs`) and the
ray-tracing entries. Results: `gfx/docs/GAME_SHADER_COVERAGE.md`.
