// RHI-P3/P3d native depth-only draws: the pure parts of the binder and of the pass contexts (RhiShadow.cpp), header-only
// so they are unit tested headless (tests/test_rhi_native.cpp). See internal design notes (not included) sections 6-9.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_DEVICE_RHINATIVEKEYS_HPP
#define ANYPS5_GFX_METAL_DEVICE_RHINATIVEKEYS_HPP

#include "DrawState.hpp"
#include "PipelineKeys.hpp"
#include "RenderTargets.hpp"
#include "RhiShadowAbi.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <deque>
#include <optional>
#include <span>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Metal::RhiShadow {

// ---- the per-draw value table a recipe sources its dwords from ----
inline constexpr int kUbDwords = APS5_RHI_MAX_UBS * 4, kSrvDwords = APS5_RHI_MAX_SRVS * 4;
inline constexpr int kShRegs = 512;        // SH register offsets 0x000..0x1ff (relative to 0x2c00): every stage's user data
// P3e (ABI 4): the pixel stage's UB V#s and SRV descriptors follow the SH registers (earlier indices unchanged)
inline constexpr int kPsUbBase = kUbDwords + kSrvDwords + kShRegs, kPsSrvBase = kPsUbBase + kUbDwords;
// P3f: the record's draw parameters (the mesh path's hidden user words 4..7 = the index-buffer descriptor the driver
// builds from them, Graphics::MeshIndexBufferDescriptor, and the MeshDrawPush words): index address low / high 16 bits,
// index bytes rounded up to 4, index count, base vertex, first instance, instances, index size
inline constexpr int kDrawBase = kPsSrvBase + kSrvDwords, kDrawParams = 8;
inline constexpr int kTable = kDrawBase + kDrawParams;
static_assert(kTable < 0x10000, "table entries are 16-bit");
// GX-RHI-TABLE-WORDS: the presence bits as plain words (std::bitset offers no word access): FillTable sets a V#'s 4 bits
// and a run of present SH registers a word at a time, and the per-draw reset is 22 stores (rhix: FillTable was 4 % of the
// native draw and 3 % of the observer, ~1700 single-bit sets per draw).
struct TableBits {
    static constexpr std::size_t kWords = (kTable + 63) / 64;
    std::array<std::uint64_t, kWords> w{};
    bool test(std::size_t e) const { return ((w[e >> 6] >> (e & 63)) & 1u) != 0; }
    void set(std::size_t e) { w[e >> 6] |= std::uint64_t{1} << (e & 63); }
    void reset() { w.fill(0); }
    // bits [first, first + n) of `bits` (bit i of word i / 64), n <= 64
    void setRun(std::size_t first, std::uint64_t bits, unsigned n) {
        if (n < 64) bits &= (std::uint64_t{1} << n) - 1;
        if (bits == 0) return;
        const std::size_t word = first >> 6, shift = first & 63;
        w[word] |= bits << shift;
        if (shift != 0 && word + 1 < kWords) w[word + 1] |= bits >> (64 - shift);
    }
};
struct ValueTable {
    std::array<std::uint32_t, kTable> v{};
    TableBits valid;
};
// The packet's present SH registers as words (bit r of word r / 64).
using ShPresentWords = std::array<std::uint64_t, kShRegs / 64>;
inline ShPresentWords PresentWords(const std::bitset<kShRegs>& present) {
    ShPresentWords out{};
    for (int r = 0; r < kShRegs; ++r)
        if (present.test(r)) out[r >> 6] |= std::uint64_t{1} << (r & 63);
    return out;
}
inline void FillTableRhi(ValueTable& t, const Aps5RhiDraw& d) {
    for (std::uint32_t m = d.ubMask & ((1u << APS5_RHI_MAX_UBS) - 1); m != 0; m &= m - 1) {
        const int i = __builtin_ctz(m);
        std::memcpy(&t.v[i * 4], d.ub[i], 16);
        t.valid.setRun(i * 4, 0xf, 4);
    }
    for (std::uint32_t m = d.srvMask; m != 0; m &= m - 1) {
        const int j = __builtin_ctz(m);
        std::memcpy(&t.v[kUbDwords + j * 4], d.srv[j], 16);
        t.valid.setRun(kUbDwords + j * 4, 0xf, 4);
    }
    for (std::uint32_t m = d.psUbMask & ((1u << APS5_RHI_MAX_UBS) - 1); m != 0; m &= m - 1) {
        const int i = __builtin_ctz(m);
        std::memcpy(&t.v[kPsUbBase + i * 4], d.psUb[i], 16);
        t.valid.setRun(kPsUbBase + i * 4, 0xf, 4);
    }
    for (std::uint32_t m = d.psSrvMask; m != 0; m &= m - 1) {
        const int j = __builtin_ctz(m);
        std::memcpy(&t.v[kPsSrvBase + j * 4], d.psSrv[j], 16);
        t.valid.setRun(kPsSrvBase + j * 4, 0xf, 4);
    }
}
inline void FillTableDraw(ValueTable& t, const Aps5RhiDraw& d) {
    if (d.indexed) {
        const std::uint32_t size = d.index32 ? 4u : 2u;
        const std::uint32_t draw[kDrawParams] = {static_cast<std::uint32_t>(d.indexAddress), static_cast<std::uint32_t>(d.indexAddress >> 32) & 0xffffu,
                                                 static_cast<std::uint32_t>((std::uint64_t(d.indexCount) * size + 3u) & ~std::uint64_t{3}), d.indexCount,
                                                 static_cast<std::uint32_t>(d.baseVertex), d.firstInstance, std::max<std::uint32_t>(d.numInstances, 1u), size};
        std::memcpy(&t.v[kDrawBase], draw, sizeof draw);
        t.valid.setRun(kDrawBase, (std::uint64_t{1} << kDrawParams) - 1, kDrawParams);
    }
}
// GX-RHI-TABLE-WORDS: the same table from the SH registers' presence words (the packet loop's registers: RhiShadow
// t_packet), the values copied whole (absent registers hold 0 and stay invalid).
inline void FillTable(ValueTable& t, const Aps5RhiDraw& d, const std::uint32_t* sh, const ShPresentWords& present) {
    FillTableRhi(t, d);
    std::memcpy(&t.v[kUbDwords + kSrvDwords], sh, sizeof(std::uint32_t) * kShRegs);
    for (std::size_t k = 0; k < present.size(); ++k) t.valid.setRun(kUbDwords + kSrvDwords + k * 64, present[k], 64);
    FillTableDraw(t, d);
}
inline void FillTable(ValueTable& t, const Aps5RhiDraw& d, const std::uint32_t* sh, const std::bitset<kShRegs>* present = nullptr) {
    for (int i = 0; i < APS5_RHI_MAX_UBS; ++i)
        if ((d.ubMask >> i) & 1u)
            for (int k = 0; k < 4; ++k) { t.v[i * 4 + k] = d.ub[i][k]; t.valid.set(i * 4 + k); }
    for (int j = 0; j < APS5_RHI_MAX_SRVS; ++j)
        if ((d.srvMask >> j) & 1u)
            for (int k = 0; k < 4; ++k) { t.v[kUbDwords + j * 4 + k] = d.srv[j][k]; t.valid.set(kUbDwords + j * 4 + k); }
    if (sh != nullptr)
        for (int r = 0; r < kShRegs; ++r)
            if (present == nullptr || present->test(r)) { t.v[kUbDwords + kSrvDwords + r] = sh[r]; t.valid.set(kUbDwords + kSrvDwords + r); }
    for (int i = 0; i < APS5_RHI_MAX_UBS; ++i)
        if ((d.psUbMask >> i) & 1u)
            for (int k = 0; k < 4; ++k) { t.v[kPsUbBase + i * 4 + k] = d.psUb[i][k]; t.valid.set(kPsUbBase + i * 4 + k); }
    for (int j = 0; j < APS5_RHI_MAX_SRVS; ++j)
        if ((d.psSrvMask >> j) & 1u)
            for (int k = 0; k < 4; ++k) { t.v[kPsSrvBase + j * 4 + k] = d.psSrv[j][k]; t.valid.set(kPsSrvBase + j * 4 + k); }
    if (d.indexed) {
        const std::uint32_t size = d.index32 ? 4u : 2u;
        const std::uint32_t draw[kDrawParams] = {static_cast<std::uint32_t>(d.indexAddress), static_cast<std::uint32_t>(d.indexAddress >> 32) & 0xffffu,
                                                 static_cast<std::uint32_t>((std::uint64_t(d.indexCount) * size + 3u) & ~std::uint64_t{3}), d.indexCount,
                                                 static_cast<std::uint32_t>(d.baseVertex), d.firstInstance, std::max<std::uint32_t>(d.numInstances, 1u), size};
        for (int k = 0; k < kDrawParams; ++k) { t.v[kDrawBase + k] = draw[k]; t.valid.set(kDrawBase + k); }
    }
}
struct Dw {
    std::uint32_t first = 0;
    bool varied = false;
    std::vector<std::uint16_t> cands;  // table entries equal to the dword on every learn draw (ascending)
    int source = -1;                   // resolved first candidate (when varied)
    // P3f: a dword that never varied while learning, taken from the same place as the varied dwords of its run (CohereRun:
    // V# dword 1 next to a varied address dword 0, the high half of a pointer). rhi3e-1 reset recipes on "V# pm4 1fd8f58c
    // 00100081 .. rhi 1fd8f58c 00100080": the address high byte was a learned constant. Absent source: the constant.
    bool pinned = false;
    // P3i: an address-high dword (V# dword 1: stride / swizzle in the high half, address bits 47:32 in the low half; the
    // high half of a push-block V#) that never varied while learning, whose LOW 16 bits equal a table entry next to the
    // varied address dword's source on every learn draw (a 64-bit pointer's high dword in user data, a V# whose stride
    // differs). rhi3h / wholeprof: "push dword 1: pm4 0x00100081 rhi 0x00100080" reset and then DISABLED the recipe of
    // pso 0x70e1312880 (5187 recipe-not-ready draws per 10 s): the buffer ring crosses 0x81_0000_0000. Pinned this way
    // (pinnedLo16) the low half follows the source and the high half stays the learned constant.
    std::vector<std::uint16_t> lo16;
    bool pinnedLo16 = false;
};
// P3i: a dword shaped like an address high half with constant high bits: address bits 47:32 in 1..0xff (guest VAs are
// below 2^40) and a non-zero high half (stride / swizzle bits). Only those keep lo16 candidates.
inline bool AddressHighShape(std::uint32_t x) { return (x & 0xffffu) != 0 && (x & 0xffffu) <= 0xffu && (x >> 16) != 0; }
// rhix3: an address high half, with or without stride / swizzle bits: AddressHighShape, or a plain 64-bit pointer's
// high dword. rhix2 boot: "PS shader-data b125 e0 dword 29 of 117: pm4 0x00000081 rhi 0x00000080 (constant)" (6286 + 3688
// + 678 draws per 10 s on DISABLED recipes): a pointer in shader data. The plain form needs evidence that it is one (review:
// small counts and flags would pin to a coincidental neighbour): bits 47:32 in 0x10..0xff (the title's GPU pools sit at
// 0x74_..-0x81_..) after a dword-aligned low half (`lo`: the low dword's value on the first learn draw).
inline bool AddressHighLike(std::uint32_t x, std::uint32_t lo) { return AddressHighShape(x) || (x >= 0x10u && x <= 0xffu && (lo & 3u) == 0u && lo != 0u); }
inline constexpr std::size_t kLo16MaxCands = 256;
// P3d: the first learn scans the table once; later learns only filter the surviving candidates (P3c rescanned all 720
// entries for each of ~80 dwords on every learn draw: 58 us per draw, the main reason the native path was net slower).
// P3i: a learn draw in which NONE of a dword's candidates is present (the record lacks that UB / SRV slot, the packet
// that register) says nothing about them: they are kept (a native draw without them refuses: ResolveDw finds no
// source). Only a candidate that is present and holds another value is dropped. rhi3h / wholeprof: recipes that had
// been ready for 1900-2050 learns turned NOT CAPABLE on one such draw ("PS guest-buffers b63 e0 dword 0 of 4 varies
// with no memory, RHI, user-data source"), for good.
inline void LearnDw(Dw& dw, std::uint32_t x, const ValueTable& t, bool first) {
    dw.pinned = false;  // CohereRun pins again after each learn
    dw.pinnedLo16 = false;
    if (first) {
        dw.first = x;
        dw.cands.clear();
        dw.lo16.clear();
        const bool hiShape = AddressHighShape(x);
        for (int e = 0; e < kTable; ++e) {
            if (!t.valid.test(e)) continue;
            if (t.v[e] == x) dw.cands.push_back(static_cast<std::uint16_t>(e));
            else if (hiShape && (t.v[e] & 0xffffu) == (x & 0xffffu) && dw.lo16.size() < kLo16MaxCands) dw.lo16.push_back(static_cast<std::uint16_t>(e));
        }
    } else {
        bool anyPresent = false;
        for (const auto e : dw.cands) anyPresent = anyPresent || t.valid.test(e);
        if (anyPresent) {
            std::size_t n = 0;
            for (const auto e : dw.cands)
                if (t.v[e] == x && t.valid.test(e)) dw.cands[n++] = e;
            dw.cands.resize(n);
        }
        if (x != dw.first) dw.varied = true;
        if (!dw.lo16.empty()) {
            if (dw.varied) {
                dw.lo16.clear();
            } else {
                std::size_t n = 0;
                for (const auto e : dw.lo16)
                    if (!t.valid.test(e) || (t.v[e] & 0xffffu) == (x & 0xffffu)) dw.lo16[n++] = e;
                dw.lo16.resize(n);
            }
        }
    }
    dw.source = dw.varied && !dw.cands.empty() ? dw.cands.front() : -1;
}
inline bool ResolveDw(const Dw& dw, const ValueTable& t, std::uint32_t& out) {
    if (dw.pinnedLo16) {
        out = dw.source >= 0 && t.valid.test(dw.source) ? (t.v[dw.source] & 0xffffu) | (dw.first & 0xffff0000u) : dw.first;
        return true;
    }
    if (dw.pinned) {
        out = dw.source >= 0 && t.valid.test(dw.source) ? t.v[dw.source] : dw.first;
        return true;
    }
    if (!dw.varied) { out = dw.first; return true; }
    if (dw.source >= 0 && t.valid.test(dw.source)) {
        out = t.v[dw.source];
        return true;
    }
    // P3f: the chosen source is absent in this draw (rhi3e-1: "push dword 8 source ub0.0 not present in this draw"); every
    // candidate held the same value on every learn draw, so the first one present stands in
    for (const auto e : dw.cands)
        if (t.valid.test(e)) {
            out = t.v[e];
            return true;
        }
    return false;
}
// P3f: a varied dword whose value more than one table entry held on every learn draw (the recipe learns longer before it
// is used: rhi3e-1 disabled recipes whose V# had been sourced from a slot that only coincided on the 4 learn draws).
inline bool Ambiguous(const Dw& dw) { return dw.varied && !dw.pinned && !dw.pinnedLo16 && dw.cands.size() > 1; }
// P3h: an ambiguous dword resolves only when every candidate present in this draw holds the same value (whichever of them
// is the real source, the value is then right). rhi3g-1 / h1-1 had 1-4 bad predictions per 10 s on ready ambiguous
// recipes, e.g. "V# pm4 216f0000 00100081 00048000 .. rhi d25a0000 00100080 00024000": two slots that agreed on every
// learn draw, and native draws in between used the wrong one. False: they disagree (the draw falls back; the PM4 draw's
// learn then drops the wrong candidates, see Recipe::Settled).
inline bool ResolveDwChecked(const Dw& dw, const ValueTable& t, std::uint32_t& out) {
    if (!ResolveDw(dw, t, out)) return false;
    if (!Ambiguous(dw)) return true;
    for (const auto e : dw.cands)
        if (t.valid.test(e) && t.v[e] != out) return false;
    return true;
}
// rhix3 GX-RHI-EXACT-CONST: a dword that never varied while learning resolves to its learned value without looking at any
// source, so a descriptor that later names another resource (a reallocated buffer, another texture) was drawn with the
// old one until a sparse PM4 check saw it (rhix2 boot: 15 of 40 logged mispredictions). For the address dwords of V# / T#
// elements: false when a candidate entry that held the value on every learn draw is present in this draw and none of the
// present ones still holds it (the resource moved: the draw falls back and its PM4 draw learns the new source).
inline bool ConstStillHolds(const Dw& dw, const ValueTable& t) {
    if (dw.varied || dw.pinned || dw.pinnedLo16 || dw.cands.empty()) return true;
    bool anyPresent = false;
    for (const auto e : dw.cands) {
        if (!t.valid.test(e)) continue;
        if (t.v[e] == dw.first) return true;
        anyPresent = true;
    }
    return !anyPresent;
}
// ... and an address dword that never varied and had no candidate at all (in the RHI record, the user data or the draw
// parameters) can never be checked: true for such a descriptor that is not null.
inline bool UnsourcedConstant(const Dw& dw, bool nonNull) { return nonNull && !dw.varied && !dw.pinned && !dw.pinnedLo16 && dw.cands.empty(); }

