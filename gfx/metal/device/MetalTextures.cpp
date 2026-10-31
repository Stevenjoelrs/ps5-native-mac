// SPDX-License-Identifier: GPL-2.0-only
#include "MetalTextures.hpp"
#include <vector>
#include <tuple>
#include <string>
#include <mutex>
#include <map>
#include <optional>
#include "Common.hpp"
#include "Telemetry.hpp"
#include "GuestWriteTrace.hpp"
#include "MetalReadGuard.hpp"
#include "UntrackedHash.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace AgcDriver::Metal {

namespace {
thread_local bool g_inFlushTargets = false;  // GX-ZEROPM4-TRACE: writeBackTarget runs for the batch-end flush
// perf2 diagnostics: APS5_TRACE_WRITEBACKS=1 counts write-backs by (site, guest base, bytes) and dumps the
// top entries every 2000 write-backs.
bool Is8888(Mtl::PixelFormat f) {
    return f == Mtl::PixelFormatRGBA8Unorm || f == Mtl::PixelFormatRGBA8Unorm_sRGB || f == Mtl::PixelFormatBGRA8Unorm || f == Mtl::PixelFormatBGRA8Unorm_sRGB;
}
void NoteWriteBackTrace(const char* site, std::uint64_t base, std::uint64_t bytes) {
    static const bool on = std::getenv("APS5_TRACE_WRITEBACKS") != nullptr;
    if (!on) return;
    static std::mutex m;
    static std::map<std::tuple<std::string, std::uint64_t, std::uint64_t>, std::uint64_t> counts;
    static std::uint64_t total = 0;
    const std::lock_guard lock(m);
    ++counts[{site, base, bytes}];
    if (++total % 2000 != 0) return;
    std::vector<std::pair<std::uint64_t, std::tuple<std::string, std::uint64_t, std::uint64_t>>> v;
    for (const auto& [k, c] : counts) v.push_back({c, k});
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::fprintf(stderr, "[wb-census] total=%llu\n", static_cast<unsigned long long>(total));
    for (std::size_t i = 0; i < v.size() && i < 12; ++i)
        std::fprintf(stderr, "[wb-census]   %llu %s guest=0x%llx bytes=%llu\n", static_cast<unsigned long long>(v[i].first), std::get<0>(v[i].second).c_str(),
                     static_cast<unsigned long long>(std::get<1>(v[i].second)), static_cast<unsigned long long>(std::get<2>(v[i].second)));
}
}

namespace {
bool CpuCause(RtFlush cause) { return cause == RtFlush::CpuAccess || cause == RtFlush::Fault || cause == RtFlush::HostWrite; }
bool HasDepthWriteBack(std::uint32_t format) {
    return format == Mtl::PixelFormatDepth32Float || format == Mtl::PixelFormatDepth16Unorm || format == Mtl::PixelFormatStencil8;
}
// GX-RT-REMARK (MetalTextures.hpp). APS5_NO_RT_REMARK=1 restores the old behaviour.
bool RemarkOn() {
    static const bool on = [] { const char* v = std::getenv("APS5_NO_RT_REMARK"); return v == nullptr || v[0] != '1'; }();
    return on;
}
}

namespace {

constexpr const char* DetileKernel = "anyps5_texture_detile_buffer";

// APS5_PROFILE_PASS tag detail of a texture: size, MTLPixelFormat, levels x layers, linear KiB.
std::string Dims(const HostTextureDesc& t, std::uint64_t bytes) {
    return std::to_string(t.width) + "x" + std::to_string(t.height) + " f" + std::to_string(t.format) + " m" + std::to_string(t.mipCount) + "a" + std::to_string(t.arrayLength) + " " + std::to_string(bytes >> 10) + "KiB";
}

std::array<std::uint32_t, 22> ConstantWords(const DetileMath::DetileConstants& c) {
    static_assert(sizeof(DetileMath::DetileConstants) == 22 * sizeof(std::uint32_t), "detile constants are 22 uint function constants (ids 0..21)");
    std::array<std::uint32_t, 22> words{};
    std::memcpy(words.data(), &c, sizeof(c));
    return words;
}

MTL::TextureUsage UsageOf(const HostTextureDesc& d) {
    MTL::TextureUsage usage = MTL::TextureUsageShaderRead;
    if (d.shaderWrite) usage |= MTL::TextureUsageShaderWrite;
    if (d.pixelFormatView) usage |= MTL::TextureUsagePixelFormatView;
    if (d.shaderAtomic) usage |= MTL::TextureUsageShaderAtomic;
    if (d.renderTarget) usage |= MTL::TextureUsageRenderTarget;
    return usage;
}

bool Covers(const HostTextureDesc& have, const HostTextureDesc& need) {
    return (have.shaderWrite || !need.shaderWrite) && (have.pixelFormatView || !need.pixelFormatView) && (have.shaderAtomic || !need.shaderAtomic) && (have.renderTarget || !need.renderTarget);
}

// The union of two usages of one surface (recreating a texture for a wider use keeps the narrower ones).
HostTextureDesc Widened(HostTextureDesc need, const HostTextureDesc& have) {
    need.shaderWrite = need.shaderWrite || have.shaderWrite;
    need.pixelFormatView = need.pixelFormatView || have.pixelFormatView;
    need.shaderAtomic = need.shaderAtomic || have.shaderAtomic;
    need.renderTarget = need.renderTarget || have.renderTarget;
    return need;
}

// A detile/retile dispatch through the buffer kernel: buffer(0) source, buffer(1) destination,
// buffer(2) DetileParams.
void EncodeDetile(MetalRuntime& rt, MTL::ComputeCommandEncoder* encoder, const DetileDispatch& d, MTL::Buffer* source, std::uint64_t sourceBase, MTL::Buffer* destination, std::uint64_t destinationBase) {
    const auto words = ConstantWords(d.constants);
    encoder->setComputePipelineState(rt.InternalPipeline(DetileKernel, words));
    encoder->setBuffer(source, sourceBase + d.sourceBindOffset, 0);
    encoder->setBuffer(destination, destinationBase + d.destinationBindOffset, 1);
    encoder->setBytes(&d.params, sizeof(d.params), 2);
    encoder->dispatchThreadgroups(MTL::Size(d.groupsX, d.groupsY, 1), MTL::Size(DetileThreadgroupWidth, DetileThreadgroupHeight, 1));
}

}

MetalTextures::MetalTextures(MetalRuntime& runtime, std::uint64_t budgetBytes, GuestTracker guestTracker) : rt(runtime), tracker(std::move(guestTracker)), cache(budgetBytes) {
    Require(tracker.collect && tracker.unchangedSince && tracker.noteWrite, "texture cache needs the device's guest write tracker");
    // GX-RT-RESIDENT: eager (APS5_RT_EAGER_WRITEBACK=1) writes every dirty target back at the end of its batch as
    // before; resident parks them (guards their pages before the batch is committed); verify does both.
    mode = RtModeFromEnvironment();
    rt.SetBeforeSubmit([this] {
        switch (mode) {
            case RtMode::Eager:
                if (!([] { static const bool set = std::getenv("APS5_DEFER_TARGET_WRITEBACKS") != nullptr; return set; }())) FlushTargets();
                break;
            case RtMode::Resident: parkTargets(); break;
            case RtMode::Verify: {
                parkTargets();
                inEagerFlush = true;
                struct Reset {
                    bool& flag;
                    ~Reset() { flag = false; }
                } reset{inEagerFlush};
                FlushTargets();
                break;
            }
        }
    });
    if (mode != RtMode::Eager) rt.SetBeforeGuestUses([this](const std::vector<ResourceUse>& uses) { beforeGuestUses(uses); });
    rt.SetLabelWriteBackOrder(mode != RtMode::Resident);
    if (RemarkOn()) rt.SetAfterRenderTargets([this](const std::array<std::uint64_t, 10>& handles) { afterRenderTargets(handles); });
}

void MetalTextures::ConfigureGuards(bool usable) {
    // Verify mode never arms a guard: it is today's eager behaviour plus bookkeeping (a guard there could only change
    // timing and add failure modes, the first verify boot hung on one).
    guardsOn = usable && mode == RtMode::Resident;
    const bool fellBack = mode == RtMode::Resident && !usable;
    if (mode == RtMode::Resident && !usable) {
        // Without guards a deferred write-back could land after a CPU store (the zero-PM4 class): stay eager.
        mode = RtMode::Eager;
        rt.SetBeforeGuestUses(nullptr);
        rt.SetLabelWriteBackOrder(true);
    }
    // Eager because guards are unavailable (not because APS5_RT_EAGER_WRITEBACK=1 asked for today's behaviour): the
    // plane rule closes the zero-PM4 path that needs no guard. APS5_PLANE_STORE_DISCARD=0/1 overrides.
    planeStoreDiscard = mode == RtMode::Eager && std::getenv("APS5_RT_EAGER_WRITEBACK") == nullptr;
    if (const char* v = std::getenv("APS5_PLANE_STORE_DISCARD")) planeStoreDiscard = v[0] == '1' && mode == RtMode::Eager;
    std::fprintf(stderr, "[rt-resident] mode %s, guards %s, plane-store-discard %s%s\n", RtModeName(mode), guardsOn ? "on" : "off", planeStoreDiscard ? "on" : "off",
                 fellBack ? " (guards unavailable: no exception server or no GuestArena host-write hook in the runtime; render targets are written back eagerly)" : "");
    if (mode == RtMode::Eager && std::getenv("APS5_TRACE_RT_HAZARDS") != nullptr) rt.SetBeforeGuestUses([this](const std::vector<ResourceUse>& uses) { traceEagerHazards(uses); });
}

void MetalTextures::traceEagerHazards(const std::vector<ResourceUse>& uses) {
    // Eager: a target is current in guest memory only after the write-back at its batch end. A GPU buffer read or store of
    // its bytes recorded before that, in the same batch, sees (or is later overwritten by) the older bytes. Counted only.
    if (inWriteBack || cache.PendingWriteBacks().empty()) return;
    for (const auto& u : uses) {
        if (u.texture || u.host) continue;
        std::uint64_t windowBegin = 0, windowEnd = 0;
        if (const auto* w = rt.Guest().Window(u.resource)) {
            windowBegin = w->guestBase;
            windowEnd = w->guestBase + w->bytes;
        }
        const auto kind = ClassifyGuestUse(false, false, u.begin, u.end, u.write, windowBegin, windowEnd);
        if (kind != UseKind::Read && kind != UseKind::Write) continue;  // ordering-only and whole-window (BDA) uses name no bytes
        for (const auto h : cache.AuthoritativeOverlapping(u.begin, u.end, nullptr)) {
            const auto* e = cache.Entry(h);
            if (e != nullptr && !e->hostOnly) {
                rt.NoteEagerTargetHazard(kind == UseKind::Write);
                break;
            }
        }
    }
}

MetalTextures::~MetalTextures() {
    rt.SetBeforeSubmit(nullptr);
    rt.SetBeforeGuestUses(nullptr);
    rt.SetAfterRenderTargets(nullptr);
    ReleaseAllGuards();
    // The device waited for every batch before destroying the cache (VulkanDevice destructor order).
    for (auto& [handle, host] : hosts) {
        for (auto& [hash, v] : host.views) rt.RemoveResident(v.get());
        rt.RemoveResident(host.texture.get());
    }
}

