// Host texture cache over guest images (METAL_DESIGN §3.3/§3.4/§5.5; AnyPS5 Graphics TextureCache +
// Texture + StorageTexture). Executes core/GuestImage plans: creates private textures (in the residency
// set, since shaders reach them through argument buffers), records the GPU detile upload when the guest
// bytes changed since the last one, makes the swizzled/sub-range views, records the write-back of storage
// images right after the command that wrote them, and evicts LRU idle entries beyond the texture-cache
// bucket of the 16 GB plan. Render targets (GX-RT-HOST, core/HostTargets) live in the same cache under the
// same keys: ProvisionTargets creates/reuses the host textures of a draw's attachments, FlushTargets writes
// rendered colour targets back at the end of every batch. Guest memory stays authoritative: an entry is a
// clean copy once its batch completed (rendered depth planes excepted: hostOnly, never evicted), so eviction
// never loses data.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_DEVICE_METALTEXTURES_HPP
#define ANYPS5_GFX_METAL_DEVICE_METALTEXTURES_HPP

#include <atomic>
#include "GuestImage.hpp"
#include "HostTargets.hpp"
#include "MetalRuntime.hpp"
#include "ResidentTargets.hpp"
#include "TextureCache.hpp"
#include "UntrackedHash.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Metal {

class MetalTextures {
public:
    // Presented frames (PresentDisplayBuffer): untracked small images are re-hashed at most once per frame.
    static inline std::atomic<std::uint64_t> flipEpoch{0};
    // The device's guest write tracker (AnyPS5 GuestMemory) and its bookkeeping of GPU stores.
    struct GuestTracker {
        std::function<std::uint64_t(std::uint64_t address, std::uint64_t bytes)> collect;                    // GuestMemory::CollectWrites
        std::function<bool(std::uint64_t address, std::uint64_t bytes, std::uint64_t generation)> unchangedSince;  // GuestMemory::UnchangedSince
        // A GPU store over [begin, end) recorded in the open batch: access/label notes + GuestMemory::MarkWritten;
        // returns the store's stamp.
        std::function<std::uint64_t(std::uint64_t begin, std::uint64_t end)> noteWrite;
    };
    // Registers FlushTargets as the runtime's before-submit hook (removed by the destructor).
    MetalTextures(MetalRuntime& runtime, std::uint64_t budgetBytes, GuestTracker tracker);
    ~MetalTextures();
    MetalTextures(const MetalTextures&) = delete;
    MetalTextures& operator=(const MetalTextures&) = delete;

    // Start of a dispatch/draw: an image bound twice by one command is uploaded once.
    void BeginCommand() { uploadedThisCommand.clear(); }

