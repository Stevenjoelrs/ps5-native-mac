// SPDX-License-Identifier: GPL-2.0-only
// Host render-target textures (GX-RT-HOST): one identity for a target and a sampled texture of the same guest
// surface, the whole-surface write-back plan (CPU model of upload + write-back over AnyPS5's layouts), and the
// bind / batch-end write-back lifecycle against a model of AnyPS5's write tracker (UnchangedSince, review G-2).
#include "Common.hpp"
#include "Detile.hpp"
#include "DrawState.hpp"
#include "HostTargets.hpp"
#include "RenderTargets.hpp"
#include "TestMain.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include <cstring>
#include <map>
#include <random>
#include <vector>

using namespace AgcDriver::Metal;
using AgcDriver::Graphics::GuestTextureResource;
using AgcDriver::Graphics::TextureDimension;
using AgcDriver::Graphics::TextureTileMode;
using Shape = ShaderRecompiler::DescriptorImageShape;

namespace {

constexpr std::uint64_t Base = 0x10000000;

// AnyPS5's write tracker (GuestMemory.cpp), as in test_texture_cache: a global clock advanced by every collect
// and store; stores stamp 64 KiB blocks; UnchangedSince(range, g) holds while no block is stamped after g.
struct Tracker {
    std::uint64_t clock = 0;
    std::map<std::uint64_t, std::uint64_t> stamps;
    std::uint64_t Collect() { return ++clock; }
    std::uint64_t Store(std::uint64_t begin, std::uint64_t end) {
        ++clock;
        for (auto b = begin / 65536; b <= (end - 1) / 65536; ++b) stamps[b] = clock;
        return clock;
    }
    bool UnchangedSince(std::uint64_t begin, std::uint64_t end, std::uint64_t g) const {
        for (auto b = begin / 65536; b <= (end - 1) / 65536; ++b)
            if (const auto it = stamps.find(b); it != stamps.end() && it->second > g) return false;
        return true;
    }
    TextureCache::UnchangedSince Range(std::uint64_t begin, std::uint64_t end) const {
        return [this, begin, end](std::uint64_t g) { return UnchangedSince(begin, end, g); };
    }
};

// What AnyPS5's SurfaceForTarget produces for a single-mip 2D target (dstSel identity, no DCC).
GuestTextureResource Surface(std::uint32_t guestFormat, std::uint32_t w, std::uint32_t h, TextureTileMode tile, TextureDimension dim = TextureDimension::k2D, std::uint32_t mips = 1, std::uint32_t lastArrayOrDepth = 0, std::uint64_t base = Base) {
    GuestTextureResource r{};
    r.baseAddress = base;
    r.width = w;
    r.height = h;
    r.depthOrLastArray = lastArrayOrDepth;
    r.mipCount = mips;
    r.allocatedMipCount = mips;
    r.lastLevel = mips - 1;
    r.tileMode = tile;
    r.dimension = dim;
    r.format = guestFormat;
    r.pipeBankXor = 0;
    r.dstSelX = 4;
    r.dstSelY = 5;
    r.dstSelZ = 6;
    r.dstSelW = 7;
    return r;
}

std::uint32_t VkOf(const GuestTextureResource& r) { return AgcDriver::Graphics::ResolveTextureFormatValue(r.format); }

// The sampled path's request for the same surface (MetalDevice: DecodeTextureResource + ResolveTextureFormat).
GuestImagePlan Sampled(const GuestTextureResource& r, Shape shape, const char* msl) {
    GuestImageRequest q;
    q.resource = r;
    q.vkFormat = VkOf(r);
    q.components = ViewComponents(r, false);
    q.tileMode = r.tileMode;
    q.shape = shape;
    q.shaderClass = ClassifyTextureType(msl);
    return PlanGuestImage(q);
}

DrawPlan PlanFor(const RenderTargetInput& in) {
    DrawPlan p;
    p.renderWidth = in.renderWidth;
    p.renderHeight = in.renderHeight;
    p.renderLayers = in.renderLayers;
    p.sampleCount = in.samples;
    for (const auto& c : in.colors)
        if (const auto f = MapFormat(c.vkFormat); f && c.exportIndex < MaxColorAttachments) p.colorFormats[c.exportIndex] = f->format;
    if (in.depth) p.depthFormat = MapDepthFormat(in.depth->vkFormat, in.depth->stencilAddress != 0, true);
    return p;
}

RenderTargetInput OneColor(std::uint32_t vkFormat, std::uint32_t w, std::uint32_t h, std::uint64_t address = Base) {
    RenderTargetInput in;
    in.renderWidth = w;
    in.renderHeight = h;
    ColorTargetInput c;
    c.address = address;
    c.width = w;
    c.height = h;
    c.vkFormat = vkFormat;
    in.colors.push_back(c);
    return in;
}

template <typename F>
const char* ItemOf(F&& f) {
    try {
        f();
    } catch (const NotImplemented& e) {
        return e.item;
    } catch (const MetalBackendError&) {
        return "backend";
    } catch (...) {
        return "other";
    }
    return "none";
}

const auto NoRenderUsage = [](std::uint64_t) { return false; };
const auto RenderUsage = [](std::uint64_t) { return true; };

}

