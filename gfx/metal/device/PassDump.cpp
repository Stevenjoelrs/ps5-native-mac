// SPDX-License-Identifier: GPL-2.0-only
#include "PassDump.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace AgcDriver::Metal {
namespace {

float Half(std::uint16_t h) {
    const std::uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}
float Small(std::uint32_t bits, int mantissa) {  // unsigned 5-bit-exponent float (R11/G11/B10)
    const std::uint32_t e = bits >> mantissa, m = bits & ((1u << mantissa) - 1);
    if (e == 0) return std::ldexp(static_cast<float>(m), -14 - mantissa);
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp(static_cast<float>(m | (1u << mantissa)), static_cast<int>(e) - 15 - mantissa);
}

struct Decoder {
    std::uint32_t bytes = 0;  // per pixel
    bool encoded = false;     // values already display-encoded (unorm/sRGB): no gamma
    void (*decode)(const std::uint8_t*, float*) = nullptr;
};

Decoder DecoderFor(MTL::PixelFormat f) {
    using P = MTL::PixelFormat;
    switch (f) {
        case P::PixelFormatRGBA8Unorm: case P::PixelFormatRGBA8Unorm_sRGB:
            return {4, true, [](const std::uint8_t* p, float* o) { for (int i = 0; i < 4; ++i) o[i] = p[i] / 255.0f; }};
        case P::PixelFormatBGRA8Unorm: case P::PixelFormatBGRA8Unorm_sRGB:
            return {4, true, [](const std::uint8_t* p, float* o) { o[0] = p[2] / 255.0f; o[1] = p[1] / 255.0f; o[2] = p[0] / 255.0f; o[3] = p[3] / 255.0f; }};
        case P::PixelFormatR8Unorm:
            return {1, true, [](const std::uint8_t* p, float* o) { o[0] = o[1] = o[2] = p[0] / 255.0f; o[3] = 1; }};
        case P::PixelFormatRG8Unorm:
            return {2, true, [](const std::uint8_t* p, float* o) { o[0] = p[0] / 255.0f; o[1] = p[1] / 255.0f; o[2] = 0; o[3] = 1; }};
        case P::PixelFormatRGB10A2Unorm:
            return {4, true, [](const std::uint8_t* p, float* o) { std::uint32_t v; std::memcpy(&v, p, 4); o[0] = (v & 1023) / 1023.0f; o[1] = ((v >> 10) & 1023) / 1023.0f; o[2] = ((v >> 20) & 1023) / 1023.0f; o[3] = (v >> 30) / 3.0f; }};
        case P::PixelFormatR16Unorm:
            return {2, true, [](const std::uint8_t* p, float* o) { std::uint16_t v; std::memcpy(&v, p, 2); o[0] = o[1] = o[2] = v / 65535.0f; o[3] = 1; }};
        case P::PixelFormatRG16Unorm:
            return {4, true, [](const std::uint8_t* p, float* o) { std::uint16_t v[2]; std::memcpy(v, p, 4); o[0] = v[0] / 65535.0f; o[1] = v[1] / 65535.0f; o[2] = 0; o[3] = 1; }};
        case P::PixelFormatRGBA16Unorm:
            return {8, true, [](const std::uint8_t* p, float* o) { std::uint16_t v[4]; std::memcpy(v, p, 8); for (int i = 0; i < 4; ++i) o[i] = v[i] / 65535.0f; }};
        case P::PixelFormatR16Uint:
            return {2, true, [](const std::uint8_t* p, float* o) { std::uint16_t v; std::memcpy(&v, p, 2); o[0] = o[1] = o[2] = v / 65535.0f; o[3] = 1; }};
        case P::PixelFormatR16Float:
            return {2, false, [](const std::uint8_t* p, float* o) { std::uint16_t v; std::memcpy(&v, p, 2); o[0] = o[1] = o[2] = Half(v); o[3] = 1; }};
        case P::PixelFormatRG16Float:
            return {4, false, [](const std::uint8_t* p, float* o) { std::uint16_t v[2]; std::memcpy(v, p, 4); o[0] = Half(v[0]); o[1] = Half(v[1]); o[2] = 0; o[3] = 1; }};
        case P::PixelFormatRGBA16Float:
            return {8, false, [](const std::uint8_t* p, float* o) { std::uint16_t v[4]; std::memcpy(v, p, 8); for (int i = 0; i < 4; ++i) o[i] = Half(v[i]); }};
        case P::PixelFormatDepth32Float:
        case P::PixelFormatR32Float:
            return {4, false, [](const std::uint8_t* p, float* o) { std::memcpy(o, p, 4); o[1] = o[2] = o[0]; o[3] = 1; }};
        case P::PixelFormatRG32Float:
            return {8, false, [](const std::uint8_t* p, float* o) { std::memcpy(o, p, 8); o[2] = 0; o[3] = 1; }};
        case P::PixelFormatRGBA32Float:
            return {16, false, [](const std::uint8_t* p, float* o) { std::memcpy(o, p, 16); }};
        case P::PixelFormatRG11B10Float:
            return {4, false, [](const std::uint8_t* p, float* o) { std::uint32_t v; std::memcpy(&v, p, 4); o[0] = Small(v & 2047, 6); o[1] = Small((v >> 11) & 2047, 6); o[2] = Small(v >> 22, 5); o[3] = 1; }};
        case P::PixelFormatRGB9E5Float:
            return {4, false, [](const std::uint8_t* p, float* o) { std::uint32_t v; std::memcpy(&v, p, 4); const int e = static_cast<int>(v >> 27) - 24; o[0] = std::ldexp(static_cast<float>(v & 511), e); o[1] = std::ldexp(static_cast<float>((v >> 9) & 511), e); o[2] = std::ldexp(static_cast<float>((v >> 18) & 511), e); o[3] = 1; }};
        default: return {};
    }
}

std::uint32_t Crc(const std::uint8_t* p, std::size_t n, std::uint32_t c = 0xffffffffu) {
    static std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) { std::uint32_t v = i; for (int k = 0; k < 8; ++k) v = (v & 1) ? 0xedb88320u ^ (v >> 1) : v >> 1; t[i] = v; }
        return t;
    }();
    for (std::size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 255] ^ (c >> 8);
    return c;
}

