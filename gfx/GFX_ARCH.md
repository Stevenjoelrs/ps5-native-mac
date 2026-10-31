# GFX_ARCH — how AnyPS5's graphics stack works, end to end

Reference revision: AnyPS5 `7181fe94d616034679884b424d9fa0c848559121` (2026-10-14), read from
a local AnyPS5 checkout (not vendored). Paths below are relative to that tree. This document describes what the code
does today on Linux/Windows with Vulkan; METAL_DESIGN.md says what replaces each part on macOS.

Two components make up the graphics stack:

| Component | Path | Size | Job |
|---|---|---|---|
| Shader recompiler | `core/shader/recompiler` | ~62 k lines | RDNA2 (gfx10.3) machine code → AnyPS5 IR → SPIR-V |
| AGC driver | `core/libs/prx/libSceAgcDriver` | ~62 k lines (excl. tests) | `sceAgcDriver*` exports: PM4 command-buffer execution on a Vulkan device |
| Video out | `core/libs/prx/libSceVideoOut` | small | display buffers, flips; presents through the driver's `VulkanDevice` |

Nothing is emulated at the CPU level (the relinker makes the game a native x86-64 process). The GPU
side is a high-level command processor: PM4 packets are interpreted on CPU worker threads and turned
into Vulkan commands; RDNA shaders are recompiled to SPIR-V.

```
game ─ sceAgcDriverSubmitDcb/Acb ─▶ Submit/ (copy DCB/ACB dwords) ─▶ queue worker thread per queue
   ─▶ Execution/Pm4.cpp (decode packet, update QueueState registers)
   ─▶ Driver/Draw, Driver/Dispatch (decode State from registers, look up shaders)
        ├─▶ ShaderRegistry → core/shader/recompiler (RDNA → IR → SPIR-V, disk cache)
        └─▶ VulkanDevice / Graphics::* (resources, pipelines, record into Recorder batch)
   ─▶ Recorder: open batch → vkQueueSubmit, timeline semaphore serials, completion actions
   ─▶ labels (RELEASE_MEM/WRITE_DATA) land in guest memory; WAIT_REG_MEM polls guest memory
   ─▶ flip packet → VideoOut → VulkanDevice::Present* (swapchain blit)
```

---

## 1. Command submission and PM4 parsing

### 1.1 Entry points
- `Submit/src/Dcb.cpp`: `sceAgcDriverSubmitDcb`, `…SubmitMultiDcbs`, `…AgrSubmit*` → `AgcDriver::Submit(packet, queue 0)`.
  `sceAgcDriverWaitUntilSafeForRendering` writes a 4-dword private packet (`RenderingWaitPacketHeader`).
- `Submit/src/Acb.cpp`: `sceAgcDriverSubmitAcb(queue, …)` for compute queues `0x20..0x57`.
- `Execution/src/Driver/Queues/Submission.cpp` copies the guest command dwords into a `Submission`
  (`Execution/include/Driver/Queues/Submission.hpp`): serial, queue, the dword vector, the shader
  registry snapshot, flip requests and rendering waits keyed by offset, `conditionalEnds` (COND_EXEC
  ranges), `registerLists` (SET_*_REG_INDIRECT lists are read **at submit time**, see debt list).
  INDIRECT_BUFFER (and chained IBs) are inlined into the copy here; COND_INDIRECT_BUFFER supports
  only the always-pass compare; a REWIND splits the buffer and its tail is executed later by
  `executeRewindTail` once the title sets the REWIND valid bit (acquire-polled).
- `Execution/src/Driver/Queues/QueueWorker.cpp`: one worker thread per queue, FIFO of submissions.
  Graphics (queue 0) and each compute queue run concurrently; ordering between them exists only
  through labels and waits in guest memory, exactly as on the console.

### 1.2 Packet loop
`Execution/src/Driver/Packets/PacketExecution.cpp` `Driver::execute` walks the dwords:
- `Pm4::PacketWords(header)` (`Execution/include/Pm4.hpp`): type-2 filler = 1 dword; type-3 = count
  field (bits 29:16) + 2. Opcode = bits 15:8. Predicated bit = bit 0.