// P3e: a multi-dword value (the 4 dwords of a V#, the 2 dwords of a pointer in the push block) comes from ONE place.
// When every varied dword of the run has a candidate at the same table base + its index, those become the sources.
// P3d took each dword's first candidate on its own, and rhiab-1 reset recipes on mixed sources, e.g. "V# pm4 241f2010
// 00100081 .. rhi 241f2010 00100080 ..": dword 1 came from another entry that had only matched by coincidence.
// Returns true when a common base was found (constant dwords of the run do not constrain it).
// GX-RHI-HI-PIN (`hiPin`, APS5_RHI_HI_PIN=0 turns it off): in a pair of SH registers, a constant shaped like an address
// high half (AddressHighShape: stride / swizzle bits over address bits 47:32) right after the varied low half is pinned
// when the register itself held it on every learn draw. P3i's lo16 pin only covered a pointer whose high dword was a
// plain 0x80 next to it; the push block of VS 0b7b17be copies the whole V# from user data, so SH r+1 held 0x00100080
// exactly (a full candidate, never a lo16 one) and stayed a constant: "push dword 1: pm4 0x00100081 rhi 0x00100080"
// reset and then DISABLED pso 0x70e1312200 / 0x70e132e080 / 0x70e154d680 (prof30: 16.6k recipe-not-ready draws per
// 10 s, 290 per frame on the PM4 path).
inline bool CohereRun(Dw* w, int n, bool hiPin = true) {
    int k0 = -1;
    for (int k = 0; k < n; ++k)
        if (w[k].varied && !w[k].cands.empty()) { k0 = k; break; }
    if (k0 < 0) return false;
    const auto has = [](const std::vector<std::uint16_t>& v, int want) { return want >= 0 && want < kTable && std::binary_search(v.begin(), v.end(), static_cast<std::uint16_t>(want)); };
    // how a constant dword k of the run is taken at `base`: 2 pinned (whole value), 1 pinned low 16 bits, 0 not
    const auto pinKind = [&](int base, int k) {
        const int want = base + k;
        // P3f: a constant dword of the run with a candidate at the common base comes from there too. In a pair of SH
        // registers (adjacent user data need not belong together) only an address high half is pinned.
        const bool sh = want >= kUbDwords + kSrvDwords && want < kPsUbBase;
        const bool pin = n >= 4 || !sh || (w[k].first != 0 && w[k].first <= 0xffffu) || (hiPin && k > 0 && w[k - 1].varied && AddressHighLike(w[k].first, w[k - 1].first));
        if (pin && has(w[k].cands, want)) return 2;
        if (k > 0 && w[k - 1].varied && has(w[k].lo16, want)) return 1;  // P3i
        return 0;
    };
    int best = -1, bestPins = -1;
    for (const auto e : w[k0].cands) {
        const int base = static_cast<int>(e) - k0;
        bool ok = true;
        for (int k = 0; k < n && ok; ++k)
            if (w[k].varied) ok = has(w[k].cands, base + k);
        if (!ok) continue;
        // GX-RHI-HI-PIN: among the bases every varied dword agrees with, the one that also sources the most constant
        // dwords (P3e took the first: a coincidental UB / SRV match of the low half left the high half a constant)
        int pins = 0;
        if (hiPin)
            for (int k = 0; k < n; ++k)
                if (!w[k].varied) pins += pinKind(base, k) != 0;
        if (pins > bestPins) best = base, bestPins = pins;
        if (!hiPin) break;
    }
    if (bestPins < 0) return false;
    for (int k = 0; k < n; ++k) {
        if (w[k].varied) {
            w[k].source = best + k;
            continue;
        }
        const int kind = pinKind(best, k);
        if (kind == 2) {
            w[k].pinned = true;
            w[k].source = best + k;
        } else if (kind == 1) {  // P3i: the address high half next to a varied address dword: its low 16 bits from there
            w[k].pinnedLo16 = true;
            w[k].source = best + k;
        }
    }
    return true;
}


