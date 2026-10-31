// PAR-STEP0/2 micro benchmark (internal design notes (not included) section 6, item 2): what the command
// processor pays to consume a run-ahead slot instead of translating the draw itself, on the warm path (no pending GPU
// writes, no storage-texture or shadowed overlaps, no queued labels: the state of most draws).
//
// Timed with the real driver code (libanyps5_metal_driver):
//   - Driver::validateVariant for one stage, over variants of R runs of K dwords whose words equal guest memory (the
//     hit case) and, separately, one whose last dword differs (the miss case);
//   - the slot hand-off: SlotRing publish (worker) + take (CP), Pm4::ResolveDraw, and the draw-entry insert + erase
//     DrawAhead::Consume does around Driver::draw.
// Guest memory is a committed host range registered as the guest arena (tests/driver_runtime_libc_fake.cpp), so
// GuestMemory::CompareMapped takes the page-cache path it takes in the game.
//
// Driver members are private: this one TU includes Driver.hpp with `private` defined as `public` (layout is unchanged;
// clang's Itanium ABI does not lay out by access). Bench only, never part of the game build.
// SPDX-License-Identifier: GPL-2.0-only
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#define private public
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#undef private
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "DrawAheadCore.hpp"
#include "driver_runtime_libc_fake.hpp"
#include "platform/memory.hpp"

using namespace AgcDriver;
using namespace AgcDriver::DriverDetail;
using Clock = std::chrono::steady_clock;

namespace {

double nsPer(Clock::time_point start, std::size_t n) { return std::chrono::duration<double, std::nano>(Clock::now() - start).count() / static_cast<double>(n); }

struct Shape {
    std::size_t runs;
    std::size_t words;   // dwords per run
    std::size_t stride;  // bytes between run starts (SRT tables spread over a few pages)
};

std::shared_ptr<DispatchVariant> variantOver(const std::uint32_t* arena, std::uint64_t base, const Shape& shape) {
    auto v = std::make_shared<DispatchVariant>();
    v->compiled = std::make_shared<ShaderRecompiler::RecompileResult>();
    std::vector<DrawAhead::RegionBytes> regions;
    for (std::size_t r = 0; r < shape.runs; ++r) {
        const auto offset = r * shape.stride;
        regions.push_back({base + offset, std::as_bytes(std::span(arena + offset / 4, shape.words))});
    }
    DrawAhead::AppendRuns(regions, v->runs, v->words);
    return v;
}

std::vector<ShaderRecompiler::MemoryRegion> regionsOf(const DispatchVariant& v) {
    std::vector<ShaderRecompiler::MemoryRegion> regions;
    std::size_t offset = 0;
    for (const auto& [begin, end] : v.runs) {
        const auto count = static_cast<std::size_t>((end - begin) / 4);
        regions.push_back({begin, std::as_bytes(std::span<const std::uint32_t>(v.words).subspan(offset, count))});
        offset += count;
    }
    return regions;
}

double validateNs(Driver& driver, DispatchVariant& variant, std::size_t iterations, EntryOutcome& last) {
    const auto regions = regionsOf(variant);
    std::uint64_t flushed = 0, synced = 0;
    const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::DrawCache);
    for (int warm = 0; warm < 64; ++warm) {
        std::optional<SampledReadScope> sampling;
        last = driver.validateVariant(0x1000, 0, variant, regions, flushed, synced, sampling);
    }
    const auto start = Clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        std::optional<SampledReadScope> sampling;
        last = driver.validateVariant(0x1000, 0, variant, regions, flushed, synced, sampling);
    }
    return nsPer(start, iterations);
}

}

