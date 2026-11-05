// Thin Metal layer (metal-cpp): device, queue, residency set, guest windows, batches with the fence
// chain, labels in the completion path, internal kernels, pipeline/sampler caches. All decisions are
// made by the tested platform-independent core (gfx/metal/core); this file only executes them.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_DEVICE_METALRUNTIME_HPP
#define ANYPS5_GFX_METAL_DEVICE_METALRUNTIME_HPP

#include "ArgumentBuffers.hpp"
#include "EncoderPolicy.hpp"
#include "FixedFunction.hpp"
#include "GuestMemoryMap.hpp"
#include "LabelTable.hpp"
#include "MemoryBudget.hpp"
#include "PipelineKeys.hpp"
#include "RenderTargets.hpp"
#include "VariantManifest.hpp"
#include <Metal/Metal.hpp>
#include <array>
#include <atomic>
#include <optional>
#include <span>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Metal {

// Owning reference to a metal-cpp object (release on destruction).
template <typename T>
class Ref {
public:
    Ref() = default;
    explicit Ref(T* object) : p(object) {}
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    Ref(Ref&& o) noexcept : p(o.p) { o.p = nullptr; }
    Ref& operator=(Ref&& o) noexcept {
        if (this != &o) {
            reset();
            p = o.p;
            o.p = nullptr;
        }
        return *this;
    }
    ~Ref() { reset(); }
    void reset() {
        if (p != nullptr) p->release();
        p = nullptr;
    }
    T* get() const { return p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }

private:
    T* p = nullptr;
};

struct DeviceFacts {
    std::string name;
    bool apple10 = false;          // M5 (feature set tables "Apple10")
    bool apple7 = false;
    std::uint64_t maxBufferLength = 0;
    std::uint64_t recommendedMaxWorkingSetSize = 0;
    std::uint64_t physicalMemory = 0;
};

class MetalRuntime {
public:
    // `internalLibrary`: path of the backend's own metallib (kernels/*.metal built with the same flags
    // as guest shaders: -fpreserve-invariance, safe math). `manifestPath`: variants.json beside the
    // game metallib(s).
    MetalRuntime(const std::string& internalLibrary, const std::string& manifestPath);
    ~MetalRuntime();
    MetalRuntime(const MetalRuntime&) = delete;
    MetalRuntime& operator=(const MetalRuntime&) = delete;

    const DeviceFacts& Facts() const { return facts; }
    MTL::Device* Device() const { return device.get(); }
    MTL::CommandQueue* Queue() const { return queue.get(); }
    MTL::Library* InternalLibrary() const { return internal.get(); }
    // Presentation of a drawable at this point of the open batch (closes the open encoder first).
    void PresentDrawable(MTL::Drawable* drawable);
    // Device error of a completed batch (empty when none): device loss, GPU page fault.
    std::string DeviceError() const;

    // Guest memory (§3.1): registration and per-batch working set.
    MappingDiff UpdateGuestMappings(std::span<const GuestRange> ranges, std::uint64_t generation);
    // A GPU reference by the open batch; wraps the window on first use. nullopt: not GPU mapped.
    std::optional<GuestReference> ReferenceGuest(std::uint64_t address, std::uint64_t bytes);
    MTL::Buffer* WindowBuffer(std::uint64_t window) const;
    GuestMemoryMap& Guest() { return guest; }
    LabelTable& Labels() { return labels; }