// ---- P3e: descriptors read from memory (SRT tables) ----
// A pixel shader's T# / S# / V# usually is not in user data: the AgcRHI writes a resource table per draw and passes its
// address in a user-data register pair; the shader loads the descriptor from [pointer + offset] (the recompiler's
// resource program resolves these "flat slots" per draw). The learner finds, for a descriptor element (a run of n
// dwords), every (pointer register pair, dword offset) whose memory holds exactly that run on every learn draw. The
// pointer is SH register r (low) and r + 1 (high, bits 15:0), as the guest's 64-bit user-data pointers.
// P3f: two pointer levels (SRT -> table -> descriptor): the run may sit at [P + offset] where P is a 48-bit address
// stored at [user-data pointer + via] (a raw pointer, or the base of a V#: low dword, high dword bits 15:0). rhi3e had
// 114 of 115 PS recipes "not capable" on PS descriptors the resource program reaches that way (bindless tables).
inline constexpr std::uint16_t kNoVia = 0xffff;
struct MemCand {
    std::uint16_t reg = 0;      // SH register of the pointer's low dword
    std::uint16_t offset = 0;   // dword offset from the (final) pointer
    std::uint16_t via = kNoVia; // P3f: dword offset of the second-level pointer from the first (kNoVia: one level)
    bool operator==(const MemCand&) const = default;
};
inline constexpr std::uint32_t kMemScanDwords = 1024;   // 4 KiB from each user-data pointer
inline constexpr std::uint32_t kMemScan2Dwords = 4096;  // P3f: 16 KiB from each second-level pointer
inline constexpr std::size_t kMemMaxCands = 16;
inline constexpr std::size_t kMemMaxVia = 64, kMemMaxViaTotal = 256;  // second-level pointers per window / per draw
// The 48-bit address of a pointer pair (or a V#'s base): low dword, high dword bits 15:0.
inline std::uint64_t Address48(std::uint32_t lo, std::uint32_t hi) { return std::uint64_t(lo) | (std::uint64_t(hi & 0xffffu) << 32); }
// The user-data pointers of this draw: present SH register pairs whose 48-bit value `mapped` accepts.
template <typename Mapped>
std::vector<std::pair<std::uint16_t, std::uint64_t>> PointerRegs(const ValueTable& t, Mapped&& mapped) {
    std::vector<std::pair<std::uint16_t, std::uint64_t>> out;
    constexpr int sh0 = kUbDwords + kSrvDwords;
    for (int r = 0; r + 1 < kShRegs; ++r) {
        if (!t.valid.test(sh0 + r) || !t.valid.test(sh0 + r + 1)) continue;
        const std::uint32_t lo = t.v[sh0 + r], hi = t.v[sh0 + r + 1];
        if ((lo & 3u) != 0 || hi == 0 || (hi >> 16) != 0) continue;
        const std::uint64_t address = std::uint64_t(lo) | (std::uint64_t(hi) << 32);
        if (mapped(address)) out.emplace_back(static_cast<std::uint16_t>(r), address);
    }
    return out;
}
inline std::optional<std::uint64_t> PointerOf(const ValueTable& t, std::uint16_t reg) {
    constexpr int sh0 = kUbDwords + kSrvDwords;
    if (reg + 1 >= kShRegs || !t.valid.test(sh0 + reg) || !t.valid.test(sh0 + reg + 1)) return std::nullopt;
    const std::uint32_t hi = t.v[sh0 + reg + 1];
    if ((hi >> 16) != 0) return std::nullopt;
    return std::uint64_t(t.v[sh0 + reg]) | (std::uint64_t(hi) << 32);
}
// The address a candidate's run starts at in this draw (reads the second-level pointer through `read`).
template <typename Read>
std::optional<std::uint64_t> MemAddress(const MemCand& c, const ValueTable& t, Read&& read) {
    const auto pointer = PointerOf(t, c.reg);
    if (!pointer) return std::nullopt;
    std::uint64_t base = *pointer;
    if (c.via != kNoVia) {
        std::uint32_t pair[2];
        if (!read(base + std::uint64_t(c.via) * 4u, pair, 2)) return std::nullopt;
        base = Address48(pair[0], pair[1]);
        if (base == 0 || (base & 3u) != 0) return std::nullopt;
    }
    return base + std::uint64_t(c.offset) * 4u;
}
// The windows a learn draw searches: [user-data pointer, +4 KiB) and (P3f) [second-level pointer, +16 KiB) for every
// pointer-like pair (dword aligned, a non-zero high half, `mapped`) inside a first-level window. Read once per learn draw
// and shared by every element and dword searched in it.
struct MemWindow {
    MemCand at;  // reg / via of the window (offset 0)
    std::vector<std::uint32_t> words;
};
// The largest readable prefix of [address, + cap dwords) (a table near the end of its mapping is clipped there), at
// least `minDwords`; empty when not even that is readable.
template <typename Read>
std::vector<std::uint32_t> ReadWindow(std::uint64_t address, std::size_t cap, std::size_t minDwords, Read&& read) {
    std::vector<std::uint32_t> window(cap);
    if (read(address, window.data(), cap)) return window;
    std::size_t lo = std::max<std::size_t>(minDwords, 1), hi = cap;  // lo readable (checked next), hi not
    if (lo >= hi || !read(address, window.data(), lo)) return {};
    while (hi - lo > 1) {
        const std::size_t mid = (lo + hi) / 2;
        if (read(address, window.data(), mid)) lo = mid;
        else hi = mid;
    }
    window.resize(lo);
    if (!read(address, window.data(), lo)) return {};
    return window;
}
template <typename Read, typename Mapped>
std::vector<MemWindow> ScanWindows(const std::vector<std::pair<std::uint16_t, std::uint64_t>>& pointers, Read&& read, Mapped&& mapped, bool twoLevels = true) {
    std::vector<MemWindow> out;
    std::vector<std::uint64_t> seen;
    std::size_t viaTotal = 0;
    for (const auto& [reg, address] : pointers) {
        auto words = ReadWindow(address, kMemScanDwords, 1, read);
        if (words.empty()) continue;
        out.push_back(MemWindow{MemCand{reg, 0, kNoVia}, std::move(words)});
        if (!twoLevels) continue;
        const auto first = out.back().words;  // (out grows below)
        std::size_t via = 0;
        for (std::size_t o = 0; o + 1 < first.size() && via < kMemMaxVia && viaTotal < kMemMaxViaTotal; ++o) {
            const std::uint32_t lo = first[o], hi = first[o + 1];
            if ((lo & 3u) != 0 || (hi & 0xffffu) == 0) continue;
            const std::uint64_t p = Address48(lo, hi);
            if (std::find(seen.begin(), seen.end(), p) != seen.end() || !mapped(p)) continue;
            seen.push_back(p);
            auto second = ReadWindow(p, kMemScan2Dwords, 4, read);
            if (second.empty()) continue;
            out.push_back(MemWindow{MemCand{reg, 0, static_cast<std::uint16_t>(o)}, std::move(second)});
            ++via;
            ++viaTotal;
        }
    }
    return out;
}
// Every position in the windows holding `words` (at most kMemMaxCands).
inline std::vector<MemCand> FindInWindows(std::span<const std::uint32_t> words, const std::vector<MemWindow>& windows) {
    std::vector<MemCand> cands;
    if (words.empty()) return cands;
    for (const auto& w : windows) {
        for (std::size_t o = 0; o + words.size() <= w.words.size() && o <= 0xffff && cands.size() < kMemMaxCands; ++o)
            if (w.words[o] == words[0] && std::equal(words.begin(), words.end(), w.words.begin() + static_cast<std::ptrdiff_t>(o)))
                cands.push_back(MemCand{w.at.reg, static_cast<std::uint16_t>(o), w.at.via});
        if (cands.size() >= kMemMaxCands) break;
    }
    return cands;
}
// The candidates that still hold `words` in this draw.
template <typename Read>
void FilterMem(std::vector<MemCand>& cands, std::span<const std::uint32_t> words, const ValueTable& t, Read&& read) {
    std::vector<std::uint32_t> got(words.size());
    std::size_t kept = 0;
    for (const auto& c : cands) {
        const auto address = MemAddress(c, t, read);
        if (address && read(*address, got.data(), got.size()) && std::equal(words.begin(), words.end(), got.begin())) cands[kept++] = c;
    }
    cands.resize(kept);
}
// First learn: every position (from the windows) holding `words`; later learns: the candidates that still hold them.
// An all-zero run (a null descriptor) is not searched on the first learn: zeros match everywhere; it stays without
// candidates (a constant) until learning ends or a later learn starts the search. `windows` is called for the windows
// of this draw only when a search runs (they are read lazily, once per draw).
template <typename Read, typename Windows>
void LearnMem(std::vector<MemCand>& cands, bool& searched, std::span<const std::uint32_t> words, const ValueTable& t, Windows&& windows, Read&& read) {
    const bool zero = std::all_of(words.begin(), words.end(), [](std::uint32_t w) { return w == 0; });
    if (!searched) {
        if (zero) return;
        searched = true;
        cands = FindInWindows(words, windows());
        return;
    }
    FilterMem(cands, words, t, read);
}
// The run from the first surviving candidate.
template <typename Read>
bool ResolveMem(const std::vector<MemCand>& cands, const ValueTable& t, Read&& read, std::uint32_t* out, std::size_t n) {
    if (cands.empty()) return false;
    const auto address = MemAddress(cands.front(), t, read);
    return address && read(*address, out, n);
}

