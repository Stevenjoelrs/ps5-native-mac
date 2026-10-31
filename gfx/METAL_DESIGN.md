# METAL_DESIGN — native Metal backend for the AnyPS5 graphics stack

Target: MacBook Air M5, 16 GB unified memory, macOS 26. Baseline API: Metal 3 with MSL 3.1
(`MTLLanguageVersion3_1`), argument buffers tier 2, residency sets (macOS 15+). Metal 4
(`MTL4CommandBuffer`, argument tables, explicit stage barriers) is an optional later path behind the
same internal interfaces (§5.6). Companion: GFX_ARCH.md (what AnyPS5 does today).

Charter constraints that shape every choice here:
- **No Vulkan, no MoltenVK at runtime.** No Vulkan loader or ICD is linked or loaded. (Vulkan *enum
  definitions* may stay as plain data types in API-neutral code — see §2.2 — and a link check
  enforces that no `vk*` symbol is referenced.)
- **No JIT/translation.** Guest shaders are compiled ahead of time to a shipped `.metallib`. The only
  runtime compilation is Metal's own AIR→GPU backend step inside `newRenderPipelineState…`/
  `newComputePipelineState…`, which every native Metal app performs and which we pre-warm with
  `MTLBinaryArchive` (§8.5). No `newLibraryWithSource:` at runtime, ever. A shader variant that was
  not compiled ahead of time is a **hard error** with a serialized request dump, never a fallback.
- Design-time validation uses synthetic inputs, validators and compile-only steps; running a real title
  came later (see the repository README for current status).

---

## 1. Shape of the port

```
                         unchanged (API-neutral)                          │  replaced
PM4 / QueueState / Driver(Draw,Dispatch) / ShaderRegistry / GuestMemory   │
Graphics::State decode / tiling math / swizzle equations / label logic    │
core/shader/recompiler front+middle end (decoder → IR → optimisation)     │
────────────────────────────────────────────────────────────────────────────┼─────────────────────
SPIR-V backend (stage 1, offline only)  ─▶ gfx/shaderc ─▶ .metallib        │ VulkanDevice
IR → MSL backend (stage 2, offline only) ─▶ .metallib                      │ Graphics::* (Vk)
                                                                           │ → MetalDevice (gfx/metal)
```

New code lives in `gfx` (this repo): `shaderc/` (offline shader pipeline),
`metal/` (MetalDevice, resource/texture/pipeline/recorder replacements, Objective-C++ with
metal-cpp headers or plain ObjC++), `kernels/` (internal MSL compute kernels: detile/retile, CMASK
clear, colour transfer, mesh-argument building, index rewriting, label stores).

### 1.1 Interfaces
`VulkanDevice`'s public surface (GFX_ARCH §7, `Execution/include/VulkanDevice.hpp`) is already the
seam: `Draw`, `Dispatch`, `DispatchIndirect`, `PrepareDispatch`, `WriteLabelOnGpu`, `CopyBuffer`,
`FillBuffer`, `SubmitRecorded`/`SubmitAndEpoch`/`WaitRecorded`/`ReapRecorded`, `Present*`,
`ImportGuestMemory`, `Target()`. `MetalDevice` implements the same contract (same names, same
return codes, e.g. `WriteLabelOnGpu` 0/1/2/3/4/5), so `Driver` code is untouched except where it
names Vulkan types. The Graphics layer is re-implemented class-for-class where the logic is
API-specific (Texture/StorageTexture, ShaderResources, GuestBufferMemory, Recorder, Pipeline,
DepthSurface, MultisampleTarget, TextureDetiler, PresentationPass); API-neutral helpers
(TextureTiling, TextureSwizzleEquations, ColorTargetLayout math, DccMetadata decode,
GuestTextureResource/GuestSamplerResource decode, State decode) are reused as-is.

### 1.2 Vulkan enums as data
`Graphics::State`, `GuestSamplerResource`, `ColorTarget` use `VkFormat`, `VkCompareOp`,
`VkPrimitiveTopology`, `VkBlendFactor`, `VkStencilOpState`, `VkViewport`… as value types. Options:
(a) keep including `vulkan_core.h` for type definitions only (header-only, no loader, no symbols);
(b) replace with `gfx::Format`, `gfx::CompareOp`… one-to-one enums. Decision: **(a) first** (zero
behavioural risk while porting), with a CI link check (`nm -u` on every dylib: no `_vk` symbol, no
`libvulkan`/`libMoltenVK` in `otool -L`), then (b) as a mechanical cleanup commit series.

---

## 2. Vulkan → Metal mapping (every concept AnyPS5 uses)

