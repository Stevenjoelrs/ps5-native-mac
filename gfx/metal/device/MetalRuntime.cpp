// SPDX-License-Identifier: GPL-2.0-only
#include "PassDump.hpp"
#include "MetalRuntime.hpp"
#include "MetalCompletions.hpp"
#include "MetalWorkCounter.hpp"
#include "MetalReadGuard.hpp"
#include "Telemetry.hpp"
#include "GuestWriteTrace.hpp"
#include <atomic>
#include <bit>
#include "Common.hpp"
#include <Foundation/Foundation.hpp>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <chrono>
#include <objc/message.h>
#include <objc/runtime.h>
#include <cinttypes>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/qos.h>
#include <sys/wait.h>
#include <cerrno>
#include <thread>
#include <unordered_set>
extern char** environ;

namespace AgcDriver::Metal {

namespace {

thread_local bool g_labelFlushInSubmit = false;  // GX-ZEROPM4-TRACE: flushPendingLabels called from Submit (after the write-backs)

constexpr std::size_t FenceRing = 64;
// Argument buffers + shader data (RuntimeAbi::ShaderData is ~14 KiB) of every dispatch/draw of a batch.
constexpr std::uint64_t StagingBytes = 64ull << 20;
// Batches unused this long leave the residency set even under budget (serial-based idle threshold).
constexpr std::uint64_t IdleBatches = 1024;
constexpr std::uint64_t TransientPoolLimit = 256ull << 20;

bool TransientPoolEnabled() {
    static const bool enabled = std::getenv("APS5_NO_TRANSIENT_POOL") == nullptr;
    return enabled;
}

// GX-LABEL-MERGE: a queued label whose bytes the NEXT queued label covers is dropped at flush time (APS5_NO_LABEL_MERGE=1
// keeps every store). Both are stored back to back at the flush point with nothing recorded between them, so only the
// later value can ever be observed for long: the title's 256-byte zero-fill of an occlusion block is followed by the
// block itself. Only adjacent pairs: A1 B1 A2 must keep A1, or a reader that saw B1 could read A's value from before A1.
bool LabelMergeOn() {
    static const bool on = std::getenv("APS5_NO_LABEL_MERGE") == nullptr;
    return on;
}
// GX-LABEL-KERNEL (MetalRuntime::encodeLabelsByKernel). APS5_NO_LABEL_KERNEL=1: one blit encoder per label as before.
bool LabelKernelOn() {
    static const bool on = std::getenv("APS5_NO_LABEL_KERNEL") == nullptr;
    return on;
}
// GX-LABEL-BROAD-READS (opt-in, APS5_LABEL_BROAD_READS=skip): a whole-window READ use (the BDA table of a mesh / BDA draw:
// "may read anything in this window", no bytes named) does not flush the queued labels mid-batch. A BDA shader that
// really loads a label's bytes in the same batch would then read the value from before the label. Default: flush.
bool SkipBroadLabelReads() {
    static const bool on = [] {
        const char* v = std::getenv("APS5_LABEL_BROAD_READS");
        return v != nullptr && std::strcmp(v, "skip") == 0;
    }();
    return on;
}
// GX-BATCH-WHY: one [batch-end] line per 10 s.
bool BatchEndReportOn() {
    static const bool on = std::getenv("APS5_TRACE_BATCH_ENDS") != nullptr || std::getenv("APS5_PROFILE_GPU") != nullptr || std::getenv("APS5_PROFILE_DRAW") != nullptr;
    return on;
}

constexpr const char* LabelKernelSource = R"(
#include <metal_stdlib>
using namespace metal;
// GX-LABEL-KERNEL: ONE thread stores every label of a flush in queue order; a device-scope fence after each label orders
// its stores before the next label's (a blit encoder's copies are unordered on untracked resources).
struct LabelOp { device uint* dst; device const uint* src; uint dwords; uint fence; };
kernel void anyps5_label_store(constant LabelOp* ops [[buffer(0)]], constant uint& count [[buffer(1)]], device const uint* tracked [[buffer(2)]]) {
    for (uint i = 0; i < count; ++i) {
        device uint* d = ops[i].dst;
        device const uint* s = ops[i].src;
        const uint n = ops[i].dwords;
        for (uint k = 0; k < n; ++k) d[k] = s[k];
        if (ops[i].fence != 0) atomic_thread_fence(mem_flags::mem_device, memory_order_seq_cst, thread_scope_device);
    }
}
)";
// The kernel's LabelOp: two GPU addresses, the dword count and whether a fence follows (the label's last op).
struct LabelOp {
    std::uint64_t dst;
    std::uint64_t src;
    std::uint32_t dwords;
    std::uint32_t fence;
};
static_assert(sizeof(LabelOp) == 24, "LabelOp must match the MSL struct (two device pointers, two uints)");
constexpr std::size_t LabelOpsPerDispatch = 4096 / sizeof(LabelOp);  // setBytes limit

std::atomic<std::uint64_t> g_submittedSerial{0};  // BatchesInFlight
std::atomic<std::uint64_t> g_completedSerial{0};

NS::String* Str(const std::string& s) { return NS::String::string(s.c_str(), NS::UTF8StringEncoding); }

std::string ErrorText(NS::Error* error) {
    if (error == nullptr) return "unknown error";
    auto* d = error->localizedDescription();
    return d != nullptr ? std::string(d->utf8String()) : "unknown error";
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    Require(static_cast<bool>(in), "cannot open " + path);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

std::string DirectoryOf(const std::string& path) {
    const auto slash = path.find_last_of('/');
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

std::uint64_t SamplerHash(const SamplerDescription& s) {
    Fnv1a64 h;
    h.U32(static_cast<std::uint32_t>(s.minFilter));
    h.U32(static_cast<std::uint32_t>(s.magFilter));
    h.U32(static_cast<std::uint32_t>(s.mipFilter));
    h.U32(static_cast<std::uint32_t>(s.s));
    h.U32(static_cast<std::uint32_t>(s.t));
    h.U32(static_cast<std::uint32_t>(s.r));
    h.U32(s.maxAnisotropy);
    h.U32(s.compare ? 1u : 0u);
    h.U32(static_cast<std::uint32_t>(s.compareFunction));
    h.F32(s.lodMinClamp);
    h.F32(s.lodMaxClamp);
    h.U32(static_cast<std::uint32_t>(s.borderColor));
    h.U32(s.normalizedCoordinates ? 1u : 0u);
    h.F32(s.lodBias);
    h.U32(static_cast<std::uint32_t>(s.reductionMode));
    return h.value;
}

// Review G-1: commandBufferWithDescriptor, the encoder factories, renderPassDescriptor and NSString
// constructors return autoreleased objects. The recording threads (guest GPU workers) are long-lived
// pthreads with no run-loop pool, so without a local pool every batch's command buffer, encoders and
// pass descriptor stay in the thread's implicit pool until the thread exits (unbounded growth). Each
// factory call runs inside its own pool; what must outlive it is retained explicitly.
struct LocalPool {
    NS::AutoreleasePool* pool = NS::AutoreleasePool::alloc()->init();
    LocalPool() = default;
    LocalPool(const LocalPool&) = delete;
    LocalPool& operator=(const LocalPool&) = delete;
    ~LocalPool() { pool->release(); }
};

constexpr MTL::ResourceOptions GuestWrapOptions = MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked | MTL::ResourceCPUCacheModeDefaultCache;

}

// APS5_GPU_PASS_TIMING=1 (GX-GPU-PASS): GPU time per encoder from MTLCounterSampleBuffer timestamps sampled at stage
// boundaries (Apple GPUs support stage-boundary sampling only, not draw / dispatch / blit boundaries): compute and blit
// encoders record their start and end, render encoders the start and end of the vertex and of the fragment stage. Every
// encoder is attributed to its kind, its category (our translation work: write-backs, detiles, clears / metadata, labels;
// the guest's: depth prepass, base pass, lighting, post, UI, compute), its attachments (render) and its dominant tag (the
// most frequent PassTag of its acquisitions: VS/PS or CS variant key and MSL entry). One [gpu-pass] report per
// APS5_GPU_PASS_INTERVAL_S (10) seconds, per guest flip. APS5_PROFILE_PASS=1 is the older name (default split: tag).
//
// Samples: one ring over a fixed set of sample buffers. Metal caps a buffer at 32 KiB (4096 timestamps) and a process at
// 32 sample buffers on M-series (newCounterSampleBuffer then fails), so the buffers are made once and shared by every
// batch; a batch takes the next ring positions and frees them when its completion handler resolved them (in-order).
// A full ring (the GPU too far behind) leaves encoders unsampled; the report counts them. A sample that was not written
// this time (stale value of an earlier batch, 0, MTLCounterErrorValue) is rejected: every timestamp of a batch is later
// than the GPU timestamp taken when it was submitted.
//
// Encoder splits (APS5_GPU_PASS_SPLIT): cat (default) ends an open compute / blit encoder when the next acquisition's
// category differs, so our translation work never shares an encoder with guest work; tag (APS5_PROFILE_PASS's) ends it
// at every new tag (exact per-dispatch compute times, more encoders); none never splits (the unprofiled encoder stream;
// a mixed encoder goes to its dominant tag). Render encoders are never split.
struct MetalRuntime::PassProfiler {
    static constexpr std::uint64_t BufferSamples = 4096;  // Metal: 8 B .. 32 KiB of timestamps per sample buffer
    static constexpr std::uint64_t Unsampled = UINT64_MAX;
    enum class Split : std::uint8_t { Category, Tag, None };
    enum Category : std::uint8_t { WriteBack, Detile, ClearMeta, LabelFill, DepthPrepass, BasePass, Lighting, Post, Ui, Compute, Present, Other, CategoryCount };
    static constexpr std::array<const char*, CategoryCount> CategoryName{"writeback", "detile", "clear-meta", "label-fill", "depth-prepass", "base-pass",
                                                                         "lighting", "post", "ui", "compute", "present", "other"};
    static constexpr bool Ours(std::size_t c) { return c <= LabelFill; }  // translation work recorded by the backend itself

    struct Encoder {
        std::uint64_t base = Unsampled;  // ring position of the first sample
        std::uint32_t ops = 0;           // acquisitions: draws, dispatches, copies
        std::uint32_t target = 0;        // render: interned attachment description
        char kind = 'c';                 // 'c' compute, 'b' blit, 'r' render
        std::uint8_t colours = 0;
        bool depth = false, hdr = false, display = false;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> tags;  // interned tag -> acquisitions
        void add(std::uint32_t tag) {
            ++ops;
            for (auto i = tags.size(); i-- > 0;)
                if (tags[i].first == tag) {
                    ++tags[i].second;
                    return;
                }
            tags.emplace_back(tag, 1);
        }
    };
    struct BatchRec {
        std::uint64_t ringBegin = 0, ringEnd = 0;
        MTL::Timestamp submitGpu = 0;
        std::vector<Encoder> encoders;
    };
    struct Agg {
        std::uint64_t n = 0, ops = 0, ticks = 0, maxTicks = 0;
        double share = 0;  // sum of the dominant tag's share of the encoder's acquisitions
        void add(std::uint64_t t, std::uint64_t o, double s) {
            ++n;
            ops += o;
            ticks += t;
            maxTicks = std::max(maxTicks, t);
            share += s;
        }
    };
    struct Estimate {
        double ticks = 0;
        std::uint64_t ops = 0, encoders = 0;
    };

    MTL::Device* device = nullptr;
    std::vector<MTL::CounterSampleBuffer*> buffers;  // the ring; fixed after Create
    Split split = Split::Category;
    double intervalMs = 10000.0;
    std::size_t top = 25;
    // Recording thread (callers hold the GPU mutex).
    std::unique_ptr<BatchRec> open;
    std::uint64_t head = 0;
    std::unordered_map<std::string, std::uint32_t> ids;
    std::uint32_t openTag = 0;
    std::uint8_t openCategory = Other;
    std::atomic<std::uint64_t> tail{0};      // oldest ring position a submitted batch still owns
    std::atomic<std::uint64_t> ringFull{0};  // encoders left unsampled because the ring was full
    // Completion handlers (and interning).
    mutable std::mutex m;
    std::vector<std::string> names;
    std::vector<std::uint8_t> tagCategory;
    std::map<std::uint64_t, std::uint64_t> live;  // ring begin -> end of the submitted batches not completed
    std::uint64_t submittedEnd = 0;
    std::uint64_t batches = 0, encoders = 0, sampled = 0, unsampled = 0, invalid = 0, spanTicks = 0, unionTicks = 0;
    double busyMs = 0, maxBatchMs = 0;
    std::array<Agg, 3> byKind{};
    std::array<Agg, CategoryCount> byCategory{};
    std::unordered_map<std::string, Agg> byGroup, byPass;
    std::unordered_map<std::uint64_t, Estimate> byShader;  // kind << 32 | tag
    std::chrono::steady_clock::time_point windowWall;
    MTL::Timestamp windowGpu = 0;
    std::uint64_t windowFlips = 0;

    static bool Wanted() { return std::getenv("APS5_GPU_PASS_TIMING") != nullptr || std::getenv("APS5_PROFILE_PASS") != nullptr; }
    static std::unique_ptr<PassProfiler> Create(MTL::Device* device) {
        if (!Wanted()) return nullptr;
        if (!device->supportsCounterSampling(MTL::CounterSamplingPointAtStageBoundary)) {
            std::fprintf(stderr, "[gpu-pass] APS5_GPU_PASS_TIMING: the device does not support stage-boundary counter sampling; off\n");
            return nullptr;
        }
        MTL::CounterSet* timestamps = nullptr;
        auto* sets = device->counterSets();
        for (NS::UInteger i = 0; sets != nullptr && i < sets->count(); ++i) {
            auto* set = static_cast<MTL::CounterSet*>(sets->object(i));
            if (set->name()->isEqualToString(MTL::CommonCounterSetTimestamp)) timestamps = set;
        }
        if (timestamps == nullptr) {
            std::fprintf(stderr, "[gpu-pass] APS5_GPU_PASS_TIMING: no timestamp counter set; off\n");
            return nullptr;
        }
        auto p = std::make_unique<PassProfiler>();
        p->device = device;
        const char* split = std::getenv("APS5_GPU_PASS_SPLIT");
        const bool legacy = std::getenv("APS5_GPU_PASS_TIMING") == nullptr;  // APS5_PROFILE_PASS alone: its tag split
        p->split = split != nullptr ? (std::strcmp(split, "tag") == 0 ? Split::Tag : std::strcmp(split, "none") == 0 ? Split::None : Split::Category) : legacy ? Split::Tag : Split::Category;
        if (const char* v = std::getenv("APS5_GPU_PASS_INTERVAL_S"); v != nullptr && std::atof(v) > 0) p->intervalMs = std::atof(v) * 1000.0;
        if (const char* v = std::getenv("APS5_GPU_PASS_TOP"); v != nullptr && std::atoi(v) > 0) p->top = static_cast<std::size_t>(std::atoi(v));
        int count = 16;  // 64 Ki samples: ~25 frames of the 720p gameplay stream in flight; leaves 16 of the 32 for tools
        if (const char* v = std::getenv("APS5_GPU_PASS_BUFFERS"); v != nullptr && std::atoi(v) > 0) count = std::min(std::atoi(v), 30);
        {
            LocalPool local;
            auto* d = MTL::CounterSampleBufferDescriptor::alloc()->init();
            d->setCounterSet(timestamps);
            d->setStorageMode(MTL::StorageModeShared);
            d->setSampleCount(BufferSamples);
            for (int i = 0; i < count; ++i) {
                NS::Error* error = nullptr;
                auto* b = device->newCounterSampleBuffer(d, &error);
                if (b == nullptr) {
                    std::fprintf(stderr, "[gpu-pass] newCounterSampleBuffer %d failed: %s\n", i, ErrorText(error).c_str());
                    break;
                }
                p->buffers.push_back(b);
            }
            d->release();
        }
        if (p->buffers.empty()) {
            std::fprintf(stderr, "[gpu-pass] APS5_GPU_PASS_TIMING: no sample buffer; off\n");
            return nullptr;
        }
        p->intern("untagged");  // id 0
        MTL::Timestamp cpu = 0;
        device->sampleTimestamps(&cpu, &p->windowGpu);
        p->windowWall = std::chrono::steady_clock::now();
        p->windowFlips = guestFlips.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[gpu-pass] APS5_GPU_PASS_TIMING on: %zu sample buffers x %llu timestamps (ring), split %s, report every %.0f s, top %zu\n", p->buffers.size(),
                     static_cast<unsigned long long>(BufferSamples), p->split == Split::Tag ? "tag" : p->split == Split::None ? "none" : "cat", p->intervalMs / 1000.0, p->top);
        return p;
    }
    ~PassProfiler() {
        for (auto* b : buffers) b->release();
    }

    static std::string FormatName(MTL::PixelFormat f) {
        switch (f) {
            case MTL::PixelFormatR8Unorm: return "r8";
            case MTL::PixelFormatRG8Unorm: return "rg8";
            case MTL::PixelFormatRGBA8Unorm: return "rgba8";
            case MTL::PixelFormatRGBA8Unorm_sRGB: return "rgba8srgb";
            case MTL::PixelFormatBGRA8Unorm: return "bgra8";
            case MTL::PixelFormatBGRA8Unorm_sRGB: return "bgra8srgb";
            case MTL::PixelFormatRGB10A2Unorm: return "rgb10a2";
            case MTL::PixelFormatRG11B10Float: return "rg11b10f";
            case MTL::PixelFormatRGB9E5Float: return "rgb9e5f";
            case MTL::PixelFormatR16Float: return "r16f";
            case MTL::PixelFormatRG16Float: return "rg16f";
            case MTL::PixelFormatRGBA16Float: return "rgba16f";
            case MTL::PixelFormatR32Float: return "r32f";
            case MTL::PixelFormatRG32Float: return "rg32f";
            case MTL::PixelFormatRGBA32Float: return "rgba32f";
            case MTL::PixelFormatR16Unorm: return "r16";
            case MTL::PixelFormatRG16Unorm: return "rg16";
            case MTL::PixelFormatRGBA16Unorm: return "rgba16";
            case MTL::PixelFormatR32Uint: return "r32u";
            case MTL::PixelFormatRG32Uint: return "rg32u";
            case MTL::PixelFormatRGBA32Uint: return "rgba32u";
            case MTL::PixelFormatR16Uint: return "r16u";
            case MTL::PixelFormatR8Uint: return "r8u";
            case MTL::PixelFormatDepth16Unorm: return "d16";
            case MTL::PixelFormatDepth32Float: return "d32f";
            case MTL::PixelFormatDepth32Float_Stencil8: return "d32fs8";
            case MTL::PixelFormatStencil8: return "s8";
            case MTL::PixelFormatX32_Stencil8: return "x32s8";
            default: return "f" + std::to_string(static_cast<unsigned long>(f));
        }
    }
    static bool FloatFormat(MTL::PixelFormat f) {
        return f == MTL::PixelFormatRG11B10Float || f == MTL::PixelFormatRGB9E5Float || f == MTL::PixelFormatR16Float || f == MTL::PixelFormatRG16Float || f == MTL::PixelFormatRGBA16Float ||
               f == MTL::PixelFormatR32Float || f == MTL::PixelFormatRG32Float || f == MTL::PixelFormatRGBA32Float;
    }
    static bool DisplayFormat(MTL::PixelFormat f) {
        return f == MTL::PixelFormatRGBA8Unorm || f == MTL::PixelFormatRGBA8Unorm_sRGB || f == MTL::PixelFormatBGRA8Unorm || f == MTL::PixelFormatBGRA8Unorm_sRGB || f == MTL::PixelFormatRGB10A2Unorm;
    }
    static Category TagCategory(std::string_view t) {
        const auto starts = [&](std::string_view p) { return t.substr(0, p.size()) == p; };
        if (starts("rt-wb") || starts("depth-wb") || starts("storage-wb")) return WriteBack;
        if (starts("detile") || starts("upload-") || starts("depth-detile") || starts("depth-upload")) return Detile;
        if (starts("fill-expand") || starts("fill-dcc")) return ClearMeta;
        if (starts("label") || starts("fill") || starts("copy") || starts("feedback-copy")) return LabelFill;
        if (starts("cs") || starts("mesh-indirect") || starts("compute")) return Compute;
        if (starts("present")) return Present;
        return Other;
    }
    // Render encoders by their attachments (UE4 deferred frame): depth only = depth prepass (or shadow depth); 3+ colours
    // with depth = base pass (GBuffer); 1-2 colours with depth = lighting / translucency / decals; no depth with a
    // display-format target (8-bit unorm, RGB10A2) and 4+ draws = UI; anything else without depth = post.
    static Category RenderCategory(const Encoder& e, std::string_view dominant) {
        if (dominant.substr(0, 7) == "present") return Present;
        if (e.colours == 0) return e.depth ? DepthPrepass : Other;
        if (e.depth) return e.colours >= 3 ? BasePass : Lighting;
        return e.display && e.ops >= 4 ? Ui : Post;
    }
    static std::string Group(const std::string& tag) {
        const auto bar = tag.find('|');
        return bar == std::string::npos ? tag : tag.substr(0, bar);
    }

    std::uint32_t intern(const std::string& tag) {
        if (const auto found = ids.find(tag); found != ids.end()) return found->second;
        std::lock_guard lock(m);
        const auto id = static_cast<std::uint32_t>(names.size());
        names.push_back(tag);
        tagCategory.push_back(TagCategory(tag));
        ids.emplace(tag, id);
        return id;
    }
    // Profile mode: does an acquisition of the open compute / blit encoder with this tag end it first?
    bool splits(std::uint32_t tag) const {
        if (split == Split::Tag) return tag != openTag;
        if (split == Split::Category) return tagCategory[tag] != openCategory;  // grown by intern on this thread only
        return false;
    }
    std::uint64_t capacity() const { return buffers.size() * BufferSamples; }
    MTL::CounterSampleBuffer* bufferAt(std::uint64_t position) const { return buffers[(position / BufferSamples) % buffers.size()]; }
    static NS::UInteger indexAt(std::uint64_t position) { return static_cast<NS::UInteger>(position % BufferSamples); }
    // `need` consecutive samples in one buffer, Unsampled when the ring is full (never waits).
    std::uint64_t allocate(std::uint64_t need) {
        auto position = head;
        if (position % BufferSamples + need > BufferSamples) position += BufferSamples - position % BufferSamples;
        if (position + need - tail.load(std::memory_order_acquire) > capacity()) {
            ringFull.fetch_add(1, std::memory_order_relaxed);
            return Unsampled;
        }
        head = position + need;
        return position;
    }
    void beginBatch() {
        open = std::make_unique<BatchRec>();
        open->ringBegin = head;
    }
    // A new encoder of this batch (its samples allocated), opened by an acquisition with `tag`.
    Encoder& note(char kind, std::uint32_t tag) {
        auto& e = open->encoders.emplace_back();
        e.kind = kind;
        e.base = allocate(kind == 'r' ? 4 : 2);
        e.add(tag);
        if (kind != 'r') {
            openTag = tag;
            openCategory = tagCategory[tag];
        }
        return e;
    }
    // A further acquisition of the open encoder of `kind`.
    void bump(char kind, std::uint32_t tag) {
        if (open && !open->encoders.empty() && open->encoders.back().kind == kind) open->encoders.back().add(tag);
    }
    std::shared_ptr<BatchRec> submit() {
        if (!open) beginBatch();
        std::shared_ptr<BatchRec> rec(std::move(open));
        rec->ringEnd = head;
        MTL::Timestamp cpu = 0;
        device->sampleTimestamps(&cpu, &rec->submitGpu);  // before the commit: every sample of the batch is later
        std::lock_guard lock(m);
        if (rec->ringEnd > rec->ringBegin) live.emplace(rec->ringBegin, rec->ringEnd);
        submittedEnd = rec->ringEnd;
        return rec;
    }

    static const void* Bytes(NS::Data* data) { return reinterpret_cast<const void* (*)(const void*, SEL)>(&objc_msgSend)(data, sel_registerName("bytes")); }  // -[NSData bytes]

    void complete(const BatchRec& rec, double batchMs) {
        // 1. This batch's timestamps, resolved before its ring positions are released.
        std::vector<std::uint64_t> values(rec.ringEnd - rec.ringBegin, 0);
        {
            LocalPool local;
            for (auto position = rec.ringBegin; position < rec.ringEnd;) {
                const auto n = std::min<std::uint64_t>(BufferSamples - position % BufferSamples, rec.ringEnd - position);
                auto* data = bufferAt(position)->resolveCounterRange(NS::Range::Make(indexAt(position), static_cast<NS::UInteger>(n)));
                if (data != nullptr && data->length() >= n * sizeof(MTL::CounterResultTimestamp)) std::memcpy(values.data() + (position - rec.ringBegin), Bytes(data), n * sizeof(std::uint64_t));
                position += n;
            }
        }
        const auto valid = [&](std::uint64_t t) { return t != 0 && t != MTL::CounterErrorValue && t >= rec.submitGpu; };
        std::vector<std::uint64_t> ticks(rec.encoders.size(), 0);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
        std::uint64_t noSample = 0, rejected = 0;
        for (std::size_t i = 0; i < rec.encoders.size(); ++i) {
            const auto& e = rec.encoders[i];
            if (e.base == Unsampled) {
                ++noSample;
                continue;
            }
            std::uint64_t start = UINT64_MAX, end = 0;
            for (std::uint64_t k = 0, n = e.kind == 'r' ? 4 : 2; k < n; ++k) {
                const auto t = values[e.base - rec.ringBegin + k];
                if (!valid(t)) continue;
                if (k % 2 == 0) start = std::min(start, t);
                else end = std::max(end, t);
            }
            if (start == UINT64_MAX || end <= start) {
                ++rejected;
                continue;
            }
            ticks[i] = end - start;
            spans.emplace_back(start, end);
        }
        std::sort(spans.begin(), spans.end());
        std::uint64_t covered = 0, reach = 0;
        for (const auto& [s, e] : spans) {
            const auto from = std::max(s, reach);
            if (e > from) covered += e - from;
            reach = std::max(reach, e);
        }

        std::string text;
        {
            std::lock_guard lock(m);
            // 2. Release (in submission order) and aggregate.
            live.erase(rec.ringBegin);
            tail.store(live.empty() ? submittedEnd : live.begin()->first, std::memory_order_release);
            ++batches;
            if (batchMs > 0) {
                busyMs += batchMs;
                maxBatchMs = std::max(maxBatchMs, batchMs);
            }
            encoders += rec.encoders.size();
            unsampled += noSample;
            invalid += rejected;
            unionTicks += covered;
            for (std::size_t i = 0; i < rec.encoders.size(); ++i) {
                if (ticks[i] == 0) continue;
                const auto& e = rec.encoders[i];
                const auto t = ticks[i];
                ++sampled;
                spanTicks += t;
                std::uint32_t dominant = 0, most = 0;
                for (const auto& [tag, count] : e.tags)
                    if (count > most) dominant = tag, most = count;
                const double share = e.ops != 0 ? static_cast<double>(most) / e.ops : 1.0;
                const auto category = e.kind == 'r' ? RenderCategory(e, names[dominant]) : static_cast<Category>(tagCategory[dominant]);
                const char kind[2] = {static_cast<char>(e.kind == 'r' ? 'R' : e.kind == 'c' ? 'C' : 'B'), 0};
                byKind[e.kind == 'c' ? 0 : e.kind == 'b' ? 1 : 2].add(t, e.ops, share);
                byCategory[category].add(t, e.ops, share);
                std::string group = std::string(kind) + " " + CategoryName[category] + " ";
                group += e.kind == 'r' ? names[e.target] : Group(names[dominant]);
                byGroup[group].add(t, e.ops, share);
                std::string pass = std::string(kind) + " " + CategoryName[category];
                if (e.kind == 'r') pass += " " + names[e.target];
                pass += " | " + names[dominant];
                byPass[pass].add(t, e.ops, share);
                for (const auto& [tag, count] : e.tags) {
                    auto& s = byShader[static_cast<std::uint64_t>(static_cast<unsigned char>(kind[0])) << 32 | tag];
                    s.ticks += static_cast<double>(t) * count / std::max<std::uint32_t>(e.ops, 1);
                    s.ops += count;
                    ++s.encoders;
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration<double, std::milli>(now - windowWall).count() >= intervalMs) text = reportLocked(now);
        }
        if (!text.empty()) std::fputs(text.c_str(), stderr);
    }

    // The [gpu-pass] report of the open window; starts the next one. Caller holds m.
    std::string reportLocked(std::chrono::steady_clock::time_point now) {
        const double wallMs = std::chrono::duration<double, std::milli>(now - windowWall).count();
        MTL::Timestamp cpu = 0, gpu = 0;
        device->sampleTimestamps(&cpu, &gpu);
        // GPU ticks per ms over the window (M-series: nanoseconds, the CLOCK_UPTIME_RAW domain).
        const double msPerTick = gpu > windowGpu && wallMs > 0 ? wallMs / static_cast<double>(gpu - windowGpu) : 1e-6;
        const auto flips = guestFlips.load(std::memory_order_relaxed);
        const auto frames = flips - windowFlips;
        const double per = frames != 0 ? static_cast<double>(frames) : std::max(wallMs / 1000.0, 1e-9);
        const char* unit = frames != 0 ? "frame" : "s";  // no guest flips (tests, menus that never flip): per second
        const std::string ms = std::string("ms/") + (frames != 0 ? "frame" : "s"), enc = frames != 0 ? "enc/f" : "enc/s", acq = frames != 0 ? "acq/f" : "acq/s";
        const double busy = busyMs > 0 ? busyMs : unionTicks * msPerTick;
        const auto pct = [&](double ms) { return busy > 0 ? 100.0 * ms / busy : 0.0; };
        std::string out;
        char line[1024];
        const auto add = [&](const char* format, auto... args) {
            std::snprintf(line, sizeof line, format, args...);
            out += line;
        };
        add("[gpu-pass] %.1f s, %llu flips (%.2f fps): GPU busy %.1f ms/%s (%.0f%% of wall), %.1f batches/%s, max batch %.1f ms | encoders %.1f/%s: unsampled %.1f (ring full %llu), invalid %.1f | encoder spans: sum %.1f ms/%s, union %.1f ms/%s (overlap x%.2f), %llu tags, ns/tick %.3f\n",
            wallMs / 1000.0, static_cast<unsigned long long>(frames), frames * 1000.0 / std::max(wallMs, 1e-9), busyMs / per, unit, 100.0 * busyMs / std::max(wallMs, 1e-9), batches / per, unit, maxBatchMs,
            encoders / per, unit, unsampled / per, static_cast<unsigned long long>(ringFull.exchange(0, std::memory_order_relaxed)), invalid / per, spanTicks * msPerTick / per, unit, unionTicks * msPerTick / per, unit,
            unionTicks != 0 ? static_cast<double>(spanTicks) / unionTicks : 0.0, static_cast<unsigned long long>(names.size()), msPerTick * 1e6);
        add("[gpu-pass]   %-14s %9s %6s %9s %9s %8s %8s\n", "kind", ms.c_str(), "%busy", enc.c_str(), acq.c_str(), "avg_ms", "max_ms");
        static constexpr const char* KindName[3] = {"compute", "blit", "render"};
        for (int k = 0; k < 3; ++k) {
            const auto& a = byKind[k];
            add("[gpu-pass]   %-14s %9.2f %5.1f%% %9.1f %9.1f %8.3f %8.2f\n", KindName[k], a.ticks * msPerTick / per, pct(a.ticks * msPerTick), a.n / per, a.ops / per, a.n ? a.ticks * msPerTick / a.n : 0.0, a.maxTicks * msPerTick);
        }
        add("[gpu-pass]   %-14s %9s %6s %9s %9s %8s %8s\n", "category", ms.c_str(), "%busy", enc.c_str(), acq.c_str(), "avg_ms", "max_ms");
        double ours = 0, guest = 0;
        std::string oursText;
        for (std::size_t c = 0; c < CategoryCount; ++c) {
            const auto& a = byCategory[c];
            const double ms = a.ticks * msPerTick;
            (Ours(c) ? ours : guest) += ms;
            if (Ours(c)) {
                std::snprintf(line, sizeof line, " %s %.2f (%.1f enc)", CategoryName[c], ms / per, a.n / per);
                oursText += line;
            }
            if (a.n == 0) continue;
            add("[gpu-pass]   %-14s %9.2f %5.1f%% %9.1f %9.1f %8.3f %8.2f\n", CategoryName[c], ms / per, pct(ms), a.n / per, a.ops / per, ms / a.n, a.maxTicks * msPerTick);
        }
        add("[gpu-pass]   translation (ours) %.2f ms/%s (%.1f%%):%s | guest %.2f ms/%s (%.1f%%)\n", ours / per, unit, pct(ours), oursText.c_str(), guest / per, unit, pct(guest));
        const auto table = [&](const std::unordered_map<std::string, Agg>& map, const char* title, std::size_t count) {
            std::vector<const std::pair<const std::string, Agg>*> rows;
            rows.reserve(map.size());
            for (const auto& row : map) rows.push_back(&row);
            const auto shown = std::min(count, rows.size());
            std::partial_sort(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(shown), rows.end(), [](auto* a, auto* b) { return a->second.ticks > b->second.ticks; });
            add("[gpu-pass] %s (%zu of %zu)\n[gpu-pass]   %3s %9s %6s %8s %9s %8s %8s %5s  %s\n", title, shown, rows.size(), "#", ms.c_str(), "%busy", enc.c_str(), acq.c_str(), "avg_ms", "max_ms", "dom%", "label");
            for (std::size_t i = 0; i < shown; ++i) {
                const auto& a = rows[i]->second;
                const double ms = a.ticks * msPerTick;
                add("[gpu-pass]   %3zu %9.2f %5.1f%% %8.2f %9.1f %8.3f %8.2f %4.0f%%  %s\n", i + 1, ms / per, pct(ms), a.n / per, a.ops / per, a.n ? ms / a.n : 0.0, a.maxTicks * msPerTick, a.n ? 100.0 * a.share / a.n : 0.0,
                    rows[i]->first.c_str());
            }
        };
        table(byGroup, "groups by GPU ms (kind category attachments-or-tag-group)", 15);
        table(byPass, "passes by GPU ms (kind category [attachments] | dominant tag; dom% = its share of the encoder's acquisitions)", top);
        {
            std::vector<const std::pair<const std::uint64_t, Estimate>*> rows;
            rows.reserve(byShader.size());
            for (const auto& row : byShader) rows.push_back(&row);
            const auto shown = std::min(top, rows.size());
            std::partial_sort(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(shown), rows.end(), [](auto* a, auto* b) { return a->second.ticks > b->second.ticks; });
            add("[gpu-pass] shaders by estimated GPU ms (an encoder's time split over its acquisitions by count; exact only for single-tag encoders) (%zu of %zu)\n[gpu-pass]   %3s %9s %6s %9s %8s  %s\n", shown,
                rows.size(), "#", ms.c_str(), "%busy", acq.c_str(), enc.c_str(), "kind tag");
            for (std::size_t i = 0; i < shown; ++i) {
                const auto& s = rows[i]->second;
                const double ms = s.ticks * msPerTick;
                const auto tag = static_cast<std::uint32_t>(rows[i]->first & 0xffffffffu);
                add("[gpu-pass]   %3zu %9.2f %5.1f%% %9.1f %8.2f  %c %s\n", i + 1, ms / per, pct(ms), s.ops / per, s.encoders / per, static_cast<char>(rows[i]->first >> 32), names[tag].c_str());
            }
        }
        batches = encoders = sampled = unsampled = invalid = spanTicks = unionTicks = 0;
        busyMs = maxBatchMs = 0;
        byKind = {};
        byCategory = {};
        byGroup.clear();
        byPass.clear();
        byShader.clear();
        windowWall = now;
        windowGpu = gpu;
        windowFlips = flips;
        return out;
    }

    MetalRuntime::PassTimingTotals totals() const {
        std::lock_guard lock(m);
        MetalRuntime::PassTimingTotals t;
        const double wallMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - windowWall).count();
        MTL::Timestamp cpu = 0, gpu = 0;
        device->sampleTimestamps(&cpu, &gpu);
        const double msPerTick = gpu > windowGpu && wallMs > 0 ? wallMs / static_cast<double>(gpu - windowGpu) : 1e-6;
        t.batches = batches;
        t.encoders = encoders;
        t.sampled = sampled;
        t.unsampled = unsampled;
        t.invalid = invalid;
        t.sampleBuffers = buffers.size();
        t.busyMs = busyMs;
        t.spanMs = spanTicks * msPerTick;
        t.unionMs = unionTicks * msPerTick;
        for (std::size_t c = 0; c < CategoryCount; ++c)
            if (byCategory[c].n != 0) {
                t.categoryMs[CategoryName[c]] = byCategory[c].ticks * msPerTick;
                t.categoryEncoders[CategoryName[c]] = byCategory[c].n;
            }
        for (const auto& [key, a] : byPass) t.passEncoders[key] = a.n;
        return t;
    }
};

std::string MetalRuntime::takePassTag(const char* fallback) {
    std::string tag = nextPassTag.empty() ? std::string(fallback) : std::move(nextPassTag);
    nextPassTag.clear();
    return tag;
}

MetalRuntime::PassTimingTotals MetalRuntime::PassTimingSnapshot() const { return passProfiler ? passProfiler->totals() : PassTimingTotals{}; }

void MetalRuntime::PassTimingReport() {
    if (!passProfiler) return;
    std::string text;
    {
        std::lock_guard lock(passProfiler->m);
        text = passProfiler->reportLocked(std::chrono::steady_clock::now());
    }
    std::fputs(text.c_str(), stderr);
}

// APS5_GPU_CAPTURE_AT=<flip> / APS5_GPU_CAPTURE_FILE=<trigger> (GX-GPU-CAPTURE): one frame, from a guest flip to the next,
// as an Xcode GPU trace document $APS5_GPU_CAPTURE_DIR/frame-<flip>.gputrace (MTLCaptureManager, destination
// MTLCaptureDestinationGPUTraceDocument, capture object: the device). Flip <n> is the n-th guest flip packet (the n-th
// [flip] line of APS5_TRACE_FLIP). The capture starts at the first batch the runtime begins after that flip and stops when
// the first batch after the next flip begins, so it holds exactly the command buffers of that frame (presenter batches
// included). With APS5_GPU_CAPTURE_FILE the runtime checks once per flip whether the file exists; when it does the file is
// removed and the frame that starts then is captured (re-armable).
// Outside Xcode Metal inserts its capture layer only when MTL_CAPTURE_ENABLED=1 is in the environment when the process
// creates its first Metal device (later setenv has no effect; probe: supportsDestination(GPUTraceDocument) is 0 without it).
// The constructor sets it before creating the runtime's device when a capture is asked for and the variable is unset,
// which helps only if no Metal device was created earlier in the process: launch with MTL_CAPTURE_ENABLED=1.
struct MetalRuntime::GpuCapture {
    std::uint64_t at = 0;
    std::string trigger, dir, path;
    std::uint64_t seenFlips = UINT64_MAX, startFlip = 0, batches = 0;
    bool capturing = false, doneAt = false, off = false;

