// GX-HASH-BACKOFF (RHI-P3h): change detection for untracked guest images (no write watch: CollectWrites returns 0).
// SPDX-License-Identifier: GPL-2.0-only
//
// MetalTextures::Prepare re-hashes the guest bytes of an untracked, CPU-written image at most once per presented
// frame and re-detiles it when the bytes changed (text720: Slate's font atlas; the 7800x7800 virtual-texture pool,
// the green patches on the menu girl). On this build every image is untracked (the guest write watch is the
// "unavailable" stub, runtime/prx/libc/src/GuestWriteWatch.cpp), so the hash ran for ~2000 images per second, about
// 0.6 s of command-processor time per 10 s after GX-TEX-HASH-SAMPLED.
//
// Two changes, both API-neutral and tested headless (tests/test_texture_cache.cpp):
//  * HashImageBytes: the same coverage as before (every byte up to 1 MiB; above, the first 64 bytes of every 4 KiB
//    page), with a 4-lane XXH3-style accumulate (32x32->64 multiply-add per 16 bytes, NEON when available): about
//    2.1x the old FNV-multiply chain on this Mac (23 vs 11 GB/s).
//  * UntrackedHashPolicy: an image whose hash never changed is re-hashed with a growing interval (1, 2, 4 ... up to
//    `maxInterval` flips, spread by a per-image phase); an image seen changing once is "dynamic" and is hashed every
//    flip from then on, as before. "Exact" images (not block-compressed and at most 1 MiB: the font-atlas class) are
//    hashed every flip whatever their history. APS5_UNTRACKED_HASH_BACKOFF=<n> sets the cap (default 8; 1 restores
//    the per-flip hash of every image).
//
// GX-HASH-FULL4M (Opus review of review-texcache.md #1, #2):
//  * The sampled branch only reads the first 64 bytes of every 4 KiB page, so a small CPU update of an uncompressed
//    image above 1 MiB (a few 256-byte micro-tiles of a 2048x1024 R8 or 1024x1024 RGBA8 atlas) was seen only when it
//    happened to touch a sampled stripe. HashImageBytes takes the full-coverage limit as a parameter: MetalTextures
//    keeps the sampled hash and adds a full one for uncompressed images of 1-4 MiB (APS5_UNTRACKED_HASH_FULL_KB; 1024
//    or less: off), at most APS5_UNTRACKED_HASH_FULL_BUDGET_KB (4096) bytes of full hashes per presented frame (a 4 MiB
//    full hash is ~0.3 ms). Block-compressed images stay sampled (streamed whole; a VT tile covers whole pages).
//  * Backoff cap 8 -> 4 flips (APS5_UNTRACKED_HASH_BACKOFF=8 restores it), and an image bound again after `idleFlips`
//    or more presented frames without a bind is due at once (a streaming slot reused for another asset of the same
//    key is bound again after the engine's deferred release; APS5_UNTRACKED_HASH_IDLE_RECHECK=0 disables).
#ifndef ANYPS5_GFX_METAL_CORE_UNTRACKEDHASH_HPP
#define ANYPS5_GFX_METAL_CORE_UNTRACKEDHASH_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