| Vulkan concept (AnyPS5 use) | Metal mapping | Notes / gaps |
|---|---|---|
| `VkInstance`/`VkPhysicalDevice`/`VkDevice`, feature/property queries | `MTLCreateSystemDefaultDevice()`, `supportsFamily(MTLGPUFamilyApple9/10, Metal3)`, `argumentBuffersSupport == Tier2`, `maxBufferLength`, `recommendedMaxWorkingSetSize`, `maxThreadgroupMemoryLength` | `SpirvTarget` filled from Metal limits: subgroup 32, workgroup ≤1024, shared memory 32 KiB |
| `VkQueue` (single graphics queue) | one `MTLCommandQueue` for all guest queues (same serialisation as AnyPS5); optional second queue for async compute later, ordered with `MTLEvent` | |
| `VkCommandBuffer` batch (Recorder "open batch") | `MTLCommandBuffer` (unretained references, `commandBufferWithUnretainedReferences` / `MTLCommandBufferDescriptor.retainedReferences = NO`); Recorder `Keep()` holds objects until completion | |
| `vkQueueSubmit` + fence | `commit` + `addCompletedHandler` | completion actions run from handler → queued to the reaper thread (never under GpuMutex in the handler) |
| Timeline semaphore serials (`WaitSerial`) | one `MTLSharedEvent`; each batch `encodeSignalEvent:value:serial`; CPU wait `waitUntilSignaledValue:timeoutMS:` or `MTLSharedEventListener` + condvar | exact equivalent of the unlocked wait |
| `vkCmdPipelineBarrier` | resources created **untracked**; inside a compute encoder `memoryBarrierWithScope:` (buffers/textures); between encoders `MTLFence` (`updateFence:`/`waitForFence:`, render: `…afterStages:/beforeStages:`); Metal 4: `barrierAfterEncoderStages…` | §5.4 |
| `VkBuffer` over imported host memory (`VK_EXT_external_memory_host`) | `newBufferWithBytesNoCopy:length:options:deallocator:` on 16 KiB-aligned guest allocations, `MTLResourceStorageModeShared | HazardTrackingModeUntracked` | zero copy, §3 |
| Buffer device address (`vkGetBufferDeviceAddress`, PhysicalStorageBuffer) | `MTLBuffer.gpuAddress`; MSL `device T*` from `ulong` | BdaAbi range table unchanged (guest range → gpuAddress) |
| `VkDeviceMemory` + VMA-style pools (`BufferPool`) | `MTLHeap` (private, untracked) for host-only images and scratch; shared heap for staging rings | placement heaps for aliasing (MTLHeapTypePlacement) |
| `VkImage`/`VkImageView` | `MTLTexture` in a private heap; views via `newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:` | dst_sel swizzle → `MTLTextureSwizzleChannels` |
| Linear image aliasing guest memory | `MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:` | only when pitch meets `minimumLinearTextureAlignmentForPixelFormat`; otherwise copy |
| `VkSampler` | `MTLSamplerState` (`supportArgumentBuffers = YES`), deduplicated cache | LOD bias / min-max reduction: shader side, §6.4 |
| Descriptor sets/layouts/pools, `vkUpdateDescriptorSets`, descriptor indexing | **argument buffers tier 2**: one argument buffer per descriptor set, CPU writes 8-byte entries (`gpuAddress` for buffers, `gpuResourceID` for textures/samplers) into a ring-allocated shared buffer at offsets from shaderc reflection | §4 |
| Push constants (≤256 B) | `setBytes:length:atIndex:` on each stage (≤4 KiB) | fixed buffer index from shaderc options |
| Specialisation constants | MSL function constants (`MTLFunctionConstantValues`) | SPIRV-Cross emits them; same ids |
| `VkShaderModule` | `MTLFunction` from the shipped `MTLLibrary` (`newLibraryWithURL:`) | lookup by variant key → function name |
| Graphics pipeline (+ GPL libraries, LTO relink) | `MTLRenderPipelineState` / `MTLMeshRenderPipelineDescriptor`; no library split; pre-warmed via `MTLBinaryArchive` | dynamic state needs no re-link (§6.2) |
| Compute pipeline | `MTLComputePipelineState` | `threadGroupSizeIsMultipleOfThreadExecutionWidth` when wave-aligned |
| Pipeline cache (`vkGetPipelineCacheData`) | `MTLBinaryArchive` serialised next to the metallib | |
| `vkCmdBeginRendering`/render pass/framebuffer | `MTLRenderPassDescriptor` + `MTLRenderCommandEncoder`; load/store actions | §5.2 |
| Dynamic state: viewport, scissor, cull, front face, depth bias, stencil ref, blend constants, depth/stencil test/write/compare/ops, depth clamp | encoder setters + cached `MTLDepthStencilState` objects | depth bounds: native on Apple10 = M5 (feature table p.6), §6.3 (review G-0; the earlier "no Metal equivalent" holds only for Apple9 and older) |
| `vkCmdDraw(Indexed)` | `drawPrimitives`/`drawIndexedPrimitives` (base vertex/instance supported) | fans/rect lists/restart: §6.1 |
| `vkCmdDraw(Indexed)Indirect` | `drawPrimitives:indirectBuffer:` / `drawIndexedPrimitives:…indirectBuffer:` | record layouts identical to Vulkan's |
| `vkCmdDraw(Indexed)IndirectCount`, multi-draw | Indirect Command Buffer encoded by a compute kernel, executed with `executeCommandsInBuffer:indirectBuffer:` (GPU-side count) | |
| `vkCmdDrawMeshTasks(Indirect)EXT` | `drawMeshThreadgroups:…` / `drawMeshThreadgroupsWithIndirectBuffer:` | limits §6.6 |
| `vkCmdDispatch`/`DispatchBase`/`DispatchIndirect` | `dispatchThreadgroups:` / base via constant buffer (SPIRV-Cross `dispatch_base`) / `dispatchThreadgroupsWithIndirectBuffer:` | |
| `vkCmdCopyBuffer`, `CopyBufferToImage`, `CopyImageToBuffer`, `CopyImage` | `MTLBlitCommandEncoder` copies | bytesPerRow/offset alignment rules; detile path uses compute |
| `vkCmdBlitImage` (scaled) | render pass with a scaling fragment shader (`PresentationScaler` already shader-based) | blit encoder cannot scale |
| `vkCmdClearColorImage`/`ClearDepthStencilImage` | render pass with `MTLLoadActionClear` (no draws) or compute clear for non-renderable formats | |
| `vkCmdFillBuffer` (32-bit pattern) | compute kernel `fill_u32`; `fillBuffer:range:value:` only for byte patterns | |
| `vkCmdUpdateBuffer` (labels, ≤64 KiB stores) | write into a shared staging ring, `copyFromBuffer:` in a blit encoder; labels: §5.3 | |
| Occlusion queries | `visibilityResultBuffer` + `setVisibilityResultMode:Counting offset:` | |
| Timestamps / calibrated domains | `MTLCounterSampleBuffer` at stage boundaries + `sampleTimestamps:gpuTimestamp:` | profiling only |
| Sparse binding (`vkQueueBindSparse`, Linux udmabuf) | not needed (single address space, wrapped buffers) | |
| `VK_EXT_memory_budget` | `currentAllocatedSize`, `recommendedMaxWorkingSetSize`, `task_info` phys_footprint, memory-pressure dispatch source | §3.4 |
| Swapchain/present (`vkAcquireNextImage`, FIFO, `fifo_latest_ready`) | `CAMetalLayer` (`maximumDrawableCount` 2–3, `displaySyncEnabled`), `nextDrawable`, `presentDrawable:` / `presentDrawable:afterMinimumDuration:` | |
| `VK_EXT_robustness2` null descriptors | zero `gpuResourceID`/null address is not safe → bind 1×1 placeholder textures (AnyPS5 already has `PlaceholderImages` for MoltenVK) | |
| `VK_EXT_conservative_rasterization` | not available on Apple GPUs | §6.3 |
| `VK_EXT_sample_locations` | `MTLRenderPassDescriptor setSamplePositions:count:` (`supportsProgrammableSamplePositions`) | verify on M5 |
| `VK_EXT_provoking_vertex` | Metal flat shading uses a fixed provoking vertex | verify which; mismatches rotate indices or use mesh path |
| `VK_EXT_depth_clip_control` (−1..1) | shader fix-up `z = (z + w) / 2` (SPIRV-Cross `fixup_clipspace`) | |
| `VK_EXT_depth_range_unrestricted` | viewport `znear/zfar` outside [0,1] — verify; else remap in shader | |
| `VK_EXT_shader_stencil_export` | `[[stencil]]` fragment output | |
| `VK_EXT_shader_viewport_index_layer` | `[[render_target_array_index]]`, `[[viewport_array_index]]` (≤16 viewports) | |
| `VK_KHR_fragment_shader_barycentric` | `[[barycentric_coord]]` | |
| `VK_EXT_fragment_shader_interlock` | raster order groups `[[raster_order_group(0)]]` | |
| `VK_EXT_shader_image_atomic_int64` | `ulong` texture `atomic_min/atomic_max` only (Apple8+ on macOS) | other ops emulated, §7.3 |
| `VK_KHR_shader_clock` | none | lowered, §7.3 |
| `VK_KHR_shader_float_controls` (denorm/RTE) | `MTLCompileOptions.mathMode = safe` (`-fmetal-math-mode=safe`), `preserveInvariance` | exact denorm behaviour to verify |
| `VK_KHR_8bit_storage`, 16-bit types | native `uchar`, `short`, `half` | |
| `VK_EXT_non_seamless_cube_map` | cubes are already 2D arrays in AnyPS5 | |
| Primitive topology list restart | §6.1 | |

