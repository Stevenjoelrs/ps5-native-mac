// GX-BIND-CACHE: key builder, bounded cache, verify comparison and stats line (BindCache.hpp).
// SPDX-License-Identifier: GPL-2.0-only
#include "BindCache.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace AgcDriver::Metal::BindCache {

namespace {
bool Set(const char* v) { return v != nullptr && v[0] != '\0' && v[0] != '0'; }
}  // namespace

Mode ParseMode(const char* noCache, const char* verify) {
    if (Set(noCache)) return Mode::Off;
    if (Set(verify)) return Mode::Verify;
    return Mode::On;
}

Mode ModeFromEnvironment() {
    static const Mode mode = ParseMode(std::getenv("APS5_NO_BIND_CACHE"), std::getenv("APS5_VERIFY_BIND_CACHE"));
    return mode;
}

std::size_t ParseMaxEntries(const char* value) {
    constexpr std::size_t Default = 8192;
    if (value == nullptr || value[0] == '\0') return Default;
    char* end = nullptr;
    const auto n = std::strtoull(value, &end, 10);
    if (end == value || *end != '\0') return Default;
    return n < 16 ? 16 : static_cast<std::size_t>(n);
}

void KeyBuilder::AddFlags(const std::vector<bool>& flags) {
    Add(static_cast<std::uint32_t>(flags.size()));
    std::uint32_t packed = 0;
    for (std::size_t i = 0; i < flags.size(); ++i) {
        if (flags[i]) packed |= 1u << (i % 32);
        if (i % 32 == 31) {
            Add(packed);
            packed = 0;
        }
    }
    if (flags.size() % 32 != 0) Add(packed);
}