// Minimal PNG (RGB8, zlib stored blocks): no codec dependency.
bool WritePng(const std::string& path, int w, int h, const std::vector<std::uint8_t>& rgb) {
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(h) * (w * 3 + 1));
    for (int y = 0; y < h; ++y) { raw.push_back(0); raw.insert(raw.end(), rgb.begin() + static_cast<std::ptrdiff_t>(y) * w * 3, rgb.begin() + static_cast<std::ptrdiff_t>(y + 1) * w * 3); }
    std::vector<std::uint8_t> z{0x78, 0x01};
    std::uint32_t a = 1, b = 0;
    for (auto v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    for (std::size_t off = 0; off < raw.size() || off == 0; off += 65535) {
        const std::size_t n = std::min<std::size_t>(65535, raw.size() - off);
        z.push_back(off + n >= raw.size() ? 1 : 0);
        z.push_back(n & 255); z.push_back(n >> 8); z.push_back(~n & 255); z.push_back((~n >> 8) & 255);
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(off), raw.begin() + static_cast<std::ptrdiff_t>(off + n));
        if (n == 0) break;
    }
    const std::uint32_t ad = (b << 16) | a;
    for (int s = 24; s >= 0; s -= 8) z.push_back((ad >> s) & 255);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const auto chunk = [&](const char* type, const std::vector<std::uint8_t>& data) {
        std::uint8_t len[4] = {std::uint8_t(data.size() >> 24), std::uint8_t(data.size() >> 16), std::uint8_t(data.size() >> 8), std::uint8_t(data.size())};
        std::fwrite(len, 1, 4, f);
        std::vector<std::uint8_t> body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        std::fwrite(body.data(), 1, body.size(), f);
        const std::uint32_t c = ~Crc(body.data(), body.size());
        std::uint8_t cb[4] = {std::uint8_t(c >> 24), std::uint8_t(c >> 16), std::uint8_t(c >> 8), std::uint8_t(c)};
        std::fwrite(cb, 1, 4, f);
    };
    static const std::uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    std::fwrite(sig, 1, 8, f);
    std::vector<std::uint8_t> ihdr = {std::uint8_t(w >> 24), std::uint8_t(w >> 16), std::uint8_t(w >> 8), std::uint8_t(w), std::uint8_t(h >> 24), std::uint8_t(h >> 16), std::uint8_t(h >> 8), std::uint8_t(h), 8, 2, 0, 0, 0};
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    std::fclose(f);
    return true;
}

