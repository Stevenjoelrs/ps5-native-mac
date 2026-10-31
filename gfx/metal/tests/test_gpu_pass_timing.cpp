// SPDX-License-Identifier: GPL-2.0-only
// GX-GPU-PASS (APS5_GPU_PASS_TIMING) and GX-GPU-CAPTURE (APS5_GPU_CAPTURE_AT) on the Metal device, synthetic work only:
// encoders are timed and attributed to their category / attachments / dominant tag, the sample ring wraps over its
// buffers without losing or mixing up samples, a batch larger than the ring leaves the excess unsampled and the next
// batch is sampled again, the category split keeps translation work out of guest encoders, and one frame between two
// guest flips is captured into a .gputrace (when the process runs with MTL_CAPTURE_ENABLED=1).
#include "TestMain.hpp"
#include "MetalRuntime.hpp"
#include "MetalWorkCounter.hpp"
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

namespace {
using AgcDriver::Metal::MetalRuntime;
using AgcDriver::Metal::Ref;

std::string passManifest(const std::string& kernels) {
    static const std::string path = [&] {
        const std::string dir = std::filesystem::temp_directory_path().string() + "/anyps5_gpupass_" + std::to_string(getpid());
        std::filesystem::create_directories(dir);
        std::filesystem::remove(dir + "/kernels.metallib");
        std::filesystem::create_symlink(kernels, dir + "/kernels.metallib");
        const std::string p = dir + "/variants.json";
        std::ofstream(p) << R"({"abi_version":1,"libraries":["kernels.metallib"],"variants":[]})";
        return p;
    }();
    return path;
}

// The variables are read when a runtime is constructed; restored when the scope ends.
struct Env {
    std::vector<std::string> names;
    Env(std::initializer_list<std::pair<const char*, const char*>> vars) {
        for (const auto& [k, v] : vars) {
            setenv(k, v, 1);
            names.emplace_back(k);
        }
    }
    ~Env() {
        for (const auto& k : names) unsetenv(k.c_str());
    }
};

struct Fixture {
    std::size_t page = static_cast<std::size_t>(getpagesize());
    std::size_t bytes = 64 * page;
    void* mem = nullptr;
    std::uint64_t base = 0;
    std::unique_ptr<MetalRuntime> rt;
    Fixture() {
        const char* kernels = std::getenv("APS5_METAL_KERNELS");
        if (kernels == nullptr || *kernels == '\0') throw std::runtime_error("APS5_METAL_KERNELS is not set");
        rt = std::make_unique<MetalRuntime>(kernels, passManifest(kernels));
        mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        base = reinterpret_cast<std::uint64_t>(mem);
        std::memset(mem, 0, bytes);
        const AgcDriver::Metal::GuestRange range{base, bytes, true, true, true, 1};
        rt->UpdateGuestMappings(std::span(&range, 1), 1);
    }
    ~Fixture() {
        rt.reset();
        munmap(mem, bytes);
    }
    void fill(std::uint64_t offset, std::uint64_t n = 4096) {
        static constexpr std::array<std::uint32_t, 4> pattern{1, 2, 3, 4};
        if (!rt->Fill(base + offset, n, pattern)) throw std::runtime_error("Fill refused");
    }
    void waitAll() {
        if (rt->BatchOpen()) rt->Submit();
        const auto serial = rt->LastSubmittedSerial();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (rt->CompletedSerial() < serial) {
            if (std::chrono::steady_clock::now() > until) throw std::runtime_error("batch did not complete in 20 s");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // the completion handler (resolve + aggregate) may still run right after the event signalled
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        rt->Reap();
    }
    MTL::Texture* texture(MTL::PixelFormat format, std::vector<Ref<MTL::Texture>>& keep) {
        auto* td = MTL::TextureDescriptor::texture2DDescriptor(format, 64, 64, false);
        td->setUsage(MTL::TextureUsageRenderTarget);
        td->setStorageMode(MTL::StorageModePrivate);
        keep.emplace_back(rt->Device()->newTexture(td));
        return keep.back().get();
    }
};

std::uint64_t at(const std::map<std::string, std::uint64_t>& m, const std::string& k) {
    const auto f = m.find(k);
    return f == m.end() ? 0 : f->second;
}
}  // namespace

TEST(gpu_pass_timing_attributes_encoders_by_category_attachments_and_dominant_tag) {
    Env env{{"APS5_GPU_PASS_TIMING", "1"}, {"APS5_GPU_PASS_INTERVAL_S", "3600"}};
    Fixture f;
    CHECK(f.rt->PassProfiling());
    // our work: a metadata fill, a guest-style fill, a buffer copy, a label (kernel at Submit)
    f.rt->PassTag("fill-expand");
    f.fill(0);
    f.fill(4096);
    CHECK(f.rt->Copy(f.base + 8192, f.base, 4096));
    std::uint64_t value = 7;
    CHECK(f.rt->StoreLabel(f.base + 16384, std::as_bytes(std::span(&value, 1))));
    // a lighting-like pass (1 float colour + depth) with three acquisitions, two of them one pipeline
    std::vector<Ref<MTL::Texture>> keep;
    std::array<MTL::Texture*, 18> textures{};
    textures[0] = f.texture(MTL::PixelFormatRGBA16Float, keep);
    textures[8] = f.texture(MTL::PixelFormatDepth32Float, keep);
    AgcDriver::Metal::RenderPassKey key;
    key.colors[0].texture = 101;
    key.depth.texture = 102;
    key.width = key.height = 64;
    for (const char* tag : {"vs 1 ps 2", "vs 3 ps 4", "vs 3 ps 4"}) {
        f.rt->PassTag(tag);
        f.rt->RenderEncoder(key, {}, textures);
    }
    // a depth-only pass, tagged by the render fallback tag (the RHI-native path)
    AgcDriver::Metal::RenderPassKey depthKey;
    depthKey.depth.texture = 102;
    depthKey.width = depthKey.height = 64;
    std::array<MTL::Texture*, 18> depthOnly{};
    depthOnly[8] = textures[8];
    f.rt->PassRenderTag("rhi-native no-ps");
    f.rt->RenderEncoder(depthKey, {}, depthOnly);
    f.rt->PassRenderTag({});
    f.waitAll();

    const auto t = f.rt->PassTimingSnapshot();
    CHECK(t.encoders >= 6);
    CHECK_EQ(t.sampled, t.encoders);
    CHECK_EQ(t.unsampled, 0ull);
    CHECK_EQ(t.invalid, 0ull);
    CHECK_EQ(at(t.categoryEncoders, "clear-meta"), 1ull);
    CHECK(at(t.categoryEncoders, "label-fill") >= 3);  // fill, copy blit, label kernel
    CHECK_EQ(at(t.categoryEncoders, "lighting"), 1ull);
    CHECK_EQ(at(t.categoryEncoders, "depth-prepass"), 1ull);
    CHECK_EQ(at(t.passEncoders, "R lighting 64x64 rgba16f +d32f | vs 3 ps 4"), 1ull);
    CHECK_EQ(at(t.passEncoders, "R depth-prepass 64x64 +d32f | rhi-native no-ps"), 1ull);
    CHECK_EQ(at(t.passEncoders, "C clear-meta | fill-expand|4KiB"), 1ull);
    CHECK(t.categoryMs.at("clear-meta") > 0.0);
    CHECK(t.unionMs > 0.0 && t.unionMs <= t.spanMs + 1e-9);
    CHECK(t.busyMs > 0.0);
    f.rt->PassTimingReport();
}

TEST(gpu_pass_timing_category_split_keeps_translation_work_out_of_guest_encoders) {
    Env env{{"APS5_GPU_PASS_TIMING", "1"}, {"APS5_GPU_PASS_INTERVAL_S", "3600"}};
    Fixture f;
    // two guest dispatch tags share one compute encoder; a metadata fill between guest work gets its own
    std::uint64_t offset = 0;
    for (const char* tag : {"cs|aaaa", "cs|bbbb", "fill-expand", "cs|aaaa"}) {
        f.rt->PassTag(tag);
        f.fill(offset);
        offset += 4096;
    }
    f.waitAll();
    const auto t = f.rt->PassTimingSnapshot();
    CHECK_EQ(t.encoders, 3ull);
    CHECK_EQ(at(t.categoryEncoders, "compute"), 2ull);
    CHECK_EQ(at(t.categoryEncoders, "clear-meta"), 1ull);
}

TEST(gpu_pass_timing_sample_ring_wraps_and_a_full_ring_leaves_encoders_unsampled) {
    // two 4096-sample buffers: 8192 ring positions; tag split: every fill is its own encoder (2 samples)
    Env env{{"APS5_GPU_PASS_TIMING", "1"}, {"APS5_GPU_PASS_SPLIT", "tag"}, {"APS5_GPU_PASS_BUFFERS", "2"}, {"APS5_GPU_PASS_INTERVAL_S", "3600"}};
    Fixture f;
    // 6 batches x 1500 encoders = 18000 positions: the ring wraps twice; each batch completes before the next
    for (int batch = 0; batch < 6; ++batch) {
        for (int i = 0; i < 1500; ++i) {
            f.rt->PassTag(i % 2 ? "cs|odd" : "cs|even");
            f.fill(static_cast<std::uint64_t>(i % 16) * 4096);
        }
        f.waitAll();
    }
    auto t = f.rt->PassTimingSnapshot();
    CHECK_EQ(t.sampleBuffers, 2ull);
    CHECK_EQ(t.encoders, 9000ull);
    CHECK_EQ(t.sampled, 9000ull);
    CHECK_EQ(t.invalid, 0ull);
    CHECK_EQ(t.unsampled, 0ull);
    f.rt->PassTimingReport();  // starts a new window
    // one batch of 5000 encoders (10000 positions) does not fit: the rest is unsampled, nothing breaks
    for (int i = 0; i < 5000; ++i) {
        f.rt->PassTag(i % 2 ? "cs|odd" : "cs|even");
        f.fill(static_cast<std::uint64_t>(i % 16) * 4096);
    }
    f.waitAll();
    t = f.rt->PassTimingSnapshot();
    CHECK_EQ(t.encoders, 5000ull);
    CHECK(t.unsampled > 0);
    CHECK_EQ(t.sampled + t.unsampled + t.invalid, 5000ull);
    CHECK_EQ(t.invalid, 0ull);
    f.rt->PassTimingReport();
    // the ring is free again
    for (int i = 0; i < 100; ++i) {
        f.rt->PassTag(i % 2 ? "cs|odd" : "cs|even");
        f.fill(0);
    }
    f.waitAll();
    t = f.rt->PassTimingSnapshot();
    CHECK_EQ(t.sampled, 100ull);
}

TEST(gpu_pass_timing_off_costs_nothing) {
    Fixture f;  // no variable set
    CHECK(!f.rt->PassProfiling());
    f.rt->PassTag("ignored");
    f.rt->PassRenderTag("ignored");
    f.fill(0);
    f.waitAll();
    CHECK_EQ(f.rt->PassTimingSnapshot().encoders, 0ull);
}

TEST(gpu_capture_writes_one_frame_between_two_guest_flips) {
    using AgcDriver::Metal::NoteGuestFlip;
    using AgcDriver::Metal::guestFlips;
    const std::string dir = std::filesystem::temp_directory_path().string() + "/anyps5_gpucapture_" + std::to_string(getpid());
    std::filesystem::remove_all(dir);
    const auto target = guestFlips.load() + 2;
    const std::string flip = std::to_string(target);
    Env env{{"APS5_GPU_CAPTURE_AT", flip.c_str()}, {"APS5_GPU_CAPTURE_DIR", dir.c_str()}};
    Fixture f;
    // Metal inserts the capture layer when the process creates its first device (MTL_CAPTURE_ENABLED=1 by then)
    if (!MTL::CaptureManager::sharedCaptureManager()->supportsDestination(MTL::CaptureDestinationGPUTraceDocument)) {
        std::cout << "  (skipped: no GPU trace capture layer; run the binary with MTL_CAPTURE_ENABLED=1)\n";
        return;
    }
    NoteGuestFlip();  // target - 1
    f.fill(0);
    f.waitAll();
    NoteGuestFlip();  // target: the next batch starts the capture
    f.fill(4096);
    f.waitAll();
    f.fill(8192);
    f.waitAll();
    CHECK(MTL::CaptureManager::sharedCaptureManager()->isCapturing());
    NoteGuestFlip();  // the next batch ends it
    f.fill(0);
    f.waitAll();
    CHECK(!MTL::CaptureManager::sharedCaptureManager()->isCapturing());
    const auto document = dir + "/frame-" + flip + ".gputrace";
    CHECK(std::filesystem::is_directory(document));
    CHECK(std::filesystem::exists(document + "/metadata"));
    std::filesystem::remove_all(dir);
}
