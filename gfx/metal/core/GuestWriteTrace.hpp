// GX-ZEROPM4-TRACE: an env-gated ring of the writes this backend makes into guest memory, dumped when the driver
// rejects a command buffer (AGC driver: unsupported PM4 packet type: header 0x00000000 at DWORD 0).
// SPDX-License-Identifier: GPL-2.0-only
//
// Off (one getenv, then a branch) unless APS5_TRACE_ZEROPM4 is set:
//   APS5_TRACE_ZEROPM4=1        record every write below into a ring (APS5_TRACE_ZEROPM4_RING=<records>, default 262144) and,
//                               when Driver::validate rejects a submission, print "[zeropm4]" lines: where the zero
//                               dwords are (descriptor, child indirect buffer, REWIND tail), whether they are still zero
//                               after 1 / 10 / 100 ms (a read that came too early) and every recorded write that
//                               overlapped the range or its allocation, newest first, with the batch serial it was
//                               recorded in, whether that batch had completed, and which labels were recorded earlier in
//                               the same batch (a label the guest can see before the write lands).
//   APS5_TRACE_ZEROPM4=2        also one "[zp-submit]" line per submission and per REWIND tail (first 4000).
//   APS5_TRACE_ZEROPM4_WATCH=0xADDR+0xBYTES   print every recorded write overlapping that range as it happens
//                               ("[zp-live]"), for a pool known from APS5_TRACE_MEMORY=1 (map direct ... lines).
// Writers recorded (kind): rt-wb / depth-wb (render-target write-back, MetalTextures::writeBackTarget), storage-wb
// (storage image write-back after a dispatch), label-queue / label-imm (MetalRuntime::StoreLabel; every label, WRITE_DATA
// and DMA store up to 64 KiB goes through it), label-flush (the blit that publishes it; phase 1 = inside Submit after the
// write-backs, 2 = mid-batch because a later encoder touches the label's bytes, 0 = immediate), fill / copy-gpu
// (MetalRuntime::Fill / Copy), copy-cpu / memset-ff / sample-dump (MetalDevice CPU stores), cpu-write / cpu-writechanged
// (GuestMemory::Write / WriteChanged: every CP-side store), host-label (AgcDriverStoreGuestLabel), win-drop (a guest window
// dropped by a mapping change), submit / rewind-tail (the guest buffers the driver read), batch-submit / flush-targets
// (batch boundaries).
#ifndef ANYPS5_GFX_METAL_CORE_GUESTWRITETRACE_HPP
#define ANYPS5_GFX_METAL_CORE_GUESTWRITETRACE_HPP

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace AgcDriver::Metal::ZeroPm4 {

struct Record {
    std::uint64_t seq = 0;
    std::uint64_t ns = 0;      // steady clock, ns since the first record
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::uint64_t serial = 0;  // GPU batch the write was recorded in (0: a CPU store, already done)
    std::uint64_t pc = 0;      // host return address of the caller where the site records one (GuestMemory::Write)
    std::uint64_t tid = 0;
    std::uint32_t phase = 0;
    const char* kind = "";
};

struct State {
    std::mutex mutex;
    std::vector<Record> ring;
    std::uint64_t next = 0;
    std::atomic<std::uint64_t> open{0};
    std::atomic<std::uint64_t> completed{0};
    // Exposure census (every 2000 batches): a label the guest can see (recorded outside Submit's after-write-backs flush) ahead of a
    // render-target write-back that the same batch runs at its end.
    std::uint64_t curSerial = 0, labelsBefore = 0, batches = 0, exposedBatches = 0, exposedWriteBacks = 0, exposedBytes = 0;
    bool exposed = false;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

inline State& Shared() {
    static State state;
    return state;
}

inline unsigned Level() {
    static const unsigned level = [] {
        const char* e = std::getenv("APS5_TRACE_ZEROPM4");
        if (e == nullptr || *e == '\0' || (e[0] == '0' && e[1] == '\0')) return 0u;
        return e[0] == '2' ? 2u : 1u;
    }();
    return level;
}

inline bool Enabled() { return Level() != 0; }

inline std::size_t Capacity() {
    static const std::size_t n = [] {
        const char* e = std::getenv("APS5_TRACE_ZEROPM4_RING");
        const auto v = e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull;
        return static_cast<std::size_t>(v >= 1024 ? v : 262144);
    }();
    return n;
}

inline std::uint64_t ThreadId() {
    std::uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return id;
}

inline std::uint64_t NowNs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - Shared().start).count());
}

