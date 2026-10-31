// GX-BIND-CACHE (perf prototype): the API-neutral half of the per-stage binding-signature cache
// (internal design notes (not included)).
// SPDX-License-Identifier: GPL-2.0-only
//
// BindShaderResources (device/MetalDevice.cpp) turns one shader stage's guest descriptors into Metal argument
// buffers. Most of that work is a pure function of the descriptor words the stage consumes: T# decode,
// PlanGuestImage, the S# -> MTLSamplerState lookup, the MSL texture class and the placeholder fill. A UE frame
// re-binds the same textures and samplers many times; only the V# (uniform-ring) addresses and the copied
// constant data change from draw to draw. So the stage's "binding signature" is the shader variant plus every
// T#/S# word and flag the binding plan reads, with the V# addresses and the constant data left out. On a
// signature hit the device reuses the previous argument-buffer image and the cached image plans wholesale, and
// redoes only the volatile parts (texture-cache Prepare, V# translation, constant-data staging, BDA table,
// fault buffer, buffer sizes).
// This file holds the parts testable without a Metal device: the key builder, the bounded cache, the
// verify-mode comparison and the 10-second stats line.
#ifndef ANYPS5_GFX_METAL_CORE_BINDCACHE_HPP
#define ANYPS5_GFX_METAL_CORE_BINDCACHE_HPP

#include "Recompiler.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Metal::BindCache {

// APS5_NO_BIND_CACHE=1: off (the kill switch). APS5_VERIFY_BIND_CACHE=1: every hit also runs the full path,
// compares the two results and uses the full one. Default: on.
enum class Mode : std::uint8_t { Off, On, Verify };
Mode ParseMode(const char* noCache, const char* verify);
Mode ModeFromEnvironment();  // read once
// APS5_BIND_CACHE_MAX=<n>: entries per device before the cache is cleared (default 8192, at least 16).
std::size_t ParseMaxEntries(const char* value);

// The signature as words: everything appended is compared exactly on lookup (no false hit from a hash
// collision). Reused between lookups, so a lookup allocates nothing once warm.
class KeyBuilder {
public:
    void Reset() { words.clear(); }
    void Add(std::uint32_t w) { words.push_back(w); }
    void Add64(std::uint64_t v) {
        words.push_back(static_cast<std::uint32_t>(v));
        words.push_back(static_cast<std::uint32_t>(v >> 32));
    }
    void AddWords(std::span<const std::uint32_t> w) {
        Add(static_cast<std::uint32_t>(w.size()));
        words.insert(words.end(), w.begin(), w.end());
    }
    // A bool vector as its length and packed bits.
    void AddFlags(const std::vector<bool>& flags);
    void AddWords32(const std::vector<std::uint32_t>& w) { AddWords(std::span<const std::uint32_t>(w.data(), w.size())); }
    std::span<const std::uint32_t> Words() const { return words; }
    std::uint64_t Hash() const;

private:
    std::vector<std::uint32_t> words;
};
std::uint64_t HashWords(std::span<const std::uint32_t> words);

// The binding signature of one stage bind: `variant` (the identity of the variant's reflection: argument-buffer
// layouts and MSL types) and, per binding, its slot (role, kind, set, binding, count, image shape) and every T#/S#
// word and flag the image plans and sampler elements read. Left out, because every bind re-translates or re-stages
// them: V# words, shader data / flattened SRT contents, GDS, BDA table, fault buffer, push data.
void BuildSignature(KeyBuilder& key, std::uint64_t variant, std::span<const ShaderRecompiler::DescriptorBinding> bindings);