    // Batches (§5.1): one open command buffer; Submit commits it with its residency plan, signals the
    // shared event with its serial and runs its completion actions (labels, writer notes) on completion.
    std::uint64_t OpenSerial() const { return openSerial; }
    std::uint64_t CompletedSerial() const;
    bool BatchOpen() const { return static_cast<bool>(commandBuffer); }
    std::uint64_t Submit();
    // Wait until batch `serial` completed (CPU blocks on the MTLSharedEvent). False on device loss.
    bool Wait(std::uint64_t serial);
    // Waits for an already submitted batch WITHOUT running completion actions and without touching the
    // open batch, so it may run without the GPU mutex (VulkanDevice::WaitRecorded contract). False on
    // device loss.
    bool WaitSignaled(std::uint64_t serial) const;
    std::uint64_t LastSubmittedSerial() const { return openSerial - 1; }
    // Bytes in the per-batch shared staging ring, released when the open batch completes (argument
    // buffers, shader data, BDA tables, label payloads). Back-pressure submits and waits; never grows.
    struct Staging {
        std::byte* cpu;
        std::uint64_t gpuAddress;
        MTL::Buffer* buffer;
        std::uint64_t offset;
    };
    Staging Stage(std::uint64_t bytes);
    // More than half the ring in use: callers submit the open batch at a safe point (before staging a
    // dispatch) so one dispatch's slices never straddle a mid-build submit.
    bool StagingNearlyFull() const { return stagingRing->Used() > stagingRing->Capacity() / 2; }
    // A private device buffer of at least `bytes` for the open batch (LDS above 32 KiB per workgroup):
    // reused across batches, a smaller one is parked until the batches using it completed.
    MTL::Buffer* Scratch(std::uint64_t bytes);
    // A private buffer used only by the open batch (detile/retile linear staging of the texture cache),
    // released when that batch completed. Bound directly (setBuffer / blits), so no residency entry.
    // Counted against BudgetPlan::transients (GX-TRANSIENT-BUDGET): back-pressure waits for older batches holding
    // transients, never the open one.
    MTL::Buffer* Transient(std::uint64_t bytes);
    // The open batch holds over half the transient budget: callers submit it at a safe point (with StagingNearlyFull).
    bool TransientsNearlyFull() const { return transientBudget.NearlyFull(openSerial); }
    std::uint64_t TransientBytesInFlight() const { return transientBudget.InFlight(); }
    // Host textures reached through argument buffers (gpuResourceID) must be in the residency set.
    // Remove only allocations no unfinished batch references. Both mark the set dirty; Submit commits it before
    // the batch's command buffer (APS5_RESIDENCY_COMMIT_EAGER=1: commit at every call).
    void AddResident(MTL::Allocation* allocation);
    void RemoveResident(MTL::Allocation* allocation);
    const VariantManifest& Manifest() const { return manifest; }
    // GX-LIVE-SHADERS (APS5_LIVE_SHADERS=1): queue a variant the AOT manifest lacks for a background compile
    // (anyps5-shaderc SPIR-V -> MSL, then MTLDevice newLibraryWithSource). Until it lands the caller keeps
    // skipping the draw/dispatch (best-effort mode); afterwards Manifest().Find(key) returns it. Each key is
    // queued once. False when live compilation is off.
    bool RequestLiveVariant(std::uint64_t key, std::span<const std::uint32_t> words);
    // Runs at the start of Submit while a batch is open, before its encoder closes (GX-RT-HOST: MetalTextures
    // writes rendered colour targets back into the batch). Not re-entered; null removes it.
    void SetBeforeSubmit(std::function<void()> hook) { beforeSubmit = std::move(hook); }
    // GX-RT-RESIDENT: runs at every encoder acquisition (Compute/Blit/RenderEncoder) with the encoder's uses, before
    // the encoder is opened, so work it records (the write-back of a parked render target the uses read or store
    // over) lands in record order ahead of them. Not re-entered by the encoders it acquires itself; null removes it.
    void SetBeforeGuestUses(std::function<void(const std::vector<ResourceUse>&)> hook) { beforeGuestUses = std::move(hook); }
    // GX-LABEL-WB-ORDER on/off: a label published outside Submit first runs the before-submit hook (eager write-backs).
    // Resident targets need no write-back before a label: they are guarded before their batch is committed.
    void SetLabelWriteBackOrder(bool on) { labelWriteBackOrder = on; }
    // GX-RT-REMARK: runs at the end of BindRenderTargets with the draw's attachment handles, after the render encoder was
    // acquired (every label flush, write-back or other encoder that acquisition recorded is behind it) and before the
    // caller encodes the draw. It records nothing (MetalTextures re-marks targets written back since their provision).
    void SetAfterRenderTargets(std::function<void(const std::array<std::uint64_t, 10>&)> hook) { afterRenderTargets = std::move(hook); }
    // GX-BATCH-WHY: MetalTextures reports every render-target write-back it records; counted by where it lands (the
    // batch-end flush of Submit, the GX-LABEL-WB-ORDER flush ahead of a mid-batch label, anything else) in [batch-end].
    void NoteTargetWriteBack();
    // APS5_TRACE_RT_HAZARDS (MetalTextures::traceEagerHazards): a precise guest use over an un-written-back target.
    void NoteEagerTargetHazard(bool write) { ++(write ? stats.hazardWrites : stats.hazardReads); }
    // GX-LABEL-KERNEL: the label kernel was built (tests; false before the first flush or when it could not be built).
    bool LabelKernelBuilt() const { return static_cast<bool>(labelPipeline); }
    void Reap();  // run completion actions of finished batches on this thread
    void AfterBatch(std::function<void()> action);  // completion action of the open batch