- Known opcodes: `Execution/include/Pm4Opcodes.hpp` (NOP, SET_BASE, CLEAR_STATE, INDEX_BUFFER_SIZE,
  DISPATCH_DIRECT/INDIRECT, SET_PREDICATION, COND_EXEC, DRAW_INDIRECT, DRAW_INDEX_INDIRECT(_MULTI),
  INDEX_BASE, DRAW_INDEX_2, DRAW_INDEX_AUTO, DRAW_INDEX_OFFSET_2, DRAW_INDIRECT_MULTI,
  NUM_INSTANCES, INDEX_TYPE, WRITE_DATA, MEM_SEMAPHORE, WAIT_REG_MEM(_64), INDIRECT_BUFFER(_CNST),
  COPY_DATA, CP_DMA, PFP_SYNC_ME, SURFACE_SYNC, COND_WRITE, EVENT_WRITE(_EOP/_EOS), RELEASE_MEM,
  DMA_DATA, ACQUIRE_MEM, REWIND, SET_{CONFIG,CONTEXT,SH,UCONFIG,QUEUE}_REG(+INDEX/INDIRECT),
  constant-engine RAM packets, DISPATCH_DRAW(_PREAMBLE), …). Anything else throws (`UnsupportedReason`).
- `Pm4::Validate` runs at submit; `Pm4::Execute(packet, QueueState&)` (`Execution/src/Pm4.cpp`, ~1.1 k lines) applies register writes.
- Register state is `QueueState` (`Execution/include/QueueState.hpp`): three sparse register banks
  (`shader` = SH regs, `context` = context regs with `InitialContextRegisters()` defaults,
  `userConfig` = UCONFIG), constant RAM (0x3000 dwords), index base/size/type, instance count,
  indirect bases, predication. Each bank keeps an incremental 64-bit fingerprint over a register
  mask, which is how draw/dispatch caches key on "all registers that matter".
- Draw packets (`Pm4::DrawOpcode`: 0x27, 0x2d, 0x35, 0x24/0x25/0x2c/0x38) → `Pm4::ResolveDraw` →
  `DrawParameters` (index address/count/size, instances, first vertex/instance, optional
  `IndirectDraw` with argument address, stride, count/count-address, and which SGPRs the CP writes
  base vertex / start instance / draw index into). → `Driver/Draw/Draw.cpp`.
- Dispatch packets → `Pm4::ResolveDispatch` (5 dwords: groups x/y/z, initiator, …) or
  `DispatchArgumentAddress` for DISPATCH_INDIRECT (read in place by the GPU when possible) →
  `Driver/Dispatch/Dispatch.cpp`.
- Memory packets (`Pm4::DecodeLabelWrite`, `ResolveStore`, `DecodeMemoryCopy`, `DecodeStores`):
  WRITE_DATA, RELEASE_MEM with data select, COPY_DATA, DMA_DATA, CP_DMA, DUMP_CONST_RAM become either
  GPU-recorded stores behind earlier work (`VulkanDevice::WriteLabelOnGpu`, `CopyBuffer`,
  `FillBuffer`) or CPU stores after a drain.
- `WAIT_REG_MEM` (`Driver/Synchronization/WaitMemory.cpp`): polls guest memory with the packet's
  compare function; may be satisfied early from the recorder's pending-label table (§6).
- `COND_EXEC`/predication: the condition is read after earlier packets of the queue complete.
- Flip (`FlipPacketHeader`) and rendering-wait packets are private headers inserted by
  `libSceVideoOut`/`Dcb.cpp`.

### 1.3 Draw path (CPU side)
`Execution/src/Driver/Draw/*`:
1. `DrawPrecheck`/`Graphics::DrawRejection` – cheap register rules that would throw.
2. Draw key = hash of every present register in `Graphics::DrawKeyRegisters` (49 ranges over the
   context/SH/UCONFIG banks, `Graphics/include/State.hpp`). `DrawCache` maps key → decoded state +
   shader variants + optional `DrawRecipe` (pre-built record).