std::uint64_t MetalTextures::create(const TextureKey& key, std::uint64_t guestBase, std::uint64_t guestBytes, const HostTextureDesc& d, std::uint64_t generation) {
    auto* descriptor = MTL::TextureDescriptor::alloc()->init();
    descriptor->setTextureType(static_cast<MTL::TextureType>(d.type));
    descriptor->setPixelFormat(static_cast<MTL::PixelFormat>(d.format));
    descriptor->setWidth(d.width);
    descriptor->setHeight(d.height);
    descriptor->setDepth(d.depth);
    descriptor->setMipmapLevelCount(d.mipCount);
    descriptor->setArrayLength(d.arrayLength);
    descriptor->setSampleCount(1);
    descriptor->setStorageMode(MTL::StorageModePrivate);
    descriptor->setHazardTrackingMode(MTL::HazardTrackingModeUntracked);
    descriptor->setUsage(UsageOf(d));
    auto* texture = rt.Device()->newTexture(descriptor);
    descriptor->release();
    Require(texture != nullptr, "newTexture refused a guest image (" + std::to_string(d.width) + "x" + std::to_string(d.height) + "x" + std::to_string(d.depth) + ", " + std::to_string(d.mipCount) + " levels, " + std::to_string(d.arrayLength) + " layers, MTLPixelFormat " + std::to_string(d.format) + ")");
    rt.AddResident(texture);
    const auto handle = nextHandle++;
    Host host;
    host.texture = Ref<MTL::Texture>(texture);
    host.desc = d;
    hosts.emplace(handle, std::move(host));
    cache.Insert(key, handle, texture->allocatedSize(), guestBase, guestBase + guestBytes, generation);
    return handle;
}

void MetalTextures::drop(std::uint64_t handle, bool busy) {
    auto found = hosts.find(handle);
    Require(found != hosts.end(), "texture cache: dropping an unknown host texture");
    auto parked = std::make_shared<Host>(std::move(found->second));
    hosts.erase(found);
    cache.Remove(handle);
    planeRendered.erase(handle);
    targetRendered.erase(handle);
    if (mode == RtMode::Resident) {
        resident.Forget(handle);  // a guard still pending on its write-back stays (orphan) until that batch completed
    } else if (mode == RtMode::Verify && resident.Tracked(handle)) {
        if (resident.Find(handle)->guarded) ReadGuard::Get().Release(handle);
        resident.Untrack(handle);
    }
    const auto release = [this, parked] {
        for (auto& [hash, v] : parked->views) rt.RemoveResident(v.get());
        rt.RemoveResident(parked->texture.get());
    };
    // A texture an unfinished batch still samples stays resident and alive until that batch completes
    // (command buffers do not retain their resources).
    if (busy) rt.AfterBatch(release);
    else release();
}

MTL::Texture* MetalTextures::view(Host& host, const HostViewDesc& v) {
    const auto& d = host.desc;
    const bool identity = v.swizzle == std::array<Mtl::TextureSwizzle, 4>{Mtl::TextureSwizzleRed, Mtl::TextureSwizzleGreen, Mtl::TextureSwizzleBlue, Mtl::TextureSwizzleAlpha};
    const auto slices = d.type == Mtl::TextureType3D ? 1u : d.arrayLength;
    if (identity && v.format == d.format && v.type == d.type && v.baseLevel == 0 && v.levelCount == d.mipCount && v.baseSlice == 0 && v.sliceCount == slices) return host.texture.get();
    const auto hash = v.Hash();
    if (const auto found = host.views.find(hash); found != host.views.end()) return found->second.get();
    const MTL::TextureSwizzleChannels swizzle(static_cast<MTL::TextureSwizzle>(v.swizzle[0]), static_cast<MTL::TextureSwizzle>(v.swizzle[1]), static_cast<MTL::TextureSwizzle>(v.swizzle[2]), static_cast<MTL::TextureSwizzle>(v.swizzle[3]));
    auto* made = host.texture->newTextureView(static_cast<MTL::PixelFormat>(v.format), static_cast<MTL::TextureType>(v.type), NS::Range::Make(v.baseLevel, v.levelCount), NS::Range::Make(v.baseSlice, v.sliceCount), swizzle);
    Require(made != nullptr, "newTextureView refused a guest image view (MTLPixelFormat " + std::to_string(v.format) + ", type " + std::to_string(v.type) + ", levels " + std::to_string(v.baseLevel) + "+" + std::to_string(v.levelCount) + ", slices " + std::to_string(v.baseSlice) + "+" + std::to_string(v.sliceCount) + ")");
    // Views share the parent's allocation; they enter the residency set too, as argument buffers name them
    // by their own gpuResourceID (GX-VERIFY-VIEW-RESIDENCY: confirm on the Mac whether the parent alone suffices).
    rt.AddResident(made);
    host.views.emplace(hash, Ref<MTL::Texture>(made));
    return made;
}

void MetalTextures::upload(const GuestImagePlan& plan, std::uint64_t handle) {
    auto& host = hosts.at(handle);
    auto* linear = rt.Transient(plan.uploadLinearBytes);
    const auto linearId = transientId();
    if (plan.uploadFill) {
        // GX-TEX-DCC: fast-cleared keys - the surface reads as one texel. 1. Fill the linear buffer with the
        // repeated texel (anyps5_fill_pattern16 from byte 0; every copy offset and row pitch is element aligned
        // and the element divides 16, so each texel lands whole). No guest bytes are read.
        Require(plan.uploadDetiles.empty(), "a DCC-cleared guest image plan with detiles");
        const auto words = AlignUp(plan.uploadLinearBytes, 4) / 4;
        Require(words <= UINT32_MAX, "DCC clear fill of a guest image beyond 2^32 words");
        if (rt.PassProfiling()) rt.PassTag("upload-dccfill|" + Dims(plan.texture, plan.uploadLinearBytes));
        auto* compute = rt.ComputeEncoder({ResourceUse{linearId, false, 0, UINT64_MAX, true, true}});
        auto* pipeline = rt.InternalPipeline("anyps5_fill_pattern16", {});
        struct {
            std::uint32_t firstWord, wordCount, p0, p1, p2, p3;
        } params{0, static_cast<std::uint32_t>(words), (*plan.uploadFill)[0], (*plan.uploadFill)[1], (*plan.uploadFill)[2], (*plan.uploadFill)[3]};
        compute->setComputePipelineState(pipeline);
        compute->setBuffer(linear, 0, 0);
        compute->setBytes(&params, sizeof(params), 2);
        compute->dispatchThreads(MTL::Size(params.wordCount, 1, 1), MTL::Size(pipeline->threadExecutionWidth(), 1, 1));
        // 2. Blit linear -> texture.
        if (rt.PassProfiling()) rt.PassTag("upload-blit|" + Dims(plan.texture, plan.uploadLinearBytes));
        auto* blit = rt.BlitEncoder({ResourceUse{linearId, false, 0, UINT64_MAX, false, true}, ResourceUse{handle, true, 0, UINT64_MAX, true}});
        for (const auto& c : plan.uploadCopies)
            blit->copyFromBuffer(linear, c.linearOffset, c.bytesPerRow, c.bytesPerImage, MTL::Size(c.width, c.height, 1), host.texture.get(), c.slice, c.level, MTL::Origin(0, 0, c.originZ));
        return;
    }
    const auto ref = rt.ReferenceGuest(plan.guestBase, plan.guestBytes);
    Require(ref.has_value(), [&] { return "guest image at 0x" + HexDigits(plan.guestBase) + " (" + std::to_string(plan.guestBytes) + " bytes) is not GPU mapped (every guest texture must lie in one GPU mapping on the zero-copy backend)"; });
    auto* window = rt.WindowBuffer(ref->window);
    // 1. Detile guest -> linear (all subresources write disjoint linear ranges: one barrier-free run).
    if (rt.PassProfiling()) rt.PassTag("detile-upload|" + Dims(plan.texture, plan.uploadLinearBytes));
    auto* compute = rt.ComputeEncoder({ResourceUse{ref->window, false, plan.guestBase, plan.guestBase + plan.guestBytes, false}, ResourceUse{linearId, false, 0, UINT64_MAX, true, true}});
    for (const auto& d : plan.uploadDetiles) EncodeDetile(rt, compute, d, window, ref->offset, linear, 0);
    // 2. Blit linear -> texture.
    if (rt.PassProfiling()) rt.PassTag("upload-blit|" + Dims(plan.texture, plan.uploadLinearBytes));
    auto* blit = rt.BlitEncoder({ResourceUse{linearId, false, 0, UINT64_MAX, false, true}, ResourceUse{handle, true, 0, UINT64_MAX, true}});
    for (const auto& c : plan.uploadCopies)
        blit->copyFromBuffer(linear, c.linearOffset, c.bytesPerRow, c.bytesPerImage, MTL::Size(c.width, c.height, 1), host.texture.get(), c.slice, c.level, MTL::Origin(0, 0, c.originZ));
}