    // Encoders, driven by EncoderPolicy steps.
    MTL::ComputeCommandEncoder* ComputeEncoder(const std::vector<ResourceUse>& uses);
    MTL::BlitCommandEncoder* BlitEncoder(const std::vector<ResourceUse>& uses);
    // `textures`: [0..7] colour, [8] depth, [9] stencil, [10..17] MSAA resolve of colour 0..7.
    MTL::RenderCommandEncoder* RenderEncoder(const RenderPassKey& key, const std::vector<ResourceUse>& uses, const std::array<MTL::Texture*, 18>& textures, const std::array<std::uint64_t, 18>* guestAddresses = nullptr);
    // Render-target binding (GX-DRAW-RT): the render encoder of a draw whose CB/DB targets were planned by
    // PlanRenderTargets. `handles`/`textures`: [0..7] colour by slot, [8] depth, [9] stencil (ignored when
    // packed), the host textures the caller provisioned for the plan's attachments. Records the plan's
    // metadata expansion, notes its clears, then continues the open pass when the key is unchanged or
    // begins a new one (RenderEncoder).
    MTL::RenderCommandEncoder* BindRenderTargets(const RenderTargetPlan& plan, const std::array<std::uint64_t, 10>& handles, const std::array<MTL::Texture*, 10>& textures, const std::vector<ResourceUse>& uses);
    // The open render encoder (null: none open). RHI-P3f diagnostics: did a draw begin an encoder?
    MTL::RenderCommandEncoder* OpenRenderEncoder() const { return render; }
    // rhix3 GX-RHI-STATE-SKIP: advances whenever someone other than the last setter may have changed the open render
    // encoder's state: a new render encoder, a PM4 draw's state (VulkanDevice::Draw calls NoteRenderState). A native draw
    // that set the state at the same epoch on the same encoder need not set it again.
    std::uint64_t RenderStateEpoch() const { return renderStateEpoch; }
    void NoteRenderState() { ++renderStateEpoch; }
    void CloseEncoder();
    void NoteClear(std::uint64_t texture, const ClearValue& value) { policy.NoteClear(texture, value); }
    void NoteDiscard(std::uint64_t texture) { policy.NoteDiscard(texture); }