TEST(host_targets_color_target_and_sampled_texture_share_one_key) {
    // RGBA8 1920x1080 SW_64KB_R_X target (guest format 56 = VK_FORMAT_R8G8B8A8_UNORM).
    const auto surface = Surface(56, 1920, 1080, TextureTileMode::kR64KBX);
    const auto in = OneColor(VkOf(surface), 1920, 1080);
    const auto plan = PlanRenderTargets(in, PlanFor(in));
    const auto target = PlanColorTargetSurface(*plan.colors[0], surface, VkOf(surface));
    const auto sampled = Sampled(surface, Shape::Image2D, "texture2d<float>");
    CHECK(target.kind == HostTargetKind::Color);
    CHECK(target.key == sampled.key);
    CHECK_EQ(TextureKeyHash{}(target.key), TextureKeyHash{}(sampled.key));
    CHECK_EQ(target.guestBase, sampled.guestBase);
    CHECK_EQ(target.guestBytes, sampled.guestBytes);
    CHECK(target.texture.renderTarget);
    CHECK(!sampled.texture.renderTarget);
    auto same = target.texture;
    same.renderTarget = false;
    CHECK(same == sampled.texture);  // one host texture serves both: only the usage bit differs
    CHECK_EQ(target.texture.type, Mtl::TextureType2DArray);
    CHECK_EQ(target.texture.format, Mtl::PixelFormatRGBA8Unorm);
    CHECK_EQ(target.image.surfaceRetiles.size(), target.image.uploadDetiles.size());
    CHECK(sampled.surfaceRetiles.empty());

    // The cache resolves both to the same entry.
    Tracker tracker;
    TextureCache cache(1ull << 30);
    const auto g = tracker.Collect();
    cache.Insert(target.key, 7, target.texture.bytes, target.guestBase, target.guestBase + target.guestBytes, g);
    const auto hit = cache.Find(sampled.key, tracker.Collect(), tracker.Range(sampled.guestBase, sampled.guestBase + sampled.guestBytes));
    CHECK(hit.entry != nullptr && hit.entry->handle == 7ull && !hit.needsUpload);

    // Another view format of the same memory (sRGB, guest 130) is another key over the same bytes.
    auto srgb = surface;
    srgb.format = 130;
    const auto other = Sampled(srgb, Shape::Image2D, "texture2d<float>");
    CHECK(!(other.key == target.key));
    CHECK_EQ(cache.Overlapping(other.guestBase, other.guestBase + other.guestBytes).size(), 1u);

    // 2D-array slice (ArraySurfaceForTarget) and 3D slice: the same key as the T# over the array / volume.
    auto arrayIn = OneColor(VkOf(surface), 256, 256);
    arrayIn.colors[0].arrayAddress = Base;
    arrayIn.colors[0].arrayLastSlice = 3;
    arrayIn.colors[0].arraySlice = 2;
    arrayIn.colors[0].address = Base + 0x40000 * 2;
    const auto arrayPlan = PlanRenderTargets(arrayIn, PlanFor(arrayIn));
    const auto arraySurface = Surface(56, 256, 256, TextureTileMode::kR64KBX, TextureDimension::k2DArray, 1, 3);
    const auto arrayTarget = PlanColorTargetSurface(*arrayPlan.colors[0], arraySurface, VkOf(arraySurface));
    CHECK(arrayTarget.key == Sampled(arraySurface, Shape::Image2DArray, "texture2d_array<float>").key);
    CHECK_EQ(arrayTarget.texture.arrayLength, 4u);
    auto volumeIn = OneColor(VkOf(surface), 64, 64);
    volumeIn.colors[0].depth = 8;
    volumeIn.colors[0].depthSlice = 5;
    const auto volumePlan = PlanRenderTargets(volumeIn, PlanFor(volumeIn));
    const auto volumeSurface = Surface(56, 64, 64, TextureTileMode::kR64KBX, TextureDimension::k3D, 1, 7);
    const auto volumeTarget = PlanColorTargetSurface(*volumePlan.colors[0], volumeSurface, VkOf(volumeSurface));
    CHECK(volumeTarget.key == Sampled(volumeSurface, Shape::Image3D, "texture3d<float>").key);
    CHECK_EQ(volumeTarget.texture.type, Mtl::TextureType3D);

    // A mipmapped target rendering mip 2 lives in the full chain (key of the T# over the chain).
    auto mipIn = OneColor(VkOf(surface), 64, 32);
    mipIn.colors[0].surfaceAddress = Base;
    mipIn.colors[0].surfaceWidth = 256;
    mipIn.colors[0].surfaceHeight = 128;
    mipIn.colors[0].mipCount = 4;
    mipIn.colors[0].mip = 2;
    mipIn.colors[0].address = Base + 0x30000;
    const auto mipPlan = PlanRenderTargets(mipIn, PlanFor(mipIn));
    const auto mipSurface = Surface(56, 256, 128, TextureTileMode::kR64KBX, TextureDimension::k2D, 4);
    const auto mipTarget = PlanColorTargetSurface(*mipPlan.colors[0], mipSurface, VkOf(mipSurface));
    CHECK(mipTarget.key == Sampled(mipSurface, Shape::Image2D, "texture2d<float>").key);
    CHECK_EQ(mipTarget.texture.mipCount, 4u);
}