namespace {
// text720: guest bytes of an untracked image, hashed (FNV-style multiply over 64-bit words) to detect CPU rewrites.
std::uint64_t UntrackedHashMaxBytes() {
    static const std::uint64_t v = [] {
        const char* e = std::getenv("APS5_UNTRACKED_HASH_MAX_KB");
        return (e != nullptr ? std::strtoull(e, nullptr, 10) : 65536ull) << 10;  // 64 MiB: covers the VT pool (green patches on the menu girl); GPU-written images are excluded (everTarget)
    }();
    return v;
}

// GX-HASH-FAIL-CHANGED: nullopt when the bytes cannot be read (no GPU mapping / window). The caller treats that as
// "changed" (re-upload, nothing recorded): the old 0 sentinel equalled itself on every later check and froze the image.
// APS5_UNTRACKED_HASH_FAIL_KEEP=1 restores the 0 sentinel.
std::optional<std::uint64_t> HashGuestBytes(MetalRuntime& rt, std::uint64_t address, std::uint64_t bytes, std::uint64_t fullUpTo) {
    static const bool keep = std::getenv("APS5_UNTRACKED_HASH_FAIL_KEEP") != nullptr;
    const auto failed = keep ? std::optional<std::uint64_t>(0) : std::nullopt;
    const auto ref = rt.ReferenceGuest(address, bytes);
    if (!ref.has_value()) return failed;
    auto* window = rt.WindowBuffer(ref->window);
    if (window == nullptr || window->contents() == nullptr) return failed;
    const auto* p = static_cast<const std::uint8_t*>(window->contents()) + ref->offset;
    // GX-HASH-BACKOFF (core/UntrackedHash.hpp): every byte up to `fullUpTo`, above that the first 64 bytes of every 4 KiB
    // page (GX-TEX-HASH-SAMPLED: hashing all of the ~60 MB virtual-texture pool every flip dropped the menu to ~1 fps).
    return HashImageBytes(p, bytes, fullUpTo);
}

// GX-HASH-FULL4M: an uncompressed untracked image of 1 MiB < size <= this also gets a full (every byte) hash besides the
// sampled one, so a sub-page CPU update (a few micro-tiles of a 2 MiB atlas) is seen. Block-compressed images keep the
// sampled hash only (streamed whole; a VT tile covers whole pages). APS5_UNTRACKED_HASH_FULL_KB (default 4096; 1024 or
// less: off, the old sampled-only rule).
std::uint64_t UntrackedHashFullBytes() {
    static const std::uint64_t v = [] {
        const char* e = std::getenv("APS5_UNTRACKED_HASH_FULL_KB");
        return (e != nullptr ? std::strtoull(e, nullptr, 10) : 4096ull) << 10;
    }();
    return v;
}
// GX-HASH-FULL4M: the full hashes of one presented frame read at most this many bytes (a 4 MiB hash is ~0.2-0.6 ms of
// command-processor time); an image over the budget gets the sampled hash only in that flip.
// APS5_UNTRACKED_HASH_FULL_BUDGET_KB (default 4096 per flip).
std::uint64_t UntrackedHashFullBudget() {
    static const std::uint64_t v = [] {
        const char* e = std::getenv("APS5_UNTRACKED_HASH_FULL_BUDGET_KB");
        return (e != nullptr ? std::strtoull(e, nullptr, 10) : 4096ull) << 10;
    }();
    return v;
}
// GX-HASH-FULL4M: an image bound again after this many presented frames without a bind is hashed at once
// (APS5_UNTRACKED_HASH_IDLE_RECHECK=<flips>, default 2; 0 disables).
std::uint32_t UntrackedHashIdleFlips() {
    static const std::uint32_t v = [] {
        const char* e = std::getenv("APS5_UNTRACKED_HASH_IDLE_RECHECK");
        return static_cast<std::uint32_t>(std::min<unsigned long>(e != nullptr ? std::strtoul(e, nullptr, 10) : 2ul, 1024ul));
    }();
    return v;
}

// GX-HASH-BACKOFF: the longest interval (in presented frames) between two hashes of an untracked image whose bytes
// never changed (APS5_UNTRACKED_HASH_BACKOFF; 1 = every flip, as before; GX-HASH-FULL4M: default 4, was 8).
std::uint32_t UntrackedHashMaxInterval() {
    static const std::uint32_t v = [] {
        const char* e = std::getenv("APS5_UNTRACKED_HASH_BACKOFF");
        const auto n = e != nullptr ? std::strtoul(e, nullptr, 10) : 4ul;
        return static_cast<std::uint32_t>(std::clamp<unsigned long>(n, 1ul, 256ul));
    }();
    return v;
}
bool BlockCompressed(Mtl::PixelFormat f) {
    const auto v = static_cast<std::uint32_t>(f);
    return v >= static_cast<std::uint32_t>(Mtl::PixelFormatBC1_RGBA) && v <= static_cast<std::uint32_t>(Mtl::PixelFormatBC7_RGBAUnorm_sRGB);
}
}  // namespace

std::uint32_t MetalTextures::HashMaxInterval() { return UntrackedHashMaxInterval(); }