struct Watch {
    std::uint64_t begin = 0, end = 0;
};

inline const Watch& WatchRange() {
    static const Watch watch = [] {
        Watch w;
        if (const char* e = std::getenv("APS5_TRACE_ZEROPM4_WATCH")) {
            char* rest = nullptr;
            const auto base = std::strtoull(e, &rest, 0);
            if (rest != nullptr && *rest == '+') {
                const auto bytes = std::strtoull(rest + 1, nullptr, 0);
                w.begin = base;
                w.end = base + bytes;
            }
        }
        return w;
    }();
    return watch;
}

inline void PrintRecord(const char* tag, const Record& r, std::uint64_t nowNs, std::uint64_t completed) {
    const double ago = (static_cast<double>(nowNs) - static_cast<double>(r.ns)) / 1e6;
    std::fprintf(stderr, "[%s] #%llu -%.3fms tid %llu %-16s 0x%llx..0x%llx (%llu B) serial %llu%s phase %u pc 0x%llx\n", tag, static_cast<unsigned long long>(r.seq), ago,
                 static_cast<unsigned long long>(r.tid), r.kind, static_cast<unsigned long long>(r.begin), static_cast<unsigned long long>(r.end),
                 static_cast<unsigned long long>(r.end - r.begin), static_cast<unsigned long long>(r.serial),
                 r.serial == 0 ? " (cpu, done)" : r.serial <= completed ? " (batch completed)" : " (batch NOT completed)", r.phase, static_cast<unsigned long long>(r.pc));
}

// Records one write. serial = the open batch serial for GPU work recorded now, 0 for a CPU store.
inline void Note(const char* kind, std::uint64_t begin, std::uint64_t end, std::uint64_t serial = 0, std::uint32_t phase = 0, const void* pc = nullptr) {
    if (!Enabled()) return;
    auto& s = Shared();
    Record r;
    r.ns = NowNs();
    r.begin = begin;
    r.end = end;
    r.serial = serial;
    r.pc = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pc));
    r.tid = ThreadId();
    r.phase = phase;
    r.kind = kind;
    {
        std::lock_guard lock(s.mutex);
        if (s.ring.empty()) s.ring.resize(Capacity());
        r.seq = s.next++;
        s.ring[static_cast<std::size_t>(r.seq % s.ring.size())] = r;
        if (serial != 0 && serial != s.curSerial) {
            s.curSerial = serial;
            s.labelsBefore = 0;
            s.exposed = false;
        }
        if ((std::strcmp(kind, "label-flush") == 0 && phase != 1) || std::strcmp(kind, "label-imm") == 0) {
            ++s.labelsBefore;
        } else if ((std::strcmp(kind, "rt-wb") == 0 || std::strcmp(kind, "depth-wb") == 0) && phase == 1 && s.labelsBefore != 0) {
            if (!s.exposed) ++s.exposedBatches;
            s.exposed = true;
            ++s.exposedWriteBacks;
            s.exposedBytes += end - begin;
        } else if (std::strcmp(kind, "batch-submit") == 0 && ++s.batches % 2000 == 0) {
            std::fprintf(stderr, "[zeropm4-exposure] %llu batches: %llu ran a render-target write-back at their end after a label the guest could already see (%llu write-backs, %.1f MiB)\n",
                         static_cast<unsigned long long>(s.batches), static_cast<unsigned long long>(s.exposedBatches), static_cast<unsigned long long>(s.exposedWriteBacks),
                         static_cast<double>(s.exposedBytes) / 1048576.0);
        }
    }
    const auto& w = WatchRange();
    if (w.end != 0 && begin < w.end && w.begin < end) PrintRecord("zp-live", r, r.ns, s.completed.load(std::memory_order_relaxed));
}