3. On a miss: `Graphics::DecodeState` (`Graphics/src/State.cpp`, ~1.4 k lines) produces
   `Graphics::State`: shader path (Vertex / Geometry / Tessellation / TessellationGeometry, optional
   `MeshConfiguration` for NGG), depth target + DB state, 8 colour targets (`ColorTarget`: address,
   extent, VkFormat, tile mode, DCC/CMASK, mip/slice, samples, export packing), blend states,
   topology, primitive restart, viewport/scissor, cull/front face, provoking vertex, sample
   locations, conservative raster, alpha-to-coverage, depth clamp, `negativeOneToOne`, etc.
   Topology mapping (`State.cpp` ~L742): prim 1 point list (mesh path only), 2 line list, 3 line
   strip, 4 tri list, 5 tri fan, 6 tri strip, 7/17 rect list (drawn as a 3-control-point patch list
   through `SpirvBackend/src/RectListShaders.cpp`), 9 patch list. Restart = UCONFIG 0x24b
   (GE_MULTI_PRIM_IB_RESET_EN) except rect/patch lists.
4. Shader programs for each stage come from `ShaderRegistry` (§2.1), then `VulkanDevice::Draw`.

### 1.4 Dispatch path (CPU side)
`Execution/src/Driver/Dispatch/*`: dispatch key → `DispatchCache` (value-equal hits replay a
`Recipe`, `Execution/include/Recipe.hpp`); `DispatchAhead.cpp` resolves dispatches past a compute
wait; `VulkanDevice::PrepareDispatch` (stage A, no lock: binding plan, data buffers, descriptor set)
then `Dispatch`/`DispatchIndirect` (stage B under `GuestMemory::GpuMutex`: textures, uploads,
descriptor writes, record). Memcpy/fill kernels are pattern-matched and replaced by transfers
(`CopyBuffer` "copy HLE", `MatchMemoryValueFill`, HTILE clear detection in `DepthSurface.hpp`).

---

## 2. Shader recompiler (`core/shader/recompiler`)

### 2.1 Registration and preparation
- `Driver::RegisterShader` (`Execution/src/Driver/Shaders/ShaderRegistry.cpp`) splits work:
  `PlanRegistered` on the guest thread (validate registers, decode code, build the
  `RecompileRequest`), `PrepareShader` (translate + resource plan) on a background pool
  (`hardware_concurrency()/2`, 64 MiB stacks). Registry maps code address → headers; draws pick
  programs by binary type; fused hull headers (`sceAgcFuseShaderHalves`) handled.
- `s_swappc_b64` through a user-data pointer: callee copied after the caller at dispatch
  (`LinkUserDataCalls`).
- Variants prepared at registration use **registration form** when the device has graphics pipeline
  libraries (`SpirvTarget::registrationModules`): per-draw state (V# words, image modes, swizzles,
  mip ranges, depth-compare state, export mappings, vertex selectors) is read at run time from
  `RuntimeAbi::ShaderData` instead of being specialised. Above `registrationWordLimit` (200 k
  words) it falls back to a specialised module. This is the key property for an AOT pipeline.

### 2.2 Stages (`Recompiler.cpp` `RecompileImpl`)
1. **RdnaDecoder** (`RdnaDecoder/`): decodes the gfx10.3 instruction families
   of `RdnaInstructionFamily` (SOP1/SOP2/SOPK/SOPC/SOPP, VOP1/VOP2/VOP3/VOP3P/VOPC, VINTRP, SMEM,
   MUBUF, MTBUF, FLAT (incl. global/scratch), DS, MIMG incl. NSA addressing, EXP). `RdnaOpcode.cpp/hpp`
   ~2 k lines of opcode tables.
2. **ControlFlow** (`ControlFlow/`): `GraphBuilder` (CFG from branches incl. `s_cbranch_*`,
   `s_setpc`, `s_swappc`), `Structurizer` (~2.4 k lines; turns EXEC-mask-driven SIMT control flow
   into structured selection/loop constructs SPIR-V requires), `RequestSerializer` (request ⇄ bytes
   for the disk cache and replay tools).
3. **Translation** (`Translation/`): RDNA instructions → IR (`ScalarInstructions`,
   `VectorInstructions`, `Integer/Float/CompareInstructions`, `MemoryInstructions/*`,
   `SharedMemoryInstructions` (LDS/GDS), `ControlFlowInstructions`, `EmbeddedVertexFetch` (fetch
   shaders inlined into the vertex stage)). Wave size 32/64 per program; MODE register reads/writes
   limited to the initial rounding state (ARCHITECTURE.md "Shader MODE register access").