TEST(host_targets_color_surface_disagreements_are_refused) {
    const auto surface = Surface(56, 1920, 1080, TextureTileMode::kR64KBX);
    const auto in = OneColor(VkOf(surface), 1920, 1080);
    const auto plan = PlanRenderTargets(in, PlanFor(in));
    const auto& a = *plan.colors[0];
    auto moved = surface;
    moved.baseAddress = Base + 0x10000;
    CHECK_EQ(std::string(ItemOf([&] { PlanColorTargetSurface(a, moved, VkOf(moved)); })), std::string("backend"));
    auto wider = surface;  // RGBA16F surface behind an RGBA8 attachment
    wider.format = 71;
    CHECK_EQ(std::string(ItemOf([&] { PlanColorTargetSurface(a, wider, VkOf(wider)); })), std::string("backend"));
    auto smaller = surface;
    smaller.width = 1280;
    CHECK_EQ(std::string(ItemOf([&] { PlanColorTargetSurface(a, smaller, VkOf(smaller)); })), std::string("backend"));
    auto mips = surface;
    mips.mipCount = 2;
    mips.allocatedMipCount = 2;
    mips.lastLevel = 1;
    CHECK_EQ(std::string(ItemOf([&] { PlanColorTargetSurface(a, mips, VkOf(mips)); })), std::string("backend"));
    // DCC address of a target whose keys PlanRenderTargets resolved: planned without it (no GX-TEX-DCC).
    auto dcc = surface;
    dcc.dccAddress = 0x20000000;
    CHECK_EQ(std::string(ItemOf([&] { PlanColorTargetSurface(a, dcc, VkOf(dcc)); })), std::string("none"));
}