// ---- P3f: dwords of shader data / a flattened SRT that copy another descriptor element ----
// With images selected at run time (bindless tables: RecompileResult::runtimeImageCount != 0) the PS shader data carries a
// metadata record per image whose last 8 dwords are that image's T# (DescriptorBindingBuilder ShaderDataDwordsFor). Such
// a dword is learned as a copy of (element, word) of the same draw: every position of a descriptor element (V#, T#, S#)
// holding it on every learn draw.
struct CopyCand {
    std::uint16_t element = 0, word = 0;
    bool operator==(const CopyCand&) const = default;
};
inline constexpr std::size_t kCopyMaxCands = 8;
// `sources[e]`: the words of element e in this draw (empty: not a copy source). First learn: every position equal to x;
// later learns: those still equal.
inline void LearnCopy(std::vector<CopyCand>& cands, bool first, std::uint32_t x, const std::vector<std::vector<std::uint32_t>>& sources) {
    if (first) {
        cands.clear();
        for (std::size_t e = 0; e < sources.size() && cands.size() < kCopyMaxCands; ++e)
            for (std::size_t k = 0; k < sources[e].size() && cands.size() < kCopyMaxCands; ++k)
                if (sources[e][k] == x) cands.push_back(CopyCand{static_cast<std::uint16_t>(e), static_cast<std::uint16_t>(k)});
        return;
    }
    std::size_t kept = 0;
    for (const auto& c : cands)
        if (c.element < sources.size() && c.word < sources[c.element].size() && sources[c.element][c.word] == x) cands[kept++] = c;
    cands.resize(kept);
}

// rhix GX-RHI-COPY-RUNS: in a copy-target element (shader data / flattened SRT), dwords that copied consecutive words of one
// descriptor element on every learn draw (a T# or V# copied whole: image metadata, an SRT V#) form a run; each dword of a
// run of >= kCopyRunMin takes its copy, also one that stayed constant while learning. P3f / P3i used copies only for
// varied dwords: the constant words of such a run were baked, and the next texture of the same layout mispredicted
// (rhix boot: "PS shader-data b125 e0 dword 10 of 81: pm4 0x01ffc1ff rhi 0x001fc01f (constant)", "PS flattened-srt b124
// e0 dword 8 of 68: pm4 0x80b0e400 rhi 0x80481e00 (constant)": 25 of 40 logged mispredictions, recipes DISABLED).
// `copies[k]`: dword k's copy candidates (CopyCand, still holding on every learn draw); `pinned[k]`: the index of the
// candidate dword k takes, -1 none. Runs are taken greedily from the front, the longest first.
inline constexpr std::uint32_t kCopyRunMin = 4;
inline void CopyRuns(std::span<const std::vector<CopyCand>> copies, std::vector<int>& pinned) {
    const std::size_t n = copies.size();
    pinned.assign(n, -1);
    const auto at = [&](std::size_t k, CopyCand want) -> int {
        const auto& v = copies[k];
        const auto it = std::find(v.begin(), v.end(), want);
        return it == v.end() ? -1 : static_cast<int>(it - v.begin());
    };
    for (std::size_t k = 0; k < n;) {
        std::size_t bestLen = 0;
        CopyCand best{};
        for (const auto& c : copies[k]) {
            std::size_t len = 1;
            while (k + len < n && at(k + len, CopyCand{c.element, static_cast<std::uint16_t>(c.word + len)}) >= 0) ++len;
            if (len > bestLen) bestLen = len, best = c;
        }
        if (bestLen < kCopyRunMin) {
            ++k;
            continue;
        }
        for (std::size_t i = 0; i < bestLen; ++i) pinned[k + i] = at(k + i, CopyCand{best.element, static_cast<std::uint16_t>(best.word + i)});
        k += bestLen;
    }
}

// rhix GX-RHI-MEM-SPANS: the memory a PS build reads, one span per (pointer register, second-level offset) instead of one
// guest read per element and dword (each a mapping lookup, the device's GPU-write flush hook and a copy: prof30 BuildFs was
// 14 % of NativeDraw; rhix boot: ps-build 15.6 us per base draw). `needs` lists the spans: (reg, via, dwords from the
// span start); a span that cannot be read whole is left to per-read access (`Read` of each run).
struct MemSpans {
    struct Span {
        std::uint16_t reg = 0, via = kNoVia;
        std::uint32_t dwords = 0;
        bool tried = false, ok = false;
        std::uint64_t base = 0;
        std::vector<std::uint32_t> words;
    };
    std::vector<Span> spans;
    void Reset() {
        for (auto& sp : spans) sp.dwords = 0, sp.tried = sp.ok = false;
        used = 0;
    }
    void Need(std::uint16_t reg, std::uint16_t via, std::uint32_t dwords) {
        if (via != kNoVia) Need(reg, kNoVia, static_cast<std::uint32_t>(via) + 2);  // the second-level pointer itself
        for (std::size_t i = 0; i < used; ++i)
            if (spans[i].reg == reg && spans[i].via == via) {
                spans[i].dwords = std::max(spans[i].dwords, dwords);
                return;
            }
        if (used == spans.size()) spans.emplace_back();
        auto& sp = spans[used++];
        sp.reg = reg, sp.via = via, sp.dwords = dwords, sp.tried = sp.ok = false;
    }
    // [c + offset, + n) of this draw from the spans (true), else through `read` at MemAddress (the per-read path)
    template <typename Read>
    bool Get(const MemCand& c, std::uint32_t offset, std::uint32_t* out, std::size_t n, const ValueTable& t, Read&& read) {
        Span* sp = find(c.reg, c.via);
        if (sp != nullptr) {
            fill(*sp, t, read);
            if (sp->ok && std::size_t(c.offset) + offset + n <= sp->words.size()) {
                std::memcpy(out, sp->words.data() + c.offset + offset, n * 4);
                return true;
            }
        }
        const auto address = MemAddress(c, t, read);
        return address && read(*address + std::uint64_t(offset) * 4u, out, n);
    }

private:
    std::size_t used = 0;
    Span* find(std::uint16_t reg, std::uint16_t via) {
        for (std::size_t i = 0; i < used; ++i)
            if (spans[i].reg == reg && spans[i].via == via) return &spans[i];
        return nullptr;
    }
    template <typename Read>
    void fill(Span& sp, const ValueTable& t, Read&& read) {
        if (sp.tried) return;
        sp.tried = true;
        std::optional<std::uint64_t> base;
        if (sp.via == kNoVia) {
            base = PointerOf(t, sp.reg);
        } else if (Span* first = find(sp.reg, kNoVia)) {
            fill(*first, t, read);
            if (first->ok && std::size_t(sp.via) + 2 <= first->words.size()) {
                const auto p = Address48(first->words[sp.via], first->words[sp.via + 1u]);
                if (p != 0 && (p & 3u) == 0) base = p;
            }
        }
        if (!base) return;
        sp.base = *base;
        sp.words.resize(sp.dwords);
        sp.ok = sp.dwords != 0 && read(sp.base, sp.words.data(), sp.dwords);
    }
};

// ---- P3e: does a record belong to a draw packet? (RhiShadow.cpp PeekRecord) ----
// The record's VS / PS code (Agc::Shader::code) against the packet's program registers as DecodeGraphicsPrograms reads
// them: SPI_SHADER_PGM_LO/HI vertex 0xc8/0xc9, pixel 0x008/0x009, address = LO << 8 | HI[7:0] << 40, inside the
// registered code (ProgramSnapshot accepts an address within it). Absent or zero registers do not count against it.
inline bool RecordMatchesPrograms(const Aps5RhiDraw& d, const std::uint32_t* sh, const ShPresentWords& present) {
    const auto has = [&](int r) { return ((present[static_cast<std::size_t>(r) >> 6] >> (r & 63)) & 1u) != 0; };
    const auto pgm = [&](int base) -> std::optional<std::uint64_t> {
        if (!has(base)) return std::nullopt;
        const std::uint32_t hi = has(base + 1) ? sh[base + 1] : 0u;
        if ((hi & ~0xffu) != 0) return std::nullopt;
        const std::uint64_t a = (std::uint64_t(sh[base]) << 8) | (std::uint64_t(hi) << 40);
        return a != 0 ? std::optional<std::uint64_t>(a) : std::nullopt;
    };
    const auto within = [](std::uint64_t a, std::uint64_t code) { return a >= code && a - code < 0x1000; };
    if (d.vsCode != 0)
        if (const auto a = pgm(0xc8); a && !within(*a, d.vsCode)) return false;
    if (d.psCode != 0)
        if (const auto a = pgm(0x008); a && !within(*a, d.psCode)) return false;
    return true;
}
inline bool RecordMatchesPrograms(const Aps5RhiDraw& d, const std::uint32_t* sh, const std::bitset<kShRegs>& present) { return RecordMatchesPrograms(d, sh, PresentWords(present)); }

