// SPDX-License-Identifier: GPL-2.0-only
// GX-RT-REMARK on the Metal device (synthetic guest memory, no game): MetalTextures + MetalRuntime with a depth plane.
// Own executable: MetalTextures needs the reused AnyPS5 tiling sources (anyps5_reused_tiling_for_tests).
#include "TestMain.hpp"
#include "HostTargets.hpp"
#include "MetalRuntime.hpp"
#include "MetalTextures.hpp"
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
using AgcDriver::Metal::ResourceUse;

std::string manifestFor(const std::string& kernels) {
    static const std::string path = [&] {
        const std::string dir = std::filesystem::temp_directory_path().string() + "/anyps5_rt_remark_" + std::to_string(getpid());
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
};

void waitCompleted(MetalRuntime& r, std::uint64_t serial) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (r.CompletedSerial() < serial) {
        if (std::chrono::steady_clock::now() > until) throw std::runtime_error("batch did not complete in 10 s");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    r.Reap();
}

constexpr std::uint32_t Label = 0x1abe1u;
}

// GX-RT-REMARK (review-sync #1): a target provisioned (marked authoritative) for a draw and then written back by work the
// draw's own render-encoder acquisition records (the GX-LABEL-WB-ORDER flush of a label its uses touch; here the plane's
// CPU-read write-back stands in for it) is re-marked once the encoder is bound, so the draw's output is still written
// back at its batch end; and again for a later draw of the batch that reuses the provisioned handles (the RHI-native
// path, no ProvisionTargets).
TEST(rt_remark_target_written_back_during_its_draws_encoder_acquisition) {
    using namespace AgcDriver::Metal;
    Guest g;
    std::uint64_t stamp = 0;
    MetalTextures::GuestTracker tracker;
    tracker.collect = [](std::uint64_t, std::uint64_t) { return std::uint64_t{0}; };
    tracker.unchangedSince = [](std::uint64_t, std::uint64_t, std::uint64_t) { return true; };
    tracker.noteWrite = [&](std::uint64_t, std::uint64_t) { return ++stamp; };
    auto textures = std::make_unique<MetalTextures>(*g.rt, 256ull << 20, tracker);
    auto& t = *textures;
    t.ConfigureGuards(false);  // no guards in a unit test: eager, GX-LABEL-WB-ORDER on
    AttachmentPlan a;
    a.target.guestAddress = g.base;
    a.target.format = Mtl::PixelFormatDepth32Float;
    a.target.width = 64;
    a.target.height = 64;
    a.clear = ClearValue{};  // the pass clears the plane: no upload
    RenderTargetPlan plan;
    plan.depth = a;
    plan.width = 64;
    plan.height = 64;
    std::array<std::optional<HostTargetSurface>, 10> surfaces{};
    surfaces[8] = PlanDepthTargetSurface(a);
    std::array<bool, 10> stores{};
    stores.fill(true);
    const auto p = t.ProvisionTargets(plan, surfaces, &stores);
    CHECK(p.handles[8] != 0);
    // A queued label the draw's uses read: RenderEncoder flushes it, GX-LABEL-WB-ORDER runs the before-submit hook first.
    const std::uint32_t label = Label;
    const auto labelAt = g.base + 40 * g.page;
    CHECK(g.rt->StoreLabel(labelAt, std::as_bytes(std::span(&label, 1))));
    const auto ref = g.rt->ReferenceGuest(labelAt, 4);
    CHECK(ref.has_value());
    const std::vector<ResourceUse> uses{ResourceUse{ref->window, false, labelAt, labelAt + 4, false}};
    int flushes = 0;
    bool wroteBack = false;
    g.rt->SetBeforeSubmit([&] {
        ++flushes;
        wroteBack = t.PrepareGuestRead(g.base, g.base + 4);  // the plane is written back here, after its provision
    });
    auto* encoder = g.rt->BindRenderTargets(plan, p.handles, p.textures, uses);
    CHECK(encoder != nullptr);
    CHECK_EQ(flushes, 1);
    CHECK(wroteBack);
    // Re-marked: a later reader of the bytes still finds results to write back (before the fix: false, the draw's
    // output was never written back).
    CHECK(t.PrepareGuestRead(g.base, g.base + 4));
    CHECK(!t.PrepareGuestRead(g.base, g.base + 4));  // written back again just now
    // A later draw of the same batch on the same handles (native path: no ProvisionTargets): re-marked again.
    CHECK(g.rt->BindRenderTargets(plan, p.handles, p.textures, {}) != nullptr);
    CHECK(t.PrepareGuestRead(g.base, g.base + 4));
    // A draw after the batch was submitted is provisioned anew: no stale re-mark.
    g.rt->SetBeforeSubmit(nullptr);
    waitCompleted(*g.rt, g.rt->Submit());
    CHECK(g.rt->BindRenderTargets(plan, p.handles, p.textures, {}) != nullptr);
    CHECK(!t.PrepareGuestRead(g.base, g.base + 4));
    waitCompleted(*g.rt, g.rt->Submit());
    textures.reset();
}