std::mutex fileMutex;

// APS5_DUMP_PASSES_TARGET: guest colour-target filter (hex, comma-separated). Empty means every pass.
const std::vector<std::uint64_t>& DumpTargets() {
    static const std::vector<std::uint64_t> targets = [] {
        std::vector<std::uint64_t> parsed;
        if (const char* text = std::getenv("APS5_DUMP_PASSES_TARGET")) {
            std::string_view rest{text};
            while (!rest.empty()) {
                const auto comma = rest.find(',');
                const auto token = rest.substr(0, comma);
                if (!token.empty()) parsed.push_back(std::strtoull(std::string(token).c_str(), nullptr, 16));
                if (comma == std::string_view::npos) break;
                rest.remove_prefix(comma + 1);
            }
        }
        return parsed;
    }();
    return targets;
}

}  // namespace

PassDump* PassDump::Get() {
    static PassDump* instance = [] () -> PassDump* {
        if (std::getenv("APS5_DUMP_PASSES") == nullptr && std::getenv("APS5_DUMP_PASSES_FILE") == nullptr) return nullptr;
        return new PassDump();
    }();
    return instance;
}

PassDump::PassDump() {
    if (const char* t = std::getenv("APS5_DUMP_PASSES")) at = std::strtoull(t, nullptr, 10);
    if (const char* t = std::getenv("APS5_DUMP_PASSES_FILE")) triggerFile = t;
    if (const char* t = std::getenv("APS5_DUMP_PASSES_FRAMES")) framesToDump = std::max(1, std::atoi(t));
    dir = std::getenv("APS5_DUMP_DIR") ? std::getenv("APS5_DUMP_DIR") : "/tmp/aps5-passdump";
    mkdir(dir.c_str(), 0755);
    if (const char* t = std::getenv("APS5_DUMP_CS")) {
        std::string_view rest{t};
        while (!rest.empty()) {
            const auto comma = rest.find(',');
            if (comma != 0) computeFilter.emplace_back(rest.substr(0, comma));
            if (comma == std::string_view::npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    std::fprintf(stderr, "[pass-dump] enabled: after present %llu%s%s, %d frame(s), into %s\n", static_cast<unsigned long long>(at), triggerFile.empty() ? "" : " or trigger file ", triggerFile.c_str(), framesToDump, dir.c_str());
}

void PassDump::OnPresent() {
    ++presents;
    if (active) {
        std::fprintf(stderr, "[pass-dump] frame %llu (after present %llu): %d render passes dumped\n", static_cast<unsigned long long>(frame), static_cast<unsigned long long>(presents - 1), pass);
        if (--framesLeft <= 0) active = false;
        else { ++frame; pass = 0; }
        if (!active) return;
    }
    bool start = at != 0 && presents == at;
    if (!triggerFile.empty() && access(triggerFile.c_str(), F_OK) == 0) { unlink(triggerFile.c_str()); start = true; }
    if (start) {
        active = true;
        framesLeft = framesToDump;
        frame = presents;
        pass = 0;
        std::fprintf(stderr, "[pass-dump] dumping the frame after present %llu\n", static_cast<unsigned long long>(presents));
    }
}

void PassDump::FlushDispatch(const std::string& head) {
    if (!active) { pending.clear(); return; }
    std::string text = "frame " + std::to_string(frame) + " before-pass " + std::to_string(pass) + " " + head + "\n";
    for (const auto& n : pending) text += "    note " + n + "\n";
    pending.clear();
    std::lock_guard lock(fileMutex);
    if (FILE* f = std::fopen((dir + "/passes.txt").c_str(), "a")) { std::fputs(text.c_str(), f); std::fclose(f); }
}

void PassDump::OnPassOpen(std::vector<Attachment> colours, std::string description) {
    notes.clear();
    open = std::move(colours);
    openDescription = std::move(description);
    draws = 0;
    if (std::getenv("APS5_DUMP_PASSES_DEBUG"))
        std::fprintf(stderr, "[pass-dump] tid=%llu open idx=%d active=%d colours=%zu frame=%llu [%s]\n",
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(pthread_self())),
                     pass, active ? 1 : 0, open.size(), static_cast<unsigned long long>(frame), openDescription.c_str());
}

std::function<void()> PassDump::OnPassClose(MTL::CommandBuffer* commandBuffer, MTL::Device* device, MTL::Fence* fence) {
    if (std::getenv("APS5_DUMP_PASSES_DEBUG"))
        std::fprintf(stderr, "[pass-dump] tid=%llu close idx=%d active=%d colours=%zu frame=%llu [%s]\n",
                     static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(pthread_self())),
                     pass, active ? 1 : 0, open.size(), static_cast<unsigned long long>(frame), openDescription.c_str());
    if (!active) { open.clear(); notes.clear(); pending.clear(); return {}; }
    const int index = pass++;
    const auto& filter = DumpTargets();
    if (!filter.empty()) {
        bool match = false;
        for (const auto& a : open)
            if (a.guestAddress != 0 && std::find(filter.begin(), filter.end(), a.guestAddress) != filter.end()) { match = true; break; }
        if (!match) { open.clear(); notes.clear(); return {}; }
    }
    struct Copy { Attachment a; MTL::Buffer* buffer; std::uint32_t w, h, bpp; MTL::PixelFormat format; bool skipped; std::string why; std::uint32_t depth = 1; };
    auto copies = std::make_shared<std::vector<Copy>>();
    MTL::BlitCommandEncoder* blit = nullptr;
    for (const auto& a : open) {
        Copy c{a, nullptr, 0, 0, 0, a.texture->pixelFormat(), false, {}};
        const auto type = a.texture->textureType();
        const auto d = DecoderFor(c.format);
        if (type != MTL::TextureType2D && type != MTL::TextureType2DArray && type != MTL::TextureType3D) { c.skipped = true; c.why = "texture type " + std::to_string(static_cast<int>(type)); }
        else if (d.bytes == 0) { c.skipped = true; c.why = "pixel format not decoded"; }
        if (!c.skipped) {
            c.w = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, a.texture->width() >> a.level));
            c.h = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, a.texture->height() >> a.level));
            c.bpp = d.bytes;
            if (type == MTL::TextureType3D) c.depth = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, a.texture->depth() >> a.level));
            c.buffer = device->newBuffer(static_cast<NS::UInteger>(c.w) * c.h * c.depth * c.bpp, MTL::ResourceStorageModeShared);
            if (!c.buffer) { c.skipped = true; c.why = "staging allocation failed"; }
        }
        if (!c.skipped) {
            if (!blit) { blit = commandBuffer->blitCommandEncoder(); blit->waitForFence(fence); }
            if (type == MTL::TextureType3D)  // the whole volume, slices stacked vertically
                blit->copyFromTexture(a.texture, 0, a.level, MTL::Origin(0, 0, 0), MTL::Size(c.w, c.h, c.depth), c.buffer, 0, static_cast<NS::UInteger>(c.w) * c.bpp, static_cast<NS::UInteger>(c.w) * c.h * c.bpp);
            else
            blit->copyFromTexture(a.texture, a.slice, a.level, MTL::Origin(0, 0, 0), MTL::Size(c.w, c.h, 1), c.buffer, 0, static_cast<NS::UInteger>(c.w) * c.bpp, static_cast<NS::UInteger>(c.w) * c.h * c.bpp);
        }
        copies->push_back(std::move(c));
    }
    if (blit) { blit->updateFence(fence); blit->endEncoding(); }
    const bool depthOnly = open.empty() && (openDescription.find(" d=0x") != std::string::npos || openDescription.find(" s=0x") != std::string::npos);
    open.clear();
    const auto description = openDescription + " draws " + std::to_string(draws);
    const auto frameNo = frame;
    const auto out = dir;
    auto passNotes = std::make_shared<std::vector<std::string>>(std::move(notes));
    notes.clear();
    return [copies, description, frameNo, index, out, depthOnly, passNotes] {
        if (depthOnly) {
            char buf[512];
            std::snprintf(buf, sizeof buf, "frame %llu pass %d [%s] depth-only\n", static_cast<unsigned long long>(frameNo), index, description.c_str());
            std::lock_guard lock(fileMutex);
            if (FILE* f = std::fopen((out + "/passes.txt").c_str(), "a")) { std::fputs(buf, f); std::fclose(f); }
        }
        for (auto& c : *copies) {
            char name[160];
            std::snprintf(name, sizeof name, "f%llu_p%03d_c%d_%ux%u_fmt%lu.png", static_cast<unsigned long long>(frameNo), index, c.a.index, c.w, c.h, static_cast<unsigned long>(c.format));
            std::string line;
            char buf[2048];
            if (c.skipped) {
                std::snprintf(buf, sizeof buf, "frame %llu pass %d [%s] colour %d fmt %lu guest 0x%llx: not dumped (%s)\n", static_cast<unsigned long long>(frameNo), index, description.c_str(), c.a.index, static_cast<unsigned long>(c.format), static_cast<unsigned long long>(c.a.guestAddress), c.why.c_str());
                line = buf;
            } else {
                const auto d = DecoderFor(c.format);
                const auto* src = static_cast<const std::uint8_t*>(c.buffer->contents());
                const std::uint32_t step = std::max<std::uint32_t>(1, (c.w + 959) / 960);
                const std::uint32_t fullH = c.h * c.depth;
                const int ow = static_cast<int>(c.w / step), oh = static_cast<int>(fullH / step);
                std::string sliceText;
                if (c.depth > 1) {  // 3D target: mean of (r+g+b)/3 and alpha per depth slice
                    sliceText = " slices(rgb/a)";
                    for (std::uint32_t z = 0; z < c.depth; ++z) {
                        double s = 0, sa = 0;
                        for (std::uint32_t i = 0; i < c.w * c.h; ++i) {
                            float v[4];
                            d.decode(src + (static_cast<std::size_t>(z) * c.w * c.h + i) * c.bpp, v);
                            s += (v[0] + v[1] + v[2]) / 3.0; sa += v[3];
                        }
                        char t[48];
                        std::snprintf(t, sizeof t, " %u:%.3f/%.2f", z, s / (c.w * c.h), sa / (c.w * c.h));
                        sliceText += t;
                    }
                }
                std::vector<std::uint8_t> rgb(static_cast<std::size_t>(std::max(ow, 1)) * std::max(oh, 1) * 3);
                double sum[4] = {}, mx[4] = {-INFINITY, -INFINITY, -INFINITY, -INFINITY};
                std::uint64_t nonBlack = 0, nan = 0, n = 0;
                for (int y = 0; y < oh; ++y)
                    for (int x = 0; x < ow; ++x) {
                        double acc[3] = {};
                        for (std::uint32_t yy = 0; yy < step; ++yy)
                            for (std::uint32_t xx = 0; xx < step; ++xx) {
                                float v[4];
                                d.decode(src + (static_cast<std::size_t>(y * step + yy) * c.w + (x * step + xx)) * c.bpp, v);
                                bool bad = false;
                                for (int k = 0; k < 4; ++k) {
                                    if (!std::isfinite(v[k])) { bad = true; continue; }
                                    sum[k] += v[k];
                                    mx[k] = std::max<double>(mx[k], v[k]);
                                }
                                nan += bad;
                                ++n;
                                if (v[0] > 1e-3f || v[1] > 1e-3f || v[2] > 1e-3f) ++nonBlack;
                                for (int k = 0; k < 3; ++k) acc[k] += std::isfinite(v[k]) ? std::clamp(v[k], 0.0f, 1.0f) : 0.0f;
                            }
                        for (int k = 0; k < 3; ++k) {
                            double v = acc[k] / (step * step);
                            if (!d.encoded) v = std::pow(v, 1.0 / 2.2);
                            rgb[(static_cast<std::size_t>(y) * ow + x) * 3 + k] = static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
                        }
                    }
                WritePng(out + "/" + name, std::max(ow, 1), std::max(oh, 1), rgb);
                std::snprintf(buf, sizeof buf, "frame %llu pass %d [%s] colour %d %ux%u fmt %lu guest 0x%llx: mean %.4f %.4f %.4f %.4f max %.3f %.3f %.3f %.3f nonblack %.1f%% nonfinite %llu -> %s%s\n",
                              static_cast<unsigned long long>(frameNo), index, description.c_str(), c.a.index, c.w, c.h, static_cast<unsigned long>(c.format), static_cast<unsigned long long>(c.a.guestAddress),
                              sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, mx[0], mx[1], mx[2], mx[3], 100.0 * nonBlack / std::max<std::uint64_t>(n, 1), static_cast<unsigned long long>(nan), name, sliceText.c_str());
                line = buf;
                c.buffer->release();
                c.buffer = nullptr;
            }
            std::lock_guard lock(fileMutex);
            if (FILE* f = std::fopen((out + "/passes.txt").c_str(), "a")) { std::fputs(line.c_str(), f); std::fclose(f); }
        }
        if (!passNotes->empty()) {
            std::string text;
            for (const auto& n : *passNotes) text += "frame " + std::to_string(frameNo) + " pass " + std::to_string(index) + "   note " + n + "\n";
            std::lock_guard lock(fileMutex);
            if (FILE* f = std::fopen((out + "/passes.txt").c_str(), "a")) { std::fputs(text.c_str(), f); std::fclose(f); }
        }
    };
}