    static bool Wanted() {
        const char* at = std::getenv("APS5_GPU_CAPTURE_AT");
        const char* file = std::getenv("APS5_GPU_CAPTURE_FILE");
        return (at != nullptr && std::strtoull(at, nullptr, 10) != 0) || (file != nullptr && *file != '\0');
    }
    static std::unique_ptr<GpuCapture> Create() {
        if (!Wanted()) return nullptr;
        auto c = std::make_unique<GpuCapture>();
        if (const char* v = std::getenv("APS5_GPU_CAPTURE_AT")) c->at = std::strtoull(v, nullptr, 10);
        if (const char* v = std::getenv("APS5_GPU_CAPTURE_FILE")) c->trigger = v;
        const char* dir = std::getenv("APS5_GPU_CAPTURE_DIR");
        if (dir == nullptr || *dir == '\0') dir = std::getenv("TMPDIR");
        c->dir = dir != nullptr && *dir != '\0' ? dir : "/tmp";
        while (c->dir.size() > 1 && c->dir.back() == '/') c->dir.pop_back();
        auto* manager = MTL::CaptureManager::sharedCaptureManager();
        const bool supported = manager->supportsDestination(MTL::CaptureDestinationGPUTraceDocument);
        std::fprintf(stderr, "[gpu-capture] armed: %s%s%s into %s/frame-<flip>.gputrace; GPU trace documents %s\n", c->at != 0 ? ("flip " + std::to_string(c->at)).c_str() : "",
                     c->at != 0 && !c->trigger.empty() ? ", " : "", !c->trigger.empty() ? ("trigger file " + c->trigger).c_str() : "", c->dir.c_str(),
                     supported ? "supported" : "UNSUPPORTED: start the process with MTL_CAPTURE_ENABLED=1 (read when the first Metal device is created)");
        if (!supported) c->off = true;
        return c;
    }
    // At every batch begin, before its command buffer exists.
    void boundary(MTL::Device* device) {
        const auto flips = guestFlips.load(std::memory_order_relaxed);
        if (flips != seenFlips) {
            seenFlips = flips;
            if (capturing) stop(flips);
            if (!off) {
                bool want = at != 0 && !doneAt && flips >= at;
                if (!want && !trigger.empty() && ::access(trigger.c_str(), F_OK) == 0) {
                    ::unlink(trigger.c_str());
                    want = true;
                }
                if (want) start(device, flips);
            }
        }
        if (capturing) ++batches;
    }
    void start(MTL::Device* device, std::uint64_t flips) {
        if (at != 0 && flips >= at) doneAt = true;
        auto* manager = MTL::CaptureManager::sharedCaptureManager();
        if (manager->isCapturing()) {
            std::fprintf(stderr, "[gpu-capture] flip %llu: a capture is already running; skipped\n", static_cast<unsigned long long>(flips));
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        path = dir + "/frame-" + std::to_string(flips) + ".gputrace";
        for (int k = 2; std::filesystem::exists(path, ec); ++k) path = dir + "/frame-" + std::to_string(flips) + "-" + std::to_string(k) + ".gputrace";  // an existing document refuses the capture
        LocalPool local;
        auto* d = MTL::CaptureDescriptor::alloc()->init();
        d->setCaptureObject(device);
        d->setDestination(MTL::CaptureDestinationGPUTraceDocument);
        d->setOutputURL(NS::URL::fileURLWithPath(Str(path)));
        NS::Error* error = nullptr;
        const bool ok = manager->startCapture(d, &error);
        d->release();
        if (!ok) {
            std::fprintf(stderr, "[gpu-capture] flip %llu: startCapture failed: %s\n", static_cast<unsigned long long>(flips), ErrorText(error).c_str());
            return;
        }
        capturing = true;
        startFlip = flips;
        batches = 0;
        std::fprintf(stderr, "[gpu-capture] capturing the frame after flip %llu into %s\n", static_cast<unsigned long long>(flips), path.c_str());
    }
    void stop(std::uint64_t flips) {
        MTL::CaptureManager::sharedCaptureManager()->stopCapture();
        capturing = false;
        std::fprintf(stderr, "[gpu-capture] wrote %s: flip %llu -> %llu, %llu command buffers\n", path.c_str(), static_cast<unsigned long long>(startFlip), static_cast<unsigned long long>(flips),
                     static_cast<unsigned long long>(batches));
    }
};

namespace {
// GX-GPU-CAPTURE: MTL_CAPTURE_ENABLED must be in the environment when the first Metal device is created (see GpuCapture).
MTL::Device* CreateDevice() {
    if (MetalRuntime::GpuCaptureWanted() && std::getenv("MTL_CAPTURE_ENABLED") == nullptr) setenv("MTL_CAPTURE_ENABLED", "1", 0);
    return MTL::CreateSystemDefaultDevice();
}
}  // namespace

bool MetalRuntime::GpuCaptureWanted() { return GpuCapture::Wanted(); }

MetalRuntime::MetalRuntime(const std::string& internalLibrary, const std::string& manifestPath)
    : device(CreateDevice()),
      guest([&] {
          Require(static_cast<bool>(device), "no Metal device");
          return GuestWindowConfig{device->maxBufferLength(), 64ull << 20, 16 * 1024};
      }()) {
    facts.name = device->name() != nullptr ? device->name()->utf8String() : "Apple GPU";
    facts.apple7 = device->supportsFamily(MTL::GPUFamilyApple7);
    facts.apple10 = device->supportsFamily(MTL::GPUFamilyApple10);
    facts.maxBufferLength = device->maxBufferLength();
    facts.recommendedMaxWorkingSetSize = device->recommendedMaxWorkingSetSize();
    facts.physicalMemory = NS::ProcessInfo::processInfo()->physicalMemory();
    Require(facts.apple7, "the Metal backend needs an Apple7+ GPU (tier-2 argument buffers, residency sets, 64-bit atomics min/max)");

    queue = Ref<MTL::CommandQueue>(device->newCommandQueue());
    Require(static_cast<bool>(queue), "newCommandQueue failed");
    passProfiler = PassProfiler::Create(device.get());
    gpuCapture = GpuCapture::Create();
    auto* residencyDescriptor = MTL::ResidencySetDescriptor::alloc()->init();
    residencyDescriptor->setInitialCapacity(1024);
    NS::Error* error = nullptr;
    residency = Ref<MTL::ResidencySet>(device->newResidencySet(residencyDescriptor, &error));
    residencyDescriptor->release();
    Require(static_cast<bool>(residency), "newResidencySet failed: " + ErrorText(error));
    queue->addResidencySet(residency.get());
    event = Ref<MTL::SharedEvent>(device->newSharedEvent());
    Require(static_cast<bool>(event), "newSharedEvent failed");
    event->setSignaledValue(0);

    error = nullptr;
    internal = Ref<MTL::Library>(device->newLibrary(Str(internalLibrary), &error));
    Require(static_cast<bool>(internal), "cannot load the backend kernel library " + internalLibrary + ": " + ErrorText(error));
    manifest = VariantManifest::Parse(ReadFile(manifestPath));
    for (const auto& name : manifest.Libraries()) {
        const auto path = DirectoryOf(manifestPath) + "/" + name;
        error = nullptr;
        libraries.emplace_back(device->newLibrary(Str(path), &error));
        Require(static_cast<bool>(libraries.back()), "cannot load " + path + ": " + ErrorText(error));
    }

    const auto plan = PlanBudget(facts.physicalMemory, facts.recommendedMaxWorkingSetSize, 0);
    guestBudget = plan.guestMemory;
    // GX-GUEST-BUDGET-FLEX: APS5_GUEST_BUDGET_MB overrides the 6 GiB resident guest working-set budget (METAL_DESIGN §3.4).
    if (const char* value = std::getenv("APS5_GUEST_BUDGET_MB"); value != nullptr && *value != '\0') {
        const auto megabytes = std::strtoull(value, nullptr, 10);
        if (megabytes >= 1024) guestBudget = megabytes << 20;
    }
    std::uint64_t transientBytes = plan.transients;
    if (const char* value = std::getenv("APS5_TRANSIENT_BUDGET_MB"); value != nullptr && *value != '\0') {
        char* end = nullptr;
        const auto megabytes = std::strtoull(value, &end, 10);
        // The cap was 1024 MiB and an out-of-range value was ignored SILENTLY: the tb1536-* / tb2048-1 benches
        // (APS5_TRANSIENT_BUDGET_MB=1536/2048) ran with the 256 MiB default (1605 / 317 breach lines, 1.77 s per
        // flip vs 1.46 s at 768 MiB), so "a bigger budget is worse" was an artefact. Allowed range is now
        // 128..4096 MiB and a refused value is reported.
        constexpr unsigned long long kMaxBudgetMiB = 4096;
        if (end != value && *end == '\0' && megabytes >= 128 && megabytes <= kMaxBudgetMiB) {
            transientBytes = megabytes * 1024ull * 1024ull;
            std::fprintf(stderr, "[metal] transient budget override: %llu MiB\n", static_cast<unsigned long long>(megabytes));
        } else {
            std::fprintf(stderr, "[metal] APS5_TRANSIENT_BUDGET_MB=%s ignored (allowed 128..%llu); using %llu MiB\n", value, kMaxBudgetMiB, static_cast<unsigned long long>(transientBytes >> 20));
        }
    }
    transientBudget = TransientBudget(transientBytes);

    for (std::size_t i = 0; i < FenceRing; ++i) {
        fences.emplace_back(device->newFence());
        Require(static_cast<bool>(fences.back()), "newFence failed");
    }
    staging = Ref<MTL::Buffer>(device->newBuffer(StagingBytes, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked | MTL::ResourceCPUCacheModeWriteCombined));
    Require(static_cast<bool>(staging), "staging ring allocation failed");
    stagingRing = std::make_unique<RingAllocator>(StagingBytes, 256);
    residency->addAllocation(staging.get());
    createPlaceholders();
    residency->commit();
}

MetalRuntime::~MetalRuntime() {
    if (commandBuffer != nullptr) Submit();
    if (gpuCapture && gpuCapture->capturing) gpuCapture->stop(guestFlips.load(std::memory_order_relaxed));
    if (openSerial > 1) Wait(openSerial - 1);
    {
        std::unique_lock lock(completionMutex);
        callbacksFinished.wait(lock, [this] { return pendingCallbacks == 0; });
    }
    Reap();
    queue->removeResidencySet(residency.get());
}

void MetalRuntime::createPlaceholders() {
    placeholderBuffer = Ref<MTL::Buffer>(device->newBuffer(64 * 1024, MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeUntracked));
    Require(static_cast<bool>(placeholderBuffer), "placeholder buffer allocation failed");
    std::memset(placeholderBuffer->contents(), 0, 64 * 1024);
    residency->addAllocation(placeholderBuffer.get());
    placeholders.buffer = placeholderBuffer->gpuAddress();

    auto* samplerDescriptor = MTL::SamplerDescriptor::alloc()->init();
    samplerDescriptor->setSupportArgumentBuffers(true);
    placeholderSampler = Ref<MTL::SamplerState>(device->newSamplerState(samplerDescriptor));
    samplerDescriptor->release();
    Require(static_cast<bool>(placeholderSampler), "placeholder sampler creation failed");
    placeholders.sampler = placeholderSampler->gpuResourceID()._impl;

    // One 1x1 texture per (shape, component, writable) a tier-2 element can declare: Metal has no null
    // descriptors, and an element of the wrong type is undefined behaviour.
    const auto formatFor = [](TextureShape shape, TextureComponent component) {
        if (shape == TextureShape::Depth2D || shape == TextureShape::Depth2DArray || shape == TextureShape::DepthCube || shape == TextureShape::Depth2DMS) return MTL::PixelFormatDepth32Float;
        switch (component) {
            case TextureComponent::Uint: return MTL::PixelFormatRGBA32Uint;
            case TextureComponent::Int: return MTL::PixelFormatRGBA32Sint;
            default: return MTL::PixelFormatRGBA16Float;
        }
    };
    const auto typeFor = [](TextureShape shape) {
        switch (shape) {
            case TextureShape::Tex1D: return MTL::TextureType1D;
            case TextureShape::Tex1DArray: return MTL::TextureType1DArray;
            case TextureShape::Tex2D: case TextureShape::Depth2D: return MTL::TextureType2D;
            case TextureShape::Tex2DArray: case TextureShape::Depth2DArray: return MTL::TextureType2DArray;
            case TextureShape::Tex2DMS: case TextureShape::Depth2DMS: return MTL::TextureType2DMultisample;
            case TextureShape::Tex2DMSArray: return MTL::TextureType2DMultisampleArray;
            case TextureShape::Tex3D: return MTL::TextureType3D;
            case TextureShape::TexCube: case TextureShape::DepthCube: return MTL::TextureTypeCube;
            case TextureShape::TexCubeArray: return MTL::TextureTypeCubeArray;
            case TextureShape::TexBuffer: return MTL::TextureTypeTextureBuffer;
            case TextureShape::Count: break;
        }
        return MTL::TextureType2D;
    };
    for (std::size_t s = 0; s < static_cast<std::size_t>(TextureShape::Count); ++s) {
        const auto shape = static_cast<TextureShape>(s);
        for (std::size_t c = 0; c < static_cast<std::size_t>(TextureComponent::Count); ++c) {
            const auto component = static_cast<TextureComponent>(c);
            const auto format = formatFor(shape, component);
            const bool depth = format == MTL::PixelFormatDepth32Float;
            for (int writable = 0; writable < 2; ++writable) {
                const auto type = typeFor(shape);
                const bool multisample = type == MTL::TextureType2DMultisample || type == MTL::TextureType2DMultisampleArray;
                // Depth and multisample textures cannot be shader-writable: the read-only one serves.
                if (writable && (depth || multisample)) {
                    placeholders.textures[s][c][1] = placeholders.textures[s][c][0];
                    continue;
                }
                auto* d = MTL::TextureDescriptor::alloc()->init();
                d->setTextureType(type);
                d->setPixelFormat(format);
                d->setWidth(1);
                d->setHeight(1);
                d->setSampleCount(multisample ? 4 : 1);
                d->setArrayLength(type == MTL::TextureTypeCubeArray || type == MTL::TextureType2DArray || type == MTL::TextureType1DArray || type == MTL::TextureType2DMultisampleArray ? 1 : 1);
                d->setStorageMode(depth || multisample ? MTL::StorageModePrivate : MTL::StorageModeShared);
                d->setHazardTrackingMode(MTL::HazardTrackingModeUntracked);
                d->setUsage(writable ? (MTL::TextureUsageShaderRead | MTL::TextureUsageShaderWrite) : (depth || multisample ? (MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget) : MTL::TextureUsageShaderRead));
                placeholderTextures.emplace_back(device->newTexture(d));
                d->release();
                Require(static_cast<bool>(placeholderTextures.back()), "placeholder texture creation failed");
                residency->addAllocation(placeholderTextures.back().get());
                placeholders.textures[s][c][writable] = placeholderTextures.back()->gpuResourceID()._impl;
            }
        }
    }
}

MappingDiff MetalRuntime::UpdateGuestMappings(std::span<const GuestRange> ranges, std::uint64_t generation) {
    auto diff = guest.Update(ranges, generation);
    bool changed = false;
    for (const auto& w : diff.dropped) {
        ZeroPm4::Note("win-drop", w.guestBase, w.guestBase + w.bytes, openSerial);
        const auto found = wraps.find(w.id);
        if (found == wraps.end()) continue;
        // Review G-1: the residency of a dropped window follows the batches that referenced it.
        const auto plan = PlanDroppedWindow(w, openSerial, CompletedSerial());
        auto* buffer = found->second.get();
        beginBatchIfNeeded();
        if (plan.addNow) {
            residency->addAllocation(buffer);
            changed = true;
        }
        if (plan.removeAtOpenCompletion) {
            // Runs in Reap before the batch (and its retired wraps) is destroyed.
            open->completions.push_back([this, buffer] {
                residency->removeAllocation(buffer);
                residency->commit();
            });
        } else if (w.resident || plan.addNow) {
            residency->removeAllocation(buffer);
            changed = true;
        }
        // Released after the open batch completed (it completes after every batch before it).
        open->retiredWraps.push_back(std::move(found->second));
        wraps.erase(found);
    }
    if (changed) residency->commit();
    return diff;
}

namespace {
// GX-RT-NATIVE: the host protection of a window's pages is read before it is wrapped (ReadGuard::CreateWrapAlias
// scanHost) whenever the page guard runs (resident mode), or with APS5_WRAP_CHECK=1; APS5_NO_WRAP_CHECK=1 turns it off.
bool WrapScanOn() {
    static const bool forced = [] { const char* v = std::getenv("APS5_WRAP_CHECK"); return v != nullptr && v[0] == '1'; }();
    static const bool off = [] { const char* v = std::getenv("APS5_NO_WRAP_CHECK"); return v != nullptr && v[0] == '1'; }();
    return !off && (forced || ReadGuard::Get().Available());
}
std::atomic<unsigned> g_wrapLogs{0};
}  // namespace

std::optional<GuestReference> MetalRuntime::ReferenceGuest(std::uint64_t address, std::uint64_t bytes) {
    beginBatchIfNeeded();
    auto ref = guest.Reference(address, bytes, openSerial);
    if (!ref) return std::nullopt;
    if (ref->created) {
        const auto* w = guest.Window(ref->window);
        // Host VA == guest VA: the runtime maps guest memory 1:1 and page aligned (§3.1).
        MTL::Buffer* buffer = nullptr;
        // GX-RT-RESIDENT: a window over guarded (PROT_NONE) pages of parked render targets is wrapped through a private
        // alias of the same pages carrying their pre-guard protection (MetalReadGuard.hpp: a NoCopy buffer created over
        // pages that are not read-write drops every GPU store). The alias lives as long as the buffer.
        // GX-RT-NATIVE: so is a window over any other page that is not read-write in the host (scanned, logged).
        bool aliasFailed = false;
        ReadGuard::WrapScan scan;
        const auto alias = ReadGuard::Get().CreateWrapAlias(static_cast<std::uintptr_t>(w->guestBase), static_cast<std::uintptr_t>(w->guestBase + w->bytes), &aliasFailed, WrapScanOn(), &scan);
        if (scan.otherPages != 0 && g_wrapLogs.fetch_add(1, std::memory_order_relaxed) < 32)
            std::fprintf(stderr, "[rt-resident] GX-WRAP-PROT: window [0x%llx, +0x%llx) has %zu page(s) outside the guard that are not read-write (first 0x%llx, prot %d)%s: %s\n",
                         static_cast<unsigned long long>(w->guestBase), static_cast<unsigned long long>(w->bytes), scan.otherPages, static_cast<unsigned long long>(scan.firstOther), scan.otherProtection,
                         scan.heldPages != 0 ? " and guarded pages" : "", aliasFailed ? "no alias could be made, the wrap is refused" : "wrapped through a read-write alias (a direct wrap drops every GPU store to the window)");
        if (!aliasFailed) {
            if (alias != 0) {
                const auto aliasBytes = static_cast<std::size_t>(w->bytes);
                buffer = device->newBuffer(reinterpret_cast<const void*>(alias), w->bytes, GuestWrapOptions, ^(void* pointer, NS::UInteger) {
                    ReadGuard::ReleaseWrapAlias(reinterpret_cast<std::uintptr_t>(pointer), aliasBytes);
                });
                if (buffer == nullptr) ReadGuard::ReleaseWrapAlias(alias, aliasBytes);
            } else {
                buffer = device->newBuffer(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(w->guestBase)), w->bytes, GuestWrapOptions, nullptr);
            }
        }
        if (buffer == nullptr) {
            // GX-RT-NATIVE: never leave the window registered without a wrap. Every later reference of its bytes found
            // it (gpuAddress 0, no buffer): label stores into it were skipped and binds pointed at address 0, silently,
            // because the native draw path catches this exception and lets the PM4 path draw.
            const auto base = w->guestBase, length = w->bytes;
            guest.ForgetUnwrapped(ref->window);
            Require(!aliasFailed, [&] { return "GX-RT-RESIDENT: cannot alias guest window [0x" + HexDigits(base) + ", +" + std::to_string(length) + ") for its wrap (mach_vm_remap); run with APS5_RT_EAGER_WRITEBACK=1"; });
            Require(false, "newBufferWithBytesNoCopy refused guest window [" + std::to_string(base) + ", +" + std::to_string(length) + ") (not page aligned, or not one VM region: METAL_DESIGN §3.1)");
        }
        guest.SetGpuAddress(ref->window, buffer->gpuAddress());
        wraps.emplace(ref->window, Ref<MTL::Buffer>(buffer));
        ref->gpuAddress = buffer->gpuAddress() + ref->offset;
    }
    return ref;
}

MTL::Buffer* MetalRuntime::WindowBuffer(std::uint64_t window) const {
    const auto found = wraps.find(window);
    return found != wraps.end() ? found->second.get() : nullptr;
}

void MetalRuntime::beginBatchIfNeeded() {
    if (commandBuffer != nullptr) return;
    if (gpuCapture) gpuCapture->boundary(device.get());  // GX-GPU-CAPTURE: frame boundaries are batch boundaries
    LocalPool pool;
    auto* descriptor = MTL::CommandBufferDescriptor::alloc()->init();
    // Untracked resources and our own lifetime management (retired wraps, rings): no retained refs.
    descriptor->setRetainedReferences(false);
    descriptor->setErrorOptions(MTL::CommandBufferErrorOptionEncoderExecutionStatus);
    commandBuffer = queue->commandBuffer(descriptor);
    descriptor->release();
    Require(commandBuffer != nullptr, "commandBuffer creation failed");
    commandBuffer->retain();
    open = std::make_unique<Batch>();
    open->serial = openSerial;
    if (passProfiler) passProfiler->beginBatch();
}

MTL::Fence* MetalRuntime::fenceFor(std::uint64_t encoder) { return fences[encoder % FenceRing].get(); }

void MetalRuntime::applyStep(const EncodeStep& step) {
    if (step.endCurrent) {
        auto* fence = fenceFor(step.endingEncoder);
        if (compute != nullptr) {
            compute->updateFence(fence);
            compute->endEncoding();
            compute->release();
            compute = nullptr;
        } else if (blit != nullptr) {
            blit->updateFence(fence);
            blit->endEncoding();
            blit->release();
            blit = nullptr;
        } else if (render != nullptr) {
            render->updateFence(fence, static_cast<MTL::RenderStages>(RenderFenceUpdateStages));
            render->endEncoding();
            render->release();
            render = nullptr;
            if (auto* dump = PassDump::Get(); dump != nullptr && dump->Active() && open) {
                if (auto work = dump->OnPassClose(commandBuffer, device.get(), fence)) open->completions.push_back(std::move(work));
            }
        }
    }
    if (step.begin != EncoderKind::None) lastEncoderOfBatch = step.encoder;
}

MTL::ComputeCommandEncoder* MetalRuntime::ComputeEncoder(const std::vector<ResourceUse>& uses) {
    beginBatchIfNeeded();
    // Profile mode: the caller's tag is taken first; work the hooks below record acquires its own encoders and tags.
    std::uint32_t tag = 0;
    if (passProfiler) tag = passProfiler->intern(takePassTag("compute"));
    if (beforeGuestUses && !inBeforeGuestUses) runBeforeGuestUses(uses);
    if (!pendingLabels.empty() && !flushingLabels)
        if (const auto conflict = labelsConflict(uses); conflict != LabelConflict::None) flushPendingLabels(conflict);
    if (passProfiler && compute != nullptr && passProfiler->splits(tag)) CloseEncoder();  // APS5_GPU_PASS_SPLIT
    const auto step = policy.Dispatch(uses);
    applyStep(step);
    if (step.begin == EncoderKind::Compute) {
        {
            LocalPool pool;
            if (passProfiler) {
                auto* d = MTL::ComputePassDescriptor::computePassDescriptor();
                d->setDispatchType(MTL::DispatchTypeConcurrent);
                if (const auto base = passProfiler->note('c', tag).base; base != PassProfiler::Unsampled) {
                    auto* a = d->sampleBufferAttachments()->object(0);
                    a->setSampleBuffer(passProfiler->bufferAt(base));
                    a->setStartOfEncoderSampleIndex(PassProfiler::indexAt(base));
                    a->setEndOfEncoderSampleIndex(PassProfiler::indexAt(base) + 1);
                }
                compute = commandBuffer->computeCommandEncoder(d);
            } else {
                compute = commandBuffer->computeCommandEncoder(MTL::DispatchTypeConcurrent);
            }
            Require(compute != nullptr, "computeCommandEncoder failed");
            compute->retain();  // released after endEncoding (applyStep)
        }
        for (const auto e : step.waitForEncoders) compute->waitForFence(fenceFor(e));
    }
    else if (passProfiler) passProfiler->bump('c', tag);
    if (step.memoryBarrier) {
        MTL::BarrierScope scope = 0;
        if (step.barrierBuffers) scope |= MTL::BarrierScopeBuffers;
        if (step.barrierTextures) scope |= MTL::BarrierScopeTextures;
        compute->memoryBarrier(scope);
    }
    return compute;
}

MTL::BlitCommandEncoder* MetalRuntime::BlitEncoder(const std::vector<ResourceUse>& uses) {
    beginBatchIfNeeded();
    // Profile mode: the caller's tag is taken first; work the hooks below record acquires its own encoders and tags.
    std::uint32_t tag = 0;
    if (passProfiler) tag = passProfiler->intern(takePassTag("blit"));
    if (beforeGuestUses && !inBeforeGuestUses) runBeforeGuestUses(uses);
    if (!pendingLabels.empty() && !flushingLabels)
        if (const auto conflict = labelsConflict(uses); conflict != LabelConflict::None) flushPendingLabels(conflict);
    if (passProfiler && blit != nullptr && passProfiler->splits(tag)) CloseEncoder();  // APS5_GPU_PASS_SPLIT
    const auto step = policy.Blit(uses);
    applyStep(step);
    if (step.begin == EncoderKind::Blit) {
        {
            LocalPool pool;
            if (passProfiler) {
                auto* d = MTL::BlitPassDescriptor::blitPassDescriptor();
                if (const auto base = passProfiler->note('b', tag).base; base != PassProfiler::Unsampled) {
                    auto* a = d->sampleBufferAttachments()->object(0);
                    a->setSampleBuffer(passProfiler->bufferAt(base));
                    a->setStartOfEncoderSampleIndex(PassProfiler::indexAt(base));
                    a->setEndOfEncoderSampleIndex(PassProfiler::indexAt(base) + 1);
                }
                blit = commandBuffer->blitCommandEncoder(d);
            } else {
                blit = commandBuffer->blitCommandEncoder();
            }
            Require(blit != nullptr, "blitCommandEncoder failed");
            blit->retain();  // released after endEncoding (applyStep)
        }
        for (const auto e : step.waitForEncoders) blit->waitForFence(fenceFor(e));
    } else if (passProfiler) {
        passProfiler->bump('b', tag);
    }
    return blit;
}

MTL::RenderCommandEncoder* MetalRuntime::RenderEncoder(const RenderPassKey& key, const std::vector<ResourceUse>& uses, const std::array<MTL::Texture*, 18>& textures, const std::array<std::uint64_t, 18>* guestAddresses) {
    beginBatchIfNeeded();
    std::string tag;
    std::uint32_t tagId = 0;
    if (passProfiler) {
        // Taken before the hooks below (their work tags itself). A draw without its own PassTag takes the caller's
        // render tag (RHI-native draws: PassRenderTag).
        tag = takePassTag(renderPassTag.empty() ? "untagged" : renderPassTag.c_str());
        tagId = passProfiler->intern(tag);
    }
    if (beforeGuestUses && !inBeforeGuestUses) runBeforeGuestUses(uses);
    if (!pendingLabels.empty() && !flushingLabels)
        if (const auto conflict = labelsConflict(uses); conflict != LabelConflict::None) flushPendingLabels(conflict);
    const auto step = policy.Draw(key, uses);
    applyStep(step);
    if (step.begin != EncoderKind::Render) {  // same attachments: the open pass continues
        if (passProfiler) passProfiler->bump('r', tagId);
        if (auto* dump = PassDump::Get(); dump != nullptr && dump->Active()) dump->OnDraw();
        return render;
    }
    // The descriptor is decided by the tested core (RenderTargets.hpp DescribeRenderPass); this only copies it.
    const auto plan = DescribeRenderPass(key, step);
    LocalPool pool;  // the pass descriptor; the encoder is retained below
    auto* pass = MTL::RenderPassDescriptor::renderPassDescriptor();
    const auto attach = [](MTL::RenderPassAttachmentDescriptor* a, const PassAttachmentDescriptor& d, MTL::Texture* texture) {
        Require(texture != nullptr, "render pass attachment without a texture");
        a->setTexture(texture);
        a->setLevel(d.level);
        a->setSlice(d.slice);
        a->setDepthPlane(d.depthPlane);
        a->setLoadAction(static_cast<MTL::LoadAction>(d.load));
        a->setStoreAction(static_cast<MTL::StoreAction>(d.store));
    };
    for (std::size_t i = 0; i < MaxColorAttachments; ++i) {
        const auto& d = plan.colors[i];
        if (!d.used) continue;
        auto* a = pass->colorAttachments()->object(i);
        attach(a, d, textures[i]);
        if (d.load == Mtl::LoadActionClear) a->setClearColor(MTL::ClearColor(d.clearColor[0], d.clearColor[1], d.clearColor[2], d.clearColor[3]));
        if (d.resolveTexture != 0) {
            Require(textures[10 + i] != nullptr, "render pass resolve target without a texture");
            a->setResolveTexture(textures[10 + i]);
        }
    }
    if (plan.depth.used) {
        auto* d = pass->depthAttachment();
        attach(d, plan.depth, textures[8]);
        if (plan.depth.load == Mtl::LoadActionClear) d->setClearDepth(plan.depth.clearDepth);
    }
    if (plan.stencil.used) {
        auto* s = pass->stencilAttachment();
        attach(s, plan.stencil, textures[9]);
        if (plan.stencil.load == Mtl::LoadActionClear) s->setClearStencil(plan.stencil.clearStencil);
    }
    if (visibility) {
        // GX-OCCLUSION-REAL: every pass can count (a query may begin while it is open); untouched offsets are kept.
        pass->setVisibilityResultBuffer(visibility.get());
        pass->setVisibilityResultType(MTL::VisibilityResultTypeAccumulate);
    }
    pass->setRenderTargetWidth(plan.width);
    pass->setRenderTargetHeight(plan.height);
    pass->setRenderTargetArrayLength(plan.arrayLength);
    if (plan.defaultRasterSampleCount != 0) pass->setDefaultRasterSampleCount(plan.defaultRasterSampleCount);
    if (passProfiler) {
        // The attachments: render area, colour formats in slot order, +depth/stencil format, MSAA samples.
        std::string target = std::to_string(plan.width) + "x" + std::to_string(plan.height);
        std::uint8_t colours = 0;
        bool hdr = false, display = false;
        NS::UInteger samples = 1;
        for (std::size_t i = 0; i < MaxColorAttachments; ++i) {
            if (!plan.colors[i].used || textures[i] == nullptr) continue;
            const auto format = textures[i]->pixelFormat();
            target += (colours++ == 0 ? " " : ",") + PassProfiler::FormatName(format);
            hdr = hdr || PassProfiler::FloatFormat(format);
            display = display || PassProfiler::DisplayFormat(format);
            samples = std::max(samples, textures[i]->sampleCount());
        }
        const bool ds = plan.depth.used || plan.stencil.used;
        if (auto* d = plan.depth.used ? textures[8] : plan.stencil.used ? textures[9] : nullptr; d != nullptr) {
            target += " +" + PassProfiler::FormatName(d->pixelFormat());
            samples = std::max(samples, d->sampleCount());
        }
        if (samples > 1) target += " x" + std::to_string(samples);
        auto& e = passProfiler->note('r', tagId);
        e.target = passProfiler->intern(target);
        e.colours = colours;
        e.depth = ds;
        e.hdr = hdr;
        e.display = display;
        if (e.base != PassProfiler::Unsampled) {
            auto* a = pass->sampleBufferAttachments()->object(0);
            a->setSampleBuffer(passProfiler->bufferAt(e.base));
            const auto index = PassProfiler::indexAt(e.base);
            a->setStartOfVertexSampleIndex(index);
            a->setEndOfVertexSampleIndex(index + 1);
            a->setStartOfFragmentSampleIndex(index + 2);
            a->setEndOfFragmentSampleIndex(index + 3);
        }
    }
    if (guestAddresses != nullptr && ([] { static const bool set = std::getenv("APS5_TRACE_RT_ADDR") != nullptr; return set; }())) {
        std::fprintf(stderr, "[rtaddr] pass %ux%u", plan.width, plan.height);
        for (std::size_t i = 0; i < MaxColorAttachments; ++i)
            if (plan.colors[i].used) std::fprintf(stderr, " c%zu=0x%llx", i, static_cast<unsigned long long>((*guestAddresses)[i]));
        if (plan.depth.used) std::fprintf(stderr, " d=0x%llx", static_cast<unsigned long long>((*guestAddresses)[8]));
        if (plan.stencil.used) std::fprintf(stderr, " s=0x%llx", static_cast<unsigned long long>((*guestAddresses)[9]));
        std::fputc('\n', stderr);
    }
    render = commandBuffer->renderCommandEncoder(pass);
    Require(render != nullptr, "renderCommandEncoder failed");
    renderVisibility = VisibilityOff;  // a new encoder starts with MTLVisibilityResultModeDisabled
    ++renderStateEpoch;  // (rhix3 GX-RHI-STATE-SKIP: a new encoder has no state)
    if (auto* dump = PassDump::Get(); dump != nullptr && dump->Active()) {
        std::vector<PassDump::Attachment> colours;
        int count = 0;
        MTL::Texture* first = nullptr;
        for (std::size_t i = 0; i < MaxColorAttachments; ++i) {
            if (!plan.colors[i].used) continue;
            ++count;
            if (first == nullptr) first = textures[i];
            colours.push_back({textures[i], static_cast<std::uint32_t>(plan.colors[i].level), static_cast<std::uint32_t>(plan.colors[i].slice), static_cast<int>(i), guestAddresses != nullptr ? (*guestAddresses)[i] : 0});
        }
        const bool ds = plan.depth.used || plan.stencil.used;
        char group[128];
        std::snprintf(group, sizeof group, "rt %ux%u c%d%s%s", plan.width, plan.height, count, ds ? "+ds" : "", plan.depth.used && plan.depth.load == Mtl::LoadActionClear ? " dclear" : "");
        std::string description = group;
        for (std::size_t i = 0; i < MaxColorAttachments; ++i)
            if (plan.colors[i].used) description += plan.colors[i].load == Mtl::LoadActionClear ? " clear" : plan.colors[i].load == Mtl::LoadActionLoad ? " load" : " dontcare";
        // Depth-only encoders are otherwise invisible in the dump; record their target so a frame's
        // shadow/prepass work can be told apart from the colour passes.
        if (plan.depth.used && guestAddresses != nullptr) { char text[40]; std::snprintf(text, sizeof text, " d=0x%llx", static_cast<unsigned long long>((*guestAddresses)[8])); description += text; }
        if (plan.stencil.used && guestAddresses != nullptr) { char text[40]; std::snprintf(text, sizeof text, " s=0x%llx", static_cast<unsigned long long>((*guestAddresses)[9])); description += text; }
        if (!tag.empty()) description += " | " + tag;
        dump->OnPassOpen(std::move(colours), std::move(description));
        dump->OnDraw();
    }
    render->retain();  // released after endEncoding (applyStep)
    // Waits before the first stage that can read guest memory (vertex/object/mesh).
    for (const auto e : step.waitForEncoders) render->waitForFence(fenceFor(e), static_cast<MTL::RenderStages>(RenderFenceWaitStages));
    return render;
}

MTL::RenderCommandEncoder* MetalRuntime::BindRenderTargets(const RenderTargetPlan& plan, const std::array<std::uint64_t, 10>& handles, const std::array<MTL::Texture*, 10>& textures, const std::vector<ResourceUse>& uses) {
    const auto key = MakeRenderPassKey(plan, handles);
    const auto clears = PlannedClears(plan, handles);
    // A fast clear is applied once: its metadata is marked expanded (CMASK 0xff) / uncompressed (DCC keys
    // 0xff) in record order before the pass that clears, so the next draw reads the stored state, keeps
    // the pass, and the host attachment is authoritative (AnyPS5 materializeCmaskClear / MarkDccUncompressed).
    static constexpr std::array<std::uint32_t, 4> Ones{0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
    std::string drawTag;
    if (passProfiler) drawTag = std::move(nextPassTag), nextPassTag.clear();
    for (const auto& e : plan.expand) {
        if (passProfiler) nextPassTag = "fill-expand";
        if (e.cmaskAddress != 0) Require(Fill(e.cmaskAddress, e.cmaskBytes, Ones), "CMASK expand of a fast-cleared color target: range not GPU fillable (unaligned or not mapped)");
        if (e.dccAddress != 0) Require(Fill(e.dccAddress, e.dccKeyBytes, Ones), "DCC keys of a fast-cleared color target: range not GPU fillable (unaligned or not mapped)");
    }
    for (const auto& [handle, value] : clears) policy.NoteClear(handle, value);
    if (passProfiler) nextPassTag = std::move(drawTag);
    std::array<MTL::Texture*, 18> all{};
    for (std::size_t i = 0; i < textures.size(); ++i) all[i] = textures[i];
    if (plan.packedDepthStencil) all[9] = textures[8];
    std::array<std::uint64_t, 18> guestAddresses{};
    for (std::size_t i = 0; i < plan.colors.size(); ++i)
        if (plan.colors[i].has_value()) guestAddresses[i] = plan.colors[i]->target.guestAddress;
    if (plan.depth.has_value()) guestAddresses[8] = plan.depth->target.guestAddress;
    if (plan.stencil.has_value()) guestAddresses[9] = plan.stencil->target.guestAddress;
    auto* encoder = RenderEncoder(key, uses, all, &guestAddresses);
    if (afterRenderTargets) afterRenderTargets(handles);  // GX-RT-REMARK
    return encoder;
}

void MetalRuntime::CloseEncoder() { applyStep(policy.Close()); }

void MetalRuntime::runBeforeGuestUses(const std::vector<ResourceUse>& uses) {
    inBeforeGuestUses = true;
    struct Reset {
        bool& flag;
        ~Reset() { flag = false; }
    } reset{inBeforeGuestUses};
    beforeGuestUses(uses);
}

bool MetalRuntime::Fill(std::uint64_t address, std::uint64_t bytes, std::span<const std::uint32_t, 4> pattern) {
    if (bytes == 0 || address % 4 != 0 || bytes % 4 != 0 || bytes / 4 > UINT32_MAX) return false;
    const auto ref = ReferenceGuest(address, bytes);
    if (!ref) return false;
    auto* pipeline = ComputePipeline(MakeComputePipelineKey(InternalKernelKey("anyps5_fill_pattern16"), {}), nullptr, "anyps5_fill_pattern16");
    if (passProfiler) nextPassTag = (nextPassTag.empty() ? std::string("fill") : nextPassTag) + "|" + std::to_string(std::bit_ceil(std::max<std::uint64_t>(bytes >> 10, 1))) + "KiB";
    auto* encoder = ComputeEncoder({ResourceUse{ref->window, false, address, address + bytes, true}});
    struct {
        std::uint32_t firstWord, wordCount, p0, p1, p2, p3;
    } params{0, static_cast<std::uint32_t>(bytes / 4), pattern[0], pattern[1], pattern[2], pattern[3]};
    encoder->setComputePipelineState(pipeline);
    encoder->setBuffer(WindowBuffer(ref->window), ref->offset, 0);
    encoder->setBytes(&params, sizeof(params), 2);
    const NS::UInteger width = pipeline->threadExecutionWidth();
    encoder->dispatchThreads(MTL::Size(params.wordCount, 1, 1), MTL::Size(width, 1, 1));
    labels.NoteWrite(address, bytes);
    ZeroPm4::Note("fill", address, address + bytes, openSerial, pattern[0]);
    return true;
}

bool MetalRuntime::Copy(std::uint64_t destination, std::uint64_t source, std::uint64_t bytes) {
    if (bytes == 0) return false;
    const auto src = ReferenceGuest(source, bytes);
    const auto dst = ReferenceGuest(destination, bytes);
    if (!src || !dst) return false;
    if (passProfiler) nextPassTag = "copy|" + std::to_string(std::bit_ceil(std::max<std::uint64_t>(bytes >> 10, 1))) + "KiB";
    auto* encoder = BlitEncoder({ResourceUse{src->window, false, source, source + bytes, false}, ResourceUse{dst->window, false, destination, destination + bytes, true}});
    encoder->copyFromBuffer(WindowBuffer(src->window), src->offset, WindowBuffer(dst->window), dst->offset, bytes);
    labels.NoteWrite(destination, bytes);
    ZeroPm4::Note("copy-gpu", destination, destination + bytes, openSerial);
    return true;
}

MetalRuntime::LabelConflict MetalRuntime::labelsConflict(const std::vector<ResourceUse>& uses) {
    LabelConflict found = LabelConflict::None;
    bool skipped = false;
    for (const auto& u : uses) {
        if (u.texture || u.host) continue;  // guest uses conflict by address alone (EncoderPolicy)
        bool overlaps = false;
        for (const auto& l : pendingLabels)
            if (u.begin < l.address + l.bytes && l.address < u.end) {
                overlaps = true;
                break;
            }
        if (!overlaps) continue;
        // GX-BATCH-WHY: a use spanning its whole window names no bytes (the BDA table's "may access anything in this
        // window", ResidentTargets.hpp ClassifyGuestUse); a precise use always flushes.
        const auto* w = guest.Window(u.resource);
        const bool broad = w != nullptr && w->bytes != 0 && u.begin <= w->guestBase && u.end >= w->guestBase + w->bytes;
        if (!broad) return LabelConflict::Precise;
        if (u.write) found = LabelConflict::BroadWrite;
        else if (SkipBroadLabelReads()) skipped = true;
        else if (found == LabelConflict::None) found = LabelConflict::BroadRead;
    }
    if (found == LabelConflict::None && skipped) ++stats.broadReadsSkipped;
    return found;
}

namespace {
// GX-LABEL-WB-ORDER: Submit() records the render-target write-backs (the retile of every dirty target, MetalTextures::FlushTargets)
// at the END of the batch that rendered them, and only then the coalesced labels. A label flushed any other time (a later
// encoder touches the label's bytes: flushPendingLabels from an encoder acquisition; or APS5_NO_LABEL_COALESCE, which blits each
// label as it is stored) is a blit in the middle of the batch, so the guest can see it (an end-of-pipe fence, a WRITE_DATA that
// signals "the pass is done") while the retile of the target it covers is still ahead in the same command buffer. Guest memory
// the guest then recycles (command buffers are carved from the same GPU pools as render targets: i5 zero PM4 buffer) is
// overwritten by the late retile with the target's stale texels. The hook below runs the write-backs first, so every label
// is recorded behind every write-back that precedes it in the guest's stream. Cost: one retile of the dirty targets per
// mid-batch label flush. APS5_NO_LABEL_WB_ORDER=1 restores the old order.
thread_local bool g_inSubmit = false;  // Submit() orders its own labels behind its write-backs

struct SubmitScope {
    SubmitScope() { g_inSubmit = true; }
    ~SubmitScope() { g_inSubmit = false; }
    SubmitScope(const SubmitScope&) = delete;
    SubmitScope& operator=(const SubmitScope&) = delete;
};

bool WriteBacksBeforeLabels(const std::function<void()>& beforeSubmit, bool& inBeforeSubmit, bool batchOpen, bool enabled) {
    static const bool off = std::getenv("APS5_NO_LABEL_WB_ORDER") != nullptr;
    if (off || !enabled || g_inSubmit || !beforeSubmit || !batchOpen || inBeforeSubmit) return false;
    inBeforeSubmit = true;
    struct Reset {
        bool& flag;
        ~Reset() { flag = false; }
    } reset{inBeforeSubmit};
    beforeSubmit();
    static std::atomic<std::uint64_t> ordered{0};
    const auto n = ordered.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n % 5000 == 0) std::fprintf(stderr, "[metal] GX-LABEL-WB-ORDER: %llu labels were published outside Submit; the dirty render targets were written back first each time\n", static_cast<unsigned long long>(n));
    return true;
}
// Thread of the write-backs recorded by WriteBacksBeforeLabels (GX-BATCH-WHY counts them apart from Submit's).
thread_local bool g_inLabelOrder = false;
}  // namespace

void MetalRuntime::NoteTargetWriteBack() {
    if (g_inSubmit && inBeforeSubmit) ++stats.writeBacksAtSubmit;
    else if (g_inLabelOrder) ++stats.writeBacksBeforeLabels;
    else ++stats.writeBacksOther;
}

void MetalRuntime::flushPendingLabels(LabelConflict cause) {
    if (pendingLabels.empty() || flushingLabels) return;
    flushingLabels = true;
    struct Reset {
        bool& flag;
        ~Reset() { flag = false; }
    } reset{flushingLabels};
    {
        g_inLabelOrder = true;
        struct Order {
            ~Order() { g_inLabelOrder = false; }
        } order;
        if (WriteBacksBeforeLabels(beforeSubmit, inBeforeSubmit, commandBuffer != nullptr, labelWriteBackOrder)) ++stats.orderFlushes;
    }
    auto queued = std::move(pendingLabels);
    pendingLabels.clear();
    if (g_labelFlushInSubmit) {
        ++stats.submitFlushes;
        stats.labelsAtSubmit += queued.size();
    } else {
        ++stats.midFlushes[static_cast<std::size_t>(cause)];
        stats.labelsMidBatch += queued.size();
    }
    if (LabelMergeOn() && queued.size() > 1) {
        // GX-LABEL-MERGE: drop a label the next one covers (LabelMergeOn has the rule).
        std::size_t kept = 0;
        for (std::size_t i = 0; i < queued.size(); ++i) {
            const auto& l = queued[i];
            if (kept != 0) {
                const auto& previous = queued[kept - 1];
                if (l.address <= previous.address && previous.address + previous.bytes <= l.address + l.bytes) {
                    ZeroPm4::Note("label-merged", previous.address, previous.address + previous.bytes, openSerial);
                    ++stats.labelsMerged;
                    queued[kept - 1] = l;
                    continue;
                }
            }
            if (kept != i) queued[kept] = l;
            ++kept;
        }
        queued.resize(kept);
    }
    // The tag the caller set for the encoder it is about to acquire (profile mode) is not the labels'.
    std::string callerTag;
    if (passProfiler) callerTag = std::move(nextPassTag);
    if (!LabelKernelOn() || !encodeLabelsByKernel(queued)) {
        for (const auto& l : queued) {
            // Re-resolved here: the range may have been unmapped since the store was recorded (nothing to publish then).
            const auto dst = ReferenceGuest(l.address, l.bytes);
            if (!dst) continue;
            if (WindowBuffer(dst->window) == nullptr) {  // GX-RT-NATIVE detector (cannot happen since ForgetUnwrapped)
                noteLabelWithoutWrap(l.address, l.bytes, dst->window);
                continue;
            }
            if (passProfiler) nextPassTag = "label";
            // Whole-range guest write use, as the immediate path: every label is its own blit encoder, ordered behind
            // the previous label by the fence chain. Copies inside one blit encoder are not ordered with each other on
            // untracked resources, so two labels sharing an encoder could become visible to a polling CPU in either
            // order (a waiter that saw label B could still read the older value of label A recorded before it).
            auto* encoder = BlitEncoder({ResourceUse{dst->window, false, 0, UINT64_MAX, true}});
            encodeLabel(encoder, l, WindowBuffer(dst->window), dst->offset);
            ++stats.labelEncoders;
            ZeroPm4::Note("label-flush", l.address, l.address + l.bytes, openSerial, g_labelFlushInSubmit ? 1u : 2u);
        }
    }
    if (passProfiler) nextPassTag = std::move(callerTag);
}

bool MetalRuntime::encodeLabelsByKernel(const std::vector<PendingLabel>& queued) {
    if (labelPipelineFailed) return false;
    // Dword-shaped labels only (WriteLabelOnGpu requires it; StoreLabelFrom does not): otherwise the blits do the flush.
    // A label above 16 KiB (one thread would copy it dword by dword) also leaves the flush to the blits.
    for (const auto& l : queued)
        if (l.address % 4 != 0 || l.bytes % 4 != 0 || l.bytes == 0 || l.bytes > (16u << 10) || l.slice.gpuAddress % 4 != 0 || (l.patch != nullptr && (l.patchAt % 4 != 0 || l.patchOffset % 4 != 0))) return false;
    if (!labelPipeline) {
        LocalPool pool;
        NS::Error* error = nullptr;
        auto* options = MTL::CompileOptions::alloc()->init();
        options->setLanguageVersion(MTL::LanguageVersion3_2);  // atomic_thread_fence(..., memory_order_seq_cst, ...)
        Ref<MTL::Library> library(device->newLibrary(NS::String::string(LabelKernelSource, NS::UTF8StringEncoding), options, &error));
        options->release();
        Ref<MTL::Function> function(library ? library->newFunction(NS::String::string("anyps5_label_store", NS::UTF8StringEncoding)) : nullptr);
        if (function) labelPipeline = Ref<MTL::ComputePipelineState>(device->newComputePipelineState(function.get(), &error));
        if (!labelPipeline) {
            labelPipelineFailed = true;
            std::fprintf(stderr, "[metal] GX-LABEL-KERNEL: the label kernel did not build (%s); labels keep one blit encoder each\n", error != nullptr ? error->localizedDescription()->utf8String() : "no error");
            return false;
        }
    }
    static thread_local std::vector<LabelOp> ops;
    static thread_local std::vector<ResourceUse> uses;
    static thread_local std::vector<MTL::Buffer*> sources;  // read through their GPU address: made resident / hazard-ordered below
    ops.clear();
    uses.clear();
    sources.clear();
    const auto noteSource = [&](MTL::Buffer* b) {
        if (b != nullptr && b != staging.get() && std::find(sources.begin(), sources.end(), b) == sources.end()) sources.push_back(b);
    };
    for (const auto& l : queued) {
        // Re-resolved here: the range may have been unmapped since the store was recorded (nothing to publish then).
        const auto dst = ReferenceGuest(l.address, l.bytes);
        if (!dst) continue;
        if (dst->gpuAddress == 0) {  // GX-RT-NATIVE detector (cannot happen since ForgetUnwrapped)
            noteLabelWithoutWrap(l.address, l.bytes, dst->window);
            continue;
        }
        if (std::none_of(uses.begin(), uses.end(), [&](const ResourceUse& u) { return u.resource == dst->window; }))
            uses.push_back(ResourceUse{dst->window, false, 0, UINT64_MAX, true});  // the same ordering-only use as a label blit
        noteSource(l.slice.buffer);
        if (l.patch == nullptr) {
            ops.push_back(LabelOp{dst->gpuAddress, l.slice.gpuAddress, static_cast<std::uint32_t>(l.bytes / 4), 1});
        } else {
            noteSource(l.patch);
            if (l.patchAt != 0) ops.push_back(LabelOp{dst->gpuAddress, l.slice.gpuAddress, static_cast<std::uint32_t>(l.patchAt / 4), 0});
            ops.push_back(LabelOp{dst->gpuAddress + l.patchAt, l.patch->gpuAddress() + l.patchOffset, 2, 0});
            const auto tail = l.patchAt + 8;
            if (tail < l.bytes) ops.push_back(LabelOp{dst->gpuAddress + tail, l.slice.gpuAddress + tail, static_cast<std::uint32_t>((l.bytes - tail) / 4), 0});
            ops.back().fence = 1;
        }
        ZeroPm4::Note("label-flush", l.address, l.address + l.bytes, openSerial, g_labelFlushInSubmit ? 1u : 2u);
    }
    if (ops.empty()) return true;
    if (passProfiler) nextPassTag = "label";
    // Its own encoder: it begins behind the fence of the encoder before it, so the labels land after everything recorded
    // so far (the write-backs of Submit / GX-LABEL-WB-ORDER included), as the per-label blits did.
    CloseEncoder();
    auto* encoder = ComputeEncoder(uses);
    encoder->setComputePipelineState(labelPipeline.get());
    // A source other than the staging ring (the hazard-tracked visibility buffer of GX-OCCLUSION-REAL, a StoreLabelFrom
    // buffer) is bound, so Metal orders the dispatch behind the passes that wrote it as it did for the blit; the shader
    // reaches it through its GPU address.
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (i == 0) encoder->setBuffer(sources[i], 0, 2);
        else encoder->useResource(sources[i], MTL::ResourceUsageRead);
    }
    if (sources.empty()) encoder->setBuffer(staging.get(), 0, 2);
    for (std::size_t at = 0; at < ops.size(); at += LabelOpsPerDispatch) {
        const auto count = static_cast<std::uint32_t>(std::min(LabelOpsPerDispatch, ops.size() - at));
        if (at != 0) encoder->memoryBarrier(MTL::BarrierScopeBuffers);  // the next chunk's stores after this one's
        encoder->setBytes(ops.data() + at, count * sizeof(LabelOp), 0);
        encoder->setBytes(&count, sizeof(count), 1);
        encoder->dispatchThreads(MTL::Size(1, 1, 1), MTL::Size(1, 1, 1));
        ++stats.labelDispatches;
    }
    ++stats.labelEncoders;
    return true;
}