namespace AgcDriver::Metal {

namespace UntrackedHashDetail {
inline constexpr std::uint32_t kSecret[16] = {0x9e3779b1u, 0x85ebca77u, 0xc2b2ae3du, 0x27d4eb2fu, 0x165667b1u, 0xd3a2646cu, 0xfd7046c5u, 0xb55a4f09u,
                                              0x3c6ef372u, 0xdaa66d2bu, 0x5bd1e995u, 0xcc9e2d51u, 0x1b873593u, 0xe6546b64u, 0x85ebca6bu, 0xc2b2ae35u};
// One 64-byte stripe into 8 64-bit accumulators: acc[i] += swap32(d[i]) ; acc[i] += lo(x) * hi(x) with
// x = d[i] ^ k[i] ^ stripe index: the index makes the hash depend on the stripes' order (a permutation of whole stripes,
// e.g. a scrolled ring of tiles, changes it).
inline void Stripe(std::uint64_t acc[8], const std::uint8_t* p, std::uint64_t index) {
    const std::uint32_t salt = static_cast<std::uint32_t>(index * 0x9e3779b1u) ^ static_cast<std::uint32_t>(index >> 32);
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    const uint32x4_t saltv = vdupq_n_u32(salt);
    for (int k = 0; k < 4; ++k) {
        const uint32x4_t d = vld1q_u32(reinterpret_cast<const std::uint32_t*>(p + 16 * k));
        const uint32x4_t x = veorq_u32(veorq_u32(d, vld1q_u32(kSecret + 4 * k)), saltv);
        uint64x2_t a = vld1q_u64(acc + 2 * k);
        a = vaddq_u64(a, vreinterpretq_u64_u32(vrev64q_u32(d)));
        a = vmlal_u32(a, vmovn_u64(vreinterpretq_u64_u32(x)), vshrn_n_u64(vreinterpretq_u64_u32(x), 32));
        vst1q_u64(acc + 2 * k, a);
    }
#else
    for (int i = 0; i < 8; ++i) {
        std::uint64_t d;
        std::memcpy(&d, p + 8 * i, 8);
        const std::uint64_t key = static_cast<std::uint64_t>(kSecret[2 * i]) | static_cast<std::uint64_t>(kSecret[2 * i + 1]) << 32;
        const std::uint64_t x = d ^ key ^ (static_cast<std::uint64_t>(salt) * 0x0000000100000001ull);
        acc[i] += (d << 32) | (d >> 32);
        acc[i] += (x & 0xffffffffull) * (x >> 32);
    }
#endif
}
inline std::uint64_t Mix(std::uint64_t h, std::uint64_t v) {
    h = (h ^ v) * 0x9fb21c651e98df25ull;
    return h ^ (h >> 29);
}
}  // namespace UntrackedHashDetail

// Above this size only a 64-byte sample of every 4 KiB page is hashed (GX-TEX-HASH-SAMPLED): large untracked images
// (the virtual-texture pool) change by whole tiles, so a sample per page still sees every update.
inline constexpr std::uint64_t kUntrackedHashSampledAbove = 1ull << 20;

// The hash of `bytes` guest bytes at `p` (full coverage up to `fullUpTo`, by default kUntrackedHashSampledAbove; above
// it the first 64 bytes of every 4 KiB page).
inline std::uint64_t HashImageBytes(const std::uint8_t* p, std::uint64_t bytes, std::uint64_t fullUpTo = kUntrackedHashSampledAbove) {
    using namespace UntrackedHashDetail;
    std::uint64_t acc[8] = {0x9e3779b97f4a7c15ull ^ bytes, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x85ebca77c2b2ae63ull,
                            0x27d4eb2f165667c5ull, 0x94d049bb133111ebull, 0xbf58476d1ce4e5b9ull, 0xff51afd7ed558ccdull};
    std::uint64_t h = 0;
    if (bytes > fullUpTo) {
        for (std::uint64_t page = 0; page + 64 <= bytes; page += 4096) Stripe(acc, p + page, page >> 12);
    } else {
        std::uint64_t i = 0;
        for (; i + 64 <= bytes; i += 64) Stripe(acc, p + i, i >> 6);
        for (; i < bytes; ++i) h = Mix(h, static_cast<std::uint64_t>(p[i]) | (i << 8));
    }
    for (int k = 0; k < 8; ++k) h = Mix(h, acc[k]);
    return Mix(h, bytes);
}

// Per image: when its next hash is due, and what a hash outcome does to the interval.
struct UntrackedHashState {
    std::uint64_t nextEpoch = 0;  // flip epoch from which the next hash is due (0: due now)
    std::uint32_t interval = 1;   // flips between hashes
    bool dynamic = false;         // the hash changed once after the first one: every flip from then on
    std::uint64_t lastUse = ~0ull;  // GX-HASH-FULL4M: flip epoch of the last bind (Use); ~0: never
};
struct UntrackedHashPolicy {
    std::uint32_t maxInterval = 8;
    std::uint32_t idleFlips = 0;  // GX-HASH-FULL4M: > 0: bound again after this many flips without a bind -> due now
    bool Due(const UntrackedHashState& s, std::uint64_t epoch) const { return epoch >= s.nextEpoch || IdleRecheck(s, epoch); }
    // The image was not bound for `idleFlips` or more presented frames before this one (its slot may hold a new asset).
    bool IdleRecheck(const UntrackedHashState& s, std::uint64_t epoch) const {
        return idleFlips != 0 && s.lastUse != ~0ull && epoch >= s.lastUse + idleFlips && epoch < s.nextEpoch;
    }
    void Use(UntrackedHashState& s, std::uint64_t epoch) const { s.lastUse = epoch; }
    // After a hash at `epoch`: `changed` (differs from the previous hash of this image), `first` (no previous hash),
    // `exact` (the image must be checked every flip), `phase` (per image, spreads the hashes of images first seen
    // together over the interval).
    void Note(UntrackedHashState& s, std::uint64_t epoch, bool changed, bool first, bool exact, std::uint64_t phase) const {
        if (changed && !first) s.dynamic = true;
        if (exact || s.dynamic || maxInterval <= 1 || changed) {
            s.interval = 1;
        } else {
            s.interval = std::min<std::uint32_t>(maxInterval, s.interval * 2);
        }
        std::uint64_t step = s.interval;
        if (step > 2) step -= phase % (step / 2);  // in [interval/2 + 1, interval]
        s.nextEpoch = epoch + std::max<std::uint64_t>(1, step);
    }
};

}  // namespace AgcDriver::Metal

#endif
