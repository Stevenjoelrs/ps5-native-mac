// SPDX-License-Identifier: GPL-2.0-only
// GX-OCCLUSION-REAL on the Metal device (synthetic guest memory, no game): a query whose draws span several render
// encoders and two command buffers counts every sample once (MTLVisibilityResultTypeAccumulate into one preset image),
// draws outside the bracket count nothing, and the image reaches the guest block through the label stream behind the
// zero-fill and ahead of the end-of-pipe label, with sum(end) - sum(begin) = samples as the title reads it.
#include "TestMain.hpp"
#include "MetalRuntime.hpp"
#include "GuestMemoryMap.hpp"
#include "OcclusionQueries.hpp"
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
using AgcDriver::Metal::OcclusionQueries;
using AgcDriver::Metal::Ref;

std::string occlusionManifest(const std::string& kernels) {
    static const std::string path = [&] {
        const std::string dir = std::filesystem::temp_directory_path().string() + "/anyps5_occlusion_" + std::to_string(getpid());
        std::filesystem::create_directories(dir);
        std::filesystem::remove(dir + "/kernels.metallib");
        std::filesystem::create_symlink(kernels, dir + "/kernels.metallib");
        const std::string p = dir + "/variants.json";
        std::ofstream(p) << R"({"abi_version":1,"libraries":["kernels.metallib"],"variants":[]})";
        return p;
    }();
    return path;
}

constexpr const char* Source = R"(
#include <metal_stdlib>
using namespace metal;
struct V { float4 p [[position]]; };
vertex V occlusion_vs(uint vid [[vertex_id]], constant float4& r [[buffer(0)]]) {
    const float2 c[6] = {float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1)};
    V o;
    o.p = float4(mix(r.xy, r.zw, c[vid]), 0.5, 1.0);
    return o;
}
fragment void occlusion_fs() {}
)";

constexpr std::uint32_t Size = 64;
constexpr std::uint64_t HalfSamples = Size / 2 * Size;  // the left half of the 64x64 target
constexpr std::uint64_t DepthHandle = 0x0cc1;