MetalTextures::Prepared MetalTextures::Prepare(const GuestImagePlan& plan, std::uint64_t generation, const TextureCache::UnchangedSince& unchangedSince) {
    // [tex-prepare] cost counters. GX-PREPARE-TIME-SAMPLE (rhix): the two clock reads on 1 call in 8, scaled (prof30:
    // mach_absolute_time was 4.5 % of BindStage; each read is an ISB-serialised counter read, not ~10 ns in this code)
    struct Timed {
        PrepareStats& s;
        const std::uint64_t t0;
        static std::uint64_t Start() {
            static thread_local std::uint32_t tick = 0;
            return (++tick & 7u) == 0 ? Telemetry::NowNs() : 0;
        }
        ~Timed() {
            if (t0 != 0) s.ns += (Telemetry::NowNs() - t0) * 8u;
            ++s.calls;
        }
    } timed{prepareStats, Timed::Start()};
    // Render targets of other keys over these bytes hold results guest memory does not have yet (GX-RT-HOST):
    // written back first, in record order before the upload below. A target of the same key is this texture.
    const auto aliases = PlanAliasWriteBacks(cache, plan.guestBase, plan.guestBase + plan.guestBytes, plan.key);
    // perf2 (GX-RT-HOST sample-through): a read-only sample of the very surface an authoritative render target
    // holds (same address, extent, tiling, no fast-clear contents, same base format, levels and slices the
    // target has) reads the target's host texture instead of writing it back and re-detiling it into a second
    // texture (the menu did this ~100 times a frame on a 3840x2160 target). A draw that samples one of its own
    // attachments is still split/copied by GX-FEEDBACK, as the handle is the attachment's.
    // Opt-in (APS5_RT_SAMPLE_THROUGH=1): no menu fps gain was measured (the targets then go out in the end-of-batch flush).
    if (aliases.size() == 1 && plan.writeBackRetiles.empty() && !plan.texture.shaderWrite && !plan.texture.shaderAtomic &&
        ([] { static const bool set = std::getenv("APS5_RT_SAMPLE_THROUGH") != nullptr; return set; }())) {
        const auto h = aliases.front();
        const auto* e = cache.Entry(h);
        auto& target = hosts.at(h);
        const auto& d = target.desc;
        const auto& v = plan.view;
        const auto& a = e->key;
        const auto& b = plan.key;
        const char* refuse = nullptr;
        if (a.address != b.address || a.width != b.width || a.height != b.height || a.depth != b.depth || a.layers != b.layers) refuse = "extent";
        else if (a.tileMode != b.tileMode || a.pipeBankXor != b.pipeBankXor || a.samples != b.samples || b.samples != 1) refuse = "tiling";
        else if (a.contents != 0 || b.contents != 0) refuse = "contents";
        else if (d.format != plan.texture.format && !(d.pixelFormatView && Is8888(d.format) && Is8888(plan.texture.format) && Is8888(v.format))) refuse = "format";
        else if (v.format != d.format && !d.pixelFormatView) refuse = "view-format";
        else if (v.baseLevel + v.levelCount > d.mipCount) refuse = "levels";
        else if (!(v.type == d.type || (d.type == Mtl::TextureType2DArray && v.type == Mtl::TextureType2D) || (d.type == Mtl::TextureType2D && v.type == Mtl::TextureType2DArray))) refuse = "type";
        else if (v.baseSlice + v.sliceCount > (d.type == Mtl::TextureType3D ? 1u : d.arrayLength)) refuse = "slices";
        if (refuse == nullptr) {
            if (([] { static const bool set = std::getenv("APS5_TRACE_WRITEBACKS") != nullptr; return set; }())) NoteWriteBackTrace("sample-through(hit)", e->guestBegin, e->guestEnd - e->guestBegin);
            cache.Touch(h, rt.OpenSerial(), rt.OpenSerial());
            return Prepared{view(target, v), h};
        }
        if (([] { static const bool set = std::getenv("APS5_TRACE_WRITEBACKS") != nullptr; return set; }())) {
            static std::atomic<unsigned> n{0};
            if (const auto k = n.fetch_add(1); k < 40)
                std::fprintf(stderr, "[rt-sample-refused] %s rt{fmt %u %ux%ux%u l%u m%u tile %u dim %u c%llu mtl %u type %u mips %u pfv %d} tex{fmt %u %ux%ux%u l%u m%u tile %u dim %u c%llu mtl %u} view{fmt %u type %u lv %u+%u sl %u+%u}\n", refuse,
                             a.vkFormat, a.width, a.height, a.depth, a.layers, a.mips, a.tileMode, a.dimension, static_cast<unsigned long long>(a.contents), static_cast<unsigned>(d.format), static_cast<unsigned>(d.type), d.mipCount, d.pixelFormatView ? 1 : 0,
                             b.vkFormat, b.width, b.height, b.depth, b.layers, b.mips, b.tileMode, b.dimension, static_cast<unsigned long long>(b.contents), static_cast<unsigned>(plan.texture.format),
                             static_cast<unsigned>(v.format), static_cast<unsigned>(v.type), v.baseLevel, v.levelCount, v.baseSlice, v.sliceCount);
        }
    }
    for (const auto h : aliases) {
        if (const auto* e = cache.Entry(h)) NoteWriteBackTrace("prepare-alias", e->guestBegin, e->guestEnd - e->guestBegin);
        writeBackTarget(h, RtFlush::Alias);
    }
    if (mode == RtMode::Verify) {
        // Shadow: the targets resident mode would still hold over these bytes (eagerly clean here).
        for (const auto h : resident.Parked(plan.guestBase, plan.guestBase + plan.guestBytes))
            if (const auto* e = cache.Entry(h); e == nullptr || !(e->key == plan.key)) retire(h, RtFlush::Alias);
    }
    if (!aliases.empty() && generation != 0) generation = tracker.collect(plan.guestBase, plan.guestBytes);
    auto lookup = cache.Find(plan.key, generation, unchangedSince);
    std::uint64_t handle = 0;
    bool needsUpload = true;
    bool recreated = false;  // (GX-PREPARE-MEMO: an outcome that recorded nothing is "quiet")
    if (lookup.entry != nullptr) {
        handle = lookup.entry->handle;
        needsUpload = lookup.needsUpload;
        const auto& have = hosts.at(handle).desc;
        const bool covered = Covers(have, plan.texture);
        // A rendered target the command stores to, or one that must be recreated: its results reach guest memory
        // first (the storage write-back and the recreated texture's upload then see them).
        if (lookup.entry->authoritative && (!covered || !plan.writeBackRetiles.empty())) writeBackTarget(handle);
        if (!covered) {
            // Created for a narrower use (sampled only, no format views, no render target): recreate with the union.
            const auto wider = Widened(plan.texture, have);
            const bool busy = lookup.entry->busyUntilSerial > rt.CompletedSerial();
            auto target = hosts.at(handle).target;
            drop(handle, busy);
            handle = create(plan.key, plan.guestBase, plan.guestBytes, wider, generation);
            hosts.at(handle).target = std::move(target);
            needsUpload = true;
            recreated = true;
        }
    } else {
        handle = create(plan.key, plan.guestBase, plan.guestBytes, plan.texture, generation);
    }
    // Remapped since the last upload (unmap + map at the same address: new pages, no guest write, so no
    // generation change): the copy belongs to the old mapping.
    const auto mapping = rt.Guest().MappingIdentity(plan.guestBase, plan.guestBytes);
    Require(mapping != 0, [&] { return "guest image at 0x" + HexDigits(plan.guestBase) + " (" + std::to_string(plan.guestBytes) + " bytes) is not inside one GPU mapping"; });
    if (hosts.at(handle).mapping != mapping && !cache.Entry(handle)->authoritative) needsUpload = true;
    // Some title-owned read-only surfaces are outside the write-watch table and therefore
    // report generation 0. Their mapping identity still changes on remap, so reuse the
    // resident copy between remaps. APS5_NO_CACHE_UNTRACKED_TEXTURES restores re-detiling.
    //
    // text720: an untracked image can still be CPU-rewritten (Slate's 1024x1024 R8 font atlas: generation 0, no
    // write notification). Reusing the first copy forever froze it before its glyphs were rasterized, so every UI
    // text draw sampled zeros at 1280x720 (at 3840x2160 the 4K pool pressure evicted the entry each flip, which
    // re-uploaded it by accident). Small untracked images are therefore re-checked by a hash of their guest bytes
    // and re-detiled only when the bytes changed. APS5_NO_UNTRACKED_HASH=1 restores the unconditional reuse;
    // APS5_UNTRACKED_HASH_MAX_KB (default 65536) bounds the hashed image size.
    // GX-RT-RESIDENT: bytes under a guard are never hashed from the CPU (the read would fault on this thread, which holds
    // the device lock, and could only see pre-write-back bytes): the copy follows the stale flags as without the hash.
    const bool hashUntracked = generation == 0 && plan.guestBytes <= UntrackedHashMaxBytes() && !([] { static const bool set = std::getenv("APS5_NO_UNTRACKED_HASH") != nullptr; return set; }()) &&
                               !(guardsOn && Guarded(plan.guestBase, plan.guestBase + plan.guestBytes));
    std::uint64_t sourceHash = 0;
    bool hashChanged = false;  // the guest bytes differ from the last upload (or were never hashed): re-detile
    bool hashFailed = false;   // GX-HASH-FAIL-CHANGED: the bytes could not be hashed (counts as changed, nothing recorded)
    std::optional<std::uint64_t> fullHash;  // GX-HASH-FULL4M: every byte of a 1-4 MiB uncompressed image (budget permitting)
    if (hashUntracked) {
        // A GPU-written (authoritative) entry or a render target holds results guest memory does not have yet: never
        // hashed. Otherwise the hash runs at most once per presented frame per image (a 1 MiB atlas is sampled by
        // hundreds of draws; per batch, or per bind for a never-hashed entry, it cost 33-57% of the command processor).
        auto& h = hosts.at(handle);
        const auto epoch = flipEpoch.load(std::memory_order_relaxed);
        // everTarget: GPU-written images (render targets, storage writes) change every frame through our own
        // write-backs; hashing them re-uploaded what the GPU had just written. Only CPU-written images are hashed.
        // GX-HASH-BACKOFF (core/UntrackedHash.hpp): an image whose bytes never changed is re-hashed every 2, 4 ... up to
        // APS5_UNTRACKED_HASH_BACKOFF flips; one seen changing, and every uncompressed image of at most 1 MiB (the font
        // atlas class), every flip as before.
        const UntrackedHashPolicy policy{UntrackedHashMaxInterval(), UntrackedHashIdleFlips()};
        const bool eligible = !cache.Entry(handle)->authoritative && !cache.Entry(handle)->everTarget && !h.desc.renderTarget;
        // (a Prepare that re-uploads anyway, below: remapped, stale or authoritative, hashes too, so the recorded hash
        // always matches the uploaded bytes; an untracked lookup reports needsUpload on every call, which the reuse rule
        // below clears, so needsUpload alone is not that case)
        const bool reuploads = needsUpload && (h.mapping != mapping || cache.Entry(handle)->stale || cache.Entry(handle)->authoritative ||
                                               ([] { static const bool set = std::getenv("APS5_NO_CACHE_UNTRACKED_TEXTURES") != nullptr; return set; }()));
        const bool due = eligible && (reuploads || (h.hashEpoch != epoch && policy.Due(h.hashState, epoch)));
        if (due && !reuploads && policy.IdleRecheck(h.hashState, epoch)) ++prepareStats.hashIdle;
        if (eligible) policy.Use(h.hashState, epoch);
        if (eligible && h.hashEpoch != epoch && !due) {
            ++prepareStats.hashSkipped;  // (once per image and flip: not due again before the next flip)
            h.hashEpoch = epoch;
        }
        if (due) {
            const auto th = Telemetry::NowNs();
            const auto hashed = HashGuestBytes(rt, plan.guestBase, plan.guestBytes, kUntrackedHashSampledAbove);
            // GX-HASH-FULL4M: an uncompressed image of 1-4 MiB is also hashed in full while this flip's budget lasts
            if (hashed.has_value() && plan.guestBytes > kUntrackedHashSampledAbove && plan.guestBytes <= UntrackedHashFullBytes() && !BlockCompressed(h.desc.format)) {
                if (fullBudgetEpoch != epoch) {
                    fullBudgetEpoch = epoch;
                    fullBudgetUsed = 0;
                }
                if (fullBudgetUsed + plan.guestBytes <= UntrackedHashFullBudget()) {
                    fullBudgetUsed += plan.guestBytes;
                    fullHash = HashGuestBytes(rt, plan.guestBase, plan.guestBytes, ~0ull);
                    ++prepareStats.hashFullLarge;
                    prepareStats.hashFullLargeBytes += plan.guestBytes;
                    prepareStats.hashBytes += plan.guestBytes;
                }
            }
            const auto hashNs = Telemetry::NowNs() - th;
            prepareStats.hashNs += hashNs;
            if (timed.t0 != 0) prepareStats.hashNsSampled += hashNs * 8u;
            ++prepareStats.hashes;
            prepareStats.hashBytes += plan.guestBytes > kUntrackedHashSampledAbove ? plan.guestBytes / 64 : plan.guestBytes;  // (sampled above 1 MiB)
            hashFailed = !hashed.has_value();
            sourceHash = hashed.value_or(0);
            if (hashFailed) {
                ++prepareStats.hashFailures;
                static std::atomic<unsigned> logged{0};
                if (logged.fetch_add(1) < 4)
                    std::fprintf(stderr, "[untracked-hash] GX-HASH-FAIL-CHANGED: guest 0x%llx (%llu bytes) not readable; treated as changed (re-upload)\n",
                                 static_cast<unsigned long long>(plan.guestBase), static_cast<unsigned long long>(plan.guestBytes));
            }
            static std::atomic<std::uint64_t> hashedImages{0}, hashedBytes{0}, reported{0};
            hashedImages.fetch_add(1, std::memory_order_relaxed);
            hashedBytes.fetch_add(plan.guestBytes, std::memory_order_relaxed);
            if (epoch >= reported.load(std::memory_order_relaxed) + 300) {
                reported.store(epoch, std::memory_order_relaxed);
                std::fprintf(stderr, "[untracked-hash] flip %llu: %llu images %llu MiB hashed since last report\n", static_cast<unsigned long long>(epoch),
                             static_cast<unsigned long long>(hashedImages.exchange(0)), static_cast<unsigned long long>(hashedBytes.exchange(0) >> 20));
            }
            h.hashEpoch = epoch;
            hashChanged = hashFailed || !h.sourceHashed || h.sourceHash != sourceHash || (fullHash.has_value() && h.fullHashed && h.fullHash != *fullHash);
            if (!hashChanged && fullHash.has_value() && !h.fullHashed) {
                h.fullHash = *fullHash;  // first full hash of an image uploaded while the budget was spent: the baseline from now on
                h.fullHashed = true;
            }
            if (hashChanged) needsUpload = true;
            if (hashChanged && h.sourceHashed) ++prepareStats.hashChanges;
            const bool exact = !BlockCompressed(h.desc.format) && plan.guestBytes <= kUntrackedHashSampledAbove;
            policy.Note(h.hashState, epoch, hashChanged, !h.sourceHashed, exact, handle * 0x9e3779b97f4a7c15ull >> 40);
            if (h.hashState.dynamic) ++prepareStats.hashDynamic;
        }
    }
    if (needsUpload && !hashChanged && generation == 0 && !([] { static const bool set = std::getenv("APS5_NO_CACHE_UNTRACKED_TEXTURES") != nullptr; return set; }()) &&
        hosts.at(handle).mapping == mapping && !cache.Entry(handle)->stale && !cache.Entry(handle)->authoritative) {
        needsUpload = false;
    }
    const bool uploadedNow = needsUpload && uploadedThisCommand.count(handle) == 0;
    if (uploadedNow) {
        if (([] { static const bool set = std::getenv("APS5_TRACE_TARGET_UPLOADS") != nullptr; return set; }())) {
            static std::atomic<unsigned> n{0};
            const auto* e = cache.Entry(handle);
            if (const auto k = n.fetch_add(1); k < 80 || k % 500 == 0)
                std::fprintf(stderr, "[tex-upload] #%u guest=0x%llx bytes=%llu %ux%u aliases=%zu found=%d stale=%d validGen=%llu gen=%llu\n", k,
                             static_cast<unsigned long long>(plan.guestBase), static_cast<unsigned long long>(plan.guestBytes), plan.texture.width, plan.texture.height,
                             aliases.size(), lookup.entry != nullptr ? 1 : 0, e != nullptr && e->stale ? 1 : 0, static_cast<unsigned long long>(e != nullptr ? e->validGeneration : 0),
                             static_cast<unsigned long long>(generation));
        }
        upload(plan, handle);
        hosts.at(handle).mapping = mapping;
        if (hashChanged && !hashFailed) {
            hosts.at(handle).sourceHash = sourceHash;
            hosts.at(handle).sourceHashed = true;
            hosts.at(handle).fullHash = fullHash.value_or(0);
            hosts.at(handle).fullHashed = fullHash.has_value();
        } else if (hashFailed || !hashUntracked) {
            hosts.at(handle).sourceHashed = false;
            hosts.at(handle).fullHashed = false;
        }
        cache.MarkUploaded(handle, generation);
    }
    uploadedThisCommand.insert(handle);
    cache.Touch(handle, rt.OpenSerial(), rt.OpenSerial());
    // GX-PREPARE-MEMO-RESIDENT (APS5_PREPARE_MEMO_RESIDENT=0: eager mode only, as before): in resident mode an outcome
    // over guest bytes that no guard and no parked target covers is as quiet as in eager mode. Parking and guarding
    // happen at a batch's submit (parkTargets) and the memo lives for its batch only; a guard lift only removes guards; a
    // target that becomes authoritative over the range, a write-back or a discard moves TextureCache::Mutations. prof30
    // (resident, guards on): Prepare calls 435k per 10 s, quiet 0, so the GX-PREPARE-MEMO and GX-FS-BIND-MEMO never hit.
    static const bool residentQuiet = [] {
        const char* v = std::getenv("APS5_PREPARE_MEMO_RESIDENT");
        return v == nullptr || std::strcmp(v, "0") != 0;
    }();
    const auto residentRange = [&] {
        return residentQuiet && mode == RtMode::Resident && !Guarded(plan.guestBase, plan.guestBase + plan.guestBytes) &&
               resident.Parked(plan.guestBase, plan.guestBase + plan.guestBytes).empty();
    };
    const bool quiet = aliases.empty() && lookup.entry != nullptr && !recreated && !needsUpload && ((mode == RtMode::Eager && !guardsOn) || residentRange());
    if (quiet) ++prepareStats.quiet;
    return Prepared{view(hosts.at(handle), plan.view), handle, uploadedNow, cache.Entry(handle)->authoritative, quiet};
}