void MetalRuntime::noteLabelWithoutWrap(std::uint64_t address, std::uint64_t bytes, std::uint64_t window) {
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 16)
        std::fprintf(stderr, "[rt-resident] GX-LABEL-DROP: label [0x%llx, +%llu) is in window %llu, which has no Metal buffer (its wrap failed): the store is lost\n",
                     static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(window));
}

bool MetalRuntime::StoreLabel(std::uint64_t address, std::span<const std::byte> bytes) {
    if (!ReferenceGuest(address, bytes.size())) return false;
    const auto slice = Stage(bytes.size());
    std::memcpy(slice.cpu, bytes.data(), bytes.size());
    return queueLabel(PendingLabel{slice, address, bytes.size()}, "label-queue");
}

bool MetalRuntime::StoreLabelPatched(std::uint64_t address, std::span<const std::byte> bytes, std::uint64_t patchAt, MTL::Buffer* source, std::uint64_t sourceOffset) {
    if (source == nullptr || patchAt % 4 != 0 || patchAt + 8 > bytes.size() || sourceOffset + 8 > source->length()) return false;
    if (!ReferenceGuest(address, bytes.size())) return false;
    const auto slice = Stage(bytes.size());
    std::memcpy(slice.cpu, bytes.data(), bytes.size());
    PendingLabel label{slice, address, bytes.size()};
    label.patch = source;
    label.patchAt = patchAt;
    label.patchOffset = sourceOffset;
    return queueLabel(label, "label-queue-patched");
}