TEST(host_targets_whole_surface_write_back_inverts_the_upload) {
    // CPU model: guest -> uploadDetiles -> linear (the texture's contents through uploadCopies) ->
    // surfaceRetiles -> guest. A mip chain with a packed tail and an array, two tile modes.
    struct Case {
        GuestTextureResource r;
    };
    const Case cases[] = {
        {Surface(56, 200, 72, TextureTileMode::kR64KBX, TextureDimension::k2D, 6)},
        {Surface(71, 64, 64, TextureTileMode::kS64KBX, TextureDimension::k2DArray, 3, 2)},
        {Surface(56, 32, 32, TextureTileMode::kZ64KBX, TextureDimension::k3D, 1, 7)},
    };
    std::uint32_t seed = 11;
    for (const auto& c : cases) {
        GuestImageRequest q;
        q.resource = c.r;
        q.vkFormat = VkOf(c.r);
        q.components = ViewComponents(c.r, false);
        q.tileMode = c.r.tileMode;
        q.shape = c.r.dimension == TextureDimension::k3D ? Shape::Image3D : c.r.dimension == TextureDimension::k2DArray ? Shape::Image2DArray : Shape::Image2D;
        q.shaderClass = ClassifyTextureType(c.r.dimension == TextureDimension::k3D ? "texture3d<float>" : c.r.dimension == TextureDimension::k2DArray ? "texture2d_array<float>" : "texture2d<float>");
        q.renderTarget = true;
        const auto plan = PlanGuestImage(q);
        CHECK(plan.texture.renderTarget);
        CHECK_EQ(plan.surfaceRetiles.size(), plan.uploadDetiles.size());
        std::mt19937 rng(seed++);
        std::vector<std::byte> guest(plan.guestBytes);
        for (auto& b : guest) b = static_cast<std::byte>(rng() & 0xff);
        std::vector<std::byte> linear(plan.uploadLinearBytes);
        for (const auto& d : plan.uploadDetiles) ExecuteDetileOnCpu(d, guest, linear);
        // Write-back over the unchanged texture leaves guest memory byte-identical.
        auto back = guest;
        for (const auto& d : plan.surfaceRetiles) ExecuteDetileOnCpu(d, linear, back);
        CHECK(back == guest);
        // Rendered texels (every linear byte changed) reach exactly the elements the upload read.
        std::vector<std::byte> rendered(linear.size());
        for (std::size_t i = 0; i < rendered.size(); ++i) rendered[i] = linear[i] ^ std::byte{0x5a};
        auto written = guest;
        for (const auto& d : plan.surfaceRetiles) ExecuteDetileOnCpu(d, rendered, written);
        std::vector<std::byte> again(linear.size());
        for (const auto& d : plan.uploadDetiles) ExecuteDetileOnCpu(d, written, again);
        // Compare the texel bytes (the linear layout's row/level padding holds no texels).
        const std::vector<std::byte> ones(guest.size(), std::byte{0xff});
        std::vector<std::byte> texels(linear.size());
        for (const auto& d : plan.uploadDetiles) ExecuteDetileOnCpu(d, ones, texels);
        std::size_t texelBytes = 0, mismatches = 0;
        for (std::size_t i = 0; i < texels.size(); ++i) {
            if (texels[i] != std::byte{0xff}) continue;
            ++texelBytes;
            if (again[i] != rendered[i]) ++mismatches;
        }
        CHECK(texelBytes > 0);
        CHECK_EQ(mismatches, std::size_t(0));
    }
}