4. **IR** (`IntermediateRepresentation/`): SSA IR, opcodes in `IrOpcode.hpp` (~550 lines), program
   metadata (resources, bindings, stage info).
5. **Optimization** (`Optimization/`): `ConstantFolder`, `RedundantValueEliminator`,
   `MaskedSelectEliminator`, `ResourceTracker` (~1.5 k lines: follows SGPR values back to user data
   / SRT loads to find each V#/T#/S#), `SrtWalker`/`SrtEvaluator` (evaluates the shader resource
   table walk against guest memory at capture time, records every dereferenced address),
   `DescriptorBindingBuilder` (assigns resources to the fixed runtime ABI), `ResourceMaterializer`
   (bindless T# tables, flat SRT), `ShaderInfoCollector`, `TessellationLowering` (~0.9 k lines: LS/HS
   → TCS, ES/DS → TES).
6. **SpirvBackend** (`SpirvBackend/`): `SpirvModuleEmitter`, ALU (`SpirvAlu*`, incl. a dedicated
   Float64 emitter), memory (`SpirvMemoryInstructions` 2 k lines, `SpirvDescriptors`,
   `SpirvFormatConvert` for typed buffer formats, `SpirvSubgroup`), `SpirvImageEmitter` (2.1 k
   lines; MIMG sample/gather/load/store/atomics with RDNA addressing quirks), `SpirvFlowEmitter`,
   `SpirvBdaRead`/`SpirvBdaFault` (address-based loads), `SpirvRuntimeBuffer`, `SpirvSpecialization`
   (spec constants), `RectListShaders`.
7. With `ANYPS5_ENABLE_SPIRV_TOOLS`: spirv-val + spirv-opt. `ShaderDiskCache.cpp` stores variants
   keyed by request + `hostSubgroupSize` + target.

### 2.3 SPIR-V target and features emitted
`SpirvTarget` (`Recompiler.hpp` L227): Vulkan/SPIR-V versions, host subgroup size, BDA ABI version,
supported capabilities/extensions, barycentrics, workgroup limits, mesh/tessellation limits,
`registrationModules`, `fixedPushSlots`, float16/64 denorm preservation.

Capabilities and extensions found in the emitter (grep of the backend): Shader, Int8, Int16, Int64,
Float16, Float64, StorageBuffer8BitAccess, Int64Atomics, Int64ImageEXT (`SPV_EXT_shader_image_int64`),
ImageQuery, ImageGatherExtended, MinLod, Sampled1D/Image1D, ImageMSArray, StorageImageMultisample,
StorageImageWriteWithoutFormat, Sampled/StorageImageArray{Dynamic,NonUniform}Indexing,
ShaderNonUniform (`SPV_EXT_descriptor_indexing`), PhysicalStorageBufferAddresses
(`SPV_KHR_physical_storage_buffer`), GroupNonUniform{,Ballot,Shuffle,Arithmetic},
ShaderClockKHR, DenormPreserve/RoundingModeRTE/SignedZeroInfNanPreserve (`SPV_KHR_float_controls`),
StencilExportEXT, ShaderViewportIndexLayerEXT/ShaderLayer/ShaderViewportIndex,
FragmentShaderPixelInterlockEXT, FragmentBarycentricKHR, ComputeDerivativeGroupQuadsKHR,
DotProductInput4x8Bit, SampleRateShading, ClipDistance/CullDistance, Geometry, Tessellation,
MeshShadingEXT (`SPV_EXT_mesh_shader`).

### 2.4 Wave size vs host subgroup
`Recompiler.cpp` `HostSubgroupSize`, `SpirvEmitter.cpp` L256-272: a wave64 program on a 32-wide
host subgroup runs **two guest lanes per invocation** (`laneCount == 2`); a wave32 program on a
64-wide host splits the subgroup (`splitSubgroup`); vertex stages may run one lane per invocation
(`vertexSubgroups == false` → host size 1). Cross-lane ops outside the host subgroup fail at compile
time (`FailOutsideHostSubgroup`). Apple GPUs have a fixed 32-wide SIMD-group, which matches the
`laneCount == 2` wave64 path and the native wave32 path.