void MetalRuntime::encodeLabel(MTL::BlitCommandEncoder* encoder, const PendingLabel& l, MTL::Buffer* window, std::uint64_t windowOffset) {
    if (l.patch == nullptr) {
        encoder->copyFromBuffer(l.slice.buffer, l.slice.offset, window, windowOffset, l.bytes);
        return;
    }
    // Disjoint ranges of one destination: no ordering is needed between them inside the encoder.
    if (l.patchAt != 0) encoder->copyFromBuffer(l.slice.buffer, l.slice.offset, window, windowOffset, l.patchAt);
    encoder->copyFromBuffer(l.patch, l.patchOffset, window, windowOffset + l.patchAt, 8);
    const auto tail = l.patchAt + 8;
    if (tail < l.bytes) encoder->copyFromBuffer(l.slice.buffer, l.slice.offset + tail, window, windowOffset + tail, l.bytes - tail);
}

bool MetalRuntime::StoreLabelFrom(std::uint64_t address, MTL::Buffer* source, std::uint64_t sourceOffset, std::uint64_t bytes) {
    if (source == nullptr || bytes == 0 || sourceOffset + bytes > source->length()) return false;
    if (!ReferenceGuest(address, bytes)) return false;
    return queueLabel(PendingLabel{Staging{nullptr, source->gpuAddress() + sourceOffset, source, sourceOffset}, address, bytes}, "label-queue-gpu");
}