TEST(host_targets_bind_and_batch_end_write_back_lifecycle) {
    Tracker tracker;
    TextureCache cache(1ull << 30);
    const auto surface = Surface(56, 1920, 1080, TextureTileMode::kR64KBX);
    const auto in = OneColor(VkOf(surface), 1920, 1080);
    const auto rt = PlanRenderTargets(in, PlanFor(in));
    const auto target = PlanColorTargetSurface(*rt.colors[0], surface, VkOf(surface));
    const auto begin = target.guestBase, end = target.guestBase + target.guestBytes;
    std::uint64_t serial = 1;

    // An sRGB sampled copy of the same bytes, uploaded before any rendering.
    auto srgbSurface = surface;
    srgbSurface.format = 130;
    const auto srgb = Sampled(srgbSurface, Shape::Image2D, "texture2d<float>");
    cache.Insert(srgb.key, 50, srgb.texture.bytes, srgb.guestBase, srgb.guestBase + srgb.guestBytes, tracker.Collect());

    // 1. First bind: no copy, Load: create + upload; then authoritative and pending write-back.
    auto collected = tracker.Collect();
    auto bind = PlanTargetBind(cache, target, false, collected, tracker.Range(begin, end), RenderUsage);
    CHECK_EQ(bind.handle, 0ull);
    CHECK(bind.upload && !bind.recreate && bind.writeBackFirst.empty());
    cache.Insert(target.key, 1, target.texture.bytes, begin, end, collected);
    CommitTargetBind(cache, target, 1, true, collected, serial);
    CHECK(cache.Entry(1)->authoritative);
    CHECK_EQ(cache.PendingWriteBacks().size(), 1u);

    // 2. A draw sampling the same surface in the same batch reads the rendered texture itself.
    auto hit = cache.Find(Sampled(surface, Shape::Image2D, "texture2d<float>").key, tracker.Collect(), tracker.Range(begin, end));
    CHECK(hit.entry != nullptr && hit.entry->handle == 1ull && !hit.needsUpload);
    // ...while the sRGB copy over the same bytes waits for the write-back (it is an alias of other key).
    CHECK_EQ(PlanAliasWriteBacks(cache, begin, end, srgb.key).size(), 1u);
    CHECK(PlanAliasWriteBacks(cache, begin, end, target.key).empty());
    // Rebinding the same target in the batch: same texture, no upload over the GPU results.
    bind = PlanTargetBind(cache, target, false, tracker.Collect(), tracker.Range(begin, end), RenderUsage);
    CHECK_EQ(bind.handle, 1ull);
    CHECK(!bind.upload && bind.writeBackFirst.empty());

    // 3. Batch end: write-back recorded, range stamped; the target is clean and current at the stamp, the sRGB
    // copy is stale.
    const auto stamp = tracker.Store(begin, end);
    CHECK(cache.NoteWriteBack(1, stamp).empty());
    CHECK(!cache.Entry(1)->authoritative);
    CHECK(cache.PendingWriteBacks().empty());
    CHECK(cache.Find(srgb.key, tracker.Collect(), tracker.Range(begin, end)).needsUpload);
    CHECK_THROWS(cache.NoteWriteBack(1, stamp));  // nothing pending any more
    ++serial;

    // 4. Next batch: the written-back texture is current by UnchangedSince (no re-detile, review G-2), even
    // though the global clock moved on (collects and stores elsewhere).
    tracker.Store(0x70000000, 0x70010000);
    bind = PlanTargetBind(cache, target, false, tracker.Collect(), tracker.Range(begin, end), RenderUsage);
    CHECK_EQ(bind.handle, 1ull);
    CHECK(!bind.upload);
    CommitTargetBind(cache, target, 1, false, 0, serial);
    CHECK(cache.NoteWriteBack(1, tracker.Store(begin, end)).empty());
    // A CPU store into the surface afterwards: the next bind re-detiles.
    tracker.Store(begin + 0x1000, begin + 0x2000);
    cache.InvalidateRange(begin + 0x1000, begin + 0x2000);
    bind = PlanTargetBind(cache, target, false, tracker.Collect(), tracker.Range(begin, end), RenderUsage);
    CHECK(bind.upload);
    // ...unless the pass clears the whole surface.
    bind = PlanTargetBind(cache, target, true, tracker.Collect(), tracker.Range(begin, end), RenderUsage);
    CHECK(!bind.upload);
    // A not write-watched range (collect 0) always re-detiles a clean copy.
    bind = PlanTargetBind(cache, target, false, 0, tracker.Range(begin, end), RenderUsage);
    CHECK(bind.upload);
}