### 2.5 Runtime binding ABI (`RuntimeAbi.hpp`, version 11)
One descriptor set (set 0; set 1 for the pixel stage in registration form so each stage library
has its own layout). Binding number = `stageGroup * 63 + kind` with stage groups Main(0),
Fragment(1), TessellationControl(2), TessellationEvaluation(3). Kinds:

| kind | binding | contents | capacity |
|---|---|---|---|
| Buffers | 0 | storage buffers for V# ranges (array) | 128 (`BufferCapacity`) |
| sampled image heaps | 1–21 | typed heaps: {float,uint,sint} × 7 dims (1D, 2D, 3D, 1DArray, 2DArray, 2DMS, 2DMSArray; cubes are 2D arrays) | 64 each (`SampledHeapCapacity`) |
| comparison images | 22–28 | depth-compare sampled heaps | 64 each |
| storage image heaps | 29–56 | typed storage heaps incl. per-mip slots (`StorageMipSlots` 4) | 16 each |
| Samplers | 57 | sampler heap | 32 |
| Gds | 58 | GDS (64 KiB, `Pm4::GdsBytes`) | 1 |
| BdaPagetable | 59 | `BdaAbi::Range` table (guest range → device address, permissions) | 1 |
| FaultBuffer | 60 | `BdaAbi::Fault` + written-page set | 1 |
| FlattenedSrt | 61 | flattened shader resource table | 1 |
| ShaderData | 62 | `RuntimeAbi::ShaderData` (14528 bytes): user SGPR data (128 dwords), buffer sub-offsets, dispatch thread limit, `ResourceMetadata` for 256 images and 32 samplers (binding, element, flags, raw 8-dword descriptor), export mappings | 1 |

Push constants: 32 dwords; with pipeline libraries a 256-byte block with the pixel stage at byte
128 (`StagePushOffset`). Mesh draws use push bytes 104..127 (`MeshDrawPushOffsetBytes`),
tessellation levels 120..127. Heap element indices are **specialisation constants**
(`PipelineSpecialization::DescriptorIndex`) in specialised modules and runtime metadata in
registration modules.

---

## 3. Resource descriptors (V#, T#, S#)

RDNA shaders receive resource descriptors as raw dwords in SGPRs, loaded from user data or from
memory (the SRT). AnyPS5 resolves them on the CPU at draw/dispatch time:

- **Discovery** – `ResourceTracker` + `SrtWalker` follow each MUBUF/MTBUF/MIMG/sampler operand back
  to `s_load_dwordx4/x8` chains rooted at user SGPRs; at capture time `SrtEvaluator` reads guest
  memory to get the actual descriptor words (and remembers which addresses it read, so a cache hit
  can be revalidated). Descriptors that are only known on the GPU (bindless tables indexed by
  runtime values) go through `ResourceMaterializer` (bindless image tables, up to
  `BindlessTableSlots` 16) or the address-based (BDA) path.
- **V# (buffer, 4 dwords)** – base address (48-bit), stride, num_records, dst_sel/format,
  swizzle/index-stride/add-tid. Decoded in the backend (`SpirvMemoryInstructions`,
  `SpirvFormatConvert` for typed MTBUF formats). Each V# range becomes an element of the `Buffers`
  array bound to a storage-buffer view of host-imported guest memory
  (`Graphics/src/GuestBufferMemory.cpp`); `ShaderData::bufferOffsets` carry the sub-alignment
  offset because Vulkan storage buffer offsets must be aligned. Out-of-range behaviour (RDNA returns
  0 / drops stores past num_records) is implemented in the shader. Read-only inputs may be
  snapshotted (`PrepareDrawBindings`, 64 MiB cap).