// ---- pass context keys ----
// Byte-wise signature of plain values (no struct padding: each field is appended on its own).
// P3i: one multiply per value of at most 8 bytes (P3h hashed byte by byte: TargetSig alone was 0.8 % of the CP thread,
// run twice per PM4 draw of the class, and FfRegKey hashed 64 registers per recorded packet). Only compared in-process.
struct Sig {
    std::uint64_t h = 0xcbf29ce484222325ull;
    void Mix(std::uint64_t x) {
        h = (h ^ x) * 0x9fb21c651e98df25ull;
        h ^= h >> 32;
    }
    template <typename T>
    Sig& operator<<(const T& v) {
        if constexpr (sizeof(T) <= 8) {
            std::uint64_t x = 0;
            std::memcpy(&x, &v, sizeof(T));
            Mix(x ^ (std::uint64_t(sizeof(T)) << 59));
        } else {
            unsigned char b[sizeof(T)];
            std::memcpy(b, &v, sizeof(T));
            for (std::size_t o = 0; o < sizeof(T); o += 8) {
                std::uint64_t x = 0;
                std::memcpy(&x, b + o, std::min<std::size_t>(8, sizeof(T) - o));
                Mix(x);
            }
        }
        return *this;
    }
};
// The fixed-function state SetFixedFunction encodes from the plan (plus the topology), field by field. P3e: a context
// check compares these fields and names the ones that changed; fields that cannot change what the draw does are left
// at their defaults (benign differences): the blend colour unless an enabled blend of a written attachment uses a
// constant factor, the stencil references without a stencil test, the depth bounds without the bounds test, every
// depth-stencil field without a depth target. (P3d hashed all of them.)
struct FfFields {
    std::array<double, 6> viewport{};
    std::array<std::uint32_t, 4> scissor{};
    std::uint32_t winding = 0, depthClip = 0;
    std::array<float, 4> blendColor{};
    std::uint32_t depthFormat = 0;
    std::uint64_t depthStencil = 0;
    std::uint32_t stencilFront = 0, stencilBack = 0;
    std::uint32_t boundsTest = 0;
    float boundsMin = 0.0f, boundsMax = 1.0f;
    std::uint64_t passes = 0;
    std::uint32_t cull = 0;
    float biasConstant = 0.0f, biasSlope = 0.0f, biasClamp = 0.0f;
    std::uint32_t primitive = 0;
    bool operator==(const FfFields&) const = default;
};
inline bool UsesConstantBlend(const BlendInput& b) {
    const auto constant = [](std::uint32_t f) { return f >= Vk::BLEND_FACTOR_CONSTANT_COLOR && f <= Vk::BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; };
    return b.enable && b.writeMask != 0 && (constant(b.srcColor) || constant(b.dstColor) || constant(b.srcAlpha) || constant(b.dstAlpha));
}
inline FfFields FixedFunctionFields(const DrawPlan& plan, Mtl::PrimitiveType primitive) {
    FfFields f;
    f.viewport = {plan.viewport.originX, plan.viewport.originY, plan.viewport.width, plan.viewport.height, plan.viewport.znear, plan.viewport.zfar};
    f.scissor = {plan.scissor.x, plan.scissor.y, plan.scissor.width, plan.scissor.height};
    f.winding = static_cast<std::uint32_t>(plan.winding);
    f.depthClip = static_cast<std::uint32_t>(plan.depthClip);
    bool constantBlend = false;
    for (const auto& pass : plan.passes)
        for (std::size_t slot = 0; slot < pass.blends.size(); ++slot)
            constantBlend = constantBlend || (plan.colorFormats[slot] != 0 && UsesConstantBlend(pass.blends[slot]));
    if (constantBlend) f.blendColor = plan.blendColor;
    f.depthFormat = static_cast<std::uint32_t>(plan.depthFormat.depthFormat);
    if (plan.depthFormat.depthFormat != Mtl::PixelFormatInvalid) {
        f.depthStencil = MakeDepthStencilKey(plan.depthStencil).hash;
        if (plan.depthStencil.stencilTest) {
            f.stencilFront = plan.stencilFrontReference;
            f.stencilBack = plan.stencilBackReference;
        }
        if (plan.depthBoundsTest) {
            f.boundsTest = 1;
            f.boundsMin = plan.depthBounds.minBound;
            f.boundsMax = plan.depthBounds.maxBound;
        }
    }
    f.passes = plan.passes.size();
    if (!plan.passes.empty()) {
        f.cull = static_cast<std::uint32_t>(plan.passes[0].cull);
        f.biasConstant = plan.passes[0].bias.encoderConstant;
        f.biasSlope = plan.passes[0].bias.slopeScale;
        f.biasClamp = plan.passes[0].bias.clamp;
    }
    f.primitive = static_cast<std::uint32_t>(primitive);
    return f;
}
// Byte-wise signature of the fields (no struct padding: each field is appended on its own).
inline std::uint64_t FixedFunctionSig(const FfFields& f) {
    Sig s;
    for (const auto v : f.viewport) s << v;
    for (const auto v : f.scissor) s << v;
    s << f.winding << f.depthClip;
    for (const auto v : f.blendColor) s << v;
    s << f.depthFormat << f.depthStencil << f.stencilFront << f.stencilBack << f.boundsTest << f.boundsMin << f.boundsMax;
    s << f.passes << f.cull << f.biasConstant << f.biasSlope << f.biasClamp << f.primitive;
    return s.h;
}
inline std::uint64_t FixedFunctionSig(const DrawPlan& plan, Mtl::PrimitiveType primitive) { return FixedFunctionSig(FixedFunctionFields(plan, primitive)); }
// The fields that differ, with both values ("viewport [0 0 1280 720 0 1] -> [..]; cull 2 -> 0").
inline std::string DiffFixedFunction(const FfFields& a, const FfFields& b) {
    std::string out;
    char t[200];
    const auto add = [&out](const char* text) {
        if (!out.empty()) out += "; ";
        out += text;
    };
    if (a.viewport != b.viewport) {
        std::snprintf(t, sizeof t, "viewport [%g %g %g %g %g %g] -> [%g %g %g %g %g %g]", a.viewport[0], a.viewport[1], a.viewport[2], a.viewport[3], a.viewport[4], a.viewport[5],
                      b.viewport[0], b.viewport[1], b.viewport[2], b.viewport[3], b.viewport[4], b.viewport[5]);
        add(t);
    }
    if (a.scissor != b.scissor) {
        std::snprintf(t, sizeof t, "scissor [%u %u %u %u] -> [%u %u %u %u]", a.scissor[0], a.scissor[1], a.scissor[2], a.scissor[3], b.scissor[0], b.scissor[1], b.scissor[2], b.scissor[3]);
        add(t);
    }
    if (a.winding != b.winding) { std::snprintf(t, sizeof t, "winding %u -> %u", a.winding, b.winding); add(t); }
    if (a.depthClip != b.depthClip) { std::snprintf(t, sizeof t, "depth clip %u -> %u", a.depthClip, b.depthClip); add(t); }
    if (a.blendColor != b.blendColor) {
        std::snprintf(t, sizeof t, "blend colour [%g %g %g %g] -> [%g %g %g %g]", a.blendColor[0], a.blendColor[1], a.blendColor[2], a.blendColor[3], b.blendColor[0], b.blendColor[1], b.blendColor[2],
                      b.blendColor[3]);
        add(t);
    }
    if (a.depthFormat != b.depthFormat) { std::snprintf(t, sizeof t, "depth format %u -> %u", a.depthFormat, b.depthFormat); add(t); }
    if (a.depthStencil != b.depthStencil) {
        std::snprintf(t, sizeof t, "depth-stencil state %016llx -> %016llx", static_cast<unsigned long long>(a.depthStencil), static_cast<unsigned long long>(b.depthStencil));
        add(t);
    }
    if (a.stencilFront != b.stencilFront || a.stencilBack != b.stencilBack) {
        std::snprintf(t, sizeof t, "stencil refs %u/%u -> %u/%u", a.stencilFront, a.stencilBack, b.stencilFront, b.stencilBack);
        add(t);
    }
    if (a.boundsTest != b.boundsTest || a.boundsMin != b.boundsMin || a.boundsMax != b.boundsMax) {
        std::snprintf(t, sizeof t, "depth bounds %u [%g %g] -> %u [%g %g]", a.boundsTest, a.boundsMin, a.boundsMax, b.boundsTest, b.boundsMin, b.boundsMax);
        add(t);
    }
    if (a.passes != b.passes) { std::snprintf(t, sizeof t, "recordings %llu -> %llu", static_cast<unsigned long long>(a.passes), static_cast<unsigned long long>(b.passes)); add(t); }
    if (a.cull != b.cull) { std::snprintf(t, sizeof t, "cull %u -> %u", a.cull, b.cull); add(t); }
    if (a.biasConstant != b.biasConstant || a.biasSlope != b.biasSlope || a.biasClamp != b.biasClamp) {
        std::snprintf(t, sizeof t, "depth bias [%g %g %g] -> [%g %g %g]", a.biasConstant, a.biasSlope, a.biasClamp, b.biasConstant, b.biasSlope, b.biasClamp);
        add(t);
    }
    if (a.primitive != b.primitive) { std::snprintf(t, sizeof t, "topology %u -> %u", a.primitive, b.primitive); add(t); }
    return out;
}

