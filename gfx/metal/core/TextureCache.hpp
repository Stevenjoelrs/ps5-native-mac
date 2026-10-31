// Host texture cache over guest surfaces (METAL_DESIGN §3.3/§3.4/§5.5): detiled sampled textures are
// an evictable cache (the guest copy is authoritative); render-target textures written by the GPU are
// authoritative until written back and are never dropped without a write-back.
// SPDX-License-Identifier: GPL-2.0-only
//
// API-neutral: an entry carries an opaque handle (the Metal layer's texture id). Validation follows
// AnyPS5's write tracker protocol (GuestMemory.hpp): the caller collects the surface's range
// (CollectWrites), then the entry is current while UnchangedSince(range, the generation of its upload)
// holds. A generation is a point on the tracker's global clock, not a version of one range: every
// collect and every MarkWritten anywhere advances it (review G-2).
#ifndef ANYPS5_GFX_METAL_CORE_TEXTURECACHE_HPP
#define ANYPS5_GFX_METAL_CORE_TEXTURECACHE_HPP

#include <unordered_set>
#include <map>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <optional>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Metal {

struct TextureKey {
    std::uint64_t address = 0;
    std::uint32_t vkFormat = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 1;
    std::uint32_t layers = 1;
    std::uint32_t mips = 1;
    std::uint32_t tileMode = 0;
    std::uint32_t pipeBankXor = 0;
    std::uint32_t dimension = 0;
    std::uint32_t samples = 1;
    // What the host texture holds (GX-TEX-DCC): 0 = the guest texels (detiled); otherwise the DCC fast-clear
    // it reads as (GuestImagePlan::uploadFill; TextureContentsOfClear), so a cleared and a stored view of one
    // surface never share a texture.
    std::uint64_t contents = 0;
    bool operator==(const TextureKey&) const = default;
};
struct TextureKeyHash {
    std::size_t operator()(const TextureKey& k) const;
};

struct TextureEntry {
    TextureKey key;
    std::uint64_t handle = 0;
    std::uint64_t bytes = 0;            // host allocation size (heap placement size)
    std::uint64_t guestBegin = 0;       // guest bytes the surface covers
    std::uint64_t guestEnd = 0;
    std::uint64_t validGeneration = 0;  // guest write generation the host contents reflect
    bool authoritative = false;         // GPU wrote it after the last upload/write-back
    bool stale = false;                 // guest bytes changed since the upload (re-detile before use)
    // GX-RT-HOST: a depth/stencil plane (core/HostTargets). Once rendered the host texture is the only copy
    // (no write-back path yet, as AnyPS5 keeps depth surfaces host-resident): never in PendingWriteBacks,
    // never planned for eviction while authoritative.
    bool hostOnly = false;
    // menu2: set once the texture was ever bound as a rendered target (MarkAuthoritative). PlanEvictionSplit keeps
    // such textures in their own byte pool so the render targets of a frame do not count against the sampled-texture
    // budget (PlanBudget is called with renderTargetBytes = 0, so the cache budget never covered them).
    bool everTarget = false;
    std::uint64_t lastUseFrame = 0;
    std::uint64_t busyUntilSerial = 0;  // last batch serial that references the texture
};

struct TextureLookup {
    TextureEntry* entry = nullptr;      // null: miss, create a texture and Insert
    bool needsUpload = false;           // hit whose host contents are older than the guest bytes
};

struct EvictionPlan {
    std::vector<std::uint64_t> drop;        // release these handles now (clean, idle)
    std::vector<std::uint64_t> writeBack;   // authoritative and idle: retile into guest memory, then MarkWrittenBack, then they become droppable
    std::uint64_t bytesAfter = 0;           // resident bytes once `drop` is applied
};

class TextureCache {
public:
    explicit TextureCache(std::uint64_t budgetBytes) : budget(budgetBytes) {}

    // GuestMemory::UnchangedSince over the entry's guest range: true while no store stamped the range's
    // blocks after `generation`.
    using UnchangedSince = std::function<bool(std::uint64_t generation)>;
    // `collected`: GuestMemory::CollectWrites over the key's surface, made just before (0: the range is not
    // write-watched, so a hit always re-uploads). A hit is current when it is not stale and
    // unchangedSince(its upload generation) holds.
    TextureLookup Find(const TextureKey& key, std::uint64_t collected, const UnchangedSince& unchangedSince);
    // A newly created and uploaded texture. Throws if the key is already present.
    TextureEntry& Insert(const TextureKey& key, std::uint64_t handle, std::uint64_t bytes, std::uint64_t guestBegin, std::uint64_t guestEnd, std::uint64_t generation, bool authoritative = false);
    void MarkUploaded(std::uint64_t handle, std::uint64_t generation);
    void Touch(std::uint64_t handle, std::uint64_t frame, std::uint64_t serial);
    // GPU rendering/storage writes into the texture: host contents now newer than the guest bytes.
    void MarkAuthoritative(std::uint64_t handle);
    // The retile into guest memory completed; `generation` is the stamp of that guest write.
    void MarkWrittenBack(std::uint64_t handle, std::uint64_t generation);
    // GX-RT-RESIDENT: the pending GPU results of an authoritative colour target are dropped instead of written back
    // (a recorded store covers every byte, or the mapping under it changed). The entry becomes a stale clean copy, so
    // its next use re-detiles from guest memory; nothing is ever retiled from it.
    // `markStale` false keeps the host copy usable as today's host-only depth planes are (no upload path).
    void Discard(std::uint64_t handle, bool markStale = true);
    // CPU (or DMA) wrote [begin, end) of guest memory. Clean overlapping entries become stale.
    // Returns the authoritative entries overlapping the write: the caller must have written them back
    // first (AnyPS5's flush hook does this before the CPU store); hitting one here is a sync bug the
    // caller reports, never something to drop.
    std::vector<std::uint64_t> InvalidateRange(std::uint64_t begin, std::uint64_t end, bool keepHostOnly = false);
    // Entries overlapping [begin, end), e.g. textures that alias a range a draw renders into.
    std::vector<std::uint64_t> Overlapping(std::uint64_t begin, std::uint64_t end) const;