---

## 3. Memory: zero copy over guest memory

### 3.1 Wrapping guest allocations
- Apple Silicon host pages are **16 KiB**. `newBufferWithBytesNoCopy` requires a page-aligned
  pointer and a page-multiple length, memory from `mmap`/`vm_allocate`, and (Apple docs,
  `makeBuffer(bytesNoCopy:…)`) the allocation must lie **within a single VM region** (review G-0):
  never wrap a guest range that spans two separate host mappings, and verify on the Mac that a wrap
  stays valid after `mprotect` write-watching splits the region (§3.1 must-verify list).
- The runtime's guest memory manager (owned by the runtime workstream) must therefore place every
  GPU-visible guest mapping (direct memory mapped with GPU protection bits) on a 16 KiB boundary in
  host VA, and notify the graphics backend on map/unmap/protect (the hook `ImportGuestMemory` already
  receives `GuestAllocations::Mapped` ranges and a generation).
- **Working set, not mappings (redesign after review G-0; `gfx/metal/core/GuestMemoryMap`).** A
  registered range is only recorded: no `MTLBuffer`, nothing resident. The GPU reaches guest bytes
  through **windows**, `newBufferWithBytesNoCopy` wraps created lazily on the first GPU reference:
  canonical windows start at multiples of 64 MiB (guest VA) and are 128 MiB long, clipped to their
  mapping, so any access of ≤ 64 MiB fits one window (neighbours overlap by 64 MiB); a larger access
  gets a dedicated window over exactly its 16 KiB pages (≤ `maxBufferLength`, else a loud error,
  never a copy). Each window lies inside one mapping = one host VM region. Wrapped buffers are
  `StorageModeShared`, `HazardTrackingModeUntracked`, `CPUCacheModeDefaultCache`.
- **Address translation**: `guest → (buffer, offset)` via an interval map; GPU-side
  `guest → gpuAddress` via AnyPS5's existing `BdaAbi::Range` table (binding 59), rebuilt when the
  registry generation changes. V# storage-buffer entries in argument buffers are written directly as
  `gpuAddress(guest base aligned down to 16 B)`; `ShaderData::bufferOffsets` keep the sub-16 B
  offset as today, so no shader change is needed.
- This keeps AnyPS5's windowed-import idea (`GuestBufferMemory.cpp`) without its copies: a window is
  a view of the guest pages, so dropping one loses nothing. (Superseded plan: "one wrap per
  allocation, no LRU", rejected by review G-0 because it makes every mapped byte resident.)
- The guest executable image itself is loaded by our runtime at 16 KiB alignment, so it can be
  wrapped as well; AnyPS5's "read-only mirror" copies disappear.
- **Residency is per batch**: one `MTLResidencySet` on the queue holds the texture heaps, the rings
  and the *current* guest windows. Before a batch is committed, every window it referenced is added;
  windows unused since an idle threshold, and the least recently used ones while the resident guest
  bytes exceed the guest bucket (§3.4), are removed (and released) once no in-flight batch references
  them; then `commit`. Resources reached only through argument buffers and `gpuAddress` must be
  resident; this replaces per-encoder `useResource:` calls. A batch whose own working set exceeds the
  bucket is reported (budget overshoot), never "fixed" by evicting in-flight windows. The BDA range
  table covers resident windows only; a BDA access to a cold window reaches AnyPS5's fault path
  (item GX-BDA-RESIDENCY: pre-reference ranges known from SRT/fault history).
- **Must verify on the Mac (synthetic test, not the game):** (1) wrapping a range whose pages are
  not yet touched does not fault or wire the whole range eagerly beyond what residency requires;
  (2) `mprotect` write-watching of a wrapped range keeps working for CPU stores while GPU stores
  bypass it (AnyPS5 already treats GPU writes as `MarkWritten`); (3) unmapping a wrapped range after
  the buffer is released and its last command buffer completed is safe (deallocator block).

### 3.2 Coherence
Shared memory is CPU/GPU coherent at command-buffer boundaries: GPU writes are guaranteed visible
to the CPU after the command buffer completes; CPU writes made before `commit` are visible to that
command buffer. This matches AnyPS5's model (CPU reads of GPU-written ranges go through the flush
hook → `SyncThrough`, which waits for the writing batch). Labels are designed around it (§5.3).