bool MetalRuntime::queueLabel(const PendingLabel& label, const char* note) {
    const auto address = label.address;
    const auto bytes = label.bytes;
    static const bool immediate = std::getenv("APS5_NO_LABEL_COALESCE") != nullptr;
    ++stats.labelsQueued;
    if (!immediate) {
        pendingLabels.push_back(label);
        ZeroPm4::Note(note, address, address + bytes, openSerial);
        return true;
    }
    const auto dst = ReferenceGuest(address, bytes);
    if (!dst) return false;
    // A label must land after everything recorded before it: it is its own blit, ordered by the chain.
    g_inLabelOrder = true;
    if (WriteBacksBeforeLabels(beforeSubmit, inBeforeSubmit, commandBuffer != nullptr, labelWriteBackOrder)) ++stats.orderFlushes;  // GX-LABEL-WB-ORDER
    g_inLabelOrder = false;
    if (passProfiler) nextPassTag = "label";
    auto* encoder = BlitEncoder({ResourceUse{dst->window, false, 0, UINT64_MAX, true}});
    encodeLabel(encoder, label, WindowBuffer(dst->window), dst->offset);
    ++stats.labelEncoders;
    ++stats.midFlushes[static_cast<std::size_t>(LabelConflict::None)];
    ++stats.labelsMidBatch;
    ZeroPm4::Note("label-imm", address, address + bytes, openSerial);
    return true;
}