std::pair<std::uint64_t, std::uint64_t> MetalTextures::WriteBack(const GuestImagePlan& plan, std::uint64_t handle) {
    NoteWriteBackTrace("storage", plan.guestBase, plan.guestBytes);
    Require(!plan.writeBackRetiles.empty(), "write-back of a guest image with no written level");
    auto& host = hosts.at(handle);
    const auto ref = rt.ReferenceGuest(plan.guestBase, plan.guestBytes);
    Require(ref.has_value(), "storage image write-back: guest image is not GPU mapped");
    auto* window = rt.WindowBuffer(ref->window);
    auto* linear = rt.Transient(plan.writeBackLinearBytes);
    const auto linearId = transientId();
    if (rt.PassProfiling()) rt.PassTag("storage-wb-blit|" + Dims(plan.texture, plan.writeBackLinearBytes));
    auto* blit = rt.BlitEncoder({ResourceUse{handle, true, 0, UINT64_MAX, false}, ResourceUse{linearId, false, 0, UINT64_MAX, true, true}});
    for (const auto& c : plan.writeBackCopies)
        blit->copyFromTexture(host.texture.get(), c.slice, c.level, MTL::Origin(0, 0, c.originZ), MTL::Size(c.width, c.height, 1), linear, c.linearOffset, c.bytesPerRow, c.bytesPerImage);
    if (rt.PassProfiling()) rt.PassTag("storage-wb-retile|" + Dims(plan.texture, plan.writeBackLinearBytes));
    auto* compute = rt.ComputeEncoder({ResourceUse{linearId, false, 0, UINT64_MAX, false, true}, ResourceUse{ref->window, false, plan.guestBase, plan.guestBase + plan.guestBytes, true}});
    for (const auto& d : plan.writeBackRetiles) EncodeDetile(rt, compute, d, linear, 0, window, ref->offset);
    if (plan.dccKeysNeedUncompress) {
        if (rt.PassProfiling()) rt.PassTag("fill-dcc-uncompress");
        // Fill takes 32-bit words: every key BYTE must be 0xff (a word of 0x000000ff marks only every fourth
        // 256-byte block uncompressed and the other three "clear to 0000", which later reads as Mixed keys).
        constexpr std::uint32_t KeyWord = 0x01010101u * DccUncompressedKey;
        const std::array<std::uint32_t, 4> uncompressed{KeyWord, KeyWord, KeyWord, KeyWord};
        Require(rt.Fill(plan.dccKeyAddress, plan.dccKeyBytes, uncompressed), "DCC metadata at 0x" + HexDigits(plan.dccKeyAddress) + " is not GPU mapped for the uncompressed-key write-back");
    }
    cache.Touch(handle, rt.OpenSerial(), rt.OpenSerial());
    return {plan.guestBase, plan.guestBase + plan.guestBytes};
}

void MetalTextures::NoteGuestWrite(std::uint64_t begin, std::uint64_t end, std::uint64_t keep, std::uint64_t generation) {
    if (begin >= end) return;
    auto conflicts = cache.InvalidateRange(begin, end);
    // Storage results are written back eagerly; a rendered target is written back at the end of its batch
    // (FlushTargets) or before an alias is used. A store recorded over it before that would be overwritten by
    // the write-back.
    if (!conflicts.empty()) {
        // GX-RT-RESIDENT verify: the store is already recorded, so the write-back below lands AFTER it (it overwrites
        // the stored bytes with the target's texels: the clobber class behind the zero PM4 buffers).
        if (mode == RtMode::Verify) Violation("retile-after-store", begin, end);
        // A missed pre-store reconciliation is still made safe: flush the target before
        // allowing the guest range to become stale instead of aborting the game.
        PrepareGuestWrite(begin, end);
        conflicts = cache.InvalidateRange(begin, end);
        if (!conflicts.empty()) throw NotImplemented("GX-RT-INBATCH-HAZARD", "a GPU or CPU store over guest bytes [0x" + HexDigits(begin) + ", 0x" + HexDigits(end) + ") that a render target rendered in the open batch (write the target back before recording the store)");
    }
    if (keep != 0 && cache.Entry(keep) != nullptr) cache.MarkUploaded(keep, generation);
}

void MetalTextures::PrepareGuestWrite(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) return;
    const auto conflicts = cache.AuthoritativeOverlapping(begin, end, nullptr);
    for (const auto handle : conflicts) {
        // GX-PLANE-STORE-DISCARD. Depth/stencil planes are host-only: never written back at their batch end, so a plane
        // rendered long ago is still "authoritative" when the guest has recycled its memory (UE carves command buffers
        // and their completion labels from the same pools; four of five zero-PM4 crash addresses lie inside target
        // ranges, three inside the 1280x720 scene stencil plane s=0x8024a70000). A store landing anywhere in the plane's
        // range then retiled the WHOLE plane (a cleared stencil plane is all zero bytes) over the command buffers the
        // CPU had written there. Neither the batch-end flush nor GX-LABEL-WB-ORDER covers planes. A plane rendered by
        // an older batch is therefore dropped, never retiled, when a store hits it; one rendered by the open batch keeps
        // today's order (its own batch's work).
        if (planeStoreDiscard) {
            const auto* e = cache.Entry(handle);
            const auto rendered = planeRendered.find(handle);
            if (e != nullptr && e->hostOnly && rendered != planeRendered.end() && rendered->second < rt.OpenSerial()) {
                const auto& host = hosts.at(handle);
                cache.Discard(handle, host.target != nullptr && HasDepthWriteBack(host.target->texture.format));
                ++counters.discarded[static_cast<std::size_t>(RtDiscard::Overwrite)];
                ZeroPm4::Note("plane-discard", e->guestBegin, e->guestEnd, rt.OpenSerial());
                static std::atomic<unsigned> logged{0};
                if (logged.fetch_add(1) < 32)
                    std::fprintf(stderr, "[rt-resident] GX-PLANE-STORE-DISCARD: store [0x%llx, 0x%llx) over plane h%llu [0x%llx, 0x%llx) rendered in batch %llu (open %llu): dropped, not retiled\n",
                                 static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), static_cast<unsigned long long>(handle), static_cast<unsigned long long>(e->guestBegin),
                                 static_cast<unsigned long long>(e->guestEnd), static_cast<unsigned long long>(rendered->second), static_cast<unsigned long long>(rt.OpenSerial()));
                continue;
            }
        }
        writeBackTarget(handle, RtFlush::GpuWrite);
    }
}

bool MetalTextures::PrepareGuestRead(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) return false;
    const auto conflicts = cache.AuthoritativeOverlapping(begin, end, nullptr);
    for (const auto handle : conflicts) writeBackTarget(handle, RtFlush::CpuAccess);
    return !conflicts.empty();
}

std::optional<DccKeyState> MetalTextures::CachedDccKeys(std::uint64_t address, std::uint64_t bytes, std::uint64_t generation) const {
    static const bool trustZero = [] { const char* v = std::getenv("APS5_DCC_KEY_CACHE_GEN0"); return v != nullptr && std::strcmp(v, "1") == 0; }();
    if (generation == 0 && !trustZero) return std::nullopt;  // unwatched range: no proof the keys are unchanged
    const auto found = dccCache.find({address, bytes});
    if (found == dccCache.end() || found->second.generation != generation) return std::nullopt;
    return found->second.state;
}

void MetalTextures::NoteDccKeys(std::uint64_t address, std::uint64_t bytes, std::uint64_t generation, DccKeyState state) {
    dccCache[{address, bytes}] = {generation, state};
}

void MetalTextures::Trim(std::uint64_t targetBytes) {
    // menu2: PlanBudget() is called with renderTargetBytes = 0, yet every rendered target (4K RGBA16F, ~66 MB each)
    // is a cache entry, so `resident` sat far above the 2 GiB budget and every clean idle texture was evicted after
    // every batch (v3 run.log: ~189 new texture handles per flip, ~1.7 GiB of up=1 uploads per frame). The frames
    // that showed the 3D menu scene (flips 196/197, 235/236, 276/277) are exactly the ones with ~22 fewer
    // creations. Render-target textures now live in their own pool (APS5_TEXCACHE_TARGET_MB, default 2048).
    // APS5_TEXCACHE_LEGACY_TRIM=1 restores the single pool.
    static const bool legacyTrim = std::getenv("APS5_TEXCACHE_LEGACY_TRIM") != nullptr;
    static const std::uint64_t targetPoolBytes = [] {
        const char* v = std::getenv("APS5_TEXCACHE_TARGET_MB");
        const unsigned long long mb = v != nullptr ? std::strtoull(v, nullptr, 10) : 2048ull;
        return static_cast<std::uint64_t>(mb) << 20;
    }();
    const auto plan = legacyTrim ? cache.PlanEviction(targetBytes, rt.CompletedSerial()) : cache.PlanEvictionSplit(targetBytes, targetPoolBytes, rt.CompletedSerial(), mode == RtMode::Resident);
    if (mode == RtMode::Resident) {
        // GX-RT-RESIDENT: parked targets are idle authoritative entries; over budget they are written back now and
        // dropped by a later Trim once clean.
        for (const auto handle : plan.writeBack) writeBackTarget(handle, RtFlush::Evict);
    } else {
        Require(plan.writeBack.empty(), "texture cache: eviction found an idle authoritative texture (storage write-backs are eager, render targets are written back at the end of their batch)");
    }
    for (const auto handle : plan.drop) drop(handle, false);
}