### 3.3 Host-only resources
Render targets, depth, MSAA, detiled sampled textures and LDS-overflow buffers live in private
`MTLHeap`s (untracked). Detiled textures are a **cache** over guest memory (evictable); render
targets are authoritative until written back.

### 3.4 16 GB budget plan
`recommendedMaxWorkingSetSize` on a 16 GB Apple Silicon machine is roughly two thirds of RAM; the
plan keeps the whole process (CPU + GPU, unified) under **10.5 GB** and checks the real value at
startup (if lower, the texture-cache budget shrinks first).

| Bucket | Budget | Policy |
|---|---|---|
| macOS + WindowServer + background | ~3.5–4 GB | not ours; leave alone |
| Guest memory (game's own allocations, CPU+GPU shared, zero copy) | ≤ 6.0 GB **resident GPU working set** (review G-0) | what the title maps can be larger (PS5 gives ~13.5 GiB): only windows the GPU referenced recently are resident (§3.1), LRU beyond this bucket. CPU-side committed pages are the runtime's budget; the title's real need is measured from its allocation calls (R-1/R-6) and at first permitted run (GX-BUDGET) |
| Recompiled game code + runtime + system libs | ≤ 0.6 GB | |
| Host render targets / depth / MSAA | **measured from the guest's targets** (review G-0) | the guest chooses its targets (4K RGBA16F = 66 MB each); the bucket is the sum of live host targets and the texture cache yields to it; a plan with no room left is refused |
| Detiled texture cache (private) | ≤ 2.0 GB, LRU | evict = drop host texture (guest copy is authoritative); never duplicate linear textures (alias instead); BCn stays compressed (BC is supported on Apple Silicon macOS) |
| Pipelines + metallib + binary archive | ≤ 0.4 GB | load metallib once; PSO cache LRU |
| Rings: argument buffers, staging, label stores, ICBs, BDA tables, fault buffers | ≤ 0.25 GB | fixed-size rings, back-pressure on the recorder |
| Headroom | ≥ 0.25 GB | |

Enforcement: `MTLDevice.currentAllocatedSize` + `task_info(TASK_VM_INFO).phys_footprint` sampled per
frame; `DISPATCH_SOURCE_TYPE_MEMORYPRESSURE` warning → shrink texture cache to 50 %, critical →
drop all clean cached textures and purgeable staging. Never silently drop authoritative render-target
contents: a write-back precedes eviction.

---

## 4. Descriptors: argument buffers tier 2

- SPIR-V from AnyPS5 uses descriptor set 0 (and set 1 for the pixel stage in registration form)
  with bindings `stageGroup * 63 + kind` (GFX_ARCH §2.5). Every set becomes **one argument buffer**
  passed at a fixed buffer index per stage (`[[buffer(0)]]` for set 0, `[[buffer(1)]]` for set 1).
- shaderc assigns MSL `[[id(n)]]` itself (`spvc_compiler_msl_add_resource_binding_2`): bindings are
  sorted ascending and given **dense ids, each array consuming `arraySize` ids**. With tier 2 every
  argument-buffer element is 8 bytes (buffer `gpuAddress`, texture/sampler `MTLResourceID`), so the
  byte offset of element `i` of a binding is `(id + i) * 8`. shaderc writes this into the variant's
  reflection JSON; MetalDevice writes argument buffers straight from it (no `MTLArgumentEncoder`).
- Runtime arrays / `OpArrayLength`: SPIRV-Cross needs buffer sizes; they go into an auxiliary
  `spvBufferSizeConstants` buffer at a fixed index (reflected).
- Heaps (typed sampled/storage/sampler heaps, capacities 64/16/32) keep AnyPS5's semantics: unused
  slots get placeholder resources (no null descriptors in Metal).
- Samplers: deduplicated `MTLSamplerState` cache (S# words → state); total unique sampler states kept
  well below the device limit for argument-buffer samplers (checked at startup against the feature
  table; exceeding it is a hard error with the count).
- Push constants: `setBytes` at a fixed index (`[[buffer(4)]]`, `MslAbi::PushConstantBufferIndex`; review G-0 corrected the earlier `[[buffer(2)]]`), 256-byte block layout unchanged
  (pixel stage at byte 128).
- Argument buffers are sub-allocated from a per-batch shared ring; recipe/template caches in AnyPS5
  (`ShaderResources` templates) map to cached argument-buffer images that are memcpy'd into the ring.

---

## 5. Command recording and synchronisation

### 5.1 Recorder
Same model as AnyPS5's Recorder: one open `MTLCommandBuffer` per batch, encoders appended in
program order, `Submit` = `commit`, serial = shared-event value. Encoder policy:
- A **render encoder** stays open across consecutive draws with identical attachments and no
  intervening compute/blit/label/barrier need (critical on a TBDR GPU: each encoder boundary costs a
  tile store + load).
- Compute work uses a compute encoder with `MTLDispatchTypeConcurrent` and explicit
  `memoryBarrierWithScope:` between dependent dispatches (AnyPS5 already computes which barriers are
  needed; its "covered" merging maps 1:1).
- Blit work (copies, label stores) in blit encoders; adjacent ones merged.

### 5.2 Render passes, load/store
- Attachments: up to 8 colour + depth + stencil. Load action: `Load` by default; `Clear` when AnyPS5
  knows the target is cleared (CMASK fast clear noted by `NoteColorMetadataFill`, HTILE clear noted
  by `NoteDepthMetadataFill`), `DontCare` only for proven fully-overwritten targets.
- **Depth/stencil clears as implemented (GX-DRAW-HTILE-CLEAR, `core/DepthFastClear`, `device/MetalDepthSurface`):**
  AnyPS5's DepthSurface bookkeeping per HTILE surface, fed by the Driver's unchanged calls
  (`NoteDepthMetadataFill` from CP DMA_DATA fills and uniform buffer fills, `NoteHtileDepthClear` from the
  HTILE mask kernel, `NoteMemoryValueFill`), defined by the Metal build over one process-wide tracker. A
  full-cover fill sets each aspect it writes cleared (ZMask 0 / SMem 0) or data; the next pass binding the
  surface gets `Clear` with that draw's DB_DEPTH_CLEAR / DB_STENCIL_CLEAR (AnyPS5 DepthSurfaceView), then
  the attachment holds data (`Load`). A surface seen for the first time takes its state from the guest HTILE
  words (AnyPS5 instead creates it pre-cleared). Partial fills or mixed tiles refuse GX-DRAW-HTILE-PARTIAL;
  HTILE words made stale by a host-consumed clear, or unreadable, refuse GX-DRAW-HTILE-UNKNOWN.
- Store action: `Store`; MSAA + CB resolve → `StoreAndMultisampleResolve` into CB1's texture.
- Fast-clear eliminate / DCC decompress passes become no-ops on Metal (host textures are never
  DCC-compressed; Apple lossless compression is transparent); resolve stays.

### 5.3 Labels, waits, events
- **Batch serials**: `MTLSharedEvent`, signalled at the end of each command buffer.
- **Labels** (RELEASE_MEM/WRITE_DATA/EOP/EOS into guest memory): written by the **CPU in the
  completion path** of the command buffer that contains their producers (AnyPS5's "completion
  action" mode, `WriteLabelOnGpu` return 5), in record order. This gives the guarantee pollers rely
  on (all results visible before the label) without depending on mid-command-buffer cache flushes.
  To keep label latency low, the recorder **closes and commits the batch at a label** when a
  waiter exists or after a short coalescing window (AnyPS5's `LabelBatchSubmit` policy).
- The **pending-label table** is kept unchanged: a `WAIT_REG_MEM` on a recorded label can be
  satisfied early, and when the waiter is another guest queue recording on the same device, the
  wait becomes `encodeWaitForEvent:value:` on the GPU instead of a CPU stall.
- GPU-side label stores (blit copy from a staging ring) are still used when the consumer is GPU
  work in a later batch (e.g. an indirect-argument count produced by a label).
- `ACQUIRE_MEM`/`SURFACE_SYNC` with GPU-only cache actions → barrier (§5.4); CPU-visible ones →
  submit + wait as today.

### 5.4 Barriers and hazards
All guest-memory buffers and heap resources are **untracked**, so ordering is our job:
- Within a compute encoder: `memoryBarrierWithScope:MTLBarrierScopeBuffers | Textures`.
- Within a render encoder: `memoryBarrierWithScope:…afterStages:beforeStages:` **only with `after` = vertex/object/mesh stages**: Apple3–Apple10 GPUs (M5 included) do not support render-encoder barriers with the fragment or tile stage in `after`, nor `MTLBarrierScopeRenderTargets` (feature table p.6, footnote 3). A fragment→anything dependency inside a pass therefore **requires** an encoder split (review G-0) (Apple GPUs:
  fragment→vertex barriers inside a render pass are expensive; prefer splitting the encoder).
- Across encoders, in one command buffer **and across command buffers**: `MTLFence`. Implemented
  (`core/EncoderPolicy`) as a chain: every encoder updates its own fence when it ends (render: after
  fragment) and every new encoder waits for the fence of the encoder begun before it (render: before
  vertex) until that encoder's command buffer completed. Waits only take effect at encoder starts and
  later commands are unknown then, so the chain (transitively total order, AnyPS5's own model) is the
  first correct version; hazard-class fences that allow overlap are item GX-SYNC-FINE.
- Across command buffers on the same queue: **an `MTLFence` (or event) is still required** for untracked resources; the GPU may overlap passes from consecutive command buffers, and fences are the documented way to order them ("Synchronizing passes with a fence": resolves conflicts between passes "including the passes you commit in other command buffers"). Submission order alone is not enough (review G-0). Original text: submission order + the fact that the previous buffer's
  encoders completed their fence updates; across queues: `MTLEvent`.
- A `BarrierRecorder` interface hides these so a Metal 4 implementation
  (`MTL4ComputeCommandEncoder barrierAfterEncoderStages:…`) can replace them later.

### 5.5 Write tracking and write-back
Unchanged logic: GPU writes into wrapped guest memory are reported with `MarkWritten` after the
writing batch completes; render-target and storage-texture results are written back (retile kernel
into the wrapped guest buffer) when the CPU, a DMA or a texture read touches the range.

**As implemented (GX-RT-HOST, `core/HostTargets`, `MetalTextures::ProvisionTargets/FlushTargets`):**
storage images are written back right after their command; a colour render target and a T# over the
same surface share one host texture (same `TextureKey`: the target's surface is AnyPS5
`SurfaceForTarget`, planned through `PlanGuestImage`), so sampling a target needs no write-back. A
rendered colour target is written back **at the end of its batch** (before-submit hook) and its range
stamped, which keeps guest memory authoritative whenever a batch has completed (AnyPS5's CPU visibility
via `SyncThrough`) without a hook in every CPU/DMA path; the texture stays current at its write-back
stamp (`UnchangedSince`, review G-2). Textures of another key over the same bytes are written back
first, then re-detile. Depth/stencil planes are host-resident (AnyPS5 keeps depth surfaces in their own
images): their upload, write-back and sampling are item GX-RT-DEPTH-UPLOAD / GX-RT-DEPTH-SAMPLE (loud
refusals). A store recorded over a target rendered earlier in the same batch is GX-RT-INBATCH-HAZARD.

### 5.6 Metal 4 (optional, later)
Same recorder interface implemented with `MTL4CommandQueue`/`MTL4CommandBuffer`,
`MTL4ArgumentTable` (replaces per-stage `setBuffer`), explicit encoder-stage barriers and residency
sets (already used in §3.1). Not required for correctness; considered only after the Metal 3 path
is complete and reviewed.

---

## 6. Fixed-function mapping

### 6.1 Topologies, primitive restart, rect lists
| Guest | Metal |
|---|---|
| point/line list/strip, triangle list/strip | native `MTLPrimitiveType` |
| triangle fan | compute kernel rewrites indices to a list (honours restart), then indexed draw |
| rect list (prim 7/17) | mesh-shader pipeline: one primitive group per rect, 4th vertex = v1 + v2 − v0 (AMD rule) as AnyPS5's `RectListShaders` does; partial trailing rect dropped (same as upstream debt) |
| patch list | tessellation pipeline (§6.5) |
| restart disabled, strip, index buffer may contain all-ones | Metal restart is always on for strips: scan (GPU kernel, or CPU when the index range is CPU-current) and split/rewrite when an all-ones index exists |
| restart enabled with list topology | compute compaction to drop the incomplete primitive per AMD semantics |

### 6.2 Viewport, Y flip, clip space
Guest transform: `x_w = xs·x + xo`, `y_w = ys·y + yo`, `z_w = zs·z + zo` (PA_CL_VPORT_*).
Metal: `x_w = (x+1)·w/2 + ox`, `y_w = (1−y)·h/2 + oy`. Hence `w = 2xs`, `ox = xo − xs`,
`h = −2ys`, `oy = yo + ys`. Typical titles have `ys < 0`, so `h > 0` and no shader change is
needed. If `ys > 0`, the last pre-raster stage negates `y` (function constant), `h = 2ys` and
`oy = yo − ys`. Window coordinates are then identical to the guest's in both cases, so the winding is
**not** flipped (gfx/metal `core/FixedFunction` MapViewport derivation and test; Mac check
GX-VERIFY-YFLIP). Positions stay `[[position, invariant]]` with `-fpreserve-invariance` (review G-0),
including the backend's internal vertex functions (`kernels/Present.metal`, enforced by
`scripts/check_kernels.py`). Depth: `znear = zo` (or `zo − zs` for −1..1),
`zfar = zo + zs`; −1..1 clip space uses the SPIRV-Cross clip-space fix-up. Depth clamp →
`setDepthClipMode:MTLDepthClipModeClamp`.

### 6.3 Depth/stencil formats and missing fixed function
| Guest | Metal | Notes |
|---|---|---|
| Z16 | `Depth16Unorm` | exact |
| Z32F | `Depth32Float` | exact |
| Z16 + S8 | **review G-0: separate `Depth16Unorm` depth + `Stencil8` stencil attachments** — "Separate depth and stencil attachments" is an Apple2+ feature in the feature table (p.3), so the M5 has it; the ANGLE note is about Mac-family (Intel/AMD) GPUs. That keeps depth exact, the depth-bias unit exact and needs no clip-space bias trick. Previous plan, now only a fallback if the Mac test fails: `Depth32Float_Stencil8` | stencil exact; depth precision higher than the guest's. Constant depth bias differs (unorm16 unit 2⁻¹⁶ vs float unit 2^(e−23)); AnyPS5 throws here today. Plan: apply the constant term in the last pre-raster stage as a clip-space offset `z_clip += c·2⁻¹⁶·w / zs` (function constant, exact for the constant term), slope/clamp via `setDepthBias:slopeScale:clamp:`. Alternative to test on M5: separate `Depth16Unorm` + `Stencil8` attachments (allowed on iOS; reported not allowed on macOS) |
| Z32F + S8 | `Depth32Float_Stencil8` | exact |
| Z24 (if ever) | not supported on Apple GPUs → `Depth32Float` | bias as above |
| HTILE | not materialised; clears detected as today | |
| Depth bounds test | **review G-0: native on Apple10 (M5)** — feature table p.6 "Depth bounds testing: Apple10". Use it (API to confirm in the macOS 26 SDK headers on the Mac, GFX-MAC-XCRUN); the emulation below is only for Apple9 and older, which are not targets | previous plan: emulate: fragment-stage discard comparing a sampled copy of the depth attachment taken at the pass break before the draw (DB depth-bounds compares the *stored* depth). Exact but costs a copy; measured per use. Used by UE for deferred light culling, so required |
| Conservative rasterisation | **none on Apple GPUs** | emulate with mesh-stage triangle dilation; until then a draw requesting it is a hard error |
| Per-face depth bias | one bias per encoder state → draw twice (front/back cull), as upstream |
| Depth range unrestricted | verify Metal viewport depth outside [0,1]; else remap |

### 6.4 Samplers
`MTLSamplerDescriptor` covers filters, mip filter, address modes (incl. mirror-clamp), anisotropy,
LOD min/max, compare function, border colour (transparent black / opaque black / opaque white —
the three AMD presets; the S# border-colour table is applied in the shader), unnormalised
coordinates (`normalizedCoordinates = NO`, same restrictions as Vulkan). **Review G-0: on Apple10 (M5) sampler LOD bias and min/max reduction are native** (feature table p.6: "Sampler LOD bias", "Sampler minimum and maximum reduction": Apple10); the shader-side workarounds below are only needed for older families. Previously: **Not available**: LOD bias
(applied in the shader with `bias()` — registration modules already carry the S# words in
`ShaderData`), min/max reduction (emulated with `gather` + min/max in the shader; only for samplers
whose S# requests it), force-degamma (sRGB view of the texture). Seamless cube filtering is always
on; AnyPS5 treats cubes as 2D arrays, so it does not matter.

### 6.5 Tessellation
Metal tessellation = a compute pass that writes per-patch tessellation factors (half precision) and
control points into buffers, then a draw with a post-tessellation vertex function. AnyPS5's
`TessellationLowering` produces TCS/TES; SPIRV-Cross converts TCS to a compute kernel
(`multi_patch_workgroup`, VS as compute with `vertex_for_tessellation`) and TES to a
`[[patch(…)]]` vertex function. Max factor 64 (as AMD). Domains tri/quad, partitioning integer/
pow2/fractional odd/even map directly.

### 6.6 Geometry and NGG/mesh
- AnyPS5 runs RDNA NGG (primitive shader) work through `VK_EXT_mesh_shader`; Metal mesh shaders
  map directly (SPIRV-Cross emits `[[mesh]]` functions with `metal::mesh<…>` output). Metal limits:
  ≤256 vertices and ≤512 primitives per mesh threadgroup, 1024 threads, 16 KiB payload — NGG
  subgroups (≤256 verts/prims) fit.
- Legacy GS path (`ShaderPath::Geometry`): Metal has no geometry stage. Emulate VS+GS in a mesh
  pipeline (object stage runs the VS for a primitive batch, mesh stage runs the GS and emits strips
  as lists), the approach Apple's Metal Shader Converter uses for DXIL GS; GS with total output
  >256 vertices per threadgroup falls back to a compute pre-pass writing a vertex/index buffer.
- Stream-out (if a title uses it) via the compute path.

### 6.7 Indirect draws/dispatches
Record layouts are identical to Vulkan's (`{count, instances, first, (vertexOffset), firstInstance}`;
dispatch `{x,y,z}`), so AnyPS5's in-place GPU-read decisions carry over (4-byte alignment).
CP register side effects (base vertex / start instance / draw index written into SGPRs) are served
by `[[base_vertex]]`, `[[base_instance]]` and, for draw index, an ICB per-command constant.
Count-indirect and multi-draw use an ICB built by a compute kernel and executed with
`executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:` (GPU-provided range).

### 6.8 Compute
`dispatchThreadgroups` with threadgroup size from the RDNA program (wave32/64 × waves). LDS: Metal
threadgroup memory is 32 KiB; RDNA allows 64 KiB per workgroup. AnyPS5 already supports
"LDS above the device limit lives in a storage buffer" (`WorkgroupMemoryDescriptorSet`), so
`SpirvTarget.maxWorkgroupSharedMemoryBytes = 32768` routes larger programs there. GDS (64 KiB):
a wrapped buffer bound at binding 58.

### 6.9 Presentation
`CAMetalLayer` drawable; the existing presentation pass (scaler, PQ→SDR, half-float scanout) is
ported as MSL kernels/fragment functions compiled into the internal metallib. Flip slots map to
in-flight drawables (`maximumDrawableCount` 3, `APS5_FLIP_INFLIGHT` semantics kept).

---

## 7. Shaders

### 7.1 Stage 1 (now): RDNA → AnyPS5 IR → SPIR-V → MSL → .metallib, offline
```
harvest (static)  →  anyps5 recompiler (SpirvTarget = Metal profile)  →  *.spv + request.bin
   → gfx/shaderc: spirv-val (Vulkan 1.3 env) → SPIRV-Cross MSL 3.1 (macOS, argument buffers tier 2,
     our [[id]] assignment, fixed buffer indices) → reflection JSON → clang -fsyntax-only + shim
     (sandbox)  → on the Mac: xcrun -sdk macosx metal -std=metal3.1 -c → metal-ar/metallib
   → game.metallib + variants.json (variant key → function name, reflection, function constants)
```
- **SpirvTarget for Metal**: subgroup 32, max workgroup 1024, shared memory 32 KiB,
  `registrationModules = true` (state read from `ShaderData` at run time ⇒ far fewer variants),
  no Float64 / Int64Atomics / ShaderClock / ComputeDerivativeGroupQuads / conservative raster /
  depth-bounds features advertised (so the recompiler either lowers or fails at build time).
- **Harvesting without running the game**: PS5 shader binaries carry their register headers
  (`sceAgc` shader headers: RSRC1/RSRC2, user-data layout, VS/PS IO), which is what
  `PlanRegistered` needs. The harvester locates shader blobs in the title's files and builds
  `RecompileRequest`s from the headers. Open item: where the title stores them (Unreal shader
  archives inside pak/iostore containers). If those containers are encrypted, extracting them would
  require the title's key — per the no-decryption rule that is **out of scope, not done**.
- **Variant keys**: the recompile request (`RequestSerializer`) minus run-time-read state; anything
  still specialised becomes a function constant where SPIRV-Cross can express it, otherwise a
  separate function. A run-time miss throws with the serialized request (to be added to the
  manifest) — no runtime compile.

### 7.2 Stage 2 (later): IR → MSL directly
A new backend beside `SpirvBackend` emitting MSL text from AnyPS5 IR, for: fewer instructions
(no SPIR-V structurisation round trip), native Metal constructs (simdgroup functions, `device`
pointers for BDA, `raster_order_group`, texture atomics), exact control of argument-buffer layout,
and lowering of Metal-missing features in one place (f64 soft-float, 64-bit atomics, compute
derivatives, clock). Validated by differential compile: every shader compiled by both stages and
compared on synthetic inputs in a Metal unit-test harness on the Mac (compile-only until runs are
allowed, then compute-shader execution with synthetic buffers — not the game).

### 7.3 Feature gap table (SPIR-V capability → MSL)
| Capability | Metal | Plan |
|---|---|---|
| GroupNonUniform{Ballot,Shuffle,Arithmetic} | `simd_ballot`, `simd_shuffle*`, `simd_sum/prefix_*` (32 lanes) | wave64 uses AnyPS5's 2-lanes-per-invocation path |
| Float16, Int8, Int16, 8/16-bit storage | native | |
| Int64 | native `long/ulong` | |
| Int64Atomics (buffer) | only `atomic_min/max_explicit` on `device atomic_ulong` (Apple8+ macOS) | other ops: 32-bit CAS-loop emulation where the IR proves single-word halves suffice, else a per-address lock table; build-time error until done |
| Int64ImageEXT | `ulong` texture `atomic_min/max` | same restriction |
| 32-bit image atomics | MSL 3.1 texture atomics (`atomic_fetch_add_explicit`, …) | needs MSL ≥ 3.1 — reason for the version floor |
| Float64 | **none** | soft-f64 lowering (uint2) in IR; build error until done |
| PhysicalStorageBufferAddresses | `device T*` from `ulong` | supported by SPIRV-Cross |
| ShaderClockKHR | none | lower to a monotonically increasing per-invocation counter (only used for timing) |
| ComputeDerivativeGroupQuadsKHR | no implicit derivatives in kernels | lower to explicit gradients via `quad_shuffle` |
| FragmentShaderPixelInterlockEXT | raster order groups | |
| FragmentBarycentricKHR | `[[barycentric_coord]]` | |
| StencilExportEXT | `[[stencil]]` | |
| CullDistance | no cull distance output | emulate in mesh/vertex path (cull primitive when all vertices negative) |
| DenormPreserve / RoundingModeRTE | safe math mode | verify f16/f32 denorm handling on M5 |
| MinLod | `min_lod_clamp()` | |
| Geometry / Tessellation / MeshShadingEXT | §6.5–6.6 | |
| DotProductInput4x8Bit | expanded by SPIRV-Cross | |
| Image robustness (RDNA returns 0 OOB) | Metal OOB is undefined | explicit bounds guards emitted for image load/store |

---

## 8. Validation plan
1. **spirv-val** on every module (Vulkan 1.3 environment, as the recompiler targets) — in shaderc,
   hard failure.
2. **SPIRV-Cross conversion** with the fixed option set; any exception = hard failure with the
   module name.
3. **Sandbox syntax check**: `clang -fsyntax-only -std=c++17` with a Metal stdlib shim header
   (`shaderc/shim/`) that models the MSL types/functions SPIRV-Cross emits. It catches undeclared
   identifiers, wrong arities and type errors; it cannot check address spaces or Metal-specific
   semantic rules, so it is a pre-filter, not proof.
4. **On the Mac (compile-only, allowed)**: `xcrun -sdk macosx metal -std=metal3.1 -c` for every MSL
   file with `-Werror` for the internal kernels, `metallib` link, `metal-objdump` spot checks, then
   `MTLBinaryArchive` pre-warm of every pipeline descriptor in the manifest (creates PSOs, runs no
   draw).
5. **Metal API validation** (`MTL_DEBUG_LAYER=1`, `MTL_SHADER_VALIDATION=1`) on synthetic unit tests
   of MetalDevice (detile/retile kernels against the CPU reference, label ordering, argument-buffer
   encoding, indirect draws into an offscreen target) — these run only synthetic inputs, never the
   game. Later, the same layers on a real title.
6. **Differential**: the CPU reference of the swizzle equations (existing AnyPS5 tests) vs. the
   MSL detile kernel; stage-1 vs stage-2 shader outputs.
7. **Reviewer pass** (the independent-review rule) on each component against GFX_ARCH, this document and the
   Metal docs before it is marked done.

## 9. Work breakdown (milestones, each with evidence)
1. shaderc stage-1 tool + tests (this commit series) — evidence: test suite output.
2. Internal kernels (detile/retile/CMASK/fill/index-rewrite/ICB build) ported to MSL through
   shaderc; Mac compile; CPU-reference unit tests.
3. MetalDevice skeleton: device, queue, shared event, recorder, residency set, wrapped guest
   buffers, argument-buffer writer — unit-tested with synthetic compute dispatches.
4. Textures/render targets/depth/samplers/pipelines/render encoder policy.
5. Draw path: topologies, indirect, ICB, mesh, tessellation, GS emulation.
6. Presentation.
7. Metal SpirvTarget profile in the recompiler + harvester + full AOT build of the title's shaders
   with zero errors (validation ladder step 3).
8. Stage-2 IR→MSL backend.

## 10. Open questions to settle on the Mac (compile-only or synthetic tests)
- Wrapped-buffer behaviour on untouched/mprotected pages (§3.1).
- Separate depth + stencil attachments on macOS/M5 (§6.3): feature table says Apple2+; confirm with a synthetic render-pass test.
- Provoking vertex convention; programmable sample positions; viewport depth outside [0,1].
- f32/f16 denormal behaviour under safe math.
- Exact unique-sampler limit for argument buffers on Apple10 family.
- Which 64-bit atomics the M5 compiler accepts at MSL 3.1/3.2/4.0 (reports say min/max only).

## Sources
- Metal Feature Set Tables (2026-05 revision): 64-bit atomics (Apple8 macOS min/max on `ulong`
  buffers and textures; footnote on Apple9), texture atomics (Apple6+), mesh-grid limits —
  https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf
- Metal Shading Language Specification (MSL 3.1 texture atomics, mesh types) —
  https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf
- Report that the shipping compiler accepts only void `atomic_min/max_explicit` on
  `device atomic_ulong` — https://github.com/singhpratech/ArrowMetal/blob/main/docs/APPLE_REPORTS.md
- Mesh shader limits (256 vertices, 512 primitives, 16 KiB payload) — WWDC22 session 10162,
  https://developer.apple.com/videos/play/wwdc2022/10162
- Separate depth/stencil textures (allowed on iOS, not on macOS per ANGLE's Metal backend notes) —
  https://chromium.googlesource.com/angle/angle/+/HEAD/src/libANGLE/renderer/metal/doc/PackedDepthStencilSupport.md
- AnyPS5 behaviour: GFX_ARCH.md (revision 7181fe9).