// ---- P3e: the CP context registers the fixed-function state is decoded from ----
// The PM4 path decodes a draw's fixed-function state (AnyPS5 Graphics State.cpp decodeDepth / decodeDepthBias /
// the raster, viewport, scissor and blend decode) from these context registers (offsets from 0xa000) plus the targets
// (TargetSig) and the topology (the RHI PSO). P3d keyed contexts by the RHI's view of that state (the values of four
// RHI state commands), which misses state the AgcRHI programs on its own: above all DB_RENDER_CONTROL, whose clear
// bits make the decode force depth ALWAYS / write / no bounds / no bias and the viewport depth range to the clear
// value for the pass's first draw. That draw and the later draws of the same PSO shared a context, so its state
// alternated every frame: "changed (fixed-function state)" twice, then unstable (6977 fallbacks per 10 s in rhiab-1).
// Keying by the registers themselves makes the context key what the decode reads. A register enters the key only
// where the decode reads it (stencil with the stencil test, bounds with the bounds test, bias with a bias enable, blend
// constants with an enabled blend, a colour slot's registers with an export into it), so stale state of disabled
// features does not split keys.
inline constexpr std::array<std::uint16_t, 64> kFfRegs = {
    0x000, 0x002, 0x008, 0x009, 0x00c, 0x00d, 0x010, 0x011,               // DB_RENDER_CONTROL, DB_DEPTH_VIEW, bounds, screen scissor, Z/stencil info
    0x081, 0x082, 0x08e, 0x08f, 0x090, 0x091, 0x094, 0x095,               // window scissor, CB_TARGET_MASK, CB_SHADER_MASK, generic / viewport scissor
    0x105, 0x106, 0x107, 0x108, 0x10b, 0x10c, 0x10d, 0x10f,               // blend constants, stencil control / ref masks, PA_CL_VPORT_XSCALE
    0x110, 0x111, 0x112, 0x113, 0x114, 0x200, 0x202, 0x204,               // viewport transform, DB_DEPTH_CONTROL, CB_COLOR_CONTROL, PA_CL_CLIP_CNTL
    0x205, 0x292, 0x2de, 0x2df, 0x2e0, 0x2e1, 0x2e2, 0x2e3,               // PA_SU_SC_MODE_CNTL, PA_SC_MODE_CNTL_0, depth bias format / clamp / scales
    0x1e0, 0x1e1, 0x1e2, 0x1e3, 0x1e4, 0x1e5, 0x1e6, 0x1e7,               // CB_BLEND0..7_CONTROL
    0x31c, 0x32b, 0x33a, 0x349, 0x358, 0x367, 0x376, 0x385,               // CB_COLOR0..7_INFO (blend bypass)
    0x31d, 0x32c, 0x33b, 0x34a, 0x359, 0x368, 0x377, 0x386,               // CB_COLOR0..7_ATTRIB (opaque destination)
};
inline constexpr std::size_t kFfRegCount = kFfRegs.size();
struct FfRegs {
    std::array<std::uint32_t, kFfRegCount> v{};
    std::bitset<kFfRegCount> present;  // the register was written (an unset one reads as absent)
    std::bitset<kFfRegCount> used;     // the decode reads it for this state (FfRegKey)
    std::uint64_t key = 0;
    bool valid = false;
};
constexpr int FfRegIndex(std::uint16_t offset) {
    for (std::size_t i = 0; i < kFfRegCount; ++i)
        if (kFfRegs[i] == offset) return static_cast<int>(i);
    return -1;
}
// P3i: the rule under which the decode reads each register, as compile-time masks over kFfRegs (P3h classified the 64
// registers one by one on every recorded packet and searched kFfRegs linearly for each of ~40 reads)
enum class FfRule : int { Always, Bounds, Stencil, ViewportScissor, Exports, Bias, Slot, BlendConstants };
constexpr FfRule FfRuleOf(std::uint16_t o) {
    if (o == 0x008 || o == 0x009) return FfRule::Bounds;                          // depth bounds
    if (o == 0x10b || o == 0x10c || o == 0x10d) return FfRule::Stencil;           // stencil
    if (o == 0x094 || o == 0x095) return FfRule::ViewportScissor;                 // viewport scissor enable
    if (o == 0x08e || o == 0x202) return FfRule::Exports;                         // target mask / colour control: with exports
    if (o >= 0x2de && o <= 0x2e3) return FfRule::Bias;                            // poly offset enables
    if ((o >= 0x1e0 && o <= 0x1e7) || o >= 0x31c) return FfRule::Slot;           // a colour slot: only with an export into it
    if (o >= 0x105 && o <= 0x108) return FfRule::BlendConstants;                  // blend constants: with an enabled blend
    return FfRule::Always;
}
constexpr std::uint32_t FfSlotOf(std::uint16_t o) { return o <= 0x1e7 ? o - 0x1e0u : (o - 0x31cu) / 0xfu; }
constexpr std::uint64_t FfRuleMask(FfRule rule, int slot = -1) {
    std::uint64_t m = 0;
    for (std::size_t i = 0; i < kFfRegCount; ++i)
        if (FfRuleOf(kFfRegs[i]) == rule && (slot < 0 || FfSlotOf(kFfRegs[i]) == static_cast<std::uint32_t>(slot))) m |= 1ull << i;
    return m;
}
static_assert(kFfRegCount == 64, "the rule masks are 64-bit");
inline constexpr std::array<std::uint64_t, 8> kFfSlotMasks = {FfRuleMask(FfRule::Slot, 0), FfRuleMask(FfRule::Slot, 1), FfRuleMask(FfRule::Slot, 2), FfRuleMask(FfRule::Slot, 3),
                                                              FfRuleMask(FfRule::Slot, 4), FfRuleMask(FfRule::Slot, 5), FfRuleMask(FfRule::Slot, 6), FfRuleMask(FfRule::Slot, 7)};
// Marks the registers the decode reads and hashes them (offset, presence, value).
inline void FfRegKey(FfRegs& r) {
    const auto atIndex = [&r](int i) -> std::uint32_t { return i >= 0 && r.present[static_cast<std::size_t>(i)] ? r.v[static_cast<std::size_t>(i)] : 0u; };
    constexpr int iDepth = FfRegIndex(0x200), iRaster = FfRegIndex(0x205), iTarget = FfRegIndex(0x08e), iShader = FfRegIndex(0x08f), iMode = FfRegIndex(0x292), iBlend0 = FfRegIndex(0x1e0);
    static_assert(iDepth >= 0 && iRaster >= 0 && iTarget >= 0 && iShader >= 0 && iMode >= 0 && iBlend0 >= 0 && iBlend0 + 7 < static_cast<int>(kFfRegCount));
    static_assert(FfRegIndex(0x1e7) == iBlend0 + 7, "CB_BLEND0..7_CONTROL are adjacent in kFfRegs");
    constexpr std::uint64_t always = FfRuleMask(FfRule::Always), bounds = FfRuleMask(FfRule::Bounds), stencil = FfRuleMask(FfRule::Stencil), vpScissor = FfRuleMask(FfRule::ViewportScissor),
                            exports = FfRuleMask(FfRule::Exports), bias = FfRuleMask(FfRule::Bias), blendConstants = FfRuleMask(FfRule::BlendConstants);
    const std::uint32_t depthControl = atIndex(iDepth), raster = atIndex(iRaster), targetMask = atIndex(iTarget), shaderMask = atIndex(iShader), modeCntl = atIndex(iMode);
    std::uint64_t used = always;
    if ((depthControl & 8u) != 0) used |= bounds;
    if ((depthControl & 1u) != 0) used |= stencil;
    if ((modeCntl & 2u) != 0) used |= vpScissor;
    if (shaderMask != 0) used |= exports;
    if ((raster & 0x1800u) != 0) used |= bias;
    bool anyConstantBlend = false;
    for (std::uint32_t slot = 0; slot < 8; ++slot) {
        if (((shaderMask >> (4u * slot)) & 0xfu) == 0 || ((targetMask >> (4u * slot)) & 0xfu) == 0) continue;
        used |= kFfSlotMasks[slot];
        if (((atIndex(iBlend0 + static_cast<int>(slot)) >> 30u) & 1u) != 0) anyConstantBlend = true;
    }
    if (anyConstantBlend) used |= blendConstants;
    r.used = std::bitset<kFfRegCount>(used);
    // (P3i: one mix per used register: offset, presence and value in one word)
    Sig s;
    for (std::uint64_t m = used; m != 0; m &= m - 1) {
        const auto i = static_cast<std::size_t>(__builtin_ctzll(m));
        const bool present = r.present[i];
        s.Mix(std::uint64_t(kFfRegs[i]) | (std::uint64_t(present) << 16) | (present ? std::uint64_t(r.v[i]) << 32 : 0ull));
    }
    r.key = s.h;
    r.valid = true;
}
// The used registers whose presence or value differs ("0x10f 0x44200000 -> 0x44a00000, 0x000 absent -> 0x1").
inline std::string DiffFfRegs(const FfRegs& a, const FfRegs& b, std::uint64_t* mask = nullptr) {
    std::string out;
    char t[64];
    for (std::size_t i = 0; i < kFfRegCount; ++i) {
        if (!a.used.test(i) && !b.used.test(i)) continue;
        const bool pa = a.present.test(i) && a.used.test(i), pb = b.present.test(i) && b.used.test(i);
        if (pa == pb && (!pa || a.v[i] == b.v[i])) continue;
        if (mask != nullptr && i < 64) *mask |= 1ull << i;
        char x[16], y[16];
        if (pa) std::snprintf(x, sizeof x, "0x%x", a.v[i]); else std::snprintf(x, sizeof x, "-");
        if (pb) std::snprintf(y, sizeof y, "0x%x", b.v[i]); else std::snprintf(y, sizeof y, "-");
        std::snprintf(t, sizeof t, "%s0x%03x %s -> %s", out.empty() ? "" : ", ", kFfRegs[i], x, y);
        out += t;
    }
    return out;
}

// ---- GX-RHI-PGM-PICK: the variant a native draw of a key with several variant recipes uses, from the packet's programs ----
// One RHI key (PSO + strides + shader code) is drawn with several variants. prof30: pso 0x70e0e3ae80 (no PS in the RHI
// PSO, psCode 0) drew PS 65a171a7 (no resources, 30k draws per 10 s) and, earlier, PS 2cf33638 (19 elements). The
// variant without PS elements can never refuse a PS build, so the P3g / P3h pick stayed ambiguous for every draw and all
// of them went to PM4 (31k ambiguous picks per 10 s, 20 % of all draws). The programs the PM4 decode binds are a function
// of the packet's registers (AnyPS5 DecodeGraphicsPrograms: the pixel program at SPI_SHADER_PGM_LO/HI_PS 0x008/0x009,
// the null pixel program for a null address or a skipped pixel stage, the vertex program at 0x0c8/0x0c9). Their
// signature, recorded per variant recipe on its PM4 draws, names the variant: a signature only one recipe of the key has
// drawn picks that recipe. Same evidence as a key's only variant (P3g picks that one unchecked); the selection check on
// every PM4 draw of the key still compares the pick with the variant the PM4 path bound (a wrong one makes the key
// PM4-only).
inline constexpr std::array<std::uint16_t, 4> kProgramRegs = {0x008, 0x009, 0x0c8, 0x0c9};
// The context registers AnyPS5 PixelProgramSkipped reads besides CB_TARGET_MASK / CB_SHADER_MASK (kFfRegs):
// SPI_SHADER_Z_FORMAT and DB_SHADER_CONTROL (the packet loop hands them over: RhiShadow SetPacketProgramRegisters).
inline constexpr std::array<std::uint16_t, 2> kPixelSkipRegs = {0x1c4, 0x203};
struct PixelSkipRegs {
    std::array<std::uint32_t, kPixelSkipRegs.size()> v{};
    std::array<bool, kPixelSkipRegs.size()> present{};
    bool valid = false;  // handed over for this packet
};
// AnyPS5 Graphics State.cpp PixelProgramSkipped: no pixel program address, or no export into a written target with no
// depth export and no pixel-stage side effect (DB_SHADER_CONTROL & PixelStageRunsMask). The decode then binds the null
// pixel program whatever the address. -1: not decidable (registers not handed over).
inline constexpr std::uint32_t kPixelStageRunsMask = 0x00020747u;
inline int PixelSkipped(const std::uint32_t* sh, const ShPresentWords& present, const FfRegs& ff, const PixelSkipRegs& px) {
    const auto has = [&](int r) { return ((present[static_cast<std::size_t>(r) >> 6] >> (r & 63)) & 1u) != 0; };
    if ((!has(0x008) || sh[0x008] == 0) && (!has(0x009) || sh[0x009] == 0)) return 1;
    constexpr int iTarget = FfRegIndex(0x08e), iShader = FfRegIndex(0x08f);
    static_assert(iTarget >= 0 && iShader >= 0);
    if (!ff.valid || !px.valid) return -1;
    if (!ff.present.test(iTarget) || !ff.present.test(iShader) || !px.present[0] || !px.present[1]) return 0;
    return (ff.v[iTarget] & ff.v[iShader]) == 0 && px.v[0] == 0 && (px.v[1] & kPixelStageRunsMask) == 0 ? 1 : 0;
}
// The signature: the pixel and vertex program addresses (with presence) and the pixel-skip outcome; a skipped pixel
// stage ignores the pixel address (the null program either way).
inline std::uint64_t ProgramSig(const std::uint32_t* sh, const ShPresentWords& present, const FfRegs& ff, const PixelSkipRegs& px = {}) {
    Sig s;
    const int skipped = PixelSkipped(sh, present, ff, px);
    for (const auto r : kProgramRegs) {
        if (skipped == 1 && r < 0x0c8) continue;
        const bool p = ((present[r >> 6] >> (r & 63)) & 1u) != 0;
        s.Mix(std::uint64_t(r) | (std::uint64_t(p) << 16) | (p ? std::uint64_t(sh[r]) << 32 : 0ull));
    }
    s.Mix(static_cast<std::uint64_t>(skipped + 2));
    if (skipped < 0 && ff.valid) {  // undecided: at least the export-mask half of the test
        constexpr int iTarget = FfRegIndex(0x08e), iShader = FfRegIndex(0x08f);
        const bool masks = ff.present.test(iTarget) && ff.present.test(iShader);
        s.Mix(!masks ? 5u : (ff.v[iTarget] & ff.v[iShader]) == 0 ? 6u : 7u);
    }
    return s.h;
}
struct ProgramSigSet {
    static constexpr std::size_t kMax = 32;
    std::vector<std::uint64_t> sigs;
    bool overflow = false;  // more signatures than kMax: may hold any (never excluded by a pick)
    void Insert(std::uint64_t sig) {
        if (std::find(sigs.begin(), sigs.end(), sig) != sigs.end()) return;
        if (sigs.size() >= kMax) {
            overflow = true;
            return;
        }
        sigs.push_back(sig);
    }
    // 0: never drew it, 1: drew it, 2: cannot tell (overflowed)
    std::uint8_t Has(std::uint64_t sig) const { return std::find(sigs.begin(), sigs.end(), sig) != sigs.end() ? 1 : overflow ? 2 : 0; }
};
// has[i]: ProgramSigSet::Has of variant recipe i. The one recipe that drew the signature while no other can have
// (>= 0); kPgmUnknown when none drew it and none can have (the PM4 path draws it and records it); kPgmSeveral when more
// than one did or may have (an overflowed set is never the evidence for a pick, and never excluded).
inline constexpr int kPgmUnknown = -3, kPgmSeveral = -4;
inline int PickByProgram(std::span<const std::uint8_t> has) {
    int pick = kPgmUnknown, candidates = 0;
    bool maybe = false;
    for (std::size_t i = 0; i < has.size(); ++i) {
        if (has[i] == 0) continue;
        ++candidates;
        if (has[i] == 2) maybe = true;
        else pick = static_cast<int>(i);
    }
    if (candidates == 0) return kPgmUnknown;
    return candidates == 1 && !maybe ? pick : kPgmSeveral;
}