inline void NoteSerials(std::uint64_t open, std::uint64_t completed) {
    if (!Enabled()) return;
    auto& s = Shared();
    if (open != 0) s.open.store(open, std::memory_order_relaxed);
    if (completed != 0) s.completed.store(completed, std::memory_order_relaxed);
}

// One "[zp-submit]" line per guest buffer the driver reads (level 2), and a ring record at level 1 and 2.
inline void NoteGuestBuffer(const char* kind, const void* address, std::size_t words, std::size_t flattened, const char* extra) {
    if (!Enabled()) return;
    const auto begin = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(address));
    Note(kind, begin, begin + words * 4);
    if (Level() < 2) return;
    static std::atomic<unsigned> lines{0};
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 4000) return;
    const auto* p = static_cast<const volatile std::uint32_t*>(address);
    std::fprintf(stderr, "[zp-submit] %-12s at 0x%llx %zu dwords (%zu flattened) first %08x %08x %08x %08x %s\n", kind, static_cast<unsigned long long>(begin), words, flattened,
                 words > 0 ? p[0] : 0u, words > 1 ? p[1] : 0u, words > 2 ? p[2] : 0u, words > 3 ? p[3] : 0u, extra != nullptr ? extra : "");
}

// The guest allocation holding `address` (the caller owns the runtime's GuestAllocations API): bounds and a
// description; false when nothing maps it (the dump then reads no memory around it).
using LookupFn = bool (*)(std::uint64_t address, std::uint64_t& begin, std::uint64_t& end, std::string& text);

namespace detail {

inline bool Mapped(LookupFn lookup, std::uint64_t address) {
    if (lookup == nullptr) return true;
    std::uint64_t b = 0, e = 0;
    std::string t;
    return lookup(address, b, e, t) && address >= b && address < e;
}

inline void PrintDwords(const char* label, const volatile std::uint32_t* p, std::size_t words, std::size_t n) {
    std::fprintf(stderr, "[zeropm4] %s:", label);
    for (std::size_t i = 0; i < std::min(words, n); ++i) std::fprintf(stderr, " %08x", p[i]);
    std::fprintf(stderr, "\n");
}

inline std::size_t CountNonZero(const volatile std::uint32_t* p, std::size_t words) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < words; ++i) n += p[i] != 0;
    return n;
}

// Follows the first packet of a buffer through indirect buffers (IB / chained IB), the way FlattenCommands does, to the
// buffer that supplies DWORD 0 of the flattened stream.
inline void FollowFirstPacket(LookupFn lookup, const volatile std::uint32_t* p, std::size_t words) {
    for (int hop = 0; hop < 8 && words != 0; ++hop) {
        const std::uint32_t header = p[0];
        std::fprintf(stderr, "[zeropm4]   hop %d: buffer 0x%llx, %zu dwords, first %08x %08x %08x %08x\n", hop, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(p)), words, header,
                     words > 1 ? p[1] : 0u, words > 2 ? p[2] : 0u, words > 3 ? p[3] : 0u);
        if ((header & 0xc0000000u) != 0xc0000000u) {
            std::fprintf(stderr, "[zeropm4]   -> DWORD 0 of the flattened stream comes from this buffer's first dword (0x%08x, not a type-3 packet)\n", header);
            return;
        }
        const auto opcode = (header >> 8u) & 0xffu;
        const auto count = ((header >> 16u) & 0x3fffu) + 2u;
        if (opcode != 0x3fu || count != 4 || words < 4) {
            std::fprintf(stderr, "[zeropm4]   -> first packet is opcode 0x%02x (%u dwords): DWORD 0 is in this buffer\n", opcode, count);
            return;
        }
        const std::uint64_t target = (static_cast<std::uint64_t>(p[1]) & ~3ull) | ((static_cast<std::uint64_t>(p[2]) & 0xffffu) << 32u);
        const std::size_t targetWords = p[3] & 0xfffffu;
        std::fprintf(stderr, "[zeropm4]   -> INDIRECT_BUFFER to 0x%llx, %zu dwords, chain %u\n", static_cast<unsigned long long>(target), targetWords, (p[3] >> 20u) & 1u);
        if (targetWords == 0 || !Mapped(lookup, target)) {
            std::fprintf(stderr, "[zeropm4]   -> target empty or not mapped\n");
            return;
        }
        p = reinterpret_cast<const volatile std::uint32_t*>(static_cast<std::uintptr_t>(target));
        words = targetWords;
    }
}