void MetalRuntime::EnableVisibilityResults(std::uint64_t bytes) {
    if (visibility || bytes == 0) return;
    // GX-OCCLUSION-OFFSET: setVisibilityResultMode offsets wrap at 256 KiB on Apple GPUs (counting at 262144 + x lands at x).
    Require(bytes <= VisibilityOffsetLimit, "visibility-result buffer above 256 KiB: Metal wraps the offsets beyond it");
    visibility = Ref<MTL::Buffer>(device->newBuffer(AlignUp(bytes, 16), MTL::ResourceStorageModeShared | MTL::ResourceHazardTrackingModeTracked));
    Require(static_cast<bool>(visibility), "visibility-result buffer allocation failed");
    std::memset(visibility->contents(), 0, visibility->length());
    residency->addAllocation(visibility.get());
    residency->commit();
}

void MetalRuntime::CountVisibility(std::optional<std::uint64_t> offset) {
    if (render == nullptr || !visibility) return;
    const auto want = offset.value_or(VisibilityOff);
    if (want == renderVisibility) return;
    Require(!offset || (*offset % 8 == 0 && *offset + 8 <= std::min<std::uint64_t>(visibility->length(), VisibilityOffsetLimit)), "visibility-result offset outside the buffer or above Metal's 256 KiB limit");
    render->setVisibilityResultMode(offset ? MTL::VisibilityResultModeCounting : MTL::VisibilityResultModeDisabled, offset.value_or(0));
    renderVisibility = want;
}

bool MetalRuntime::RewriteVisibilityZero(std::uint64_t offset, std::uint64_t zero, std::uint64_t replacement) {
    if (!visibility || offset % 8 != 0 || offset + 8 > visibility->length() || visibilityZeroFailed) return false;
    if (!visibilityZeroPipeline) {
        // Tiny diagnostic kernel compiled from source once (not part of the backend metallib).
        static constexpr const char* Source = R"(
#include <metal_stdlib>
using namespace metal;
kernel void anyps5_occlusion_zero_as_visible(device ulong* counters [[buffer(0)]], constant ulong3& p [[buffer(1)]]) {
    const uint slot = uint(p.x);
    if (counters[slot] == p.y) counters[slot] = p.z;
}
)";
        LocalPool pool;
        NS::Error* error = nullptr;
        Ref<MTL::Library> library(device->newLibrary(NS::String::string(Source, NS::UTF8StringEncoding), nullptr, &error));
        Ref<MTL::Function> function(library ? library->newFunction(NS::String::string("anyps5_occlusion_zero_as_visible", NS::UTF8StringEncoding)) : nullptr);
        if (function) visibilityZeroPipeline = Ref<MTL::ComputePipelineState>(device->newComputePipelineState(function.get(), &error));
        if (!visibilityZeroPipeline) {
            visibilityZeroFailed = true;
            std::fprintf(stderr, "[occlusion] APS5_OCCLUSION_ZERO_AS_VISIBLE: the rewrite kernel did not build (%s); zeros stay zeros\n", error != nullptr ? error->localizedDescription()->utf8String() : "no error");
            return false;
        }
    }
    constexpr std::uint64_t VisibilityResource = 0x0cc1'0000'0000ull;  // host-buffer id of the visibility buffer
    auto* encoder = ComputeEncoder({ResourceUse{VisibilityResource, false, offset, offset + 8, true, true}});
    const std::array<std::uint64_t, 4> params{offset / 8, zero, replacement, 0};  // ulong3 is 32 bytes in MSL
    encoder->setComputePipelineState(visibilityZeroPipeline.get());
    encoder->setBuffer(visibility.get(), 0, 0);
    encoder->setBytes(params.data(), sizeof params, 1);
    encoder->dispatchThreads(MTL::Size(1, 1, 1), MTL::Size(1, 1, 1));
    return true;
}

void MetalRuntime::ReadBackGuest(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges, std::function<void(std::vector<std::vector<std::byte>>)> done) {
    std::uint64_t total = 0;
    for (const auto& r : ranges) total += AlignUp(r.second, 16);
    auto buffer = std::make_shared<Ref<MTL::Buffer>>(device->newBuffer(std::max<std::uint64_t>(total, 16), MTL::ResourceStorageModeShared));
    Require(static_cast<bool>(*buffer), "read-back buffer allocation failed");
    std::memset((*buffer)->contents(), 0, (*buffer)->length());
    constexpr std::uint64_t ReadBackResource = 0x0cc2'0000'0000ull;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> placed;  // (offset in the read-back buffer, bytes copied)
    std::uint64_t at = 0;
    for (const auto& [address, bytes] : ranges) {
        const auto ref = bytes != 0 ? ReferenceGuest(address, bytes) : std::nullopt;
        if (!ref) {
            placed.emplace_back(at, 0);
        } else {
            auto* encoder = BlitEncoder({ResourceUse{ref->window, false, address, address + bytes, false}, ResourceUse{ReadBackResource, false, at, at + bytes, true, true}});
            encoder->copyFromBuffer(WindowBuffer(ref->window), ref->offset, buffer->get(), at, bytes);
            placed.emplace_back(at, bytes);
        }
        at += AlignUp(bytes, 16);
    }
    AfterBatch([buffer, placed, done = std::move(done)] {
        std::vector<std::vector<std::byte>> out;
        const auto* base = static_cast<const std::byte*>((*buffer)->contents());
        for (const auto& [offset, bytes] : placed) out.emplace_back(base + offset, base + offset + bytes);
        done(std::move(out));
    });
}

MetalRuntime::Staging MetalRuntime::Stage(std::uint64_t bytes) {
    Require(bytes != 0 && bytes <= StagingBytes / 4, [&] { return "staging request of " + std::to_string(bytes) + " bytes is outside the ring's limits"; });
    beginBatchIfNeeded();
    auto offset = stagingRing->Allocate(bytes, openSerial);
    if (!offset) {
        // Back-pressure: wait for the oldest unfinished batch. Never the open batch: submitting it here
        // would split a dispatch's slices across two batches (callers check StagingNearlyFull first).
        const auto oldest = stagingRing->OldestSerial();
        Require(oldest != 0 && oldest < openSerial, "staging ring filled by the open batch alone (StagingNearlyFull was not honoured)");
        Wait(oldest);
        beginBatchIfNeeded();
        offset = stagingRing->Allocate(bytes, openSerial);
        Require(offset.has_value(), "staging ring exhausted after waiting");
    }
    return Staging{static_cast<std::byte*>(staging->contents()) + *offset, staging->gpuAddress() + *offset, staging.get(), *offset};
}

MTL::Buffer* MetalRuntime::Scratch(std::uint64_t bytes) {
    beginBatchIfNeeded();
    if (!scratch || scratch->length() < bytes) {
        Require(bytes <= facts.maxBufferLength, "LDS scratch of " + std::to_string(bytes) + " bytes exceeds MTLDevice.maxBufferLength");
        if (scratch) {
            // Still used by batches up to the open one: it leaves the residency set (which retains it)
            // and is released only when the open batch completed.
            auto parked = std::make_shared<Ref<MTL::Buffer>>(std::move(scratch));
            open->completions.push_back([this, parked] {
                residency->removeAllocation(parked->get());
                residency->commit();
            });
        }
        const auto size = AlignUp(bytes, 1ull << 20);
        scratch = Ref<MTL::Buffer>(device->newBuffer(size, MTL::ResourceStorageModePrivate | MTL::ResourceHazardTrackingModeUntracked));
        Require(static_cast<bool>(scratch), "LDS scratch allocation failed");
        residency->addAllocation(scratch.get());
        residency->commit();
    }
    return scratch.get();
}

MTL::Buffer* MetalRuntime::Transient(std::uint64_t bytes) {
    beginBatchIfNeeded();
    Require(bytes != 0 && bytes <= facts.maxBufferLength, [&] { return "transient buffer of " + std::to_string(bytes) + " bytes exceeds MTLDevice.maxBufferLength"; });
    const auto size = AlignUp(bytes, 256);
    // GX-TRANSIENT-BUDGET back-pressure: older batches' transients are released by their completion (Reap).
    if (transientBudget.InFlight() + size > transientBudget.Budget()) Reap();
    if (const auto target = transientBudget.WaitTarget(size, openSerial)) {
        Telemetry::Add(Telemetry::Counter::TransientWaitCount);
        Telemetry::Scope transientWaitScope(Telemetry::Counter::TransientWaitUsSum);  // subset of gpu_wait_us_sum
        Require(Wait(*target), "Metal device error while waiting for transient buffers: " + DeviceError());
        beginBatchIfNeeded();
    }
    Ref<MTL::Buffer> buffer;
    if (TransientPoolEnabled()) {
        if (const auto found = transientPool.find(size); found != transientPool.end() && !found->second.empty()) {
            buffer = std::move(found->second.back());
            found->second.pop_back();
            transientPoolBytes -= size;
        }
    }
    if (!buffer) {
        buffer = Ref<MTL::Buffer>(device->newBuffer(size, MTL::ResourceStorageModePrivate | MTL::ResourceHazardTrackingModeUntracked));
        Require(static_cast<bool>(buffer), [&] { return "transient buffer allocation of " + std::to_string(bytes) + " bytes failed"; });
    }
    auto* result = buffer.get();
    open->transients.emplace_back(std::move(buffer));
    transientBudget.Allocated(openSerial, size);
    if (transientBudget.OpenOverBudget(openSerial) && transientOverBudgetReported != openSerial) {
        transientOverBudgetReported = openSerial;
        Telemetry::Add(Telemetry::Counter::StagingBreachCount);
        std::fprintf(stderr, "[metal] batch %llu: transient texture staging %llu MiB exceeds the %llu MiB budget (one command's uploads; METAL_DESIGN §3.4)\n", static_cast<unsigned long long>(openSerial), static_cast<unsigned long long>(transientBudget.BatchBytes(openSerial) >> 20), static_cast<unsigned long long>(transientBudget.Budget() >> 20));
    }
    return result;
}

// perf (GX-RESIDENCY-COALESCE): MTLResidencySet::commit is a synchronous IOGPU call (IOGPUResourceGroupUpdateResources,
// ~1 ms with this working set: 218 of 3345 draw-thread samples in gi1-4, every texture create, view create and drop
// paid one). The changes only have to be in effect when a command buffer that uses them is committed, and Submit
// already commits the set right before commandBuffer->commit(): so adds and removes are batched there. A removed
// allocation stays retained by the set (and alive) until that commit, at most one batch later.
// APS5_RESIDENCY_COMMIT_EAGER=1 commits at every call as before.
namespace {
bool EagerResidencyCommit() {
    static const bool eager = std::getenv("APS5_RESIDENCY_COMMIT_EAGER") != nullptr;
    return eager;
}
}  // namespace

void MetalRuntime::AddResident(MTL::Allocation* allocation) {
    residency->addAllocation(allocation);
    if (EagerResidencyCommit()) residency->commit();
    else residencyDirty.store(true, std::memory_order_release);
}

void MetalRuntime::RemoveResident(MTL::Allocation* allocation) {
    residency->removeAllocation(allocation);
    if (EagerResidencyCommit()) residency->commit();
    else residencyDirty.store(true, std::memory_order_release);
}

void MetalRuntime::PresentDrawable(MTL::Drawable* drawable) {
    beginBatchIfNeeded();
    CloseEncoder();
    if (auto* dump = PassDump::Get()) dump->OnPresent();
    commandBuffer->presentDrawable(drawable);
}

std::string MetalRuntime::DeviceError() const {
    std::lock_guard lock(completionMutex);
    return deviceError;
}

namespace {
alignas(128) std::atomic<std::uint64_t> pendingCompletionActions{0};  // own cache line: polled by the queue workers
}

std::uint64_t PendingCompletionActions() { return pendingCompletionActions.load(std::memory_order_acquire); }

std::uint64_t BatchesInFlight() {
    const auto submitted = g_submittedSerial.load(std::memory_order_relaxed);
    const auto done = g_completedSerial.load(std::memory_order_relaxed);
    return submitted > done ? submitted - done : 0;
}