    // Guest-memory fill with a 16-byte pattern (kernel anyps5_fill_pattern16) and buffer copy (blit).
    bool Fill(std::uint64_t address, std::uint64_t bytes, std::span<const std::uint32_t, 4> pattern);
    bool Copy(std::uint64_t destination, std::uint64_t source, std::uint64_t bytes);
    // A label recorded in the open batch: stored by the GPU into the window. GX-LABEL-COALESCE: the store is
    // queued (payload staged now) and emitted as blit copies of ONE encoder at the end of the batch (Submit,
    // after the before-submit write-backs), or earlier, right before the first encoder acquisition whose guest
    // uses overlap the label's bytes. A label used to be its own blit encoder at its record position, which ended
    // the open render pass (~620 of 904 passes in the q3 gameplay frame follow a non-draw encoder with an
    // unchanged pass key). APS5_NO_LABEL_COALESCE=1 restores the immediate blit.
    bool StoreLabel(std::uint64_t address, std::span<const std::byte> bytes);
    // GX-OCCLUSION-REAL: a label whose bytes a GPU buffer holds once the work recorded before it ran (a query image of
    // the visibility buffer). Queued and flushed exactly like StoreLabel (same order, same blit per label); the source
    // is read by the GPU at the label's position in the stream, never on the CPU.
    bool StoreLabelFrom(std::uint64_t address, MTL::Buffer* source, std::uint64_t sourceOffset, std::uint64_t bytes);
    // GX-OCCLUSION-REAL: a label of `bytes` (staged now) whose 8 bytes at `patchAt` are instead copied by the GPU from
    // `source` + `sourceOffset` (a visibility counter). Queued and flushed like StoreLabel; the three copies are disjoint
    // and recorded in the label's one blit encoder.
    bool StoreLabelPatched(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t patchAt, MTL::Buffer* source, std::uint64_t sourceOffset);

    // GX-OCCLUSION-REAL: Metal visibility results. Enable creates the shared visibility-result buffer (`bytes` long,
    // hazard-tracked so a blit reading it is ordered behind the render passes that counted into it, on top of the
    // fence chain; at most 256 KiB, Metal wraps larger visibility offsets: GX-OCCLUSION-OFFSET); from then on every render
    // pass descriptor gets it with MTLVisibilityResultTypeAccumulate (a pass
    // adds to the values already there, so a query spanning several encoders or command buffers sums by itself).
    // CountVisibility sets the counting offset of the open render encoder for the draws encoded next (nullopt:
    // disabled); it is a no-op when the mode already matches. New encoders start disabled.
    void EnableVisibilityResults(std::uint64_t bytes);
    MTL::Buffer* VisibilityBuffer() const { return visibility.get(); }
    void CountVisibility(std::optional<std::uint64_t> offset);
    // APS5_OCCLUSION_ZERO_AS_VISIBLE: records a one-thread compute pass (ordered behind the passes that counted, ahead of
    // any later blit reading the buffer) that rewrites the 8-byte counter at `offset` to `replacement` when it holds
    // exactly `zero` (the preset `ready | 0`). False when the kernel could not be built.
    bool RewriteVisibilityZero(std::uint64_t offset, std::uint64_t zero, std::uint64_t replacement);
    // Diagnostic (APS5_OCCLUSION_TRACE): copies guest ranges with blits recorded now (behind everything recorded so
    // far, so a draw's inputs as the GPU sees them right after it) into a shared buffer; `done` gets the bytes when the
    // batch completed (run by Reap). Ranges that are not GPU mapped come back empty. Ends the open encoder.
    void ReadBackGuest(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges, std::function<void(std::vector<std::vector<std::byte>>)> done);

    // Pipelines (§2, §7.1): AOT functions only, cached by key.
    MTL::ComputePipelineState* ComputePipeline(const ComputePipelineKey& key, const ShaderVariant* variant, const char* internalName, std::string_view entry = {});
    // An internal kernel (backend metallib) specialised with uint function constants 0..n-1 (the detile
    // kernels' 22 constants); cached with the guest pipelines under InternalKernelKey(name).
    MTL::ComputePipelineState* InternalPipeline(const char* name, std::span<const std::uint32_t> constants);
    MTL::RenderPipelineState* RenderPipeline(const RenderPipelineKey& key, const ShaderVariant& vertexOrMesh, const ShaderVariant* object, const ShaderVariant* fragment);
    MTL::DepthStencilState* DepthStencil(const DepthStencilKey& key);
    MTL::SamplerState* Sampler(const SamplerDescription& description);
    const Placeholders& ArgumentPlaceholders() const { return placeholders; }