// A bounded map from signature to value. One slot per hash; a hash collision with a different key is a miss
// whose insert replaces the slot. When `maxEntries` is reached the whole cache is cleared (counted): the
// working set of a UE scene is a few hundred signatures per stage, so clearing is rare and keeps no LRU cost.
template <class V>
class SignatureCache {
public:
    explicit SignatureCache(std::size_t maxEntries) : maxEntries(maxEntries < 16 ? 16 : maxEntries) {}
    V* Find(std::uint64_t hash, std::span<const std::uint32_t> key) {
        const auto found = slots.find(hash);
        if (found == slots.end()) return nullptr;
        if (!SameKey(found->second.key, key)) {
            ++collisions;
            return nullptr;
        }
        return &found->second.value;
    }
    V& Insert(std::uint64_t hash, std::span<const std::uint32_t> key, V value) {
        if (slots.size() >= maxEntries && slots.find(hash) == slots.end()) {
            slots.clear();
            ++clears;
        }
        auto& slot = slots[hash];
        slot.key.assign(key.begin(), key.end());
        slot.value = std::move(value);
        return slot.value;
    }
    void Clear() { slots.clear(); }
    std::size_t Size() const { return slots.size(); }
    std::uint64_t Clears() const { return clears; }
    std::uint64_t Collisions() const { return collisions; }

private:
    static bool SameKey(const std::vector<std::uint32_t>& a, std::span<const std::uint32_t> b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
    }
    struct Slot {
        std::vector<std::uint32_t> key;
        V value;
    };
    std::size_t maxEntries;
    std::unordered_map<std::uint64_t, Slot> slots;
    std::uint64_t clears = 0, collisions = 0;
};

// Verify mode: the first 8-byte argument-buffer element that differs between the cached-path image `a` and the
// full-path image `b`, skipping the elements `masked` lists (element indices that point at per-draw staging:
// constant data, BDA table, fault buffer, buffer-size table). nullopt: equal. Different sizes differ at the
// first element past the shorter one.
std::optional<std::size_t> FirstArgumentDifference(std::span<const std::byte> a, std::span<const std::byte> b, std::span<const std::uint32_t> masked);

// Counters of one reporting window (and the running total).
struct Stats {
    std::uint64_t lookups = 0;        // stage binds the cache could serve
    std::uint64_t bypass = 0;         // stage binds it does not serve (diagnostics on, device-memory LDS, ...)
    std::uint64_t hits = 0;
    std::uint64_t missNew = 0;        // signature not cached
    std::uint64_t missDcc = 0;        // cached, but an image's DCC key state changed (plan invalid): full path
    std::uint64_t inserts = 0;
    std::uint64_t hitImages = 0;      // images re-prepared on hits
    std::uint64_t hitImagesStable = 0;  // ... that Prepare returned with the same handle and view as last time
    std::uint64_t hitsAllStable = 0;  // hits whose every image was stable (an epoch-validated cache could skip Prepare)
    std::uint64_t prepareMemoHits = 0;  // GX-PREPARE-MEMO: images of hits whose Prepare was skipped (quiet outcome reused)
    std::uint64_t hitBuffers = 0;     // V# elements translated on hits
    std::uint64_t hitBuffersMemo = 0; // ... served by the same-batch translation memo (same words, same mapping)
    std::uint64_t verifyOk = 0, verifyBad = 0;
    std::uint64_t hitNs = 0, hitTimed = 0;    // sampled timings (1 in TimingSample binds of each kind)
    std::uint64_t missNs = 0, missTimed = 0;
    void Add(const Stats& o);
};
inline constexpr std::uint64_t TimingSample = 8;

// "[bind-cache] ..." for one window plus the totals. `entries`, `clears`, `collisions` are cache gauges.
std::string FormatStats(const Stats& window, const Stats& total, std::size_t entries, std::uint64_t clears, std::uint64_t collisions, double windowSeconds);

// Every `periodMs` (10 s) of steady-clock time: true once, then the window restarts.
class Reporter {
public:
    explicit Reporter(std::uint64_t periodMs = 10000) : periodMs(periodMs) {}
    bool Due(std::uint64_t nowMs) {
        if (startMs == 0) {
            startMs = nowMs;
            return false;
        }
        if (nowMs - startMs < periodMs) return false;
        lastWindowMs = nowMs - startMs;
        startMs = nowMs;
        return true;
    }
    std::uint64_t LastWindowMs() const { return lastWindowMs; }

private:
    std::uint64_t periodMs;
    std::uint64_t startMs = 0;
    std::uint64_t lastWindowMs = 0;
};

}  // namespace AgcDriver::Metal::BindCache

#endif