void MetalRuntime::countBatchEnd(bool empty) {
    ++stats.batches;
    if (empty) ++stats.empty;
    ++stats.ends[static_cast<std::size_t>(batchEndReason)];
    if (!BatchEndReportOn()) return;
    const auto now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (stats.windowStartNs == 0) stats.windowStartNs = now;
    if (now - stats.windowStartNs < 10'000'000'000ull) return;
    const double seconds = static_cast<double>(now - stats.windowStartNs) / 1e9;
    std::string line;
    char text[640];
    std::snprintf(text, sizeof text, "[batch-end] %.1f s: %llu batches (%llu empty) by reason:", seconds, static_cast<unsigned long long>(stats.batches), static_cast<unsigned long long>(stats.empty));
    line += text;
    for (std::size_t i = 0; i < static_cast<std::size_t>(BatchEnd::Count); ++i) {
        if (stats.ends[i] == 0) continue;
        std::snprintf(text, sizeof text, " %s %llu", BatchEndNames[i], static_cast<unsigned long long>(stats.ends[i]));
        line += text;
    }
    std::snprintf(text, sizeof text, " | labels: %llu queued, %llu merged; %llu at submit in %llu flushes; %llu mid-batch in %llu flushes (precise %llu, broad-read %llu, broad-write %llu, immediate %llu; broad reads skipped %llu)",
                  static_cast<unsigned long long>(stats.labelsQueued), static_cast<unsigned long long>(stats.labelsMerged), static_cast<unsigned long long>(stats.labelsAtSubmit), static_cast<unsigned long long>(stats.submitFlushes),
                  static_cast<unsigned long long>(stats.labelsMidBatch), static_cast<unsigned long long>(stats.midFlushes[1] + stats.midFlushes[2] + stats.midFlushes[3] + stats.midFlushes[0]), static_cast<unsigned long long>(stats.midFlushes[1]),
                  static_cast<unsigned long long>(stats.midFlushes[2]), static_cast<unsigned long long>(stats.midFlushes[3]), static_cast<unsigned long long>(stats.midFlushes[0]), static_cast<unsigned long long>(stats.broadReadsSkipped));
    line += text;
    std::snprintf(text, sizeof text, "; %llu label encoders (%llu kernel dispatches) | target write-backs: %llu at submit, %llu before mid-batch labels (%llu WB-ORDER flushes), %llu other",
                  static_cast<unsigned long long>(stats.labelEncoders), static_cast<unsigned long long>(stats.labelDispatches), static_cast<unsigned long long>(stats.writeBacksAtSubmit),
                  static_cast<unsigned long long>(stats.writeBacksBeforeLabels), static_cast<unsigned long long>(stats.orderFlushes), static_cast<unsigned long long>(stats.writeBacksOther));
    line += text;
    std::snprintf(text, sizeof text, " | cap cuts below the cap %llu (GX-BATCH-WORK-RESET %s)", static_cast<unsigned long long>(earlyCapCuts.exchange(0, std::memory_order_relaxed)), BatchWorkResetOn() ? "on" : "off");
    line += text;
    if (stats.hazardReads != 0 || stats.hazardWrites != 0 || std::getenv("APS5_TRACE_RT_HAZARDS") != nullptr) {
        std::snprintf(text, sizeof text, " | in-batch uses of un-written-back target bytes: %llu reads, %llu stores", static_cast<unsigned long long>(stats.hazardReads), static_cast<unsigned long long>(stats.hazardWrites));
        line += text;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
    stats = BatchStats{};
    stats.windowStartNs = now;
}

void MetalRuntime::AfterBatch(std::function<void()> action) {
    beginBatchIfNeeded();
    open->completions.push_back(std::move(action));
}

std::uint64_t MetalRuntime::CompletedSerial() const { return event->signaledValue(); }

std::uint64_t MetalRuntime::Submit() {
    const SubmitScope submitScope;  // GX-LABEL-WB-ORDER
    countBatchEnd(commandBuffer == nullptr);  // GX-BATCH-WHY
    if (beforeSubmit && commandBuffer != nullptr && !inBeforeSubmit) {
        // Work that must end the batch it belongs to (render-target write-backs), recorded before it closes.
        inBeforeSubmit = true;
        struct Reset {
            bool& flag;
            ~Reset() { flag = false; }
        } reset{inBeforeSubmit};
        beforeSubmit();
    }
    beginBatchIfNeeded();  // an empty batch still advances the serial (AnyPS5 SubmitAndEpoch)
    g_labelFlushInSubmit = true;
    flushPendingLabels();  // GX-LABEL-COALESCE: after the write-backs above, so a label lands behind everything recorded
    g_labelFlushInSubmit = false;
    CloseEncoder();
    const auto serial = openSerial;
    ZeroPm4::NoteSerials(serial, 0);
    ZeroPm4::Note("batch-submit", 0, 0, serial);
    // Working set (review G-0): make this batch's windows resident, retire idle/LRU ones.
    const auto plan = guest.PlanResidency(serial, CompletedSerial(), serial > IdleBatches ? serial - IdleBatches : 0, guestBudget);
    for (const auto id : plan.add) residency->addAllocation(WindowBuffer(id));
    for (const auto id : plan.remove) {
        const auto found = wraps.find(id);
        if (found == wraps.end()) continue;
        residency->removeAllocation(found->second.get());
        open->retiredWraps.push_back(std::move(found->second));
        wraps.erase(found);
    }
    // Also the adds/removes of AddResident/RemoveResident since the last commit (GX-RESIDENCY-COALESCE).
    const bool residencyPending = residencyDirty.exchange(false, std::memory_order_acq_rel);
    if (residencyPending || !plan.add.empty() || !plan.remove.empty()) residency->commit();
    if (plan.overBudget) {
        // Rate-limited: with GX-GUEST-BUDGET-FLEX an over-budget batch is the expected steady state, not an anomaly.
        static std::uint64_t overBudgetReports = 0;
        if (overBudgetReports++ % 256 == 0)
            std::fprintf(stderr, "[metal] batch %llu: resident guest working set %llu MiB exceeds the %llu MiB guest budget (METAL_DESIGN §3.4); %llu over-budget batches, %llu budget flexes (GX-GUEST-BUDGET-FLEX)\n", static_cast<unsigned long long>(serial), static_cast<unsigned long long>(plan.residentBytes >> 20), static_cast<unsigned long long>(guestBudget >> 20), static_cast<unsigned long long>(overBudgetReports), static_cast<unsigned long long>(guest.BudgetFlexes()));
    }
    commandBuffer->encodeSignalEvent(event.get(), serial);
    std::shared_ptr<PassProfiler::BatchRec> passRec;
    if (passProfiler) passRec = passProfiler->submit();  // APS5_GPU_PASS_TIMING: resolved in the completion handler
    commandBuffer->addCompletedHandler([this, serial, profiler = passProfiler, passRec](MTL::CommandBuffer* buffer) {
        if (profiler) {
            const double start = buffer->GPUStartTime(), end = buffer->GPUEndTime();
            profiler->complete(*passRec, end > start && start > 0 ? (end - start) * 1000.0 : 0.0);
        }
        // APS5_PROFILE_GPU: GPU execution time of the batches (GPUEndTime - GPUStartTime), one
        // [gpu-time] line per 10 s: whether a frame is bound by the GPU itself.
        static const bool profileGpu = std::getenv("APS5_PROFILE_GPU") != nullptr;
        if (profileGpu) {
            static std::mutex m;
            static double busy = 0, maxMs = 0, windowStart = 0, firstStart = 0, lastEnd = 0;
            static std::uint64_t batches = 0;
            const double start = buffer->GPUStartTime(), end = buffer->GPUEndTime();
            std::lock_guard lock(m);
            if (end > start && start > 0) {
                const double ms = (end - start) * 1000.0;
                busy += ms;
                maxMs = std::max(maxMs, ms);
                ++batches;
                if (windowStart == 0) windowStart = firstStart = start;
                lastEnd = std::max(lastEnd, end);
                if (end - windowStart >= 10.0) {
                    std::fprintf(stderr, "[gpu-time] %.1f s window: batches %llu gpu_busy_ms %.0f (%.0f%%) max_batch_ms %.1f\n", end - windowStart, static_cast<unsigned long long>(batches), busy, 100.0 * busy / ((end - windowStart) * 1000.0), maxMs);
                    busy = 0;
                    maxMs = 0;
                    batches = 0;
                    windowStart = end;
                }
            }
        }
        {
            // Always-on GPU busy time (APS5_PROFILE_GPU needs a special run and was never captured on a clean menu).
            const double gpuStart = buffer->GPUStartTime(), gpuEnd = buffer->GPUEndTime();
            if (gpuEnd > gpuStart && gpuStart > 0) {
                Telemetry::Add(Telemetry::Counter::GpuBusyUsSum, static_cast<std::uint64_t>((gpuEnd - gpuStart) * 1e6));
                Telemetry::Add(Telemetry::Counter::GpuBatches);
            }
        }
        if (buffer->status() == MTL::CommandBufferStatusError) {
            std::lock_guard lock(completionMutex);
            if (deviceError.empty()) deviceError = "batch " + std::to_string(serial) + ": " + ErrorText(buffer->error());
        }
        onCompleted(serial);
    });
    labels.MarkSubmitted(serial);
    {
        std::lock_guard lock(completionMutex);
        lastEncoderOf[serial] = lastEncoderOfBatch;
        // Counted when the batch leaves the open slot: only a submitted batch can be reaped (PendingCompletionActions).
        if (!open->completions.empty()) pendingCompletionActions.fetch_add(open->completions.size(), std::memory_order_acq_rel);
        inFlight.push_back(std::move(open));
        ++pendingCallbacks;
    }
    commandBuffer->commit();
    commandBuffer->release();
    commandBuffer = nullptr;
    NoteBatchCommitted();  // GX-BATCH-WORK-RESET (MetalWorkCounter.hpp)
    ++openSerial;
    g_submittedSerial.store(serial, std::memory_order_relaxed);  // BatchesInFlight
    return serial;
}

void MetalRuntime::onCompleted(std::uint64_t serial) {
    std::lock_guard lock(completionMutex);
    finishedSerials.push_back(serial);
    --pendingCallbacks;
    callbacksFinished.notify_all();
    auto prev = completed.load(std::memory_order_relaxed);
    while (prev < serial && !completed.compare_exchange_weak(prev, serial, std::memory_order_release)) {}
    auto shown = g_completedSerial.load(std::memory_order_relaxed);
    while (shown < serial && !g_completedSerial.compare_exchange_weak(shown, serial, std::memory_order_relaxed)) {}
}

bool MetalRuntime::WaitSignaled(std::uint64_t serial) const {
    // `serial` comes from a SubmitAndEpoch under the mutex (submitted); openSerial is not read here
    // because another thread may be recording.
    while (!event->waitUntilSignaledValue(serial, 1000)) {
        std::lock_guard lock(completionMutex);
        if (!deviceError.empty()) return false;
    }
    std::lock_guard lock(completionMutex);
    return deviceError.empty();
}

bool MetalRuntime::Wait(std::uint64_t serial) {
    if (serial >= openSerial) {
        Require(serial == openSerial, "waiting for a batch that was never recorded");
        const BatchEndScope why(BatchEnd::CpuWait);
        Submit();
    }
    // Time the CP thread spends parked on the GPU (only when it actually has to wait): the CP-thread profile
    // had 62% of the worker in this call (waitForAccess 26%, Transient back-pressure 35%).
    Telemetry::Scope waitScope(Telemetry::Counter::GpuWaitUsSum);
    if (event->signaledValue() < serial) Telemetry::Add(Telemetry::Counter::GpuWaitCount);
    // The shared event is signalled in submission order on the one queue.
    while (!event->waitUntilSignaledValue(serial, 1000)) {
        std::lock_guard lock(completionMutex);
        if (!deviceError.empty()) break;
    }
    Reap();
    std::lock_guard lock(completionMutex);
    return deviceError.empty();
}

void MetalRuntime::Reap() {
    const auto done = CompletedSerial();
    ZeroPm4::NoteSerials(0, done);
    std::vector<std::unique_ptr<Batch>> finished;
    std::uint64_t lastEncoder = 0;
    {
        std::lock_guard lock(completionMutex);
        while (!inFlight.empty() && inFlight.front()->serial <= done) {
            const auto s = inFlight.front()->serial;
            if (const auto e = lastEncoderOf.find(s); e != lastEncoderOf.end()) {
                lastEncoder = std::max(lastEncoder, e->second);
                lastEncoderOf.erase(e);
            }
            finished.push_back(std::move(inFlight.front()));
            inFlight.pop_front();
        }
    }
    if (lastEncoder != 0) policy.Retire(lastEncoder);
    stagingRing->Retire(done);
    if (TransientPoolEnabled()) {
        for (auto& batch : finished) {
            for (auto& buffer : batch->transients) {
                const auto size = static_cast<std::uint64_t>(buffer->length());
                if (transientPoolBytes + size <= TransientPoolLimit) {
                    transientPool[size].emplace_back(std::move(buffer));
                    transientPoolBytes += size;
                }
            }
        }
    }
    // Any transient buffers not retained by the bounded pool are released with their batches.
    transientBudget.Retire(done);
    // Uncounted before they run: the actions run on this thread right below, so no reaper may go idle on them,
    // and an action that throws cannot leave the queue workers polling forever.
    for (auto& batch : finished)
        if (!batch->completions.empty()) pendingCompletionActions.fetch_sub(batch->completions.size(), std::memory_order_acq_rel);
    for (auto& batch : finished) {
        for (auto& action : batch->completions) action();
        labels.RetireBatch(batch->serial);
    }
}

MTL::Function* MetalRuntime::internalFunction(const char* name) {
    LocalPool pool;
    auto* f = internal->newFunction(Str(name));
    Require(f != nullptr, std::string("internal kernel ") + name + " is missing from the backend metallib");
    return f;
}

// GX-LIVE-SHADERS: a variant missing from the AOT manifest used to stay skipped for the whole session (best-effort
// boot), so a new area whose composite or lighting pass used an unharvested shader stayed black until the next
// offline harvest (SoS play-1031: 60 misses over 26 min, black screen in the cave/market). With APS5_LIVE_SHADERS=1
// each new key is compiled once in the background: the anyps5-shaderc binary (APS5_LIVE_SHADERC) turns the SPIR-V
// into MSL + reflection exactly as the harvest does, then MTLDevice newLibraryWithSource compiles it with the
// offline flags (Metal 3.1, safe math, preserve invariance). The draw is skipped until the variant lands
// (a few hundred ms), then drawn. The miss is still dumped, so the offline harvest (and its gpu2 rewrites) keeps
// working. APS5_LIVE_SHADERS_THREADS (default 2) worker threads at utility QoS (E-cores).
struct MetalRuntime::LiveCompiler {
    std::string shaderc;
    std::string dir;
    unsigned threadCount = 2;
    std::mutex mutex;  // everything below
    std::condition_variable wake;
    std::deque<std::pair<std::uint64_t, std::vector<std::uint32_t>>> queue;
    std::unordered_set<std::uint64_t> seen;
    std::deque<Ref<MTL::Library>> libraries;
    std::vector<std::thread> threads;
    bool stop = false;
    std::atomic<std::uint64_t> compiled{0}, failed{0};
    ~LiveCompiler() {
        {
            const std::lock_guard lock(mutex);
            stop = true;
        }
        wake.notify_all();
        for (auto& t : threads)
            if (t.joinable()) t.join();
    }
};

MTL::Library* MetalRuntime::libraryFor(std::uint32_t index) {
    if (index < VariantManifest::kLiveLibraryBase) return index < libraries.size() ? libraries[index].get() : nullptr;
    if (!live) return nullptr;
    const std::lock_guard lock(live->mutex);
    const auto slot = index - VariantManifest::kLiveLibraryBase;
    return slot < live->libraries.size() ? live->libraries[slot].get() : nullptr;
}

std::string MetalRuntime::libraryName(std::uint32_t index) const {
    if (index < VariantManifest::kLiveLibraryBase) return index < manifest.Libraries().size() ? manifest.Libraries()[index] : "?";
    return "live library " + std::to_string(index - VariantManifest::kLiveLibraryBase);
}

bool MetalRuntime::RequestLiveVariant(std::uint64_t key, std::span<const std::uint32_t> words) {
    static const bool enabled = [] {
        const char* v = std::getenv("APS5_LIVE_SHADERS");
        return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
    }();
    if (!enabled || words.empty()) return false;
    {
        static std::once_flag once;
        std::call_once(once, [this] {
            auto c = std::make_unique<LiveCompiler>();
            if (const char* s = std::getenv("APS5_LIVE_SHADERC"); s != nullptr) c->shaderc = s;
            if (c->shaderc.empty() || ::access(c->shaderc.c_str(), X_OK) != 0) {
                std::fprintf(stderr, "[gpu] live shaders: off (APS5_LIVE_SHADERC '%s' is not an executable anyps5-shaderc)\n", c->shaderc.c_str());
                return;
            }
            const char* tmp = std::getenv("TMPDIR");
            c->dir = std::string(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp") + "/anyps5-live-" + std::to_string(::getpid());
            std::error_code ec;
            std::filesystem::create_directories(c->dir + "/msl", ec);
            if (ec) {
                std::fprintf(stderr, "[gpu] live shaders: off (cannot create %s: %s)\n", c->dir.c_str(), ec.message().c_str());
                return;
            }
            if (const char* n = std::getenv("APS5_LIVE_SHADERS_THREADS"); n != nullptr) c->threadCount = std::clamp(static_cast<unsigned>(std::strtoul(n, nullptr, 10)), 1u, 6u);
            std::fprintf(stderr, "[gpu] live shaders: on (%u threads, %s, work dir %s)\n", c->threadCount, c->shaderc.c_str(), c->dir.c_str());
            live = std::move(c);
        });
    }
    if (!live) return false;
    const std::lock_guard lock(live->mutex);
    if (live->stop || !live->seen.insert(key).second) return true;
    live->queue.emplace_back(key, std::vector<std::uint32_t>(words.begin(), words.end()));
    if (live->threads.empty())
        for (unsigned i = 0; i < live->threadCount; ++i) live->threads.emplace_back([this] { liveWorker(); });
    live->wake.notify_one();
    return true;
}

namespace {
std::string ReadText(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}
}

void MetalRuntime::liveWorker() {
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    pthread_setname_np("aps5-live-shaders");
    for (;;) {
        std::pair<std::uint64_t, std::vector<std::uint32_t>> job;
        {
            std::unique_lock lock(live->mutex);
            live->wake.wait(lock, [this] { return live->stop || !live->queue.empty(); });
            if (live->stop) return;
            job = std::move(live->queue.front());
            live->queue.pop_front();
        }
        LocalPool pool;
        const auto start = std::chrono::steady_clock::now();
        const auto key = job.first;
        char stem[40];
        std::snprintf(stem, sizeof(stem), "live_%016llx", static_cast<unsigned long long>(key));
        const std::string spv = live->dir + "/" + stem + ".spv";
        const std::string msl = live->dir + "/msl";
        const std::string log = live->dir + "/" + stem + ".log";
        const auto fail = [&](const std::string& why) {
            live->failed.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[gpu] live shader %016llx failed: %s\n", static_cast<unsigned long long>(key), why.c_str());
        };
        {
            std::ofstream out(spv, std::ios::binary);
            out.write(reinterpret_cast<const char*>(job.second.data()), static_cast<std::streamsize>(job.second.size() * sizeof(std::uint32_t)));
            if (!out) {
                fail("cannot write " + spv);
                continue;
            }
        }
        // SPIR-V -> MSL + reflection (the harvest's anyps5-shaderc invocation).
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&actions, 1, 2);
        posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
        std::vector<std::string> args = {live->shaderc, "--no-syntax-check", "-o", msl, spv};
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        pid_t pid = 0;
        const int spawned = posix_spawn(&pid, live->shaderc.c_str(), &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        if (spawned != 0) {
            fail(std::string("posix_spawn: ") + std::strerror(spawned));
            continue;
        }
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fail("anyps5-shaderc exit " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1) + " (log " + log + ")");
            continue;
        }
        const std::string source = ReadText(msl + "/" + stem + ".metal");
        const std::string reflection = ReadText(msl + "/" + stem + ".json");
        if (source.empty() || reflection.empty()) {
            fail("shaderc wrote no MSL/reflection for " + std::string(stem));
            continue;
        }
        const auto shadercDone = std::chrono::steady_clock::now();
        // MSL -> library with the offline flags (gfx/scripts/build_metallib.sh "Fixed flags").
        auto* options = MTL::CompileOptions::alloc()->init();
        options->setLanguageVersion(MTL::LanguageVersion3_1);
        options->setFastMathEnabled(false);  // the legacy switch defaults to YES; keep it consistent with mathMode
        options->setMathMode(MTL::MathModeSafe);
        options->setPreserveInvariance(true);
        NS::Error* error = nullptr;
        auto* library = device->newLibrary(Str(source), options, &error);
        options->release();
        if (library == nullptr) {
            fail("newLibraryWithSource: " + ErrorText(error));
            continue;
        }
        std::uint32_t slot = 0;
        {
            const std::lock_guard lock(live->mutex);
            slot = static_cast<std::uint32_t>(live->libraries.size());
            live->libraries.emplace_back(library);
        }
        try {
            manifest.AddLive(key, VariantManifest::kLiveLibraryBase + slot, reflection);
        } catch (const std::exception& e) {
            fail(std::string("reflection: ") + e.what());
            continue;
        }
        const auto n = live->compiled.fetch_add(1, std::memory_order_relaxed) + 1;
        const auto ms = [](auto a, auto b) { return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count()); };
        std::fprintf(stderr, "[gpu] live shader %016llx ready (#%llu, shaderc %lld ms, metal %lld ms)\n", static_cast<unsigned long long>(key), static_cast<unsigned long long>(n), ms(start, shadercDone), ms(shadercDone, std::chrono::steady_clock::now()));
    }
}