    // APS5_GPU_PASS_TIMING=1 (GX-GPU-PASS; APS5_PROFILE_PASS=1 is the older name): per-encoder GPU time from
    // MTLCounterSampleBuffer stage-boundary timestamps, attributed to kind, category, attachments and dominant tag, one
    // [gpu-pass] report per APS5_GPU_PASS_INTERVAL_S (10) s per guest flip (MetalRuntime.cpp PassProfiler has the
    // details and the APS5_GPU_PASS_SPLIT modes). PassTag labels the GPU work of the next encoder acquisition (consumed
    // by it). No effect and no cost when the variables are unset (callers test PassProfiling() before building a tag).
    bool PassProfiling() const { return passProfiler != nullptr; }
    void PassTag(std::string tag) {
        if (passProfiler) nextPassTag = std::move(tag);
    }
    // The tag of render-encoder acquisitions that come without a PassTag until it is cleared with {} (RHI-native draws,
    // whose shader keys MetalDevice does not see).
    void PassRenderTag(std::string tag) {
        if (passProfiler) renderPassTag = std::move(tag);
    }
    // The open report window (tests). Category names: writeback detile clear-meta label-fill depth-prepass base-pass
    // lighting post ui compute present other; pass keys as in the report's passes table.
    struct PassTimingTotals {
        std::uint64_t batches = 0, encoders = 0, sampled = 0, unsampled = 0, invalid = 0, sampleBuffers = 0;
        double busyMs = 0, spanMs = 0, unionMs = 0;
        std::map<std::string, double> categoryMs;
        std::map<std::string, std::uint64_t> categoryEncoders, passEncoders;
    };
    PassTimingTotals PassTimingSnapshot() const;
    void PassTimingReport();  // prints the open window's [gpu-pass] report now and starts the next window
    // APS5_GPU_CAPTURE_AT=<flip> or APS5_GPU_CAPTURE_FILE=<trigger file> (GX-GPU-CAPTURE): one frame into
    // $APS5_GPU_CAPTURE_DIR/frame-<flip>.gputrace (needs MTL_CAPTURE_ENABLED=1 at launch; MetalRuntime.cpp GpuCapture).
    static bool GpuCaptureWanted();

    std::uint64_t ResidentGuestBytes() const { return guest.ResidentBytes(); }
    void SetGuestBudget(std::uint64_t bytes) { guestBudget = bytes; }

private:
    struct Batch {
        std::uint64_t serial;
        std::vector<std::function<void()>> completions;
        std::vector<Ref<MTL::Buffer>> retiredWraps;  // released after the batch completed
        std::vector<Ref<MTL::Buffer>> transients;    // Transient() buffers of this batch
    };
    MTL::Function* function(const ShaderVariant& variant, const std::vector<FunctionConstant>& constants, std::string_view entry = {});
    MTL::Function* internalFunction(const char* name);
    void beginBatchIfNeeded();
    void applyStep(const EncodeStep& step);
    MTL::Fence* fenceFor(std::uint64_t encoder);
    void createPlaceholders();
    void onCompleted(std::uint64_t serial);
    struct PassProfiler;
    struct GpuCapture;
    std::string takePassTag(const char* fallback);