std::uint64_t MetalTextures::bindTarget(const HostTargetSurface& s, bool clearsWholeSurface, bool modifies) {
    const auto unchanged = [this, &s](std::uint64_t since) { return tracker.unchangedSince(s.guestBase, s.guestBytes, since); };
    const auto collected = tracker.collect(s.guestBase, s.guestBytes);
    const auto bind = PlanTargetBind(cache, s, clearsWholeSurface, collected, unchanged, [this](std::uint64_t h) { return hosts.at(h).desc.renderTarget; });
    for (const auto h : bind.writeBackFirst) writeBackTarget(h, RtFlush::Alias);
    if (mode == RtMode::Verify)
        for (const auto h : resident.Parked(s.guestBase, s.guestBase + s.guestBytes))
            if (h != bind.handle) retire(h, RtFlush::Alias);
    // The upload generation is taken after the alias write-backs stamped the range.
    const auto generation = bind.writeBackFirst.empty() || collected == 0 ? collected : tracker.collect(s.guestBase, s.guestBytes);
    auto handle = bind.handle;
    auto desc = s.texture;
    // perf2: colour targets carry MTLTextureUsagePixelFormatView so a sample of the same surface in another
    // 8888 channel order (BGRA target sampled as RGBA) can read the target in place (RT sample-through).
    // Only with APS5_RT_SAMPLE_THROUGH=1.
    if (s.kind == HostTargetKind::Color && ([] { static const bool set = std::getenv("APS5_RT_SAMPLE_THROUGH") != nullptr; return set; }())) desc.pixelFormatView = true;
    if (bind.recreate) {
        const auto* entry = cache.Entry(handle);
        desc = Widened(s.texture, hosts.at(handle).desc);
        drop(handle, entry->busyUntilSerial > rt.CompletedSerial());
        handle = 0;
    }
    if (handle == 0) handle = create(s.key, s.guestBase, s.guestBytes, desc, generation);
    auto& host = hosts.at(handle);
    host.target = std::make_shared<const HostTargetSurface>(s);
    bool needsUpload = bind.upload;
    // perf2: a target over guest bytes outside the write-watch table (collected == 0) can never be proven
    // current by generation, so every bind after its end-of-batch write-back re-detiled the whole surface
    // (up to 64 MiB at 3840x2160). As for sampled textures (APS5_NO_CACHE_UNTRACKED_TEXTURES), the resident
    // copy is reused while it is the same texture, nothing marked it stale (GPU stores over the range and
    // other write-backs do) and the mapping is unchanged. APS5_NO_CACHE_UNTRACKED_TARGETS=1 restores the upload.
    if (needsUpload && collected == 0 && bind.handle != 0 && !bind.recreate && bind.writeBackFirst.empty() &&
        !([] { static const bool set = std::getenv("APS5_NO_CACHE_UNTRACKED_TARGETS") != nullptr; return set; }())) {
        const auto* entry = cache.Entry(handle);
        const auto mapping = rt.Guest().MappingIdentity(s.guestBase, s.guestBytes);
        if (entry != nullptr && !entry->stale && !entry->authoritative && host.mapping != 0 && host.mapping == mapping) needsUpload = false;
    }
    if (s.kind == HostTargetKind::Color) {
        // Remapped since the last upload (new pages at the same address, no store stamp): the copy is the old
        // mapping's, unless the texture holds GPU results or the pass overwrites it.
        const auto mapping = rt.Guest().MappingIdentity(s.guestBase, s.guestBytes);
        Require(mapping != 0, [&] { return "colour target at 0x" + HexDigits(s.guestBase) + " (" + std::to_string(s.guestBytes) + " bytes) is not inside one GPU mapping"; });
        if (host.mapping != mapping && !cache.Entry(handle)->authoritative && !clearsWholeSurface) needsUpload = true;
        if (needsUpload) upload(s.image, handle);
        host.mapping = mapping;
    } else {
        if (needsUpload) {
            // PS5 depth and stencil planes use the thin Z64KBX layout (the same 64 KiB
            // block geometry used by Graphics::DepthSliceBytes).  Detile the guest plane
            // into a pitched linear staging buffer, then copy it into Metal's private
            // depth/stencil texture before the render pass begins.
            std::uint32_t bytesPerTexel = 0;
            switch (s.texture.format) {
                case Mtl::PixelFormatDepth32Float: bytesPerTexel = 4; break;
                case Mtl::PixelFormatDepth16Unorm: bytesPerTexel = 2; break;
                case Mtl::PixelFormatStencil8: bytesPerTexel = 1; break;
                default: throw NotImplemented("GX-RT-DEPTH-PACKED-UPLOAD", "packed depth/stencil upload needs a combined Z/S detile");
            }
            const auto ref = rt.ReferenceGuest(s.guestBase, s.guestBytes);
            Require(ref.has_value(), [&] { return "depth/stencil plane at 0x" + HexDigits(s.guestBase) + " is not GPU mapped"; });
            const auto mips = Graphics::ComputeElementMipLayout(Graphics::TextureTileMode::kZ64KBX, bytesPerTexel, s.texture.width, s.texture.height, 1);
            const auto& mip = mips.front();
            const auto detile = PlanDetile(Graphics::TextureTileMode::kZ64KBX, bytesPerTexel, 0, 0, mip, false, 0, false);
            const auto linearId = transientId();
            auto* linear = rt.Transient(mip.linearSize);
            if (rt.PassProfiling()) rt.PassTag("depth-detile-upload|" + Dims(s.texture, mip.linearSize));
            auto* compute = rt.ComputeEncoder({
                ResourceUse{ref->window, false, s.guestBase, s.guestBase + s.guestBytes, false},
                ResourceUse{linearId, false, 0, UINT64_MAX, true, true},
            });
            EncodeDetile(rt, compute, detile, rt.WindowBuffer(ref->window), ref->offset, linear, 0);
            if (rt.PassProfiling()) rt.PassTag("depth-upload-blit|" + Dims(s.texture, mip.linearSize));
            auto* blit = rt.BlitEncoder({
                ResourceUse{linearId, false, 0, UINT64_MAX, false, true},
                ResourceUse{handle, true, 0, UINT64_MAX, true},
            });
            blit->copyFromBuffer(linear, 0, mip.pitchBytes, 0, MTL::Size(s.texture.width, s.texture.height, 1), host.texture.get(), 0, 0, MTL::Origin(0, 0, 0));
        }
        // perf (GX-DEPTH-MAPPING): record the mapping a depth plane's host copy belongs to, as the colour branch does.
        // Without it host.mapping stayed 0 for depth, so the untracked-target reuse above (collected == 0, not stale,
        // not authoritative, same mapping) never applied and every bind of an existing 4K depth plane after its
        // write-back re-detiled the whole plane (s1B: ~80% of 21000 [tgt-upload] events were the 33423360-byte
        // fmt=252 plane, collected=0, newHandle=0). APS5_NO_CACHE_UNTRACKED_TARGETS=1 still restores the upload.
        host.mapping = rt.Guest().MappingIdentity(s.guestBase, s.guestBytes);
    }
    if (([] { static const bool set = std::getenv("APS5_TRACE_TARGET_UPLOADS") != nullptr; return set; }()) && needsUpload) {
        static std::atomic<unsigned> n{0};
        if (const auto k = n.fetch_add(1); k < 80 || k % 500 == 0)
            std::fprintf(stderr, "[tgt-upload] #%u kind=%d guest=0x%llx bytes=%llu %ux%u fmt=%u newHandle=%d recreate=%d bindUpload=%d wbFirst=%zu collected=%llu clears=%d\n", k,
                         static_cast<int>(s.kind), static_cast<unsigned long long>(s.guestBase), static_cast<unsigned long long>(s.guestBytes), s.texture.width, s.texture.height,
                         static_cast<unsigned>(s.texture.format), bind.handle == 0 ? 1 : 0, bind.recreate ? 1 : 0, bind.upload ? 1 : 0, bind.writeBackFirst.size(),
                         static_cast<unsigned long long>(collected), clearsWholeSurface ? 1 : 0);
    }
    if (!modifies) {
        const auto* e = cache.Entry(handle);
        if (e != nullptr && !e->authoritative) NoteWriteBackTrace("bind-readonly", s.guestBase, s.guestBytes);  // census only: a bind that no longer dirties its target
    }
    CommitTargetBind(cache, s, handle, needsUpload, generation, rt.OpenSerial(), modifies);
    // GX-RT-RESIDENT: a pass that can store makes the target Dirty (parked at its batch's Submit). Depth/stencil planes
    // too: they are host-only (never written back at batch end, today already), and were the one kind of target whose
    // late write-back nothing ordered or guarded.
    if (mode != RtMode::Eager && modifies) resident.NoteRendered(handle, s.guestBase, s.guestBase + s.guestBytes, rt.OpenSerial());
    if (s.kind == HostTargetKind::Depth && modifies) planeRendered[handle] = rt.OpenSerial();
    if (modifies) targetRendered[handle] = Rendered{rt.OpenSerial(), s.guestBase, s.guestBase + s.guestBytes};  // GX-RT-REMARK
    return handle;
}

MetalTextures::ProvisionedTargets MetalTextures::ProvisionTargets(const RenderTargetPlan& plan, const std::array<std::optional<HostTargetSurface>, 10>& surfaces, const std::array<bool, 10>* modifies) {
    const auto clears = WholeSurfaceClears(plan);
    ProvisionedTargets out;
    for (std::size_t i = 0; i < 10; ++i) {
        const std::optional<AttachmentPlan>& attachment = i < MaxColorAttachments ? plan.colors[i] : i == 8 ? plan.depth : plan.stencil;
        if (i == 9 && plan.packedDepthStencil) {
            out.handles[9] = out.handles[8];
            out.textures[9] = out.textures[8];
            continue;
        }
        if (!attachment) {
            Require(!surfaces[i].has_value(), "a host target surface for an attachment the plan does not have");
            continue;
        }
        Require(surfaces[i].has_value(), "a planned attachment without its host target surface");
        const auto& s = *surfaces[i];
        Require((s.kind == HostTargetKind::Color) == (i < MaxColorAttachments), "host target surface kind differs from its attachment slot");
        Require(s.guestBase == attachment->target.guestAddress && s.texture.format == attachment->target.format, "host target surface is not its attachment's surface");
        const bool scanoutRange = (s.guestBase >= 0xefc0000000ull && s.guestBase < 0xefd0000000ull) ||
                                   (attachment->target.guestAddress >= 0xefc0000000ull && attachment->target.guestAddress < 0xefd0000000ull);
        if (([] { static const bool set = std::getenv("APS5_TRACE_SCANOUT_WRITEBACK") != nullptr; return set; }()) && scanoutRange) {
            std::fprintf(stderr, "[scanout-wb] target slot=%zu attachment=0x%llx surface=0x%llx bytes=%llu tex=%ux%u\n", i,
                         static_cast<unsigned long long>(attachment->target.guestAddress), static_cast<unsigned long long>(s.guestBase),
                         static_cast<unsigned long long>(s.guestBytes), s.texture.width, s.texture.height);
        }
        out.handles[i] = bindTarget(s, clears[i], modifies == nullptr || (*modifies)[i]);
        out.textures[i] = hosts.at(out.handles[i]).texture.get();
    }
    return out;
}

bool MetalTextures::mappingChanged(std::uint64_t handle) {
    const auto& host = hosts.at(handle);
    const auto* e = cache.Entry(handle);
    if (e == nullptr || host.mapping == 0) return false;
    return rt.Guest().MappingIdentity(e->guestBegin, e->guestEnd - e->guestBegin) != host.mapping;
}


void MetalTextures::discardTarget(std::uint64_t handle, RtDiscard cause) {
    const auto* e = cache.Entry(handle);
    if (e != nullptr && e->authoritative) {
        // The copy re-detiles at its next use; a packed depth/stencil plane (no upload path) keeps it as today.
        const auto& host = hosts.at(handle);
        cache.Discard(handle, !e->hostOnly || (host.target != nullptr && HasDepthWriteBack(host.target->texture.format)));
        ZeroPm4::Note("rt-discard", e->guestBegin, e->guestEnd, rt.OpenSerial(), static_cast<std::uint32_t>(cause));
    }
    ++counters.discarded[static_cast<std::size_t>(cause)];
    // The guard (if any) stays until the open batch completed: a store recorded over the bytes lands first.
    resident.NoteClean(handle, rt.OpenSerial());
    static std::atomic<unsigned> logged{0};
    if (e != nullptr && logged.fetch_add(1) < 32)
        std::fprintf(stderr, "[rt-resident] discarded the pending write-back of target h%llu [0x%llx, 0x%llx) (%s)\n", static_cast<unsigned long long>(handle),
                     static_cast<unsigned long long>(e->guestBegin), static_cast<unsigned long long>(e->guestEnd), RtDiscardName(cause));
}

