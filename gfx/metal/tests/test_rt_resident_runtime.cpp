// SPDX-License-Identifier: GPL-2.0-only
// GX-RT-RESIDENT on the Metal device (synthetic guest memory, no game): the encoder guest-use hook, the label
// write-back order switch, and the recycled-memory sequence end to end with a real GPU retile and the real page
// guard: target rendered -> parked (guarded) at Submit -> label visible -> the CPU recycles the page (store) ->
// the store faults, the retile lands first -> later GPU work over the range finds nothing pending.
#include "TestMain.hpp"
#include "MetalReadGuard.hpp"
#include "MetalRuntime.hpp"
#include "GuestMemoryMap.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using AgcDriver::Metal::MetalRuntime;
using AgcDriver::Metal::ReadGuard;
using AgcDriver::Metal::ResourceUse;

std::string manifestFor(const std::string& kernels) {
    static const std::string path = [&] {
        const std::string dir = std::filesystem::temp_directory_path().string() + "/anyps5_rt_resident_" + std::to_string(getpid());
        std::filesystem::create_directories(dir);
        std::filesystem::remove(dir + "/kernels.metallib");
        std::filesystem::create_symlink(kernels, dir + "/kernels.metallib");
        const std::string p = dir + "/variants.json";
        std::ofstream(p) << R"({"abi_version":1,"libraries":["kernels.metallib"],"variants":[]})";
        return p;
    }();
    return path;
}

struct Guest {
    std::size_t page = static_cast<std::size_t>(getpagesize());
    std::size_t bytes = 64 * page;
    void* mem = nullptr;
    std::uint64_t base = 0;
    std::unique_ptr<MetalRuntime> rt;
    Guest() {
        const char* kernels = std::getenv("APS5_METAL_KERNELS");
        if (kernels == nullptr || *kernels == '\0') throw std::runtime_error("APS5_METAL_KERNELS is not set");
        rt = std::make_unique<MetalRuntime>(kernels, manifestFor(kernels));
        mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        base = reinterpret_cast<std::uint64_t>(mem);
        std::memset(mem, 0, bytes);
        const AgcDriver::Metal::GuestRange range{base, bytes, true, true, true, 1};
        rt->UpdateGuestMappings(std::span(&range, 1), 1);
    }
    ~Guest() {
        rt.reset();
        munmap(mem, bytes);
    }
    std::uint32_t word(std::size_t at) const { return static_cast<const volatile std::uint32_t*>(mem)[at / 4]; }
};

void waitCompleted(MetalRuntime& r, std::uint64_t serial) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (r.CompletedSerial() < serial) {
        if (std::chrono::steady_clock::now() > until) throw std::runtime_error("batch did not complete in 10 s");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    r.Reap();
}

constexpr std::uint32_t Texel = 0x7e7e7e7eu, Label = 0x1abe1u, Pm4 = 0xc0001000u;

// The device's resolution for the end-to-end test (it would hold GpuMutex; the main thread is suspended here).
struct Resolver {
    Guest* g = nullptr;
    std::uint64_t owner = 0, begin = 0, end = 0;
    bool pending = false;  // the target still holds results guest memory does not have
    int faults = 0;
};
Resolver g_resolver;

void Resolve(void*, const ReadGuard::Fault&) {
    auto& s = g_resolver;
    ++s.faults;
    if (s.pending) {
        const std::array<std::uint32_t, 4> texels{Texel, Texel, Texel, Texel};
        CHECK(s.g->rt->Fill(s.begin, s.end - s.begin, texels));  // the retile, recorded now
        s.pending = false;
    }
    if (s.g->rt->BatchOpen()) s.g->rt->Submit();
    CHECK(s.g->rt->Wait(s.g->rt->LastSubmittedSerial()));
    ReadGuard::Get().Release(s.owner);  // only once the batch holding it completed
}
}

