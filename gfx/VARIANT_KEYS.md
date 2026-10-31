# Variant keys — contract between the Metal runtime and the SH-CACHE harvester

Owner: metal-backend. Consumers: SH-CACHE (variant cache in the bundle), gfx/shaderc (manifest writer).
Source of truth: `metal/core/VariantManifest.cpp` (`SpirvVariantKey`), `metal/core/PipelineKeys.cpp`
(`MakeComputePipelineKey`, `InternalKernelKey`). Any change here is an ABI change of `variants.json`.

## 1. Shader variant key (one MSL function in the AOT metallib)

    key = FNV-1a-64 over the SPIR-V module's 32-bit words, each word fed as 4 bytes little-endian,
          with bit 63 cleared.
    FNV-1a-64: offset basis 0xcbf29ce484222325, prime 0x100000001b3, per byte: h ^= b; h *= prime.

* Input: exactly `RecompileResult::spirv.Words()` as the AnyPS5 recompiler returns it for the Metal
  `SpirvTarget` (`metal/core/MetalSpirvTarget`), i.e. the module **before** shaderc/SPIRV-Cross. The
  harvester must recompile with the same target profile (subgroup 32, registration modules, same limits),
  or the words, and so the key, differ.
* Why the words and not the recompile request: at `Dispatch`/`Draw` the runtime holds only the
  `RecompileResult`; `variantId` is process-local and the serialized request is not available. The words
  are deterministic for a given program + state the module depends on.
* Specialisation is **not** in the key: `RecompileResult::specialization` (id, value) pairs become MSL
  function constants applied at pipeline creation (`MTLFunctionConstantValues`, typed from the variant's
  reflection; constants MSL dropped as unused are skipped). One AOT function serves every value.
* Bit 63 is reserved for internal kernels (section 3), so the two key spaces never collide.
* `variants.json` maps `key` (hex, 16 digits) -> library index, MSL entry name, reflection (argument
  buffer layout, function constants with their MSL types, push block size, buffer-size table, workgroup
  size, stage).
* A miss at run time is a hard error (`VariantMissing`), never a compile: the module is written to
  `$TMPDIR/anyps5-missing-<key>.spv` so the harvest can add it.

## 2. Pipeline keys (run-time caches, also what `MTLBinaryArchive` pre-warm enumerates)

* Compute: `ComputePipelineKey{function = variant key, constants = [(id, 32-bit value)...] in the order
  the recompiler lists them}`; its hash is FNV-1a over the function key and every (id, value).
* Render (GX-DRAW): `RenderPipelineKey` = the variant keys of the vertex/mesh, object and fragment
  functions + the function constants + the fixed-function state that Metal bakes into a PSO (attachment
  pixel formats, sample count, blend state, write masks, input primitive topology class, raster/alpha
  -to-coverage). Dynamic state (viewport, scissor, depth bias, stencil reference, blend constants, cull,
  winding, depth/stencil state objects) is never in the key.
* The harvester records, per variant, the constant tuples it observed so the archive pre-warm can build
  those PSOs ahead of the first frame (SH-CACHE item; optional for correctness).

## 3. Internal kernels (backend metallib, `metal/kernels/*.metal`)

    key = InternalKernelKey(name) = (FNV-1a-64 over the function name bytes) | (1 << 63)

* Specialised with uint function constants 0..n-1 (`MetalRuntime::InternalPipeline`), e.g. the texture
  detile kernel's 22 constants (element size, block bytes, tile family, direction, 16 equation words,
  block extent): `metal/core/Detile.cpp DetileConstantsFor`.
* Current kernels: `anyps5_texture_detile_buffer` (detile and retile), `anyps5_texture_detile_texture`,
  `anyps5_texture_retile_texture`, `anyps5_fill_pattern16`, `anyps5_present_decode`,
  `anyps5_present_vertex`/`anyps5_present_fragment` (render pipeline, built once by the presenter).
* These are not part of the game harvest; the backend metallib ships beside the executable
  (`APS5_METAL_KERNELS` overrides the path).