struct Fixture {
    std::size_t page = static_cast<std::size_t>(getpagesize());
    std::size_t bytes = 16 * page;
    void* mem = nullptr;
    std::uint64_t base = 0;
    std::unique_ptr<MetalRuntime> rt;
    Ref<MTL::Texture> depth;
    Ref<MTL::RenderPipelineState> pipeline, box;  // box: no fragment function (the title's null pixel shader)
    Ref<MTL::DepthStencilState> pass, never, nearOrEqual;
    Fixture() {
        const char* kernels = std::getenv("APS5_METAL_KERNELS");
        if (kernels == nullptr || *kernels == '\0') throw std::runtime_error("APS5_METAL_KERNELS is not set");
        rt = std::make_unique<MetalRuntime>(kernels, occlusionManifest(kernels));
        mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        base = reinterpret_cast<std::uint64_t>(mem);
        std::memset(mem, 0xee, bytes);
        const AgcDriver::Metal::GuestRange range{base, bytes, true, true, true, 1};
        rt->UpdateGuestMappings(std::span(&range, 1), 1);

        auto* device = rt->Device();
        NS::Error* error = nullptr;
        Ref<MTL::Library> library(device->newLibrary(NS::String::string(Source, NS::UTF8StringEncoding), nullptr, &error));
        if (!library) throw std::runtime_error("test shader library did not compile");
        Ref<MTL::Function> vs(library->newFunction(NS::String::string("occlusion_vs", NS::UTF8StringEncoding)));
        Ref<MTL::Function> fs(library->newFunction(NS::String::string("occlusion_fs", NS::UTF8StringEncoding)));
        auto* pd = MTL::RenderPipelineDescriptor::alloc()->init();
        pd->setVertexFunction(vs.get());
        pd->setFragmentFunction(fs.get());
        pd->setDepthAttachmentPixelFormat(MTL::PixelFormatDepth32Float);
        pipeline = Ref<MTL::RenderPipelineState>(device->newRenderPipelineState(pd, &error));
        pd->setFragmentFunction(nullptr);
        box = Ref<MTL::RenderPipelineState>(device->newRenderPipelineState(pd, &error));
        pd->release();
        if (!pipeline || !box) throw std::runtime_error("test pipeline failed");
        {
            // UE's occlusion box state with reversed Z: CF_DepthNearOrEqual = GreaterEqual, no depth write.
            auto* dd = MTL::DepthStencilDescriptor::alloc()->init();
            dd->setDepthCompareFunction(MTL::CompareFunctionGreaterEqual);
            dd->setDepthWriteEnabled(false);
            nearOrEqual = Ref<MTL::DepthStencilState>(device->newDepthStencilState(dd));
            dd->release();
        }
        for (const bool always : {true, false}) {
            auto* dd = MTL::DepthStencilDescriptor::alloc()->init();
            dd->setDepthCompareFunction(always ? MTL::CompareFunctionLessEqual : MTL::CompareFunctionNever);
            dd->setDepthWriteEnabled(false);  // an occlusion box: depth test, no writes
            (always ? pass : never) = Ref<MTL::DepthStencilState>(device->newDepthStencilState(dd));
            dd->release();
        }
        auto* td = MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormatDepth32Float, Size, Size, false);
        td->setUsage(MTL::TextureUsageRenderTarget);
        td->setStorageMode(MTL::StorageModePrivate);
        depth = Ref<MTL::Texture>(device->newTexture(td));
        rt->NoteClear(DepthHandle, AgcDriver::Metal::ClearValue{{}, 1.0, 0});  // the first pass clears depth to 1
    }
    ~Fixture() {
        rt.reset();
        munmap(mem, bytes);
    }
    // One draw of the left half into the depth-only pass (a new encoder whenever the previous one was closed).
    void draw(std::optional<std::uint64_t> counting, bool visible = true, bool boxState = false) {
        AgcDriver::Metal::RenderPassKey key;
        key.depth.texture = DepthHandle;
        key.width = Size;
        key.height = Size;
        std::array<MTL::Texture*, 18> textures{};
        textures[8] = depth.get();
        auto* encoder = rt->RenderEncoder(key, {}, textures);
        rt->CountVisibility(counting);
        static const float rect[4] = {-1.0f, -1.0f, 0.0f, 1.0f};
        encoder->setRenderPipelineState(boxState ? box.get() : pipeline.get());
        encoder->setDepthStencilState(boxState ? nearOrEqual.get() : visible ? pass.get() : never.get());
        encoder->setVertexBytes(rect, sizeof rect, 0);
        encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(6));
    }
    std::span<std::byte> contents(const OcclusionQueries& q) { return {static_cast<std::byte*>(rt->VisibilityBuffer()->contents()), static_cast<std::size_t>(q.BufferBytes())}; }
    std::span<const std::byte> guest(std::uint64_t at, std::size_t n) const { return {reinterpret_cast<const std::byte*>(at), n}; }
    void waitAll() {
        if (rt->BatchOpen()) rt->Submit();
        const auto serial = rt->LastSubmittedSerial();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (rt->CompletedSerial() < serial) {
            if (std::chrono::steady_clock::now() > until) throw std::runtime_error("batch did not complete in 10 s");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        rt->Reap();
    }
};

// The title's sequence for one query: zero-fill of the block (a queued label), begin dump, the box draws, end dump
// (the image copy, queued), end-of-pipe label at +0x100.
void zeroFill(Fixture& f, std::uint64_t block) {
    const std::array<std::byte, AgcDriver::Metal::OcclusionImageBytes> zero{};
    CHECK(f.rt->StoreLabel(block, zero));
}
// The device's publication: the block `ready | 0` everywhere, block 0's end slot copied from the counter by the GPU.
void publish(Fixture& f, std::uint64_t block, std::uint64_t counterOffset) {
    std::array<std::byte, AgcDriver::Metal::OcclusionImageBytes> image{};
    AgcDriver::Metal::WriteOcclusionImage(image, 0);
    CHECK(f.rt->StoreLabelPatched(block, image, AgcDriver::Metal::OcclusionCounterSlot, f.rt->VisibilityBuffer(), counterOffset));
}
void endQuery(Fixture& f, OcclusionQueries& q, std::uint64_t block) {
    const auto ended = q.End(block, f.rt->OpenSerial());
    CHECK(ended.fallback == AgcDriver::Metal::OcclusionFallback::None);
    publish(f, block, ended.counterOffset);
    const std::uint64_t one = 1;
    CHECK(f.rt->StoreLabel(block + 0x100, std::as_bytes(std::span(&one, 1))));
}
std::uint64_t word64(std::span<const std::byte> b) {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data(), 8);
    return v;
}
}  // namespace