    DeviceFacts facts;
    Ref<MTL::Device> device;
    Ref<MTL::CommandQueue> queue;
    Ref<MTL::ResidencySet> residency;
    std::atomic<bool> residencyDirty{false};  // AddResident/RemoveResident changes not yet committed (committed by Submit)
    Ref<MTL::SharedEvent> event;
    Ref<MTL::Library> internal;
    std::vector<Ref<MTL::Library>> libraries;
    VariantManifest manifest;
    // GX-LIVE-SHADERS: one library per run-time compiled variant (index - VariantManifest::kLiveLibraryBase).
    struct LiveCompiler;
    std::unique_ptr<LiveCompiler> live;
    MTL::Library* libraryFor(std::uint32_t index);
    std::string libraryName(std::uint32_t index) const;
    void liveWorker();

    GuestMemoryMap guest;
    std::unordered_map<std::uint64_t, Ref<MTL::Buffer>> wraps;  // window id -> NoCopy wrap
    std::uint64_t guestBudget;
    LabelTable labels;

    EncoderPolicy policy;
    std::vector<Ref<MTL::Fence>> fences;  // ring indexed by encoder id
    MTL::CommandBuffer* commandBuffer = nullptr;  // autoreleased-free: retained explicitly
    MTL::ComputeCommandEncoder* compute = nullptr;
    MTL::BlitCommandEncoder* blit = nullptr;
    MTL::RenderCommandEncoder* render = nullptr;
    std::uint64_t renderStateEpoch = 1;
    std::uint64_t openSerial = 1;
    std::uint64_t lastEncoderOfBatch = 0;
    std::unique_ptr<Batch> open;
    std::unordered_map<std::uint64_t, std::vector<Ref<MTL::Buffer>>> transientPool;
    std::uint64_t transientPoolBytes = 0;

    mutable std::mutex completionMutex;
    std::condition_variable callbacksFinished;
    std::uint64_t pendingCallbacks = 0;
    std::deque<std::unique_ptr<Batch>> inFlight;
    std::vector<std::uint64_t> finishedSerials;
    std::atomic<std::uint64_t> completed{0};
    std::unordered_map<std::uint64_t, std::uint64_t> lastEncoderOf;  // serial -> last encoder id

    LruCache<ComputePipelineKey, Ref<MTL::ComputePipelineState>> computePipelines{4096};
    LruCache<RenderPipelineKey, Ref<MTL::RenderPipelineState>> renderPipelines{8192};
    std::unordered_map<std::uint64_t, Ref<MTL::DepthStencilState>> depthStencils;
    std::vector<std::pair<SamplerDescription, Ref<MTL::SamplerState>>> samplers;
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> samplerIndex;
    Ref<MTL::Buffer> staging;              // shared per-batch ring (Stage)
    Ref<MTL::Buffer> scratch;              // private LDS-overflow buffer (Scratch)
    std::unique_ptr<RingAllocator> stagingRing;
    TransientBudget transientBudget{TransientBudgetBytes};  // GX-TRANSIENT-BUDGET (sized from PlanBudget in the constructor)
    std::uint64_t transientOverBudgetReported = 0;          // last batch whose over-budget transients were reported
    std::string deviceError;               // first command-buffer error (device loss, page fault)
    std::function<void()> beforeSubmit;    // SetBeforeSubmit
    bool inBeforeSubmit = false;
    std::function<void(const std::vector<ResourceUse>&)> beforeGuestUses;  // SetBeforeGuestUses
    bool inBeforeGuestUses = false;
    bool labelWriteBackOrder = true;
    std::function<void(const std::array<std::uint64_t, 10>&)> afterRenderTargets;  // SetAfterRenderTargets
    void runBeforeGuestUses(const std::vector<ResourceUse>& uses);
    Ref<MTL::Buffer> placeholderBuffer;
    Ref<MTL::SamplerState> placeholderSampler;
    std::vector<Ref<MTL::Texture>> placeholderTextures;
    Placeholders placeholders;
    std::shared_ptr<PassProfiler> passProfiler;  // APS5_GPU_PASS_TIMING / APS5_PROFILE_PASS only
    std::string nextPassTag;                     // PassTag, consumed by the next encoder acquisition
    std::string renderPassTag;                   // PassRenderTag
    std::unique_ptr<GpuCapture> gpuCapture;      // APS5_GPU_CAPTURE_AT / APS5_GPU_CAPTURE_FILE only