int main() {
    const auto page = rt::platform::PageSize();
    constexpr std::size_t pages = 256;
    const auto bytes = page * pages;
    std::uint64_t address = 0;
    if (!rt::platform::Reserve(&address, bytes, rt::platform::Placement::Anywhere) || !rt::platform::Commit(address, bytes, rt::platform::ProtReadWrite)) {
        std::fprintf(stderr, "cannot map the bench arena\n");
        return 1;
    }
    DriverLibcFake::SetGuestArena(static_cast<std::uintptr_t>(address), bytes);
    auto* arena = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(address));
    for (std::size_t i = 0; i < bytes / 4; ++i) arena[i] = static_cast<std::uint32_t>(i * 2654435761u);

    auto& driver = Driver::Get();
    std::printf("validateVariant, one stage, warm path (no pending writes / overlaps / labels), ns per call:\n");
    std::printf("%6s %6s %8s %10s %10s %10s\n", "runs", "dw/run", "dwords", "hit ns", "miss ns", "verdict");
    const std::array<Shape, 9> shapes{{{2, 4, 256}, {4, 4, 256}, {8, 4, 256}, {8, 8, 512}, {16, 4, 256}, {16, 8, 512}, {32, 4, 256}, {32, 8, 1024}, {64, 8, 1024}}};
    double typical = 0;
    for (const auto& shape : shapes) {
        auto hit = variantOver(arena, address, shape);
        EntryOutcome verdict{};
        const auto hitNs = validateNs(driver, *hit, 20000, verdict);
        const bool equal = verdict == EntryOutcome::Equal;
        auto miss = variantOver(arena, address, shape);
        miss->words.back() ^= 1u;
        EntryOutcome missVerdict{};
        const auto missNs = validateNs(driver, *miss, 20000, missVerdict);
        std::printf("%6zu %6zu %8zu %10.0f %10.0f %10s\n", shape.runs, shape.words, shape.runs * shape.words, hitNs, missNs, equal && missVerdict == EntryOutcome::Differing ? "ok" : "UNEXPECTED");
        if (shape.runs == 16 && shape.words == 8) typical = hitNs;
    }

    // The slot hand-off around one draw (DrawAhead::Consume): ring take, the CP's ResolveDraw, entry insert + erase.
    DrawAhead::SlotRing<std::shared_ptr<int>> ring;
    QueueState queue;
    const std::array<std::uint32_t, 3> packet{0xc0012d00u, 3u, 2u};  // DRAW_INDEX_AUTO: 3 vertices
    const auto entryShape = Shape{16, 8, 512};
    auto stageA = variantOver(arena, address, entryShape);
    auto stageB = variantOver(arena, address + 64 * 1024, entryShape);
    auto decode = std::make_shared<const DrawDecode>();
    constexpr std::size_t handoffs = 200000;
    std::uint64_t sink = 0;
    const auto start = Clock::now();
    for (std::size_t i = 0; i < handoffs; ++i) {
        ring.Publish(i * 4, std::make_shared<int>(1));
        auto taken = ring.Take(i * 4);
        const auto parameters = Pm4::ResolveDraw(packet, queue);
        sink += parameters.indexCount + (taken.found ? 1u : 0u);
        const auto key = 0x9e3779b97f4a7c15ull * (i + 1);
        {
            std::lock_guard lock(driver.drawCacheMutex);
            auto entry = std::make_shared<DrawEntry>();
            entry->decode = decode;
            entry->stages = {{stageA}, {stageB}};
            driver.drawCacheVariants += 2;
            driver.drawCacheVariantBytes += Driver::variantBytes(*stageA) + Driver::variantBytes(*stageB);
            driver.drawOrder.push_front(key);
            entry->order = driver.drawOrder.begin();
            driver.drawCache.emplace(key, std::move(entry));
        }
        {
            std::lock_guard lock(driver.drawCacheMutex);
            const auto found = driver.drawCache.find(key);
            for (const auto& variants : found->second->stages)
                for (const auto& variant : variants) {
                    --driver.drawCacheVariants;
                    driver.drawCacheVariantBytes -= Driver::variantBytes(*variant);
                }
            driver.drawOrder.erase(found->second->order);
            driver.drawCache.erase(found);
        }
    }
    const auto handoffNs = nsPer(start, handoffs);
    std::printf("slot hand-off (publish + take + ResolveDraw + entry insert/erase): %.0f ns per draw (sink %llu)\n", handoffNs, static_cast<unsigned long long>(sink));
    std::printf("estimate, 2-stage draw of 16 runs x 8 dwords per stage: %.2f us CP cost per consumed slot\n", (2 * typical + handoffNs) / 1000.0);
    std::fflush(stdout);
    std::_Exit(0);  // the driver singleton's shutdown is not part of the measurement
}