TEST(occlusion_query_spanning_encoders_and_batches_counts_every_sample_once) {
    Fixture f;
    OcclusionQueries q(8);
    f.rt->EnableVisibilityResults(q.BufferBytes());
    const auto block = f.base + 4 * f.page;
    f.draw(std::nullopt);  // before the bracket: not counted (and the pass that clears depth)
    zeroFill(f, block);
    CHECK(q.Begin(block, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
    q.NoteCountedDraw();
    f.draw(q.CountingOffset());  // continues the open pass: counting switched on mid-encoder
    // A compute fill closes the render encoder: the next draw is a second encoder.
    const std::array<std::uint32_t, 4> pattern{1, 2, 3, 4};
    CHECK(f.rt->Fill(f.base + 8 * f.page, 256, pattern));
    f.draw(q.CountingOffset());
    f.rt->Submit();  // the bracket spans command buffers
    f.draw(q.CountingOffset());
    endQuery(f, q, block);
    f.draw(std::nullopt);  // after the end dump: not counted
    f.waitAll();
    const auto result = AgcDriver::Metal::OcclusionResult(f.guest(block, AgcDriver::Metal::OcclusionImageBytes));
    CHECK_EQ(result, 3 * HalfSamples);
    CHECK_EQ(word64(f.guest(block, 8)), AgcDriver::Metal::OcclusionReady);                    // begin slot: ready | 0
    CHECK_EQ(word64(f.guest(block + 8, 8)), AgcDriver::Metal::OcclusionReady | 3 * HalfSamples);  // end slot: ready | samples
    CHECK_EQ(word64(f.guest(block + 0x100, 8)), std::uint64_t{1});
    q.Harvest(f.rt->CompletedSerial(), f.contents(q));
    CHECK_EQ(q.Totals().measured, std::uint64_t{1});
    CHECK_EQ(q.Totals().samples, 3 * HalfSamples);
}

TEST(occlusion_query_of_hidden_box_is_zero_and_images_are_reused_after_completion) {
    Fixture f;
    OcclusionQueries q(2);
    f.rt->EnableVisibilityResults(q.BufferBytes());
    f.draw(std::nullopt);
    for (int round = 0; round < 3; ++round) {  // 3 rounds of 2 queries over a 2-image ring
        const auto hidden = f.base + 2 * f.page, shown = f.base + 3 * f.page;
        zeroFill(f, hidden);
        CHECK(q.Begin(hidden, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
        q.NoteCountedDraw();
        f.draw(q.CountingOffset(), false);  // every sample fails the depth test
        endQuery(f, q, hidden);
        zeroFill(f, shown);
        CHECK(q.Begin(shown, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
        q.NoteCountedDraw();
        f.draw(q.CountingOffset());
        endQuery(f, q, shown);
        f.waitAll();
        CHECK_EQ(AgcDriver::Metal::OcclusionResult(f.guest(hidden, AgcDriver::Metal::OcclusionImageBytes)), std::uint64_t{0});
        CHECK_EQ(AgcDriver::Metal::OcclusionResult(f.guest(shown, AgcDriver::Metal::OcclusionImageBytes)), HalfSamples);
    }
    q.Harvest(f.rt->CompletedSerial(), f.contents(q));
    CHECK_EQ(q.Totals().measured, std::uint64_t{6});
    CHECK_EQ(q.Totals().zero, std::uint64_t{3});
}

TEST(occlusion_box_without_pixel_shader_counts_against_reversed_z_depth) {
    // The title's box draw: no pixel shader (no fragment function), no colour attachment, depth test GreaterEqual
    // (reversed Z), no depth write. Against far depth (cleared 0) every covered sample passes.
    Fixture f;
    f.rt->NoteClear(DepthHandle, AgcDriver::Metal::ClearValue{{}, 0.0, 0});
    OcclusionQueries q(4);
    f.rt->EnableVisibilityResults(q.BufferBytes());
    const auto block = f.base + 4 * f.page;
    zeroFill(f, block);
    CHECK(q.Begin(block, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
    q.NoteCountedDraw();
    f.draw(q.CountingOffset(), true, true);
    endQuery(f, q, block);
    f.waitAll();
    CHECK_EQ(AgcDriver::Metal::OcclusionResult(f.guest(block, AgcDriver::Metal::OcclusionImageBytes)), HalfSamples);
}

TEST(occlusion_zero_rewritten_visible_on_the_gpu_before_the_copy) {
    Fixture f;
    OcclusionQueries q(4);
    f.rt->EnableVisibilityResults(q.BufferBytes());
    f.draw(std::nullopt);
    const auto hidden = f.base + 2 * f.page, shown = f.base + 3 * f.page;
    for (const auto block : {hidden, shown}) {
        zeroFill(f, block);
        CHECK(q.Begin(block, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
        q.NoteCountedDraw();
        f.draw(q.CountingOffset(), block == shown);
        const auto ended = q.End(block, f.rt->OpenSerial());
        CHECK(ended.fallback == AgcDriver::Metal::OcclusionFallback::None);
        CHECK(f.rt->RewriteVisibilityZero(ended.counterOffset, AgcDriver::Metal::OcclusionReady,
                                          AgcDriver::Metal::OcclusionReady | AgcDriver::Metal::OcclusionZeroAsVisibleSamples));
        publish(f, block, ended.counterOffset);
    }
    f.waitAll();
    CHECK_EQ(AgcDriver::Metal::OcclusionResult(f.guest(hidden, AgcDriver::Metal::OcclusionImageBytes)), AgcDriver::Metal::OcclusionZeroAsVisibleSamples);
    CHECK_EQ(AgcDriver::Metal::OcclusionResult(f.guest(shown, AgcDriver::Metal::OcclusionImageBytes)), HalfSamples);
    q.Harvest(f.rt->CompletedSerial(), f.contents(q));
    CHECK_EQ(q.Totals().zeroAsVisible, std::uint64_t{1});
}

TEST(occlusion_probe_read_back_sees_guest_bytes_in_gpu_order) {
    // APS5_OCCLUSION_TRACE's probe: the blit copy reads what the GPU sees behind earlier recorded work (a fill here).
    Fixture f;
    const auto at = f.base + 6 * f.page;
    const std::array<std::uint32_t, 4> pattern{0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    CHECK(f.rt->Fill(at, 64, pattern));
    std::vector<std::vector<std::byte>> got;
    bool ran = false;
    f.rt->ReadBackGuest({{at, 16}, {at + 32, 8}, {0, 0}}, [&](std::vector<std::vector<std::byte>> bytes) {
        got = std::move(bytes);
        ran = true;
    });
    f.waitAll();
    CHECK(ran);
    CHECK_EQ(got.size(), std::size_t{3});
    CHECK_EQ(got[0].size(), std::size_t{16});
    CHECK_EQ(got[2].size(), std::size_t{0});
    std::uint32_t w[4];
    std::memcpy(w, got[0].data(), 16);
    CHECK_EQ(w[0], 0x11111111u);
    CHECK_EQ(w[3], 0x44444444u);
    std::memcpy(w, got[1].data(), 8);
    CHECK_EQ(w[0], 0x11111111u);  // the pattern repeats every 16 bytes
}

TEST(occlusion_counters_past_64k_count_and_the_offset_limit_is_enforced) {
    // GX-OCCLUSION-OFFSET: the full ring (256 KiB of counters) on the device; the last counter still counts, and the
    // runtime refuses a visibility buffer above 256 KiB (Metal would wrap its offsets).
    Fixture f;
    OcclusionQueries q(AgcDriver::Metal::OcclusionMaxCounters);
    f.rt->EnableVisibilityResults(q.BufferBytes());
    f.draw(std::nullopt);
    const auto block = f.base + 5 * f.page;
    for (std::uint32_t i = 0; i < AgcDriver::Metal::OcclusionMaxCounters - 1; ++i) {  // advance the cursor to the last counter
        CHECK(q.Begin(block, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
        q.NoteCountedDraw();
        q.End(block, 0);
    }
    zeroFill(f, block);
    CHECK(q.Begin(block, f.rt->CompletedSerial(), f.rt->OpenSerial(), f.contents(q)));
    CHECK_EQ(*q.CountingOffset(), AgcDriver::Metal::OcclusionVisibilityOffsetLimit - AgcDriver::Metal::OcclusionCounterBytes);
    q.NoteCountedDraw();
    f.draw(q.CountingOffset());
    endQuery(f, q, block);
    f.waitAll();
    CHECK_EQ(AgcDriver::Metal::OcclusionResult(f.guest(block, AgcDriver::Metal::OcclusionImageBytes)), HalfSamples);
    Fixture g;
    CHECK_THROWS(g.rt->EnableVisibilityResults(AgcDriver::Metal::OcclusionVisibilityOffsetLimit + 8));
}