bool PassDump::WantsCompute(const std::string& entry) const {
    if (!active) return false;
    for (const auto& f : computeFilter)
        if (f == "*" || entry.find(f) != std::string::npos) return true;
    return false;
}

std::function<void()> PassDump::CopyImage(MTL::BlitCommandEncoder* blit, MTL::Device* device, MTL::Texture* texture, const std::string& entry, const std::string& label) {
    const auto format = texture->pixelFormat();
    const auto d = DecoderFor(format);
    const auto type = texture->textureType();
    const auto frameNo = frame;
    const auto before = pass;
    const auto out = dir;
    const auto head = "frame " + std::to_string(frameNo) + " after-cs (before-pass " + std::to_string(before) + ") " + entry + " " + label;
    const auto w = static_cast<std::uint32_t>(texture->width()), h = static_cast<std::uint32_t>(texture->height());
    auto writeLine = [out](const std::string& line) {
        std::lock_guard lock(fileMutex);
        if (FILE* f = std::fopen((out + "/passes.txt").c_str(), "a")) { std::fputs(line.c_str(), f); std::fclose(f); }
    };
    if (d.bytes == 0 || (type != MTL::TextureType2D && type != MTL::TextureType2DArray && type != MTL::TextureTypeCube && type != MTL::TextureTypeCubeArray)) {
        char buf[512];
        std::snprintf(buf, sizeof buf, "%s %ux%u fmt %lu type %lu: not dumped\n", head.c_str(), w, h, static_cast<unsigned long>(format), static_cast<unsigned long>(type));
        writeLine(buf);
        return {};
    }
    auto* buffer = device->newBuffer(static_cast<NS::UInteger>(w) * h * d.bytes, MTL::ResourceStorageModeShared);
    if (!buffer) return {};
    blit->copyFromTexture(texture, 0, 0, MTL::Origin(0, 0, 0), MTL::Size(w, h, 1), buffer, 0, static_cast<NS::UInteger>(w) * d.bytes, static_cast<NS::UInteger>(w) * h * d.bytes);
    const int serial = computeCopies++;
    return [buffer, format, w, h, head, out, frameNo, serial, writeLine] {
        const auto d = DecoderFor(format);
        const auto* src = static_cast<const std::uint8_t*>(buffer->contents());
        const std::uint32_t step = std::max<std::uint32_t>(1, (w + 959) / 960);
        const int ow = std::max(1, static_cast<int>(w / step)), oh = std::max(1, static_cast<int>(h / step));
        std::vector<std::uint8_t> rgb(static_cast<std::size_t>(ow) * oh * 3);
        double sum[4] = {}, mx[4] = {-INFINITY, -INFINITY, -INFINITY, -INFINITY};
        std::uint64_t nonBlack = 0, nan = 0, n = 0;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                float v[4];
                d.decode(src + (static_cast<std::size_t>(y) * w + x) * d.bytes, v);
                bool bad = false;
                for (int k = 0; k < 4; ++k) {
                    if (!std::isfinite(v[k])) { bad = true; continue; }
                    sum[k] += v[k];
                    mx[k] = std::max<double>(mx[k], v[k]);
                }
                nan += bad;
                ++n;
                if (v[0] > 1e-3f || v[1] > 1e-3f || v[2] > 1e-3f) ++nonBlack;
                const int ox = static_cast<int>(x / step), oy = static_cast<int>(y / step);
                if (ox < ow && oy < oh && x % step == 0 && y % step == 0)
                    for (int k = 0; k < 3; ++k) {
                        double c = std::isfinite(v[k]) ? std::clamp(v[k], 0.0f, 1.0f) : 0.0;
                        if (!d.encoded) c = std::pow(c, 1.0 / 2.2);
                        rgb[(static_cast<std::size_t>(oy) * ow + ox) * 3 + k] = static_cast<std::uint8_t>(std::lround(c * 255.0));
                    }
            }
        char name[96];
        std::snprintf(name, sizeof name, "f%llu_cs%03d_%ux%u_fmt%lu.png", static_cast<unsigned long long>(frameNo), serial, w, h, static_cast<unsigned long>(format));
        WritePng(out + "/" + name, ow, oh, rgb);
        char buf[1024];
        std::snprintf(buf, sizeof buf, "%s %ux%u fmt %lu: mean %.4f %.4f %.4f %.4f max %.3f %.3f %.3f %.3f nonblack %.1f%% nonfinite %llu -> %s\n",
                      head.c_str(), w, h, static_cast<unsigned long>(format), sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, mx[0], mx[1], mx[2], mx[3],
                      100.0 * nonBlack / std::max<std::uint64_t>(n, 1), static_cast<unsigned long long>(nan), name);
        writeLine(buf);
        buffer->release();
    };
}

}  // namespace AgcDriver::Metal