void MetalTextures::retire(std::uint64_t handle, RtFlush cause) {
    if (mode == RtMode::Resident) {
        const auto* e = cache.Entry(handle);
        if (e != nullptr && e->authoritative) writeBackTarget(handle, cause);
        else resident.NoteClean(handle, rt.OpenSerial(), CpuCause(cause));
    } else if (mode == RtMode::Verify) {
        ++counters.flushed[static_cast<std::size_t>(cause)];
        resident.NoteClean(handle, rt.OpenSerial(), CpuCause(cause));
    }
}

void MetalTextures::writeBackTarget(std::uint64_t handle, RtFlush cause) {
    auto& host = hosts.at(handle);
    Require(host.target != nullptr, "an authoritative host texture without a render-target write-back plan");
    const bool tracked = mode != RtMode::Eager && resident.Tracked(handle);
    if (tracked && mode == RtMode::Resident) {
        // Never retile over bytes that are no longer this target's: its guard broke (a store went ahead, or a mapping
        // mutation made the pages accessible behind it), or the mapping under it changed (unmap + map, mprotect).
        // (A target rendered again by the open batch after the break holds the guest's newer intent: kept.)
        if (resident.Find(handle)->state != ResidentTargets::State::Dirty && ReadGuard::Get().Broken(handle)) return discardTarget(handle, RtDiscard::GuardBroken);
        if (mappingChanged(handle)) return discardTarget(handle, RtDiscard::Remap);
        if (host.target->kind == HostTargetKind::Depth && !HasDepthWriteBack(host.target->texture.format)) return discardTarget(handle, RtDiscard::NoPath);
    }
    if (mode == RtMode::Verify && tracked) {
        if (mappingChanged(handle)) Violation("remapped-target-writeback", host.target->guestBase, host.target->guestBase + host.target->guestBytes);
        // The zero-PM4 candidate: a host-only plane rendered by an older batch retiled because a store hit its range.
        if (host.target->kind == HostTargetKind::Depth && (cause == RtFlush::GpuWrite || cause == RtFlush::Alias) && resident.Find(handle)->dirtySerial < rt.OpenSerial())
            Violation(cause == RtFlush::GpuWrite ? "late-plane-retile-on-store" : "late-plane-retile-on-alias", host.target->guestBase, host.target->guestBase + host.target->guestBytes);
    }
    inWriteBack = true;
    rt.NoteTargetWriteBack();  // GX-BATCH-WHY
    struct Finish {
        MetalTextures& t;
        std::uint64_t handle;
        RtFlush cause;
        bool tracked;
        ~Finish() {
            t.inWriteBack = false;
            if (!tracked || (t.mode == RtMode::Verify && t.inEagerFlush)) return;
            ++t.counters.flushed[static_cast<std::size_t>(cause)];
            t.resident.NoteClean(handle, t.rt.OpenSerial(), CpuCause(cause));
        }
    } finish{*this, handle, cause, tracked};
    if (ZeroPm4::Enabled()) {
        // GX-ZEROPM4-TRACE: the retile below is recorded now and lands when the open batch runs (phase 1 = FlushTargets at batch end).
        const bool depthPlane = host.target->kind == HostTargetKind::Depth;
        const auto base = depthPlane ? host.target->guestBase : host.target->image.guestBase;
        const auto bytes = depthPlane ? host.target->guestBytes : host.target->image.guestBytes;
        ZeroPm4::Note(depthPlane ? "depth-wb" : "rt-wb", base, base + bytes, rt.OpenSerial(), g_inFlushTargets ? 1u : 0u);
    }
    if (host.target->kind == HostTargetKind::Depth) {
        const auto& surface = *host.target;
        std::uint32_t bytesPerTexel = 0;
        switch (surface.texture.format) {
            case Mtl::PixelFormatDepth32Float: bytesPerTexel = 4; break;
            case Mtl::PixelFormatDepth16Unorm: bytesPerTexel = 2; break;
            case Mtl::PixelFormatStencil8: bytesPerTexel = 1; break;
            default: throw NotImplemented("GX-RT-DEPTH-PACKED-WRITEBACK", "packed depth/stencil write-back needs a combined Z/S retile");
        }
        const auto ref = rt.ReferenceGuest(surface.guestBase, surface.guestBytes);
        Require(ref.has_value(), [&] { return "depth/stencil plane at 0x" + HexDigits(surface.guestBase) + " is not GPU mapped for write-back"; });
        const auto mips = Graphics::ComputeElementMipLayout(Graphics::TextureTileMode::kZ64KBX, bytesPerTexel, surface.texture.width, surface.texture.height, 1);
        const auto& mip = mips.front();
        const auto retile = PlanDetile(Graphics::TextureTileMode::kZ64KBX, bytesPerTexel, 0, 0, mip, true, 0, false);
        const auto linearId = transientId();
        auto* linear = rt.Transient(mip.linearSize);
        if (rt.PassProfiling()) rt.PassTag("depth-wb-blit|" + Dims(surface.texture, mip.linearSize));
        auto* blit = rt.BlitEncoder({
            ResourceUse{handle, true, 0, UINT64_MAX, false},
            ResourceUse{linearId, false, 0, UINT64_MAX, true, true},
        });
        blit->copyFromTexture(host.texture.get(), 0, 0, MTL::Origin(0, 0, 0), MTL::Size(surface.texture.width, surface.texture.height, 1), linear, 0, mip.pitchBytes, 0);
        if (rt.PassProfiling()) rt.PassTag("depth-wb-retile|" + Dims(surface.texture, mip.linearSize));
        auto* compute = rt.ComputeEncoder({
            ResourceUse{linearId, false, 0, UINT64_MAX, false, true},
            ResourceUse{ref->window, false, surface.guestBase, surface.guestBase + surface.guestBytes, true},
        });
        EncodeDetile(rt, compute, retile, linear, 0, rt.WindowBuffer(ref->window), ref->offset);
        const auto stamp = tracker.noteWrite(surface.guestBase, surface.guestBase + surface.guestBytes);
        // perf2 correctness (GX-DEPTH-WB-INVALIDATE, UNVERIFIED): the colour branch below goes through NoteWriteBack, which marks
        // every other copy of the bytes stale (InvalidateRange). This branch did not, so the R32F / R8_UINT sampled
        // copy of a depth/stencil plane (Prepare, key differs from the plane's) was only refreshed when the tracker
        // saw the write (generation != 0). The planes are untracked (collected=0 in every [tgt-upload] line), so
        // after its first upload the sampled copy was reused although the plane had been rendered again, while the
        // write-back it triggered was wasted. Only meaningful together with GX-TARGET-DIRTY (otherwise every sample re-uploads).
        // APS5_NO_DEPTH_WB_INVALIDATE=1 restores the old behaviour.
        static const bool noInvalidate = std::getenv("APS5_NO_DEPTH_WB_INVALIDATE") != nullptr;
        if (!noInvalidate)
            if (const auto* e = cache.Entry(handle)) cache.InvalidateRange(e->guestBegin, e->guestEnd);  // the plane itself is authoritative here: reported, not staled
        cache.MarkWrittenBack(handle, stamp);
        cache.Touch(handle, rt.OpenSerial(), rt.OpenSerial());
        noteWrittenBack(handle);
        return;
    }
    const auto& img = host.target->image;
    const auto ref = rt.ReferenceGuest(img.guestBase, img.guestBytes);
    Require(ref.has_value(), "render target write-back: guest surface is not GPU mapped");
    auto* window = rt.WindowBuffer(ref->window);
    auto* linear = rt.Transient(img.uploadLinearBytes);
    const auto linearId = transientId();
    // 1. Blit texture -> linear: every (layer, level) in the upload's linear layout.
    if (rt.PassProfiling()) rt.PassTag("rt-wb-blit|" + Dims(img.texture, img.uploadLinearBytes));
    auto* blit = rt.BlitEncoder({ResourceUse{handle, true, 0, UINT64_MAX, false}, ResourceUse{linearId, false, 0, UINT64_MAX, true, true}});
    for (const auto& c : img.uploadCopies)
        blit->copyFromTexture(host.texture.get(), c.slice, c.level, MTL::Origin(0, 0, c.originZ), MTL::Size(c.width, c.height, 1), linear, c.linearOffset, c.bytesPerRow, c.bytesPerImage);
    // 2. Retile linear -> guest window.
    if (rt.PassProfiling()) rt.PassTag("rt-wb-retile|" + Dims(img.texture, img.uploadLinearBytes));
    auto* compute = rt.ComputeEncoder({ResourceUse{linearId, false, 0, UINT64_MAX, false, true}, ResourceUse{ref->window, false, img.guestBase, img.guestBase + img.guestBytes, true}});
    for (const auto& d : img.surfaceRetiles) EncodeDetile(rt, compute, d, linear, 0, window, ref->offset);
    // 3. The store is the device's (CPU visibility, labels, tracker stamp); the texture is current at its stamp.
    const auto stamp = tracker.noteWrite(img.guestBase, img.guestBase + img.guestBytes);
    const auto conflicts = cache.NoteWriteBack(handle, stamp);
    Require(conflicts.empty(), "render target write-back over another authoritative host texture (two rendered textures over the same guest bytes)");
    cache.Touch(handle, rt.OpenSerial(), rt.OpenSerial());
    noteWrittenBack(handle);
}

// GX-RT-REMARK (MetalTextures.hpp): a write-back of a target the open batch rendered. At Submit the batch closes and the
// entry goes stale (the next batch provisions again); mid-batch, a later draw of this batch binding it re-marks it.
void MetalTextures::noteWrittenBack(std::uint64_t handle) {
    if (!RemarkOn()) return;
    const auto rendered = targetRendered.find(handle);
    if (rendered == targetRendered.end() || rendered->second.serial != rt.OpenSerial()) return;
    // Entries of submitted batches (Submit's own write-backs, no draw since) are dropped first.
    if (!remarks.empty() && remarks.front().serial != rendered->second.serial)
        std::erase_if(remarks, [&](const Remark& r) { return r.serial != rendered->second.serial; });
    for (const auto& r : remarks)
        if (r.handle == handle && r.serial == rendered->second.serial) return;
    remarks.push_back(Remark{handle, rendered->second.serial});
}

void MetalTextures::afterRenderTargets(const std::array<std::uint64_t, 10>& handles) {
    if (remarks.empty()) return;
    const auto serial = rt.OpenSerial();
    std::size_t kept = 0;
    for (std::size_t i = 0; i < remarks.size(); ++i) {
        const auto r = remarks[i];
        if (r.serial != serial) continue;  // its batch was submitted: provisioned again in the next one
        if (r.handle == 0 || std::find(handles.begin(), handles.end(), r.handle) == handles.end()) {
            remarks[kept++] = r;
            continue;
        }
        const auto* e = cache.Entry(r.handle);
        const auto rendered = targetRendered.find(r.handle);
        if (e == nullptr || e->authoritative || rendered == targetRendered.end()) continue;
        // What bindTarget did at the provision: results the batch-end write-back (eager) or park (resident) must take.
        cache.MarkAuthoritative(r.handle);
        if (mode != RtMode::Eager) resident.NoteRendered(r.handle, rendered->second.begin, rendered->second.end, serial);
        static std::atomic<std::uint64_t> remarked{0};
        const auto n = remarked.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4 || n % 1000 == 0)
            std::fprintf(stderr, "[rt-resident] GX-RT-REMARK: %llu render targets written back in the middle of the batch that renders them were rendered again by it (h%llu [0x%llx, 0x%llx), %s mode): re-marked for the batch-end write-back (before: those draws never reached guest memory; APS5_NO_RT_REMARK=1)\n",
                         static_cast<unsigned long long>(n), static_cast<unsigned long long>(r.handle), static_cast<unsigned long long>(e->guestBegin), static_cast<unsigned long long>(e->guestEnd), RtModeName(mode));
    }
    remarks.resize(kept);
}