TEST(host_targets_aliases_usage_and_whole_clears) {
    Tracker tracker;
    TextureCache cache(1ull << 30);
    const auto surface = Surface(56, 512, 512, TextureTileMode::kR64KBX);
    const auto in = OneColor(VkOf(surface), 512, 512);
    const auto a = PlanColorTargetSurface(*PlanRenderTargets(in, PlanFor(in)).colors[0], surface, VkOf(surface));
    const auto begin = a.guestBase, end = a.guestBase + a.guestBytes;

    // A sampled-only copy of the same key: recreated with render usage, re-uploaded (or not, when cleared).
    cache.Insert(a.key, 3, a.texture.bytes, begin, end, tracker.Collect());
    auto bind = PlanTargetBind(cache, a, false, tracker.Collect(), tracker.Range(begin, end), NoRenderUsage);
    CHECK_EQ(bind.handle, 3ull);
    CHECK(bind.recreate && bind.upload);
    bind = PlanTargetBind(cache, a, true, tracker.Collect(), tracker.Range(begin, end), NoRenderUsage);
    CHECK(bind.recreate && !bind.upload);
    CommitTargetBind(cache, a, 3, false, 0, 1);

    // A second target of another key over the same bytes (RGBA16F 256x512 view): A is written back first and
    // B's existing clean copy re-detiles after it.
    const auto wide = Surface(71, 256, 512, TextureTileMode::kR64KBX);
    const auto inB = OneColor(VkOf(wide), 256, 512);
    const auto b = PlanColorTargetSurface(*PlanRenderTargets(inB, PlanFor(inB)).colors[0], wide, VkOf(wide));
    CHECK(!(b.key == a.key));
    cache.Insert(b.key, 4, b.texture.bytes, b.guestBase, b.guestBase + b.guestBytes, tracker.Collect());
    bind = PlanTargetBind(cache, b, false, tracker.Collect(), tracker.Range(b.guestBase, b.guestBase + b.guestBytes), RenderUsage);
    CHECK_EQ(bind.writeBackFirst.size(), 1u);
    CHECK_EQ(bind.writeBackFirst[0], 3ull);
    CHECK_EQ(bind.handle, 4ull);
    CHECK(bind.upload);  // Find saw it current, but A's write-back changes the bytes after its upload
    CHECK(cache.NoteWriteBack(3, tracker.Store(begin, end)).empty());
    const auto g = tracker.Collect();
    CommitTargetBind(cache, b, 4, true, g, 2);
    CHECK(cache.Entry(4)->authoritative && !cache.Entry(3)->authoritative);
    CHECK(cache.Entry(3)->stale == false);  // A wrote the bytes back itself: current at its stamp...
    // ...until B's write-back stamps the range again.
    CHECK(cache.NoteWriteBack(4, tracker.Store(b.guestBase, b.guestBase + b.guestBytes)).empty());
    CHECK(cache.Find(a.key, tracker.Collect(), tracker.Range(begin, end)).needsUpload);

    // Two authoritative textures over the same bytes are a sync bug, reported.
    cache.MarkAuthoritative(3);
    cache.MarkAuthoritative(4);
    CHECK_EQ(cache.NoteWriteBack(3, tracker.Store(begin, end)).size(), 1u);
    cache.MarkAuthoritative(3);
    CHECK_THROWS(PlanTargetBind(cache, b, false, tracker.Collect(), tracker.Range(b.guestBase, b.guestBase + b.guestBytes), RenderUsage));

    // Whole-surface clears: one level, one slice, render area = surface; packed depth/stencil needs both aspects.
    RenderTargetPlan plan;
    plan.width = 512;
    plan.height = 512;
    AttachmentPlan cleared;
    cleared.target.width = 512;
    cleared.target.height = 512;
    cleared.clear = ClearValue{};
    plan.colors[0] = cleared;
    auto mip = cleared;
    mip.target.mipCount = 2;
    plan.colors[1] = mip;
    auto loaded = cleared;
    loaded.clear.reset();
    plan.colors[2] = loaded;
    auto larger = cleared;
    larger.target.width = 1024;
    plan.colors[3] = larger;
    plan.depth = cleared;
    plan.stencil = loaded;
    plan.packedDepthStencil = true;
    auto whole = WholeSurfaceClears(plan);
    CHECK(whole[0] && !whole[1] && !whole[2] && !whole[3] && !whole[4]);
    CHECK(!whole[8] && !whole[9]);
    plan.stencil = cleared;
    whole = WholeSurfaceClears(plan);
    CHECK(whole[8] && whole[9]);
    plan.packedDepthStencil = false;
    plan.stencil = loaded;
    whole = WholeSurfaceClears(plan);
    CHECK(whole[8] && !whole[9]);
}