std::uint64_t HashWords(std::span<const std::uint32_t> words) {
    // 64-bit multiply-xorshift over word pairs: fast, and every word reaches every output bit.
    std::uint64_t h = 0x9e3779b97f4a7c15ull ^ (words.size() * 0xff51afd7ed558ccdull);
    std::size_t i = 0;
    for (; i + 1 < words.size(); i += 2) {
        std::uint64_t v = static_cast<std::uint64_t>(words[i]) | static_cast<std::uint64_t>(words[i + 1]) << 32;
        v *= 0xc4ceb9fe1a85ec53ull;
        v ^= v >> 29;
        h = (h ^ v) * 0x9fb21c651e98df25ull;
        h ^= h >> 32;
    }
    if (i < words.size()) {
        std::uint64_t v = words[i] * 0xc4ceb9fe1a85ec53ull;
        v ^= v >> 29;
        h = (h ^ v) * 0x9fb21c651e98df25ull;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

std::uint64_t KeyBuilder::Hash() const { return HashWords(words); }

void BuildSignature(KeyBuilder& k, std::uint64_t variant, std::span<const ShaderRecompiler::DescriptorBinding> bindings) {
    using Role = ShaderRecompiler::DescriptorRole;
    k.Reset();
    k.Add64(variant);
    k.Add(static_cast<std::uint32_t>(bindings.size()));
    for (const auto& b : bindings) {
        k.Add(static_cast<std::uint32_t>(b.role) | static_cast<std::uint32_t>(b.kind) << 8u | (b.imageShape ? (static_cast<std::uint32_t>(*b.imageShape) + 1u) << 16u : 0u));
        k.Add(b.descriptorSet);
        k.Add(b.binding);
        k.Add(b.count);
        if (b.role == Role::GuestImages) {
            k.AddWords32(b.guestDescriptor);
            k.AddFlags(b.imageWritten.Get());
            k.AddFlags(b.imageAtomic.Get());
            k.AddFlags(b.imageAtomic64.Get());
            k.AddFlags(b.imageDepthCompare.Get());
            k.AddFlags(b.imageUnnormalized.Get());
            k.AddFlags(b.imageUnnormalizedBaseLevel.Get());
            k.AddWords32(b.imageSamplers.Get());
        } else if (b.role == Role::GuestSamplers) {
            k.AddWords32(b.guestDescriptor);
            k.AddFlags(b.samplerDepthCompare.Get());
            k.AddFlags(b.samplerUnnormalized.Get());
            k.AddFlags(b.samplerIntegerBorder.Get());
        }
    }
}

std::optional<std::size_t> FirstArgumentDifference(std::span<const std::byte> a, std::span<const std::byte> b, std::span<const std::uint32_t> masked) {
    const std::size_t elements = std::min(a.size(), b.size()) / 8;
    for (std::size_t i = 0; i < elements; ++i) {
        if (std::memcmp(a.data() + i * 8, b.data() + i * 8, 8) == 0) continue;
        if (std::find(masked.begin(), masked.end(), static_cast<std::uint32_t>(i)) != masked.end()) continue;
        return i;
    }
    if (a.size() / 8 != b.size() / 8) return elements;
    return std::nullopt;
}

void Stats::Add(const Stats& o) {
    lookups += o.lookups;
    bypass += o.bypass;
    hits += o.hits;
    missNew += o.missNew;
    missDcc += o.missDcc;
    inserts += o.inserts;
    hitImages += o.hitImages;
    hitImagesStable += o.hitImagesStable;
    hitsAllStable += o.hitsAllStable;
    prepareMemoHits += o.prepareMemoHits;
    hitBuffers += o.hitBuffers;
    hitBuffersMemo += o.hitBuffersMemo;
    verifyOk += o.verifyOk;
    verifyBad += o.verifyBad;
    hitNs += o.hitNs;
    hitTimed += o.hitTimed;
    missNs += o.missNs;
    missTimed += o.missTimed;
}

namespace {
double Pct(std::uint64_t a, std::uint64_t b) { return b == 0 ? 0.0 : 100.0 * static_cast<double>(a) / static_cast<double>(b); }
double Avg(std::uint64_t ns, std::uint64_t n) { return n == 0 ? 0.0 : static_cast<double>(ns) / static_cast<double>(n) / 1000.0; }
}  // namespace

std::string FormatStats(const Stats& w, const Stats& t, std::size_t entries, std::uint64_t clears, std::uint64_t collisions, double windowSeconds) {
    char line[768];
    const double hitUs = Avg(w.hitNs, w.hitTimed), missUs = Avg(w.missNs, w.missTimed);
    std::snprintf(line, sizeof line,
                  "[bind-cache] %.1fs: lookups %llu hit %.1f%% (miss new %llu dcc %llu) bypass %llu | images/hit %.2f stable %.1f%% all-stable hits %.1f%% prepare memo %.1f%% | "
                  "V#/hit %.2f memo %.1f%% | us/bind hit %.2f miss %.2f (x%.2f) | verify ok %llu bad %llu | entries %zu clears %llu collisions %llu | total lookups %llu hit %.1f%% verify bad %llu",
                  windowSeconds, static_cast<unsigned long long>(w.lookups), Pct(w.hits, w.lookups), static_cast<unsigned long long>(w.missNew), static_cast<unsigned long long>(w.missDcc),
                  static_cast<unsigned long long>(w.bypass), w.hits == 0 ? 0.0 : static_cast<double>(w.hitImages) / static_cast<double>(w.hits), Pct(w.hitImagesStable, w.hitImages),
                  Pct(w.hitsAllStable, w.hits), Pct(w.prepareMemoHits, w.hitImages), w.hits == 0 ? 0.0 : static_cast<double>(w.hitBuffers) / static_cast<double>(w.hits), Pct(w.hitBuffersMemo, w.hitBuffers), hitUs, missUs,
                  hitUs > 0.0 ? missUs / hitUs : 0.0, static_cast<unsigned long long>(w.verifyOk), static_cast<unsigned long long>(w.verifyBad), entries, static_cast<unsigned long long>(clears),
                  static_cast<unsigned long long>(collisions), static_cast<unsigned long long>(t.lookups), Pct(t.hits, t.lookups), static_cast<unsigned long long>(t.verifyBad));
    return line;
}

}  // namespace AgcDriver::Metal::BindCache