    // Bring resident bytes to at most `targetBytes` (or the budget when targetBytes is larger), LRU
    // first, skipping entries a batch newer than `completedSerial` still references.
    EvictionPlan PlanEviction(std::uint64_t targetBytes, std::uint64_t completedSerial) const;
    // Same as PlanEviction, but textures that were ever render targets are accounted in their own pool limited to
    // min(targetBytes, targetPoolBytes); every other texture is limited to min(targetBytes, budget).
    // `countWriteBacks` (GX-RT-RESIDENT): an idle authoritative entry planned for write-back counts as freed (it is
    // dropped by a later plan once clean), so only as many targets are written back as the pool is over budget.
    EvictionPlan PlanEvictionSplit(std::uint64_t targetBytes, std::uint64_t targetPoolBytes, std::uint64_t completedSerial, bool countWriteBacks = false) const;
    // Remove an entry (after its texture was released). Throws for an authoritative entry.
    void Remove(std::uint64_t handle);

    // --- Render targets (GX-RT-HOST, core/HostTargets) ---
    void MarkHostOnly(std::uint64_t handle);
    // Authoritative entries overlapping [begin, end) other than the one under `except` (null: none). Their
    // GPU results are not in guest memory yet: they are written back before anything else over those bytes
    // is uploaded or rendered (a texture of the same key needs nothing: it is the same host texture).
    std::vector<std::uint64_t> AuthoritativeOverlapping(std::uint64_t begin, std::uint64_t end, const TextureKey* except) const;
    // Authoritative entries with a write-back path (not hostOnly): written back at the end of every batch, so
    // guest memory is authoritative whenever a batch has completed (AnyPS5's CPU visibility model).
    std::vector<std::uint64_t> PendingWriteBacks() const;
    // The write-back of `handle` was recorded and its guest range stamped at `generation` (MarkWritten): the
    // entry is clean and current at that generation, every other entry over the range is stale. Returns the
    // other authoritative entries over the range (a sync bug the caller reports: PlanTargetBind writes them
    // back before a second texture renders or uploads over the same bytes).
    std::vector<std::uint64_t> NoteWriteBack(std::uint64_t handle, std::uint64_t generation);

    void SetBudget(std::uint64_t bytes) { budget = bytes; }
    std::uint64_t Budget() const { return budget; }
    std::uint64_t ResidentBytes() const { return resident; }
    std::size_t Size() const { return byHandle.size(); }
    const TextureEntry* Entry(std::uint64_t handle) const;
    // GX-PREPARE-MEMO: advances on every change a Prepare of an unchanged guest image could observe (an entry inserted,
    // removed, uploaded, made authoritative, written back, discarded, made stale or host-only). Touch and Find (LRU
    // order) do not move it. A bind replay reuses its last Prepare outcome only while this value is unchanged.
    std::uint64_t Mutations() const { return mutations; }

private:
    std::uint64_t mutations = 1;
    using Lru = std::list<TextureEntry>;
    Lru lru;  // front = most recently used
    std::unordered_map<TextureKey, Lru::iterator, TextureKeyHash> byKey;
    std::unordered_map<std::uint64_t, Lru::iterator> byHandle;
    // perf (GX-TEXCACHE-INDEX): range queries used to walk the whole LRU list per call (15-20% of the command
    // processor at 720p). Entries indexed by guest begin; `maxSpan` bounds how far below `begin` an
    // overlapping entry can start. The authoritative handles are kept apart (a few dozen render targets).
    std::multimap<std::uint64_t, Lru::iterator> byBegin;
    std::uint64_t maxSpan = 0;
    std::unordered_set<std::uint64_t> authoritativeHandles;
    template <typename F> void forEachOverlap(std::uint64_t begin, std::uint64_t end, F&& f) const;
    std::uint64_t budget;
    std::uint64_t resident = 0;
    // perf (GX-TEXCACHE-POOL-SUM): PlanEvictionSplit re-summed the two byte pools by walking the whole LRU list on every
    // call (once per completed batch: ~480 a second in gameplay, 202 of 7633 command-processor samples). Kept
    // incrementally instead: sampledBytes + targetPoolResident == resident; an entry moves to targetPoolResident when
    // MarkAuthoritative first sets everTarget.
    std::uint64_t sampledBytes = 0, targetPoolResident = 0;
    Lru::iterator at(std::uint64_t handle);
};

}

#endif