void MetalTextures::FlushTargets() {
    const auto pending = cache.PendingWriteBacks();
    struct InFlush {
        InFlush() { g_inFlushTargets = true; }
        ~InFlush() { g_inFlushTargets = false; }
    } inFlush;
    if (!pending.empty()) ZeroPm4::Note("flush-targets", 0, 0, rt.OpenSerial(), static_cast<std::uint32_t>(pending.size()));
    for (const auto handle : pending) {
        if (const auto* e = cache.Entry(handle)) NoteWriteBackTrace("flush", e->guestBegin, e->guestEnd - e->guestBegin);
        if (mode == RtMode::Verify && inEagerFlush && !resident.Tracked(handle)) {
            const auto* e = cache.Entry(handle);
            Violation("untracked-dirty-target", e != nullptr ? e->guestBegin : 0, e != nullptr ? e->guestEnd : 0);
        }
        writeBackTarget(handle, RtFlush::Idle);
    }
}

void MetalTextures::FlushTargetsForGuestRange(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) return;
    const auto overlapping = cache.AuthoritativeOverlapping(begin, end, nullptr);
    if (([] { static const bool set = std::getenv("APS5_TRACE_SCANOUT_WRITEBACK") != nullptr; return set; }())) {
        static std::atomic<unsigned> traceCount{0};
        const auto n = traceCount.fetch_add(1, std::memory_order_relaxed);
        if (n < 16) {
            std::fprintf(stderr, "[scanout-wb] #%u range=0x%llx..0x%llx authoritative=%zu", n,
                         static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), overlapping.size());
            for (const auto handle : overlapping) {
                const auto* entry = cache.Entry(handle);
                if (entry != nullptr) std::fprintf(stderr, " handle=%llu guest=0x%llx..0x%llx hostOnly=%d", static_cast<unsigned long long>(handle),
                    static_cast<unsigned long long>(entry->guestBegin), static_cast<unsigned long long>(entry->guestEnd), entry->hostOnly ? 1 : 0);
            }
            std::fputc('\n', stderr);
        }
    }
    for (const auto handle : overlapping) {
        const auto* entry = cache.Entry(handle);
        if (entry != nullptr && !entry->hostOnly) writeBackTarget(handle, RtFlush::Scanout);
    }
}


// --- GX-RT-RESIDENT ---

void MetalTextures::parkTargets() {
    // Guards the exception thread lifted on its own are gone: a target parked again needs a new one.
    for (const auto h : ReadGuard::Get().TakeLifted()) resident.NoteGuarded(h, false);
    std::size_t parked = 0;
    const auto unguarded = resident.Park(rt.OpenSerial(), &parked);
    counters.parks += parked;
    counters.deferred += parked;  // eager would retile each of them now
    for (const auto h : unguarded) {
        const auto* t = resident.Find(h);
        if (guardsOn && ReadGuard::Get().Guard(h, t->begin, t->end)) {
            resident.NoteGuarded(h, true);
            ++counters.guards;
            continue;
        }
        if (mode != RtMode::Resident) continue;  // verify: shadow without a guard
        // Its pages cannot be protected (nothing mapped, mprotect refused): never deferred unguarded.
        ++counters.unguardable;
        const auto& host = hosts.at(h);
        if (host.target != nullptr && host.target->kind == HostTargetKind::Depth) {
            resident.Untrack(h);  // host-only as before this change
            continue;
        }
        const auto* e = cache.Entry(h);
        if (e != nullptr && e->authoritative) writeBackTarget(h, RtFlush::Unguardable);  // into this batch, before its commit
    }
}

void MetalTextures::beforeGuestUses(const std::vector<ResourceUse>& uses) {
    // The write-back's own blit/retile encoders, and everything before the first park, need nothing.
    if (inWriteBack || resident.Size() == 0) return;
    static const bool broadReadsFlush = [] { const char* v = std::getenv("APS5_RT_RESIDENT_BDA"); return v != nullptr && v[0] == '1'; }();
    auto& views = useViews;  // reused: one hook call per encoder acquisition
    views.clear();
    for (const auto& u : uses) {
        if (u.texture || u.host) continue;
        std::uint64_t windowBegin = 0, windowEnd = 0;
        if (const auto* w = rt.Guest().Window(u.resource)) {
            windowBegin = w->guestBase;
            windowEnd = w->guestBase + w->bytes;
        }
        views.push_back({u.begin, u.end, ClassifyGuestUse(false, false, u.begin, u.end, u.write, windowBegin, windowEnd)});
    }
    const auto plan = PlanUseWriteBacks(resident, views, broadReadsFlush);
    counters.broadReadsSkipped += plan.broadReadsSkipped;
    for (const auto& [h, cause] : plan.handles) retire(h, cause);
}

std::uint64_t MetalTextures::ResolveCpuAccess(std::uint64_t begin, std::uint64_t end, RtFlush cause) {
    if (mode == RtMode::Eager || begin >= end) return 0;
    std::uint64_t wait = 0;
    for (const auto h : resident.Guarded(begin, end)) {
        const auto* t = resident.Find(h);
        if (t->state == ResidentTargets::State::Releasing) {
            // Write-back (or discard) already recorded: wait for it; the CPU touches the bytes after the release.
            resident.NoteClean(h, t->releaseSerial, CpuCause(cause));
            wait = std::max(wait, t->releaseSerial);
            continue;
        }
        retire(h, cause);
        wait = std::max(wait, rt.OpenSerial());
    }
    return wait;
}

std::optional<std::pair<std::uint64_t, std::vector<std::uint64_t>>> MetalTextures::SubmittedRelease(std::uint64_t begin, std::uint64_t end) const {
    if (mode == RtMode::Eager) return std::nullopt;
    std::uint64_t serial = 0;
    std::vector<std::uint64_t> owners;
    for (const auto h : resident.Guarded(begin, end)) {
        const auto* t = resident.Find(h);
        if (t->state != ResidentTargets::State::Releasing || t->releaseSerial >= rt.OpenSerial()) return std::nullopt;
        serial = std::max(serial, t->releaseSerial);
        owners.push_back(h);
    }
    if (owners.empty()) return std::nullopt;
    return std::make_pair(serial, std::move(owners));
}

void MetalTextures::PrepareGpuStore(std::uint64_t begin, std::uint64_t end, bool coversRange) {
    if (mode == RtMode::Eager || begin >= end || resident.Size() == 0) return;
    auto plan = PlanGpuStore(resident, begin, end);
    if (!coversRange) {
        plan.writeBack.insert(plan.writeBack.end(), plan.discard.begin(), plan.discard.end());
        plan.discard.clear();
    }
    static const bool noDiscard = std::getenv("APS5_RT_RESIDENT_NO_DISCARD") != nullptr;
    for (const auto h : plan.discard) {
        if (noDiscard) {
            retire(h, RtFlush::GpuWrite);
        } else if (mode == RtMode::Resident) {
            discardTarget(h, RtDiscard::Overwrite);
        } else {
            ++counters.discarded[static_cast<std::size_t>(RtDiscard::Overwrite)];
            resident.NoteClean(h, rt.OpenSerial());
        }
    }
    for (const auto h : plan.writeBack) retire(h, RtFlush::GpuWrite);
}

void MetalTextures::PrepareGpuRead(std::uint64_t begin, std::uint64_t end, RtFlush cause) {
    if (mode == RtMode::Eager || begin >= end || resident.Size() == 0) return;
    for (const auto h : resident.Parked(begin, end)) retire(h, cause);
}

bool MetalTextures::Guarded(std::uint64_t begin, std::uint64_t end) const {
    if (mode == RtMode::Eager || begin >= end) return false;
    if (guardsOn) return ReadGuard::Get().AnyGuarded(static_cast<std::uintptr_t>(begin), static_cast<std::uintptr_t>(end));
    return !resident.Guarded(begin, end).empty();
}

void MetalTextures::Completed(std::uint64_t completed) {
    if (mode == RtMode::Eager) return;
    auto& guard = ReadGuard::Get();
    for (const auto h : guard.TakeLifted()) resident.NoteGuarded(h, false);
    // Guards a fallback or a mapping mutation broke: the pending results are never retiled.
    for (const auto h : guard.TakeBroken()) {
        if (!resident.Tracked(h)) continue;
        resident.NoteGuarded(h, false);
        const auto* e = cache.Entry(h);
        if (mode == RtMode::Resident && e != nullptr && e->authoritative && resident.Find(h)->state != ResidentTargets::State::Dirty) discardTarget(h, RtDiscard::GuardBroken);
        else if (mode == RtMode::Verify) Violation("guard-broken", resident.Find(h)->begin, resident.Find(h)->end);
    }
    for (const auto& r : resident.Release(completed)) {
        ++counters.releases;
        if (r.guarded) guard.Release(r.handle);
        // The CPU may now change the bytes without a fault: clean copies over them re-detile at their next use
        // (host-only planes keep today's behaviour: they have no upload path for every format).
        if (r.cpuTouched) cache.InvalidateRange(r.begin, r.end, true);
    }
}

void MetalTextures::ReleaseAllGuards() {
    for (const auto h : resident.Handles()) {
        if (const auto* t = resident.Find(h); t != nullptr && t->guarded) ReadGuard::Get().Release(h);
        resident.Untrack(h);
    }
}

void MetalTextures::Violation(const char* what, std::uint64_t begin, std::uint64_t end) {
    ++counters.violations;
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1) < 64)
        std::fprintf(stderr, "[rt-resident] VERIFY %s [0x%llx, 0x%llx) batch %llu\n", what, static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), static_cast<unsigned long long>(rt.OpenSerial()));
}

std::string MetalTextures::CounterLine() const {
    auto c = counters;
    const auto& g = ReadGuard::Get();
    auto& stats = const_cast<ReadGuard&>(g).Counters();
    c.faults = stats.faults.load();
    c.faultReads = stats.reads.load();
    c.faultWrites = stats.writes.load();
    c.faultsResolved = stats.resolved.load();
    c.faultFallbacks = stats.peeks.load() + stats.breaks.load();
    auto line = FormatRtCounters(mode, c, resident.Count(ResidentTargets::State::Parked), resident.Bytes(ResidentTargets::State::Parked), g.Owners(), g.Pages());
    // GX-HOSTWRITE-PIN: guards refused over pages a host call was writing (the target was written back instead).
    line += " | host-write pins " + std::to_string(g.Pins()) + ", guards refused " + std::to_string(stats.pinRefusals.load());
    return line;
}

}