TEST(rt_resident_guest_use_hook_runs_before_the_encoder_and_is_not_reentered) {
    Guest g;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> seen;
    int nested = 0;
    g.rt->SetBeforeGuestUses([&](const std::vector<ResourceUse>& uses) {
        for (const auto& u : uses)
            if (!u.texture && !u.host) seen.emplace_back(u.begin, u.end);
        // A write-back recorded from the hook acquires encoders itself: the hook must not see those.
        const std::array<std::uint32_t, 4> p{1, 2, 3, 4};
        ++nested;
        CHECK(g.rt->Fill(g.base + 32 * g.page, g.page, p));
    });
    CHECK(g.rt->Copy(g.base + 4096, g.base, 256));
    CHECK_EQ(nested, 1);
    CHECK_EQ(seen.size(), std::size_t{2});  // the copy's source and destination, not the fill's range
    CHECK(seen[0].first == g.base && seen[0].second == g.base + 256);
    g.rt->SetBeforeGuestUses(nullptr);
    waitCompleted(*g.rt, g.rt->Submit());
}

TEST(rt_resident_label_writeback_order_switch) {
    Guest g;
    int hookRuns = 0;
    g.rt->SetBeforeSubmit([&] { ++hookRuns; });
    for (const bool order : {true, false}) {
        hookRuns = 0;
        g.rt->SetLabelWriteBackOrder(order);
        const std::uint32_t label = Label;
        CHECK(g.rt->StoreLabel(g.base + 8192, std::as_bytes(std::span(&label, 1))));
        CHECK(g.rt->Copy(g.base + 16384, g.base + 8192, 4));  // a later reader of the label: mid-batch publication
        CHECK_EQ(hookRuns, order ? 1 : 0);                     // eager: write-backs first; resident: none needed
        waitCompleted(*g.rt, g.rt->Submit());
        CHECK_EQ(g.word(16384), Label);
    }
    g.rt->SetBeforeSubmit(nullptr);
}

TEST(rt_resident_recycled_memory_end_to_end) {
    Guest g;
    auto& guard = ReadGuard::Get();
    CHECK(guard.Start());
    guard.SetResolver(&Resolve, nullptr);
    const std::uint64_t targetBegin = g.base + 8 * g.page, targetEnd = g.base + 24 * g.page;
    g_resolver = Resolver{&g, 9001, targetBegin, targetEnd, true, 0};
    // Batch 1 "renders" the target (host texture only) and records its completion label elsewhere.
    g.rt->SetBeforeSubmit([&] { CHECK(guard.Guard(9001, targetBegin, targetEnd)); });  // park: guard before commit
    const std::uint32_t label = Label;
    CHECK(g.rt->StoreLabel(g.base, std::as_bytes(std::span(&label, 1))));
    const auto serial = g.rt->Submit();
    g.rt->SetBeforeSubmit(nullptr);
    waitCompleted(*g.rt, serial);
    CHECK_EQ(g.word(0), Label);  // the guest sees the fence: the GPU is done with the target
    // Nothing retiled: the target is resident and its pages are guarded (a CPU read here would itself fault and
    // resolve, so the state is checked through the guard).
    CHECK(guard.AnyGuarded(targetBegin, targetEnd));
    CHECK_EQ(g_resolver.faults, 0);
    // The guest recycles the target's memory for a command buffer: the store faults and is retried after the retile.
    auto* cpu = static_cast<volatile std::uint32_t*>(g.mem);
    cpu[(10 * g.page) / 4] = Pm4;
    CHECK_EQ(g_resolver.faults, 1);
    CHECK_EQ(g.word(10 * g.page), Pm4);
    CHECK_EQ(g.word(10 * g.page + 4), Texel);  // the retile landed first (the rest of the old target)
    // Later GPU work over the range (the CP's copy, an alias upload): nothing is pending, nothing retiled over the store.
    CHECK(!guard.AnyGuarded(targetBegin, targetEnd));
    CHECK(g.rt->Copy(g.base + 40 * g.page, g.base + 10 * g.page, 4));
    waitCompleted(*g.rt, g.rt->Submit());
    CHECK_EQ(g.word(10 * g.page), Pm4);
    CHECK_EQ(g.word(40 * g.page), Pm4);
    guard.SetResolver(nullptr, nullptr);
}