- **T# (image, 8 dwords)** – `Graphics::DecodeTextureResource` (`GuestTextureResource.hpp/.cpp`):
  base address, width/height/depth-or-last-array, base array, mip count/base level/last level,
  `TextureTileMode` (linear, 256B/4KB/64KB standard, Z/S/D/R 64KB XOR, D variants, thick 64KB T, 4KB
  X), dimension, format, dst_sel swizzles, pipe-bank XOR, BC swizzle, DCC address/flags, min LOD.
  Format mapping: `Graphics/src/TextureFormat.cpp` (`ResolveTextureFormat`, sRGB, block-compressed).
  Images live in host `VkImage`s (`Graphics/src/Texture.cpp`, 4.8 k lines) created from the guest
  surface by detiling (§5) and kept in a texture cache validated with write tracking.
- **S# (sampler, 4 dwords)** – `Graphics::DecodeSamplerResource` (`GuestSamplerResource.hpp/.cpp`)
  → `VkSamplerCreateInfo`-like fields: filters, mip mode, address modes, anisotropy, LOD min/max/bias,
  border colour, reduction (min/max), force-degamma, compare op, unnormalised coordinates,
  non-seamless cube.
- Typed heaps are written as descriptor arrays; unused slots get null descriptors
  (`VK_EXT_robustness2`) or 1×1 placeholder images on devices without it (MoltenVK, see
  `Graphics/src/PlaceholderImages.cpp`).
- The **BDA path** (`SpirvBdaRead.cpp`, `BdaAbi.hpp`, `Graphics/src/BdaResources.cpp`): for
  address-based loads the shader looks the guest address up in a `Range{begin,end,deviceAddress,
  permissions}` table (binding 59) and converts to a `PhysicalStorageBuffer` pointer
  (`OpConvertUToPtr`); misses, permission errors and overflows are reported in the fault buffer
  (binding 60) and turned into a CPU-side error. Written pages are recorded in a hash set so the
  driver knows what the GPU wrote.

---

## 4. Render targets and depth

- **Colour targets** (`ColorTarget` in `State.hpp`, decode in `State.cpp` `DecodeColorBuffer`;
  CB_COLOR0..7 at context 0x318.., 15 regs per slot): address, extent, format, tile mode
  (`ColorTileMode`, layouts in `Graphics/src/ColorTargetLayout.cpp`, R_X/Z_X/D_X 64 KiB), DCC
  (`DccMetadata.cpp`), CMASK + fast clear (`CmaskClear.comp`), mip/slice/array, export packing
  (`ColorExportPacking`, e.g. 10_11_11 written as R32_UINT with in-shader packing), samples.
  Rendering happens into host `VkImage`s ("resident" storage textures), not into guest memory; the
  guest bytes are produced by **write-back** (retile compute pass) when the CPU, a copy, or a
  texture read of that range needs them (`Texture.cpp` `StorageTexture`, pending-result tracking).
  CB metadata passes (`ColorMetadataPass`: fast-clear eliminate, DCC decompress, resolve) are
  decoded from state and executed as explicit passes.
- **Depth/stencil** (`DepthTarget`, `Graphics/src/DepthSurface.cpp`): separate guest Z and stencil
  planes plus HTILE. Host keeps one `VkImage` per surface; `HostDepthFormat` keeps the guest format
  except D16+S8, which becomes D24S8 or D32S8 depending on support, and `HostDepthBiasConstant`
  rescales the bias (×256 for D24; **throws** for D32 float — unimplemented). HTILE clears are
  recognised from fill kernels (`HtileDepthClearAddress`, `NoteDepthMetadataFill`) and turned into
  image clears. Depth textures sample the depth image directly for a single 2D slice; arrays/cubes
  or integer views of D16 use a `DepthPlaneCopy`.
- **MSAA** (`MultisampleTarget.cpp`): host-only multisampled images keyed by address/format/
  extent/samples; FMASK/sample planes are never materialised in guest memory (guarded: CPU reads,
  DMA or texture reads of those ranges throw). Resolve via CB1 resolve attachment.
- **Pipelines** (`Graphics/src/Pipeline.cpp`, `PipelineLibrary.cpp`, `PipelineCache.cpp`): with
  `VK_EXT_graphics_pipeline_library` + extended dynamic state + dynamic rendering, pipelines are
  linked from 4 libraries (vertex input, pre-raster, fragment, fragment output), fast-linked at the
  draw and LTO-relinked on a background thread. Dynamic: cull, front face, depth/stencil test/write/
  compare/ops, depth bias, viewport, scissor, depth bounds, stencil masks/ref. Otherwise classic
  render passes and whole pipelines. Per-face depth bias and some 8_8 alpha cases draw twice.