// ---- GX-RHI-VB-CANDS: which RHI stream feeds each Metal vertex buffer slot of a context ----
// P3d stored, per slot, the FIRST stream whose base equals the binding's guest address and called any other first match
// a "vertex stream map" change (prof30: 851 bad checks and 11.3k "unstable" fallbacks per 10 s, all on the stream map,
// keys with stride-0 / shared-buffer streams, e.g. pso 0x70e132e100 strides [12,4,8,0,16]). Two streams with one base in
// the learn draw made the first one the source; a later draw whose bases differed then "changed" the map. A binding may
// also start past its stream's base (an attribute V# with an offset inside the vertex): the PM4 layout binds the
// attribute's V# base, which no stream equalled (the context was unusable). Now every stream is a candidate whose base
// equals the binding address or lies below it within one stride (delta = the offset), and each check keeps the candidates
// with the same delta (as LearnDw keeps the table entries that held a dword): a change is a slot left without a
// candidate. A native draw takes the candidates' address when they agree, else it falls back (the PM4 draw's full
// context check then drops the wrong ones).
struct VbSlot {
    std::uint32_t slot = 0;
    std::array<std::int32_t, APS5_RHI_MAX_STREAMS> delta;  // per RHI stream: binding address - stream base (-1: not this stream)
    VbSlot() { delta.fill(-1); }
    bool any() const {
        for (const auto x : delta)
            if (x >= 0) return true;
        return false;
    }
    bool operator==(const VbSlot&) const = default;
};
inline VbSlot VbCandidates(const Aps5RhiDraw& d, std::uint32_t slot, std::uint64_t address) {
    VbSlot s;
    s.slot = slot;
    const std::uint32_t n = std::min<std::uint32_t>(d.nStreams, APS5_RHI_MAX_STREAMS);
    for (std::uint32_t j = 0; j < n; ++j) {
        const auto& st = d.streams[j];
        if (st.va == 0 || address < st.va) continue;
        const std::uint64_t off = address - st.va;
        if (off < std::max<std::uint32_t>(st.stride, 1u) && off <= 0x7fffffffu) s.delta[j] = static_cast<std::int32_t>(off);
    }
    return s;
}
// Keeps, per slot, the candidates `now` agrees with. False (stored unchanged) when the slot lists differ or a slot would
// be left without a candidate (a real change).
inline bool IntersectVbSlots(std::vector<VbSlot>& stored, const std::vector<VbSlot>& now, bool* refined = nullptr) {
    if (stored.size() != now.size()) return false;
    for (std::size_t i = 0; i < stored.size(); ++i) {
        if (stored[i].slot != now[i].slot) return false;
        bool any = false;
        for (std::size_t j = 0; j < APS5_RHI_MAX_STREAMS; ++j) any = any || (stored[i].delta[j] >= 0 && stored[i].delta[j] == now[i].delta[j]);
        if (!any) return false;
    }
    for (std::size_t i = 0; i < stored.size(); ++i)
        for (std::size_t j = 0; j < APS5_RHI_MAX_STREAMS; ++j)
            if (stored[i].delta[j] != now[i].delta[j] && stored[i].delta[j] >= 0) {
                stored[i].delta[j] = -1;
                if (refined != nullptr) *refined = true;
            }
    return true;
}
// The binding address of slot `s` in this draw, and `end`: the largest V# extent (base + stride x records, at least 16
// bytes) of the candidates (whichever of them is the real stream, its reads are inside); nullopt when the candidates
// disagree or one is not a live stream of the record.
inline std::optional<std::uint64_t> ResolveVbSlot(const VbSlot& s, const Aps5RhiDraw& d, std::uint64_t& end) {
    std::optional<std::uint64_t> address;
    const std::uint32_t n = std::min<std::uint32_t>(d.nStreams, APS5_RHI_MAX_STREAMS);
    end = 0;
    for (std::uint32_t j = 0; j < APS5_RHI_MAX_STREAMS; ++j) {
        if (s.delta[j] < 0) continue;
        if (j >= n || d.streams[j].va == 0) return std::nullopt;
        const auto& st = d.streams[j];
        const std::uint64_t a = st.va + static_cast<std::uint64_t>(s.delta[j]);
        if (address && *address != a) return std::nullopt;
        address = a;
        end = std::max<std::uint64_t>(end, st.va + std::max<std::uint64_t>(std::uint64_t(st.stride) * st.records, 16));
    }
    return address;
}

// The attachments a target plan renders into (clears and expands excluded: the continuation drops them).
inline std::uint64_t TargetSig(const RenderTargetPlan& p) {
    Sig s;
    const auto add = [&s](const std::optional<AttachmentPlan>& a) {
        s << a.has_value();
        if (!a) return;
        const auto& t = a->target;
        s << t.guestAddress << t.type << t.format << t.width << t.height << t.depth << t.mipCount << t.arrayLength << t.samples << a->level << a->slice << a->depthPlane;
    };
    for (const auto& c : p.colors) add(c);
    add(p.depth);
    add(p.stencil);
    s << p.packedDepthStencil << p.width << p.height << p.layers << p.samples;
    return s.h;
}

// GX-NOEFFECT-DRAW (VulkanDevice::Draw, storesTo) for a native draw: can it store to any attachment of the continuation
// plan? The same conservative rule as the PM4 path (colour write mask, depth write, stencil test with a write mask,
// metadata expands; the continuation carries no clears). The native class has no memory-writing stage (the recipe
// refuses VS guest-buffer stores and every other binding role, the eligible pixel stage binds nothing), so a draw
// without attachment stores that does not count into an occlusion query has no effect: the PM4 path retires it
// (GX-EARLY-RETIRE in the packet loop, or GX-NOEFFECT-DRAW in Draw) and the native path must too.
inline bool ContinuationStores(const DrawPlan& plan, const RenderTargetPlan& cont) {
    if (!cont.expand.empty()) return true;
    for (std::size_t slot = 0; slot < cont.colors.size(); ++slot) {
        if (!cont.colors[slot]) continue;
        if (cont.colors[slot]->clear) return true;
        for (const auto& pass : plan.passes)
            if (slot < pass.blends.size() && pass.blends[slot].writeMask != 0) return true;
    }
    const auto& ds = plan.depthStencil;
    const bool stencilStores = ds.stencilTest && ((ds.front.writeMask | ds.back.writeMask) & 0xffu) != 0;
    if (cont.depth && (cont.depth->clear || ds.depthWrite)) return true;
    if (cont.stencil && (cont.stencil->clear || stencilStores)) return true;
    return false;
}