MTL::Function* MetalRuntime::function(const ShaderVariant& variant, const std::vector<FunctionConstant>& constants, std::string_view overrideEntry) {
    LocalPool pool;
    const auto library = variant.library;
    const std::string name = overrideEntry.empty() ? variant.reflection.mslEntry : std::string(overrideEntry);
    MTL::Library* lib = libraryFor(library);
    Require(lib != nullptr, "shader variant names a library that is not loaded");
    if (constants.empty()) {
        auto* f = lib->newFunction(Str(name));
        Require(f != nullptr, "function " + name + " is missing from " + libraryName(library));
        return f;
    }
    auto* values = MTL::FunctionConstantValues::alloc()->init();
    for (const auto& c : constants) {
        // The constant's MSL type from the variant's reflection: setConstantValue must name the type the
        // function declares (a uint value for a bool/int/float constant is rejected or misread).
        const FunctionConstantInfo* info = nullptr;
        for (const auto& fc : variant.reflection.functionConstants)
            if (fc.id == c.id) info = &fc;
        Require(info != nullptr, "function constant " + std::to_string(c.id) + " is not declared by " + name);
        // shaderc writes "uint32"/"int32"/"float32"/"bool"/... (ShaderPipeline.cpp BaseTypeName).
        const auto value = EncodeFunctionConstant(info->type, c.bits);
        values->setConstantValue(value.bytes.data(), static_cast<MTL::DataType>(value.type), c.id);
    }
    NS::Error* error = nullptr;
    // Specialisation of an AOT function (no source compilation: the function is already AIR in the
    // metallib; constants are folded by the driver's back end, the no-run-time-translation rule holds).
    auto* f = lib->newFunction(Str(name), values, &error);
    values->release();
    Require(f != nullptr, "specialising " + name + " failed: " + ErrorText(error));
    return f;
}

MTL::ComputePipelineState* MetalRuntime::ComputePipeline(const ComputePipelineKey& key, const ShaderVariant* variant, const char* internalName, std::string_view entry) {
    if (auto* cached = computePipelines.Get(key)) return cached->get();
    MTL::Function* f = variant != nullptr ? function(*variant, key.constants, entry) : internalFunction(internalName);
    NS::Error* error = nullptr;
    auto* pipeline = device->newComputePipelineState(f, &error);
    f->release();
    Require(pipeline != nullptr, "compute pipeline creation failed: " + ErrorText(error));
    // Command buffers do not retain what they reference (retainedReferences = NO), so an evicted
    // pipeline is parked in the open batch and released when that batch completes.
    if (auto evicted = computePipelines.Put(key, Ref<MTL::ComputePipelineState>(pipeline))) {
        beginBatchIfNeeded();
        auto parked = std::make_shared<Ref<MTL::ComputePipelineState>>(std::move(*evicted));
        open->completions.push_back([parked] {});
    }
    return pipeline;
}

MTL::ComputePipelineState* MetalRuntime::InternalPipeline(const char* name, std::span<const std::uint32_t> constants) {
    std::vector<FunctionConstant> list;
    list.reserve(constants.size());
    for (std::uint32_t i = 0; i < constants.size(); ++i) list.push_back({i, constants[i]});
    const auto key = MakeComputePipelineKey(InternalKernelKey(name), std::move(list));
    if (auto* cached = computePipelines.Get(key)) return cached->get();
    LocalPool pool;
    auto* values = MTL::FunctionConstantValues::alloc()->init();
    for (const auto& c : key.constants) values->setConstantValue(&c.bits, MTL::DataTypeUInt, c.id);
    NS::Error* error = nullptr;
    auto* f = internal->newFunction(Str(name), values, &error);
    values->release();
    Require(f != nullptr, std::string("specialising internal kernel ") + name + " failed: " + ErrorText(error));
    auto* pipeline = device->newComputePipelineState(f, &error);
    f->release();
    Require(pipeline != nullptr, std::string("compute pipeline creation for ") + name + " failed: " + ErrorText(error));
    if (auto evicted = computePipelines.Put(key, Ref<MTL::ComputePipelineState>(pipeline))) {
        beginBatchIfNeeded();
        auto parked = std::make_shared<Ref<MTL::ComputePipelineState>>(std::move(*evicted));
        open->completions.push_back([parked] {});
    }
    return pipeline;
}

MTL::RenderPipelineState* MetalRuntime::RenderPipeline(const RenderPipelineKey& key, const ShaderVariant& vertexOrMesh, const ShaderVariant* object, const ShaderVariant* fragment) {
    if (auto* cached = renderPipelines.Get(key)) return cached->get();
    // Cache miss: function specialisation + descriptor + newRenderPipelineState (+ eviction parking) are all timed.
    Telemetry::Add(Telemetry::Counter::PipelineCacheMiss);
    Telemetry::Scope createTimer(Telemetry::Counter::PipelineCreateUsSum);
    NS::Error* error = nullptr;
    MTL::RenderPipelineState* pipeline = nullptr;
    // Tessellation pipelines receive the evaluation-stage variant as vertexOrMesh;
    // its ordinary MSL entry is the patch vertex function. The pre-tessellation
    // compute entry belongs to the separate local/vertex compute pipeline.
    const auto entry = key.negativeOneToOne ? vertexOrMesh.reflection.clipSpaceEntry : std::string{};
    Require(!key.negativeOneToOne || !entry.empty(), "negative-one-to-one pipeline needs a harvested clip-space shader entry");
    MTL::Function* main = function(vertexOrMesh, key.constants, entry);
    MTL::Function* frag = fragment != nullptr && key.fragment != 0 ? function(*fragment, key.constants) : nullptr;
    MTL::Function* obj = object != nullptr && key.object != 0 ? function(*object, key.constants) : nullptr;
    const auto setColor = [&](auto* colorAttachments) {
        for (std::size_t i = 0; i < MaxColorAttachments; ++i) {
            if (key.colorFormats[i] == 0) continue;
            auto* a = colorAttachments->object(i);
            const auto& b = key.blends[i];
            a->setPixelFormat(static_cast<MTL::PixelFormat>(key.colorFormats[i]));
            a->setWriteMask(static_cast<MTL::ColorWriteMask>(b.writeMask));
            a->setBlendingEnabled(b.enable != 0);
            a->setSourceRGBBlendFactor(static_cast<MTL::BlendFactor>(b.srcColor));
            a->setDestinationRGBBlendFactor(static_cast<MTL::BlendFactor>(b.dstColor));
            a->setRgbBlendOperation(static_cast<MTL::BlendOperation>(b.colorOp));
            a->setSourceAlphaBlendFactor(static_cast<MTL::BlendFactor>(b.srcAlpha));
            a->setDestinationAlphaBlendFactor(static_cast<MTL::BlendFactor>(b.dstAlpha));
            a->setAlphaBlendOperation(static_cast<MTL::BlendOperation>(b.alphaOp));
        }
    };
    if (key.kind == PipelineKind::Classic) {
        auto* d = MTL::RenderPipelineDescriptor::alloc()->init();
        d->setVertexFunction(main);
        d->setFragmentFunction(frag);
        // Classic vertex functions declare the guest fetch attributes by location.  Metal
        // requires the matching descriptor on the pipeline itself; carrying the layout in
        // RenderPipelineKey is not enough.  The draw path has already planned the host buffer
        // slots and formats, so materialise that key here before compiling the pipeline.
        auto* vertexDescriptor = MTL::VertexDescriptor::alloc()->init();
        for (const auto& attribute : key.vertex.attributes) {
            auto* a = vertexDescriptor->attributes()->object(attribute.location);
            a->setFormat(static_cast<MTL::VertexFormat>(attribute.format));
            a->setOffset(attribute.offset);
            a->setBufferIndex(attribute.slot);
        }
        for (const auto& layout : key.vertex.layouts) {
            auto* l = vertexDescriptor->layouts()->object(layout.slot);
            // Metal validation: a constant-step layout needs stepRate 0 and a non-zero stride (every vertex
            // reads element 0, so the stride value itself is never used; guest V# stride-0 fetches and the
            // zero bindings of null attributes are constant-step).
            const bool constant = layout.step == Mtl::VertexStepFunctionConstant;
            l->setStride(constant && layout.stride == 0 ? 4 : layout.stride);
            l->setStepFunction(static_cast<MTL::VertexStepFunction>(layout.step));
            l->setStepRate(constant ? 0 : 1);
        }
        d->setVertexDescriptor(vertexDescriptor);
        vertexDescriptor->release();
        setColor(d->colorAttachments());
        d->setDepthAttachmentPixelFormat(static_cast<MTL::PixelFormat>(key.depthFormat));
        d->setStencilAttachmentPixelFormat(static_cast<MTL::PixelFormat>(key.stencilFormat));
        d->setRasterSampleCount(key.sampleCount);
        d->setAlphaToCoverageEnabled(key.alphaToCoverage);
        d->setRasterizationEnabled(key.rasterizationEnabled);
        d->setInputPrimitiveTopology(static_cast<MTL::PrimitiveTopologyClass>(key.topologyClass));
        d->setSupportIndirectCommandBuffers(false);
        pipeline = device->newRenderPipelineState(d, &error);
        d->release();
    } else if (key.kind == PipelineKind::Mesh) {
        auto* d = MTL::MeshRenderPipelineDescriptor::alloc()->init();
        d->setObjectFunction(obj);
        d->setMeshFunction(main);
        d->setFragmentFunction(frag);
        setColor(d->colorAttachments());
        d->setDepthAttachmentPixelFormat(static_cast<MTL::PixelFormat>(key.depthFormat));
        d->setStencilAttachmentPixelFormat(static_cast<MTL::PixelFormat>(key.stencilFormat));
        d->setRasterSampleCount(key.sampleCount);
        d->setAlphaToCoverageEnabled(key.alphaToCoverage);
        d->setRasterizationEnabled(key.rasterizationEnabled);
        pipeline = device->newRenderPipelineState(d, MTL::PipelineOptionNone, nullptr, &error);
        d->release();
    } else {
        auto* d = MTL::RenderPipelineDescriptor::alloc()->init();
        d->setVertexFunction(main);
        d->setFragmentFunction(frag);
        setColor(d->colorAttachments());
        d->setDepthAttachmentPixelFormat(static_cast<MTL::PixelFormat>(key.depthFormat));
        d->setStencilAttachmentPixelFormat(static_cast<MTL::PixelFormat>(key.stencilFormat));
        d->setRasterSampleCount(key.sampleCount);
        d->setAlphaToCoverageEnabled(key.alphaToCoverage);
        d->setRasterizationEnabled(key.rasterizationEnabled);
        d->setTessellationControlPointIndexType(MTL::TessellationControlPointIndexTypeNone);
        d->setTessellationFactorFormat(MTL::TessellationFactorFormatHalf);
        d->setTessellationFactorStepFunction(MTL::TessellationFactorStepFunctionPerPatch);
        d->setTessellationPartitionMode(static_cast<MTL::TessellationPartitionMode>(key.tessellationPartitionMode));
        d->setTessellationOutputWindingOrder(static_cast<MTL::Winding>(key.tessellationWinding));
        pipeline = device->newRenderPipelineState(d, &error);
        d->release();
    }
    main->release();
    if (frag != nullptr) frag->release();
    if (obj != nullptr) obj->release();
    Require(pipeline != nullptr, "render pipeline creation failed: " + ErrorText(error));
    if (auto evicted = renderPipelines.Put(key, Ref<MTL::RenderPipelineState>(pipeline))) {
        beginBatchIfNeeded();
        auto parked = std::make_shared<Ref<MTL::RenderPipelineState>>(std::move(*evicted));
        open->completions.push_back([parked] {});
    }
    return pipeline;
}

MTL::DepthStencilState* MetalRuntime::DepthStencil(const DepthStencilKey& key) {
    if (const auto found = depthStencils.find(key.hash); found != depthStencils.end()) return found->second.get();
    auto* d = MTL::DepthStencilDescriptor::alloc()->init();
    d->setDepthCompareFunction(static_cast<MTL::CompareFunction>(key.depthCompare));
    d->setDepthWriteEnabled(key.depthWrite);
    if (key.stencilEnabled) {
        const auto face = [](MTL::StencilDescriptor* s, const std::array<std::uint8_t, 4>& ops, const std::array<std::uint8_t, 2>& masks) {
            s->setStencilFailureOperation(static_cast<MTL::StencilOperation>(ops[0]));
            s->setDepthFailureOperation(static_cast<MTL::StencilOperation>(ops[1]));
            s->setDepthStencilPassOperation(static_cast<MTL::StencilOperation>(ops[2]));
            s->setStencilCompareFunction(static_cast<MTL::CompareFunction>(ops[3]));
            s->setReadMask(masks[0]);
            s->setWriteMask(masks[1]);
        };
        auto* front = MTL::StencilDescriptor::alloc()->init();
        auto* back = MTL::StencilDescriptor::alloc()->init();
        face(front, key.front, key.frontMasks);
        face(back, key.back, key.backMasks);
        d->setFrontFaceStencil(front);
        d->setBackFaceStencil(back);
        front->release();
        back->release();
    }
    auto* state = device->newDepthStencilState(d);
    d->release();
    Require(state != nullptr, "depth-stencil state creation failed");
    depthStencils.emplace(key.hash, Ref<MTL::DepthStencilState>(state));
    return state;
}

MTL::SamplerState* MetalRuntime::Sampler(const SamplerDescription& s) {
    const auto hash = SamplerHash(s);
    if (const auto found = samplerIndex.find(hash); found != samplerIndex.end()) {
        for (const auto index : found->second)
            if (samplers[index].first == s) return samplers[index].second.get();
    }
    auto* d = MTL::SamplerDescriptor::alloc()->init();
    d->setMinFilter(static_cast<MTL::SamplerMinMagFilter>(s.minFilter));
    d->setMagFilter(static_cast<MTL::SamplerMinMagFilter>(s.magFilter));
    d->setMipFilter(static_cast<MTL::SamplerMipFilter>(s.mipFilter));
    d->setSAddressMode(static_cast<MTL::SamplerAddressMode>(s.s));
    d->setTAddressMode(static_cast<MTL::SamplerAddressMode>(s.t));
    d->setRAddressMode(static_cast<MTL::SamplerAddressMode>(s.r));
    d->setMaxAnisotropy(s.maxAnisotropy);
    d->setCompareFunction(s.compare ? static_cast<MTL::CompareFunction>(s.compareFunction) : MTL::CompareFunctionNever);
    d->setLodMinClamp(s.lodMinClamp);
    d->setLodMaxClamp(s.lodMaxClamp);
    d->setBorderColor(static_cast<MTL::SamplerBorderColor>(s.borderColor));
    d->setNormalizedCoordinates(s.normalizedCoordinates);
    // Apple10 natives (review G-0).
    d->setLodBias(s.lodBias);
    d->setReductionMode(static_cast<MTL::SamplerReductionMode>(s.reductionMode));
    d->setSupportArgumentBuffers(true);
    auto* state = device->newSamplerState(d);
    d->release();
    Require(state != nullptr, "sampler creation failed");
    const auto index = samplers.size();
    samplers.emplace_back(s, Ref<MTL::SamplerState>(state));
    samplerIndex[hash].push_back(index);
    return state;
}

}