---

## 5. Tiling / swizzle handling

- `Graphics/include/TextureTiling.hpp` / `src/TextureTiling.cpp`: mip layouts (`TileMipLayout`:
  tiled/linear offsets and sizes, blocks per row, pitch, mip-tail placement), thin vs thick (3D)
  block extents, `SurfaceGeometry` (layers, depth slices, per-layer offsets), `CoveredMipBytes`.
- `Graphics/include/TextureSwizzleEquations.hpp`: generated from AMD addrlib GFX10 **non-RB+**
  pattern tables (PS5 = Navi-class, 16 pipes): for each swizzle mode (2/6/10 D-modes, 17/18 thick
  T, 21/22 4KB X, 24–27 64KB Z/S/D/R X, and 0x105/0x109/0x119/0x11a thick S3 patterns) and element
  size 1/2/4/8/16 bytes, 16 entries (address bits 0–15 inside a 64 KiB block), each a mask of
  x (bits 0–11), y (12–23) and slice (24–31) coordinate bits XORed into that address bit.
  `pipeBankXor` from the descriptor is XORed in.
- `Graphics/shaders/TextureDetile.comp` + `TextureDetiler.cpp`: one compute shader, specialised
  per (element size, block bytes, tile family, retile, 16 equation words, thick block extent),
  8×8 workgroups, push constants for the mip window. Modes: buffer→buffer and buffer→image
  (`LINEAR_IMAGE`), detile (upload) and retile (write-back), optionally restricted to a byte window
  (partial uploads/write-backs). CMASK clear kernel shares the infrastructure.
- Linear surfaces copy with pitch handling; block-compressed formats detile in block units.

---

## 6. Synchronisation and memory

- **Guest memory**: guest allocations are imported into Vulkan with `VK_EXT_external_memory_host`
  (`GuestBufferMemory.cpp`, 4.2 k lines) in 64 MiB windows under an LRU budget; the main image and
  non-importable ranges are copied (`ReadOnly` mirrors). Linux large shared ranges use sparse
  binding over udmabuf (`vkQueueBindSparse`).
- **Write tracking** (`Execution/include/GuestMemory.hpp`, `GuestMemory.cpp` 2.1 k lines): the
  guest arena is write-watched per page; `CollectWrites` stamps 64 KiB blocks with generations;
  textures and caches validate by generation (or by byte compare for unwatched memory). GPU writes
  into imported memory are reported with `MarkWritten`. A **flush hook** makes a CPU access to a
  range that recorded GPU work will write wait for that work (`Recorder::SyncThrough`).
- **Recorder** (`Graphics/include/Recorder.hpp`, `src/Recorder.cpp` 3.8 k lines): one open
  command buffer ("batch") accumulates dispatches/draws/copies; `Submit` sends without waiting;
  each submit signals a **timeline semaphore** with its serial so threads can wait without the
  mutex (`WaitSerial`), then run completion actions (write-backs, deferred CPU stores) in order
  under `GuestMemory::GpuMutex`. Barriers are explicit `vkCmdPipelineBarrier`s around each
  command with merging of trailing ALL_COMMANDS barriers (`MarkCovered`). Read tracking records
  ranges read in place by unexecuted batches (WAR protection for CPU copies).
- **Labels**: RELEASE_MEM / WRITE_DATA / EOP / EOS writes are queued as `vkCmdUpdateBuffer`
  stores at the end of the batch behind one "everything → transfer+host" barrier, so all results
  reach memory before the label (what CPU pollers rely on). A **pending-label table** lets a
  WAIT_REG_MEM whose submission predates the label take the value without waiting for the GPU
  (with "late rule" guards against recycled slots). Labels into non-imported memory force a drain
  + CPU store.
- **Cache packets**: ACQUIRE_MEM with GPU-only cache actions → pipeline barrier
  (`UsesGpuCacheBarrier`); CPU-visible sync → drain. SURFACE_SYNC similar.
- **Inter-queue**: compute queues and the graphics queue all record into the same device queue
  under `GpuMutex`; ordering between guest queues is expressed only by labels/waits.