// Pass instances the PM4 path has drawn into (RHI pass sequence number -> target signatures of its PM4 draws). A native
// draw continues the open pass (no clears / expands), so it needs a PM4 draw of the SAME pass instance before it
// (normally the pass's first draw), into the same attachments as its context. This also covers a first draw the PM4
// path retired early: its pending clear then stays with the next PM4 draw. The newest `capacity` passes are kept.
// P3f: every attachment set a PM4 draw of the instance used counts (up to kSigs), not only the last one. One RHI pass
// whose PSOs export to different colour slots has several target signatures; with "last PM4 draw only" each switch
// between them sent a draw to PM4 ("not-opened", 8530 per 10 s in rhi3e-1). Each set was opened (its clears applied) by
// a PM4 draw of this instance, which is exactly what the continuation needs.
class OpenedPasses {
public:
    static constexpr std::size_t kSigs = 8;
    explicit OpenedPasses(std::size_t capacity = 1024) : capacity(capacity) {}
    // true when `passSeq` is a pass instance not seen before
    bool Note(std::uint64_t passSeq, std::uint64_t targetSig) {
        auto [it, inserted] = passes.try_emplace(passSeq);
        auto& sigs = it->second;
        if (std::find(sigs.begin(), sigs.end(), targetSig) == sigs.end()) {
            if (sigs.size() >= kSigs) sigs.erase(sigs.begin());
            sigs.push_back(targetSig);
        }
        if (!inserted) return false;
        order.push_back(passSeq);
        if (order.size() > capacity) {
            passes.erase(order.front());
            order.pop_front();
        }
        return true;
    }
    bool Opened(std::uint64_t passSeq, std::uint64_t targetSig) const {
        const auto it = passes.find(passSeq);
        return it != passes.end() && std::find(it->second.begin(), it->second.end(), targetSig) != it->second.end();
    }
    bool Seen(std::uint64_t passSeq) const { return passes.find(passSeq) != passes.end(); }
    std::size_t Size() const { return passes.size(); }

private:
    std::size_t capacity;
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> passes;
    std::deque<std::uint64_t> order;
};

// ---- P3g: the vertex layout and the shader variant in the context key ----
// The PM4 vertex layout (DrawState.cpp PlanVertexLayout) orders the attribute bindings by (stride, step, guest address)
// and joins an attribute into the previous binding when its address is within one stride of it. So the Metal slot each
// RHI stream lands in, and the pipeline's vertex descriptor, follow the ORDER of the streams' addresses, which differs
// from mesh to mesh of one PSO. A context keyed without it changed "vertex stream map" / "pipeline" whenever two meshes
// of a pass had their streams in another address order (rhi3f gameplay: checks bad 1018 per 10 s, streams 410 and
// pipeline 608, and 5338 "unstable" fallbacks). This is that order as a value: the permutation of the streams sorted by
// (stride, address), whether each stream is null (address 0 or no records), and whether each sorted neighbour of equal
// stride lies within one stride (a possible join). It is computed from the RHI record on both sides (learn and native).
inline std::uint64_t StreamOrderSig(const Aps5RhiDraw& d) {
    const std::uint32_t n = std::min<std::uint32_t>(d.nStreams, APS5_RHI_MAX_STREAMS);
    std::array<std::uint8_t, APS5_RHI_MAX_STREAMS> order{};
    for (std::uint32_t i = 0; i < n; ++i) order[i] = static_cast<std::uint8_t>(i);
    std::stable_sort(order.begin(), order.begin() + n, [&](std::uint8_t a, std::uint8_t b) {
        const auto& x = d.streams[a];
        const auto& y = d.streams[b];
        if (x.stride != y.stride) return x.stride < y.stride;
        return x.va < y.va;
    });
    std::uint64_t h = 0x84222325cbf29ce4ull ^ n;
    for (std::uint32_t k = 0; k < n; ++k) {
        const auto& st = d.streams[order[k]];
        std::uint64_t v = order[k];
        if (st.va == 0 || st.records == 0) v |= 0x100;
        if (k > 0) {
            const auto& prev = d.streams[order[k - 1]];
            if (prev.stride == st.stride && st.stride != 0 && st.va >= prev.va && st.va - prev.va < st.stride) v |= 0x200;
        }
        h = (h ^ v) * 0x100000001b3ull;
        h ^= h >> 31;
    }
    return h;
}
// The variant pair a recipe and a context belong to: the VS (or mesh) and PS reflections the PM4 path bound (the
// manifest's variant objects live as long as the runtime). The same PSO is drawn with several PS variants (the recompiler
// specialises on the bound resources), and one recipe / context per PSO alternated between them ("variant" fallbacks
// 2292 per 10 s; recipes reset or disabled on "PS ... changed (constant while learning)").
inline std::uint64_t VariantId(const void* vs, const void* fs) {
    std::uint64_t h = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(vs)) * 0x9e3779b97f4a7c15ull;
    h ^= (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fs)) + 1) * 0xc2b2ae3d27d4eb4full;
    return h ^ (h >> 29);
}

// ---- P3h: the descriptor fields a stage's module is specialised on ----
// AnyPS5 Recompiler.cpp preparedBindingPlan keys the binding plan (and so the specialisation constants and the SPIR-V
// module, i.e. the Metal variant) on, per resource of the snapshot: a buffer's dword 1 & 0xffff0000, dword 3, presence
// (dword 2 != 0 and a non-zero base) with dword 0 & 3; an image's presence (dword 0 or dword 1 & 0xff), dword 1 & ~0xff
// and dwords 2..7; a sampler's 4 dwords. The base address (and a buffer's record count beyond presence) never selects a
// variant. `role`: 0 buffer (V#, 4 dwords), 1 image (T#, 8), 2 sampler (S#, 4), 3 other (shader data / flattened SRT:
// compared whole).
enum class DescKind : std::uint8_t { Buffer = 0, Image = 1, Sampler = 2, Other = 3 };
inline std::uint32_t BufferPresence(std::span<const std::uint32_t> w) {
    if (w.size() < 4) return 0;
    const bool present = w[2] != 0u && (w[0] != 0u || (w[1] & 0xffffu) != 0u);
    return present ? 4u | (w[0] & 3u) : 0u;
}
inline bool ImagePresent(std::span<const std::uint32_t> w) { return w.size() >= 2 && (w[0] != 0u || (w[1] & 0xffu) != 0u); }
// Whether two words of one element select the same specialisation (the fields above are equal).
inline bool SameSpecialisation(DescKind kind, std::span<const std::uint32_t> a, std::span<const std::uint32_t> b) {
    if (a.size() != b.size()) return false;
    switch (kind) {
        case DescKind::Buffer:
            return a.size() == 4 && (a[1] & 0xffff0000u) == (b[1] & 0xffff0000u) && a[3] == b[3] && BufferPresence(a) == BufferPresence(b);
        case DescKind::Image:
            if (a.size() != 8 || ImagePresent(a) != ImagePresent(b) || (a[1] & ~0xffu) != (b[1] & ~0xffu)) return false;
            return std::equal(a.begin() + 2, a.end(), b.begin() + 2);
        case DescKind::Sampler:
        case DescKind::Other:
            return std::equal(a.begin(), a.end(), b.begin());
    }
    return false;
}
// The selector of one element's specialisation fields, mixed into `h` (a draw's selector: every buffer, image and
// sampler element of the stage in binding order; shader data / SRT elements do not enter).
inline void MixSelector(std::uint64_t& h, DescKind kind, std::span<const std::uint32_t> w) {
    const auto mix = [&h](std::uint64_t v) {
        h = (h ^ v) * 0x9fb21c651e98df25ull;
        h ^= h >> 29;
    };
    mix(static_cast<std::uint64_t>(kind) + 1);
    switch (kind) {
        case DescKind::Buffer:
            if (w.size() == 4) {
                mix(w[1] & 0xffff0000u);
                mix(w[3]);
                mix(BufferPresence(w));
            }
            break;
        case DescKind::Image:
            if (w.size() == 8) {
                mix(ImagePresent(w) ? 1u : 0u);
                mix(w[1] & ~0xffu);
                for (std::size_t k = 2; k < 8; ++k) mix(w[k]);
            }
            break;
        case DescKind::Sampler:
            for (const auto x : w) mix(x);
            break;
        case DescKind::Other:
            break;
    }
}
// P3h: the native pick among a key's variant recipes by selectors (RhiShadow.cpp PickRecipe, when the P3g rule below is
// ambiguous). Per recipe i: builds[i] (0 its PS build refuses the draw, 1 accepts, 2 cannot tell), claims[i] (it accepts
// and its built words' selector is one the PM4 path drew with variant i), ready[i]. `ruledOut(i, j)`: recipe j cannot be
// this draw's variant given claimant i (j has i's element layout and builds the same selector, or cannot build but has
// never drawn that selector). The variant is a function of the specialisation fields (AnyPS5 preparedBindingPlan), so a
// selector drawn with variant i belongs to i. Returns the claimant when it is the only one, ready, and every other
// recipe refuses or is ruled out; kPickAmbiguous otherwise; kPickRefused when no recipe claims or accepts.
template <typename RuledOut>
int PickBySelector(std::span<const std::uint8_t> builds, std::span<const bool> claims, std::span<const bool> ready, RuledOut&& ruledOut) {
    constexpr int ambiguous = -2, refused = -1;
    int pick = -1;
    bool anyAccept = false;
    for (std::size_t i = 0; i < builds.size(); ++i) {
        if (builds[i] == 1) anyAccept = true;
        if (builds[i] == 1 && i < claims.size() && claims[i]) {
            if (pick >= 0) return ambiguous;  // two variants claim the draw
            pick = static_cast<int>(i);
        }
    }
    if (pick < 0) return anyAccept ? ambiguous : refused;
    const auto p = static_cast<std::size_t>(pick);
    if (p >= ready.size() || !ready[p]) return ambiguous;
    for (std::size_t j = 0; j < builds.size(); ++j) {
        if (j == p || builds[j] == 0) continue;
        if (!ruledOut(p, j)) return ambiguous;
    }
    return pick;
}

// P3g: the native pick among a key's variant recipes (RhiShadow.cpp PickRecipe). builds[i]: 0 recipe i's PS build refuses
// the draw, 1 accepts it, 2 cannot tell (not capable, disabled, no PS stage, never learned); ready[i]: recipe i is ready.
// Returns the index of the one recipe that accepts while every other refuses, if it is ready; kPickAmbiguous when a
// second one accepts, one cannot tell, or the accepting one still learns; kPickRefused when all refuse.
inline constexpr int kPickAmbiguous = -2, kPickRefused = -1;
inline int PickAmong(std::span<const std::uint8_t> builds, std::span<const bool> ready) {
    int pick = kPickRefused;
    for (std::size_t i = 0; i < builds.size(); ++i) {
        if (builds[i] == 0) continue;
        if (pick >= 0 || builds[i] == 2 || i >= ready.size() || !ready[i]) return kPickAmbiguous;
        pick = static_cast<int>(i);
    }
    return pick;
}

}  // namespace AgcDriver::Metal::RhiShadow

#endif