    struct Prepared {
        MTL::Texture* view = nullptr;   // the binding's view (or the texture itself)
        std::uint64_t handle = 0;       // cache handle, ResourceUse id of the texture
        bool uploaded = false;          // re-detiled from guest memory by this Prepare (pass-dump notes)
        bool authoritative = false;     // a rendered target whose host copy is newer than guest memory
        // GX-PREPARE-MEMO: this Prepare found a current cache entry and recorded nothing (no alias write-back, no
        // upload, no re-creation) in eager mode without guards: a later Prepare of the same plan returns the same
        // outcome while Epoch(), the open batch, the flip epoch, the GPU mapping set and the guest range are unchanged.
        bool quiet = false;
    };
    // GX-PREPARE-MEMO: the state a quiet Prepare outcome depends on besides its guest range (TextureCache::Mutations).
    std::uint64_t Epoch() const { return cache.Mutations(); }
    // The memo's reuse of a quiet outcome: the image counts as bound by this command (BeginCommand) as Prepare does,
    // and its cache entry is touched for the open batch.
    void NoteReused(std::uint64_t handle) {
        uploadedThisCommand.insert(handle);
        cache.Touch(handle, rt.OpenSerial(), rt.OpenSerial());
    }
    // Prepare / untracked-hash cost counters (the [tex-prepare] line; read and reset by the device's bind-cache report).
    struct PrepareStats {
        std::uint64_t calls = 0, quiet = 0, ns = 0, hashes = 0, hashBytes = 0, hashNs = 0;
        std::uint64_t hashNsSampled = 0;  // rhix: the hash time inside the timed (1 in 8) calls, scaled as `ns` is
        std::uint64_t hashSkipped = 0, hashChanges = 0, hashDynamic = 0;  // GX-HASH-BACKOFF: not due yet; bytes changed; hashes of dynamic images
        std::uint64_t hashIdle = 0, hashFullLarge = 0, hashFullLargeBytes = 0, hashFailures = 0;  // GX-HASH-FULL4M / GX-HASH-FAIL-CHANGED
    };
    // GX-HASH-BACKOFF: the longest interval between two hashes of an unchanged untracked image (APS5_UNTRACKED_HASH_BACKOFF).
    static std::uint32_t HashMaxInterval();
    PrepareStats TakePrepareStats() {
        const auto out = prepareStats;
        prepareStats = {};
        return out;
    }
    // `generation`: GuestMemory::CollectWrites over [plan.guestBase, +plan.guestBytes), made just before;
    // 0 means the range is not write-watched, so the host copy is re-detiled on every command that binds
    // it (AnyPS5 then compares bytes; re-detiling is the exact equivalent on a zero-copy backend).
    // `unchangedSince`: GuestMemory::UnchangedSince over the same range; a cached copy is reused while it
    // holds for the generation of its upload (AnyPS5's protocol; `generation` is the tracker's global
    // clock, review G-2). Upload work is recorded into the open batch before the caller opens its own encoder.
    Prepared Prepare(const GuestImagePlan& plan, std::uint64_t generation, const TextureCache::UnchangedSince& unchangedSince);
    // After the command that stored to a storage image: blit the level out and retile it into guest
    // memory (recorded in the open batch). Returns the guest range written (for MarkWritten / labels).
    std::pair<std::uint64_t, std::uint64_t> WriteBack(const GuestImagePlan& plan, std::uint64_t handle);
    // Guest bytes [begin, end) were (or will be, in record order) written by the CPU or the GPU: clean
    // copies over them must re-detile at their next use. `keep` (a handle, or 0) is the texture whose own
    // write-back produced the bytes, which stays valid at `generation`.
    void NoteGuestWrite(std::uint64_t begin, std::uint64_t end, std::uint64_t keep = 0, std::uint64_t generation = 0);
    // Reconcile authoritative render targets before a later GPU/CPU store writes the same guest range.
    void PrepareGuestWrite(std::uint64_t begin, std::uint64_t end);
    // Reconcile only authoritative render targets overlapping a CPU-visible read.
    bool PrepareGuestRead(std::uint64_t begin, std::uint64_t end);
    std::optional<DccKeyState> CachedDccKeys(std::uint64_t address, std::uint64_t bytes, std::uint64_t generation) const;
    void NoteDccKeys(std::uint64_t address, std::uint64_t bytes, std::uint64_t generation, DccKeyState state);
    // Render targets (GX-RT-HOST). `surfaces`: [0..7] colour by export slot (PlanColorTargetSurface over AnyPS5
    // SurfaceForTarget / ArraySurfaceForTarget), [8] depth, [9] stencil (PlanDepthTargetSurface; [9] unused when
    // packed), one for every attachment of `plan`. Writes back authoritative textures of other keys over the
    // same bytes, creates or reuses each surface's host texture (MTLTextureUsageRenderTarget), records the
    // detile upload unless the pass clears the whole surface, and marks it authoritative. Returns the arrays
    // MetalRuntime::BindRenderTargets takes ([9] = [8] when packed). Recorded into the open batch, before the
    // caller binds the render encoder.
    struct ProvisionedTargets {
        std::array<std::uint64_t, 10> handles{};
        std::array<MTL::Texture*, 10> textures{};
    };
    // `modifies` (perf, GX-TARGET-DIRTY): per slot, whether the draw can store to that attachment; null = all do.
    ProvisionedTargets ProvisionTargets(const RenderTargetPlan& plan, const std::array<std::optional<HostTargetSurface>, 10>& surfaces, const std::array<bool, 10>* modifies = nullptr);
    // Before-submit hook: every authoritative colour target is written back (blit -> linear -> retile into its
    // guest window) and its range stamped, so guest memory is authoritative once the batch completed; the
    // texture stays current at that stamp (TextureCache::NoteWriteBack) and later binds or samples reuse it.
    void FlushTargets();
    // Deferred presentation path: make only targets overlapping the scanout range guest-visible.
    void FlushTargetsForGuestRange(std::uint64_t begin, std::uint64_t end);
    // Evict LRU entries no unfinished batch references until resident bytes fit `targetBytes` (the
    // budget when larger). Called after batches retire and on memory pressure (EvaluateBudget).
    void Trim(std::uint64_t targetBytes = UINT64_MAX);
    // --- GX-RT-RESIDENT (core/ResidentTargets.hpp) ---
    RtMode Mode() const { return mode; }
    // After construction, by the device: whether parked targets can be guarded (exception server running and the
    // runtime's host-write hook installed). Resident mode without guards falls back to eager (logged once); verify
    // mode keeps its shadow bookkeeping without guards.
    void ConfigureGuards(bool usable);
    bool GuardsOn() const { return guardsOn; }
    // A CPU access to [begin, end) (driver read/store, fault, host syscall): records the write-back of every guarded
    // target over it (or its discard when it can no longer be written back) and returns the serial whose completion
    // releases their guards (0: nothing guarded there). The caller submits, waits and calls Completed.
    std::uint64_t ResolveCpuAccess(std::uint64_t begin, std::uint64_t end, RtFlush cause);
    // A GPU store about to be recorded over [begin, end) through another path (fill, copy destination, label):
    // parked targets it covers whole are discarded (`coversRange`: the store writes every byte of [begin, end)),
    // others overlapping it are written back first.
    void PrepareGpuStore(std::uint64_t begin, std::uint64_t end, bool coversRange);
    // A GPU read about to be recorded over [begin, end) outside an encoder hook (CPU-path copy decision).
    void PrepareGpuRead(std::uint64_t begin, std::uint64_t end, RtFlush cause = RtFlush::GpuRead);
    bool Guarded(std::uint64_t begin, std::uint64_t end) const;
    // For a fault of the device-lock holder (suspended, so this state is frozen and safe to read from the exception
    // thread): when every guard over [begin, end) only waits for a write-back already SUBMITTED, the newest such serial
    // and the owners; the exception thread then waits for it (MetalRuntime::WaitSignaled, no lock) and lifts them.
    std::optional<std::pair<std::uint64_t, std::vector<std::uint64_t>>> SubmittedRelease(std::uint64_t begin, std::uint64_t end) const;
    // Batches up to `completed` finished: broken guards are discarded, guards whose write-back completed released.
    void Completed(std::uint64_t completed);
    // Device teardown / replacement, after the caller waited for every batch: every guard released.
    void ReleaseAllGuards();
    // Verify-mode invariant failure (counted; first lines printed).
    void Violation(const char* what, std::uint64_t begin, std::uint64_t end);
    RtCounters& Counters() { return counters; }
    std::string CounterLine() const;
    void SetBudget(std::uint64_t bytes) { cache.SetBudget(bytes); }
    std::uint64_t ResidentBytes() const { return cache.ResidentBytes(); }
    std::size_t Size() const { return cache.Size(); }

private:
    struct DccCacheKey {
        std::uint64_t address, bytes;
        bool operator==(const DccCacheKey&) const = default;
    };
    struct DccCacheKeyHash {
        std::size_t operator()(const DccCacheKey& key) const {
            return static_cast<std::size_t>((key.address * 0x9e3779b97f4a7c15ull) ^ key.bytes);
        }
    };
    struct DccCacheValue { std::uint64_t generation; DccKeyState state; };
    struct Host {
        Ref<MTL::Texture> texture;
        HostTextureDesc desc;
        std::uint64_t mapping = 0;  // GuestMemoryMap::MappingIdentity of the upload's source
        std::uint64_t sourceHash = 0;  // untracked (generation 0) small images: hash of the guest bytes of the last upload
        bool sourceHashed = false;
        std::uint64_t hashEpoch = ~0ull;  // flipEpoch of the last hash (rehash at most once per presented frame)
        UntrackedHashState hashState;     // GX-HASH-BACKOFF: when the next hash is due (core/UntrackedHash.hpp)
        std::uint64_t fullHash = 0;       // GX-HASH-FULL4M: every-byte hash of a 1-4 MiB uncompressed image at its last upload
        bool fullHashed = false;
        std::unordered_map<std::uint64_t, Ref<MTL::Texture>> views;  // HostViewDesc::Hash()
        std::shared_ptr<const HostTargetSurface> target;  // set once bound as a render target: its write-back plan
    };
    std::uint64_t fullBudgetEpoch = ~0ull, fullBudgetUsed = 0;  // GX-HASH-FULL4M: full-hash bytes read in this flip
    std::uint64_t create(const TextureKey& key, std::uint64_t guestBase, std::uint64_t guestBytes, const HostTextureDesc& desc, std::uint64_t generation);
    std::uint64_t bindTarget(const HostTargetSurface& surface, bool clearsWholeSurface, bool modifies = true);
    // `cause`: why (the [rt-resident] counters). Resident mode: a target whose guard broke or whose mapping changed is
    // discarded instead (never retiled over memory that is no longer its own).
    void writeBackTarget(std::uint64_t handle, RtFlush cause = RtFlush::Alias);
    void discardTarget(std::uint64_t handle, RtDiscard cause);
    // Resident: write back (or discard) a parked target for `cause`; verify: count what resident would have done.
    void retire(std::uint64_t handle, RtFlush cause);
    void parkTargets();
    void beforeGuestUses(const std::vector<ResourceUse>& uses);
    // GX-BATCH-WHY diagnostic (APS5_TRACE_RT_HAZARDS=1, eager mode only): counts encoder uses that name bytes of a colour
    // target rendered in the open batch and not yet written back (what a larger APS5_BATCH_CAP makes more likely).
    void traceEagerHazards(const std::vector<ResourceUse>& uses);
    bool mappingChanged(std::uint64_t handle);
    RtMode mode = RtMode::Eager;
    bool guardsOn = false;
    bool inWriteBack = false;
    bool inEagerFlush = false;  // verify: FlushTargets' eager write-backs leave the shadow parked
    // GX-PLANE-STORE-DISCARD (eager without guards): a host-only depth/stencil plane last rendered by an older batch is
    // discarded, not retiled, when a GPU store over its range is about to be recorded (see PrepareGuestWrite).
    bool planeStoreDiscard = false;
    std::unordered_map<std::uint64_t, std::uint64_t> planeRendered;  // plane handle -> last batch that rendered it
    // GX-RT-REMARK: a target bound by a pass that can store to it is marked authoritative when it is PROVISIONED
    // (bindTarget). A write-back of it recorded later in the same batch (eager: the GX-LABEL-WB-ORDER flush of a label
    // flushed by the draw's own encoder acquisitions; any mode: an alias / scanout / CPU-access write-back) clears that
    // mark and parks nothing, so the draws that render into it afterwards in the batch (the draw that provisioned it,
    // and every RHI-native draw of the pass, which reuse the handles provisioned once per batch) were never written
    // back at its end. Such write-backs are listed here and the target is re-marked when a draw of the same batch binds
    // it again (MetalRuntime::SetAfterRenderTargets). APS5_NO_RT_REMARK=1: off.
    struct Rendered {
        std::uint64_t serial = 0, begin = 0, end = 0;  // batch of the last storing bind, the range NoteRendered got
    };
    std::unordered_map<std::uint64_t, Rendered> targetRendered;
    struct Remark {
        std::uint64_t handle = 0, serial = 0;
    };
    std::vector<Remark> remarks;
    void noteWrittenBack(std::uint64_t handle);
    void afterRenderTargets(const std::array<std::uint64_t, 10>& handles);
    ResidentTargets resident;
    RtCounters counters;
    std::vector<GuestUseView> useViews;
    void drop(std::uint64_t handle, bool busy);
    void upload(const GuestImagePlan& plan, std::uint64_t handle);
    MTL::Texture* view(Host& host, const HostViewDesc& v);
    std::uint64_t transientId() { return TransientIdBase | ++transients; }

    // ResourceUse ids of Transient() buffers (host = true uses, compared by id): disjoint from the
    // other host buffer ids (the LDS scratch).
    static constexpr std::uint64_t TransientIdBase = 1ull << 62;
    MetalRuntime& rt;
    GuestTracker tracker;
    TextureCache cache;
    std::unordered_map<std::uint64_t, Host> hosts;
    std::unordered_set<std::uint64_t> uploadedThisCommand;
    std::uint64_t nextHandle = 1;
    std::uint64_t transients = 0;
    std::unordered_map<DccCacheKey, DccCacheValue, DccCacheKeyHash> dccCache;
    PrepareStats prepareStats;
};

}

#endif