    // GX-LABEL-COALESCE: label stores of the open batch not yet encoded.
    struct PendingLabel {
        Staging slice;
        std::uint64_t address;
        std::uint64_t bytes;
        MTL::Buffer* patch = nullptr;  // StoreLabelPatched: 8 bytes at patchAt come from patch + patchOffset
        std::uint64_t patchAt = 0, patchOffset = 0;
    };
    void encodeLabel(MTL::BlitCommandEncoder* encoder, const PendingLabel& label, MTL::Buffer* window, std::uint64_t windowOffset);
    std::vector<PendingLabel> pendingLabels;
    bool queueLabel(const PendingLabel& label, const char* note);
    Ref<MTL::Buffer> visibility;                   // GX-OCCLUSION-REAL visibility-result buffer (EnableVisibilityResults)
    static constexpr std::uint64_t VisibilityOff = ~0ull;
    static constexpr std::uint64_t VisibilityOffsetLimit = 256ull << 10u;  // Metal wraps visibility offsets here (Apple GPUs)
    std::uint64_t renderVisibility = VisibilityOff;  // counting offset applied to the open render encoder
    Ref<MTL::ComputePipelineState> visibilityZeroPipeline;  // RewriteVisibilityZero (built from source on first use)
    bool visibilityZeroFailed = false;
    bool flushingLabels = false;
    // Why the next mid-batch label flush happens (GX-BATCH-WHY): which kind of guest use overlapped a queued label.
    enum class LabelConflict : std::uint8_t { None, Precise, BroadRead, BroadWrite };
    LabelConflict labelsConflict(const std::vector<ResourceUse>& uses);
    void flushPendingLabels(LabelConflict cause = LabelConflict::None);
    void noteLabelWithoutWrap(std::uint64_t address, std::uint64_t bytes, std::uint64_t window);  // GX-RT-NATIVE
    // GX-LABEL-KERNEL: every label of one flush stored by ONE single-thread compute dispatch, in queue order with a
    // device-scope fence after each label (the copies of one blit encoder are unordered; one blit encoder per label was
    // ~4.6% of the CP thread at ~17 labels per batch). False when the kernel is unavailable or a label is not
    // dword-shaped: the caller then encodes the per-label blits. APS5_NO_LABEL_KERNEL=1 always uses the blits.
    bool encodeLabelsByKernel(const std::vector<PendingLabel>& queued);
    Ref<MTL::ComputePipelineState> labelPipeline;
    bool labelPipelineFailed = false;
    // GX-BATCH-WHY counters (recording thread, under the GPU mutex like everything else here), one line per 10 s.
    struct BatchStats {
        std::array<std::uint64_t, 32> ends{};  // by BatchEnd (MetalWorkCounter.hpp)
        std::uint64_t batches = 0, empty = 0;
        std::uint64_t labelsQueued = 0, labelsMerged = 0, labelsAtSubmit = 0, submitFlushes = 0, labelsMidBatch = 0;
        std::array<std::uint64_t, 4> midFlushes{};  // by LabelConflict (None = immediate / other)
        std::uint64_t broadReadsSkipped = 0, labelEncoders = 0, labelDispatches = 0;
        std::uint64_t writeBacksAtSubmit = 0, writeBacksBeforeLabels = 0, writeBacksOther = 0, orderFlushes = 0;
        std::uint64_t hazardReads = 0, hazardWrites = 0;  // APS5_TRACE_RT_HAZARDS
        std::uint64_t windowStartNs = 0;
    };
    BatchStats stats;
    void countBatchEnd(bool empty);
};

}

#endif