- **Flip/present** (`VulkanDevice::Present*`, `PresentationPass.cpp`, `PresentationScaler.cpp`,
  `PqToSdr`): slots with own command buffer and fence, `APS5_FLIP_INFLIGHT` (default 1),
  swapchain acquire (FIFO waits for vblank here), blit of the display buffer after the frame's
  batches in queue order.
- **Queries/timing**: timestamps and calibrated time domains for profiling; occlusion queries.

## 7. Vulkan API surface actually used
Functions (from a grep of `libSceAgcDriver` + `libSceVideoOut`): instance/device creation and
properties/features queries; memory (`vkAllocateMemory`, `vkMapMemory`, `vkGetMemoryHostPointerPropertiesEXT`,
`vkGetBufferDeviceAddressKHR`, `vkQueueBindSparse`); buffers/images/views/samplers; descriptor
set layouts/pools/sets (`vkUpdateDescriptorSets`); pipeline layouts, shader modules, graphics/
compute pipelines, pipeline cache, render passes/framebuffers, `vkCmdBeginRenderingKHR`;
commands: bind pipeline/descriptor sets/index/vertex buffers, push constants, `vkCmdDraw`,
`DrawIndexed`, `DrawIndirect`, `DrawIndexedIndirect`, `Draw(Indexed)IndirectCountKHR`,
`DrawMeshTasks(Indirect)EXT`, `Dispatch`, `DispatchBase`, `DispatchIndirect`, copy buffer/image/
buffer↔image, blit, clear colour/depth, fill/update buffer, pipeline barrier, queries
(begin/end/reset/copy/timestamp), dynamic state setters (cull, front face, depth test/write/
compare/bounds, stencil test/op/masks/ref, depth bias, viewport, scissor); sync: fences, binary
and timeline semaphores (`vkWaitSemaphoresKHR`), `vkQueueSubmit`, `vkQueueWaitIdle`,
`vkDeviceWaitIdle`; swapchain (`vkAcquireNextImageKHR`, `vkQueuePresentKHR`).
Extensions: conservative_rasterization, depth_clip_control, depth_range_unrestricted,
descriptor_indexing, external_memory_host, graphics_pipeline_library, image_view_min_lod,
memory_budget, mesh_shader, non_seamless_cube_map, present_mode_fifo_latest_ready,
primitive_topology_list_restart, provoking_vertex, robustness2, sample_locations,
shader_image_atomic_int64, shader_stencil_export, shader_viewport_index_layer, 8bit_storage,
buffer_device_address, draw_indirect_count, fragment_shader_barycentric, maintenance8,
pipeline_executable_properties, shader_clock, shader_float_controls, timeline_semaphore.
Internal compute shaders: `TextureDetile.comp`, `ColorTransfer.comp`, `CmaskClear.comp`,
`MeshArguments.comp`, `SampleCounter.comp`, `SampleDumps.comp`, `PqToSdr.glsl` (embedded SPIR-V,
`embed_spirv.cmake`).

## 8. What this means for the Mac port
- Everything above `VulkanDevice`/`Graphics::*` (PM4, QueueState, State decode, shader registry,
  recompiler front/middle end, write tracking, label logic) is API-neutral in behaviour but uses
  Vulkan enums as data (`VkFormat`, `VkCompareOp`, `VkPrimitiveTopology`, …) in `Graphics::State`.
- The Vulkan-specific layer is `Execution/src/VulkanDevice.cpp` (4.6 k), `Graphics/src/*`
  (~35 k lines: Draw, Texture, ShaderResources, GuestBufferMemory, Recorder, Pipeline*, DepthSurface,
  MultisampleTarget, TextureDetiler, …) and the SPIR-V backend's Vulkan-specific choices
  (descriptor sets, push constants, BDA). That is the surface METAL_DESIGN.md replaces.
- Upstream debt that matters for Metal (from `docs/dev/debt/libSceAgcDriver.md`): D16S8 on a
  D32 host throws on constant depth bias; rect lists with partial primitives drop vertices;
  per-face depth bias drawn twice; SET_*_REG_INDIRECT read at submit; COND_EXEC read late; labels
  into non-imported memory stall.