TEST(host_targets_depth_planes_are_host_resident) {
    CHECK_EQ(DepthPlaneBytes(1920, 1080, 4), 1920ull * 1152 * 4);
    CHECK_EQ(DepthPlaneBytes(1920, 1080, 2), 2048ull * 1152 * 2);
    CHECK_EQ(DepthPlaneBytes(1920, 1080, 1), 2048ull * 1280);
    CHECK_THROWS(DepthPlaneBytes(64, 64, 3));

    RenderTargetInput in;
    in.renderWidth = 1920;
    in.renderHeight = 1080;
    in.depth = DepthTargetInput{};
    auto& d = *in.depth;
    d.address = 0x8000000;
    d.stencilAddress = 0x9000000;
    d.width = 1920;
    d.height = 1080;
    d.vkFormat = Vk::FORMAT_D32_SFLOAT;
    d.htileAddress = 0xa000;
    d.depthCleared = true;
    const auto plan = PlanRenderTargets(in, PlanFor(in));
    const auto z = PlanDepthTargetSurface(*plan.depth);
    const auto s = PlanDepthTargetSurface(*plan.stencil);
    CHECK(z.kind == HostTargetKind::Depth);
    CHECK_EQ(z.key.dimension, DepthPlaneKeyDimension);
    CHECK_EQ(z.key.vkFormat, static_cast<std::uint32_t>(Mtl::PixelFormatDepth32Float));
    CHECK_EQ(z.guestBytes, DepthPlaneBytes(1920, 1080, 4));
    CHECK_EQ(s.guestBytes, DepthPlaneBytes(1920, 1080, 1));
    CHECK(z.texture.renderTarget);
    CHECK_EQ(z.texture.type, Mtl::TextureType2D);
    // A T# over the Z plane (R32F, depth-compared or not) is never the depth plane's key.
    const auto asTexture = Sampled(Surface(22, 1920, 1080, TextureTileMode::kZ64KBX, TextureDimension::k2D, 1, 0, 0x8000000), Shape::Image2D, "texture2d<float>");
    CHECK(!(asTexture.key == z.key));

    Tracker tracker;
    TextureCache cache(z.texture.bytes);  // budget exactly one plane
    const auto whole = WholeSurfaceClears(plan);
    CHECK(whole[8] && !whole[9]);
    // Z cleared by HTILE on first use: created without an upload. The stencil plane is not cleared:
    // its guest texels are scheduled for the Z64KBX detile upload.
    auto bind = PlanTargetBind(cache, z, whole[8], tracker.Collect(), tracker.Range(z.guestBase, z.guestBase + z.guestBytes), RenderUsage);
    CHECK(bind.handle == 0 && !bind.upload);
    bind = PlanTargetBind(cache, s, whole[9], tracker.Collect(), tracker.Range(s.guestBase, s.guestBase + s.guestBytes), RenderUsage);
    CHECK(bind.handle == 0 && bind.upload);
    cache.Insert(z.key, 9, z.texture.bytes, z.guestBase, z.guestBase + z.guestBytes, tracker.Collect());
    CommitTargetBind(cache, z, 9, false, 0, 1);
    CHECK(cache.Entry(9)->hostOnly && cache.Entry(9)->authoritative);
    CHECK(cache.PendingWriteBacks().empty());  // never written back at batch end
    // Later passes keep it (authoritative: no upload, even though guest bytes changed under it).
    tracker.Store(z.guestBase, z.guestBase + 0x100);
    bind = PlanTargetBind(cache, z, false, tracker.Collect(), tracker.Range(z.guestBase, z.guestBase + z.guestBytes), RenderUsage);
    CHECK(bind.handle == 9ull && !bind.upload);
    // Pinned: eviction never plans it, not even as a write-back.
    cache.SetBudget(1);
    const auto evict = cache.PlanEviction(0, 100);
    CHECK(evict.drop.empty() && evict.writeBack.empty());
    // Colour targets or sampled textures over a rendered depth plane need a depth write-back path.
    CHECK_EQ(std::string(ItemOf([&] { PlanAliasWriteBacks(cache, asTexture.guestBase, asTexture.guestBase + asTexture.guestBytes, asTexture.key); })), std::string("GX-RT-DEPTH-SAMPLE"));
    CHECK_THROWS(cache.NoteWriteBack(9, 1));
}