// One character per 4 KiB of the buffer: 0 = all zero, # = no zero dword, p = partly zero.
inline void Census(const volatile std::uint32_t* p, std::size_t words) {
    const std::size_t capped = std::min<std::size_t>(words, std::size_t{1} << 20);
    std::string map;
    std::size_t firstNonZero = capped, nonZero = 0;
    for (std::size_t base = 0; base < capped; base += 1024) {
        const std::size_t n = std::min<std::size_t>(1024, capped - base);
        std::size_t z = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (p[base + i] == 0) {
                ++z;
            } else {
                ++nonZero;
                firstNonZero = std::min(firstNonZero, base + i);
            }
        }
        map += z == n ? '0' : z == 0 ? '#' : 'p';
    }
    std::fprintf(stderr, "[zeropm4]   census (%zu of %zu dwords): %zu non-zero, first non-zero dword %s%zu; 4 KiB pages: %s\n", capped, words, nonZero, firstNonZero == capped ? "none " : "", firstNonZero == capped ? 0 : firstNonZero,
                 map.size() > 200 ? (map.substr(0, 200) + "...").c_str() : map.c_str());
}

}  // namespace detail

// Prints the diagnosis of a rejected buffer. `descriptor`/`descriptorWords`: the guest memory the driver read (the
// submission descriptor, or the REWIND tail); `what`: the exception text; `extra`: path-specific facts.
inline void OnReject(const char* path, const std::uint32_t* descriptor, std::size_t descriptorWords, std::size_t flattenedWords, const char* what, const char* extra, LookupFn lookup) {
    if (!Enabled()) return;
    auto& s = Shared();
    const auto* p = reinterpret_cast<const volatile std::uint32_t*>(descriptor);
    const auto lo = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(descriptor));
    const auto hi = lo + descriptorWords * 4;
    const auto completed = s.completed.load(std::memory_order_relaxed);
    std::fprintf(stderr, "[zeropm4] ===== rejected %s: 0x%llx, %zu descriptor dwords, %zu flattened; thread %llu; batch open %llu completed %llu; %s; %s =====\n", path, static_cast<unsigned long long>(lo), descriptorWords,
                 flattenedWords, static_cast<unsigned long long>(ThreadId()), static_cast<unsigned long long>(s.open.load()), static_cast<unsigned long long>(completed), what != nullptr ? what : "", extra != nullptr ? extra : "");
    std::uint64_t allocBegin = 0, allocEnd = 0;
    std::string allocText;
    const bool mapped = lookup != nullptr && lookup(lo, allocBegin, allocEnd, allocText);
    if (mapped) std::fprintf(stderr, "[zeropm4]   allocation: %s\n", allocText.c_str());
    else std::fprintf(stderr, "[zeropm4]   allocation: none found for 0x%llx\n", static_cast<unsigned long long>(lo));
    if (!mapped) return;
    detail::PrintDwords("descriptor dwords 0..15 now", p, descriptorWords, 16);
    detail::FollowFirstPacket(lookup, p, descriptorWords);
    detail::Census(p, descriptorWords);
    // Is the zero a read that came too early? (the process ends right after this: sleeping here is harmless.)
    for (const unsigned ms : {1u, 10u, 100u}) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        std::fprintf(stderr, "[zeropm4]   +%ums:", ms);
        for (std::size_t i = 0; i < std::min<std::size_t>(descriptorWords, 8); ++i) std::fprintf(stderr, " %08x", p[i]);
        std::fprintf(stderr, "  non-zero dwords in range %zu / %zu\n", detail::CountNonZero(p, std::min<std::size_t>(descriptorWords, std::size_t{1} << 20)), std::min<std::size_t>(descriptorWords, std::size_t{1} << 20));
    }
    std::vector<Record> records;
    {
        std::lock_guard lock(s.mutex);
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(s.next, s.ring.size()));
        records.reserve(n);
        for (std::uint64_t q = s.next - n; q < s.next; ++q) records.push_back(s.ring[static_cast<std::size_t>(q % s.ring.size())]);
    }
    const auto now = NowNs();
    std::fprintf(stderr, "[zeropm4]   ring: %zu records (oldest -%.1f ms)\n", records.size(), records.empty() ? 0.0 : (static_cast<double>(now) - static_cast<double>(records.front().ns)) / 1e6);
    const auto overlaps = [](const Record& r, std::uint64_t b, std::uint64_t e) { return r.end > r.begin && r.begin < e && b < r.end; };
    // 1. writes over the buffer itself (page-rounded: a retile or fill is whole-block).
    constexpr std::uint64_t page = 16384;
    const auto pb = lo & ~(page - 1), pe = (hi + page - 1) & ~(page - 1);
    unsigned shown = 0;
    std::fprintf(stderr, "[zeropm4]   writes over [0x%llx, 0x%llx) (rounded to 16 KiB), newest first:\n", static_cast<unsigned long long>(pb), static_cast<unsigned long long>(pe));
    for (auto it = records.rbegin(); it != records.rend() && shown < 40; ++it) {
        if (!overlaps(*it, pb, pe)) continue;
        PrintRecord("zeropm4]   [over", *it, now, completed);
        ++shown;
        // Labels recorded earlier in the same batch: visible to the guest before this write lands.
        if (it->serial != 0 && std::strncmp(it->kind, "label-", 6) != 0) {
            unsigned labels = 0;
            for (auto earlier = it + 1; earlier != records.rend() && labels < 3; ++earlier) {
                if (earlier->serial != it->serial || std::strncmp(earlier->kind, "label-", 6) != 0 || std::strcmp(earlier->kind, "label-queue") == 0) continue;
                PrintRecord("zeropm4]       [label before it, same batch", *earlier, now, completed);
                ++labels;
            }
        }
    }
    if (shown == 0) std::fprintf(stderr, "[zeropm4]   (none: nothing this backend recorded touched the buffer)\n");
    // 2. the allocation as a whole, by kind.
    struct Tally {
        const char* kind;
        unsigned count = 0;
        const Record* newest = nullptr;
    };
    std::vector<Tally> tally;
    for (const auto& r : records) {
        if (!overlaps(r, allocBegin, allocEnd)) continue;
        auto t = std::find_if(tally.begin(), tally.end(), [&](const Tally& x) { return std::strcmp(x.kind, r.kind) == 0; });
        if (t == tally.end()) {
            tally.push_back({r.kind, 0, nullptr});
            t = tally.end() - 1;
        }
        ++t->count;
        t->newest = &r;
    }
    std::fprintf(stderr, "[zeropm4]   writes over the allocation [0x%llx, 0x%llx) by kind:\n", static_cast<unsigned long long>(allocBegin), static_cast<unsigned long long>(allocEnd));
    for (const auto& t : tally) PrintRecord(("zeropm4]   [" + std::to_string(t.count) + "x, newest").c_str(), *t.newest, now, completed);
    std::fprintf(stderr, "[zeropm4] ===== end =====\n");
}

}  // namespace AgcDriver::Metal::ZeroPm4

#endif