// The first resident (verify) boot hung: a guest window first referenced while it held guarded pages was wrapped over
// PROT_READ pages, which makes Metal drop every GPU store to the window: labels there never landed. The window is now
// wrapped through an alias; a label recorded into it must land.
TEST(rt_resident_label_lands_in_a_window_created_over_guarded_pages) {
    Guest g;
    auto& guard = ReadGuard::Get();
    CHECK(guard.Start());
    guard.SetResolver(nullptr, nullptr);
    CHECK(guard.Guard(9100, g.base + 16 * g.page, g.base + 20 * g.page));  // before any window exists
    const std::uint32_t label = Label;
    CHECK(g.rt->StoreLabel(g.base + 4, std::as_bytes(std::span(&label, 1))));  // first reference: creates the window
    std::array<std::uint32_t, 4> fill{Texel, Texel, Texel, Texel};
    CHECK(g.rt->Fill(g.base + 16 * g.page, 4 * g.page, fill));  // a GPU store into the guarded pages themselves
    waitCompleted(*g.rt, g.rt->Submit());
    CHECK_EQ(g.word(4), Label);
    CHECK(guard.PageHeld(g.base + 17 * g.page));  // guarded throughout
    guard.Release(9100);
    CHECK_EQ(g.word(17 * g.page), Texel);
}

// GX-RT-NATIVE (resident + native draws): a window referenced while a page of it that the guard does NOT hold is not
// read-write (here PROT_READ: a protection change racing the registry, another owner's peek) would be wrapped over that
// page, and Metal drops every GPU store to the whole window. With the guard running, the wrap's host scan aliases such
// pages read-write too: a label into the window lands, and the guest page keeps its protection.
TEST(rt_native_label_lands_in_a_window_over_an_unguarded_read_only_page) {
    Guest g;
    auto& guard = ReadGuard::Get();
    CHECK(guard.Start());
    guard.SetResolver(nullptr, nullptr);
    const auto before = guard.Counters().hostAliases.load();
    CHECK(::mprotect(static_cast<char*>(g.mem) + 30 * g.page, g.page, PROT_READ) == 0);
    const std::uint32_t label = Label;
    CHECK(g.rt->StoreLabel(g.base + 8, std::as_bytes(std::span(&label, 1))));  // first reference: creates the window
    waitCompleted(*g.rt, g.rt->Submit());
    CHECK(::mprotect(static_cast<char*>(g.mem) + 30 * g.page, g.page, PROT_READ | PROT_WRITE) == 0);
    CHECK_EQ(g.word(8), Label);
    CHECK_EQ(guard.Counters().hostAliases.load(), before + 1);
}

// GX-RT-NATIVE: a window whose wrap fails (a hole in the host mapping under a registered GPU range here; in the game an
// alias that could not be made) is not left registered without a buffer. Before, the native draw path swallowed the
// exception, the window stayed with gpuAddress 0, and every later label store into its bytes was skipped silently.
TEST(rt_native_failed_wrap_leaves_no_window_without_a_buffer) {
    Guest g;
    auto* hole = static_cast<char*>(g.mem) + 40 * g.page;
    CHECK(::munmap(hole, g.page) == 0);
    bool threw = false;
    try {
        g.rt->ReferenceGuest(g.base + 41 * g.page, 64);  // its canonical window spans the hole
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(::mmap(hole, g.page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == hole);
    std::memset(hole, 0, g.page);
    const std::uint32_t label = Label;
    CHECK(g.rt->StoreLabel(g.base + 41 * g.page, std::as_bytes(std::span(&label, 1))));
    const auto ref = g.rt->ReferenceGuest(g.base + 41 * g.page, 4);
    CHECK(ref && ref->gpuAddress != 0 && g.rt->WindowBuffer(ref->window) != nullptr);
    waitCompleted(*g.rt, g.rt->Submit());
    CHECK_EQ(g.word(41 * g.page), Label);
}
