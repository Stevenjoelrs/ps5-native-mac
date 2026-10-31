// SPDX-License-Identifier: GPL-2.0-only
#include "ArgumentBuffers.hpp"
#include "TestMain.hpp"
#include <cstring>
#include <vector>

using namespace AgcDriver::Metal;

namespace {
// Verbatim reflection emitted by gfx/shaderc (anyps5-shaderc) for tests/spvasm/anyps5_runtime_abi_layout.spvasm.
const char* kReflection = R"({"abi_version":1,"source":"a.spv","ok":true,"stage":"compute","msl_entry":"anyps5_a","msl_version":30100,"tools":"SPIRV-Cross 300681bbcb8365a8d1eacdacdbdd0249bbf1d6b1 C API 0.68.0; v2025.1","workgroup_size":[8,8,1],"push_constants":null,"argument_buffers":[{"set":0,"buffer_index":0,"bytes":1928,"entries":[{"binding":0,"kind":"buffer","name":"Buffers","msl_type":"device Words*","id":0,"count":128,"byte_offset":0},{"binding":1,"kind":"texture","name":"SampledFloat2D","msl_type":"array<texture2d<float>, 64>","id":128,"count":64,"byte_offset":1024},{"binding":29,"kind":"storage-texture","name":"StorageFloat2D","msl_type":"array<texture2d<float, access::write>, 16>","id":192,"count":16,"byte_offset":1536},{"binding":57,"kind":"sampler","name":"Samplers","msl_type":"array<sampler, 32>","id":208,"count":32,"byte_offset":1664},{"binding":62,"kind":"buffer","name":"ShaderData","msl_type":"device ShaderDataBlock*","id":240,"count":1,"byte_offset":1920}]}],"function_constants":[{"id":100,"name":"ImageSlot","type":"uint32","default_bits":0},{"id":101,"name":"SamplerSlot","type":"uint32","default_bits":0}],"needs_buffer_size_buffer":false,"buffer_size_buffer_index":5,"capabilities":[1,56],"diagnostics":[]})";

std::uint64_t Word(const std::vector<std::uint64_t>& v, std::size_t i) { return v[i]; }
}

TEST(argbuf_parse_shaderc_reflection) {
    const auto r = ParseReflection(Json::Parse(kReflection));
    CHECK_EQ(r.mslEntry, std::string("anyps5_a"));
    CHECK_EQ(r.workgroupSize[0], 8u);
    CHECK(!r.pushConstantBytes.has_value());
    CHECK_EQ(r.argumentBuffers.size(), std::size_t(1));
    const auto& l = r.argumentBuffers[0];
    CHECK_EQ(l.bytes, 1928u);
    CHECK_EQ(l.entries.size(), std::size_t(5));
    CHECK_EQ(l.Find(57)->id, 208u);
    CHECK_EQ(r.functionConstants.size(), std::size_t(2));
    CHECK_EQ(r.functionConstants[1].id, 101u);
}

TEST(argbuf_reflection_validation) {
    std::string bad = kReflection;
    bad.replace(bad.find("\"abi_version\":1"), 15, "\"abi_version\":2");
    CHECK_THROWS(ParseReflection(Json::Parse(bad)));
    std::string notDense = kReflection;
    notDense.replace(notDense.find("\"byte_offset\":1024"), 18, "\"byte_offset\":1028");
    CHECK_THROWS(ParseReflection(Json::Parse(notDense)));
    std::string failed = kReflection;
    failed.replace(failed.find("\"ok\":true"), 9, "\"ok\":fals");
    CHECK_THROWS(Json::Parse(failed));
    CHECK_THROWS(Json::Parse("{\"a\":1,\"a\":2}"));
    CHECK_THROWS(Json::Parse("[1,]"));
    CHECK_EQ(Json::Parse("18446744073709551615").AsU64(), 18446744073709551615ull);
    CHECK_EQ(Json::Parse("\"\\u00e9\\ud83d\\ude00\"").AsString(), std::string("\xc3\xa9\xf0\x9f\x98\x80"));
}

TEST(argbuf_texture_classification) {
    auto c = ClassifyTextureType("array<texture2d<float, access::write>, 16>");
    CHECK(c.shape == TextureShape::Tex2D && c.component == TextureComponent::Float && c.writable);
    c = ClassifyTextureType("texture2d_ms_array<uint>");
    CHECK(c.shape == TextureShape::Tex2DMSArray && c.component == TextureComponent::Uint && !c.writable);
    c = ClassifyTextureType("array<depth2d<float>, 64>");
    CHECK(c.shape == TextureShape::Depth2D);
    CHECK(ClassifyTextureType("texture3d<int, access::read_write>").writable);
    CHECK_THROWS(ClassifyTextureType("sampler"));
}

TEST(argbuf_writer_fills_placeholders_and_validates) {
    const auto r = ParseReflection(Json::Parse(kReflection));
    const auto& l = r.argumentBuffers[0];
    std::vector<std::uint64_t> storage(l.bytes / 8, 0);
    ArgumentBufferWriter w(l, std::as_writable_bytes(std::span(storage)));
    w.SetBuffer(0, 3, 0x1000);
    w.SetBuffer(62, 0, 0x2000);
    w.SetTexture(1, 5, 0xAA);
    w.SetTexture(29, 0, 0xBB);
    w.SetSampler(57, 31, 0xCC);
    CHECK_THROWS(w.SetBuffer(1, 0, 0x1));      // wrong kind
    CHECK_THROWS(w.SetBuffer(0, 128, 0x1));    // past the array
    CHECK_THROWS(w.SetBuffer(5, 0, 0x1));      // not in the layout
    CHECK_THROWS(w.SetTexture(1, 0, 0));       // null descriptors are not allowed
    CHECK_THROWS(w.RequireComplete());
    Placeholders p;
    p.buffer = 0xB0;
    p.sampler = 0x50;
    p.textures[static_cast<std::size_t>(TextureShape::Tex2D)][static_cast<std::size_t>(TextureComponent::Float)][0] = 0x70;
    p.textures[static_cast<std::size_t>(TextureShape::Tex2D)][static_cast<std::size_t>(TextureComponent::Float)][1] = 0x71;
    const auto filled = w.FillUnset(p);
    CHECK_EQ(filled, std::size_t(241 - 5));
    w.RequireComplete();
    CHECK_EQ(Word(storage, 3), 0x1000ull);
    CHECK_EQ(Word(storage, 0), 0xB0ull);
    CHECK_EQ(Word(storage, 128 + 5), 0xAAull);
    CHECK_EQ(Word(storage, 128), 0x70ull);
    CHECK_EQ(Word(storage, 193), 0x71ull);  // writable placeholder for storage textures
    CHECK_EQ(Word(storage, 208 + 31), 0xCCull);
    CHECK_EQ(Word(storage, 208), 0x50ull);
    CHECK_EQ(Word(storage, 240), 0x2000ull);
    Placeholders missing;
    std::vector<std::uint64_t> other(l.bytes / 8, 0);
    ArgumentBufferWriter w2(l, std::as_writable_bytes(std::span(other)));
    CHECK_THROWS(w2.FillUnset(missing));
    CHECK_THROWS(w2.SetBufferSizeTable(0x10));  // this layout has no buffer-size member
}

TEST(argbuf_ring_allocator_wraps_and_backpressures) {
    RingAllocator ring(1024, 256);
    CHECK_EQ(*ring.Allocate(100, 1), 0ull);
    CHECK_EQ(*ring.Allocate(300, 1), 256ull);   // rounded to 512
    CHECK_EQ(*ring.Allocate(200, 2), 768ull);
    CHECK(!ring.Allocate(1, 3).has_value());    // full
    CHECK_EQ(ring.OldestSerial(), 1ull);
    ring.Retire(1);
    CHECK_EQ(ring.Used(), 256ull);
    // Head is at 0 (wrapped exactly); free space [0, 768).
    CHECK_EQ(*ring.Allocate(512, 3), 0ull);
    CHECK(!ring.Allocate(512, 3).has_value());  // only [512, 768) free
    CHECK_EQ(*ring.Allocate(256, 3), 512ull);
    ring.Retire(2);
    // Head at 768: [768, 1024) free; a 512 allocation must pad to the start, which is busy -> refused.
    CHECK(!ring.Allocate(512, 4).has_value());
    CHECK_EQ(*ring.Allocate(256, 4), 768ull);
    ring.Retire(4);
    CHECK_EQ(ring.Used(), 0ull);
    CHECK_THROWS(ring.Allocate(2048, 5));
    CHECK_THROWS(RingAllocator(1000, 256));
}

// Review G-1: the zero-copy binding sized the view (and the OpArrayLength table) as bytes + adjustment
// and never applied AnyPS5's structured-buffer overhang clip, so (a) a buffer off dword alignment got a
// different array length than on the Vulkan backend and (b) a strided buffer whose last record runs past
// its allocation failed the mapping check and aborted the dispatch.
TEST(guest_buffer_view_bytes_and_overhang_follow_anyps5) {
    CHECK_EQ(GuestBufferViewBytes(64, 0), 64ull);
    CHECK_EQ(GuestBufferViewBytes(64, 8), 72ull);
    CHECK_EQ(GuestBufferViewBytes(4, 2), 8ull);   // bytes + adjustment would be 6: one dword, not two
    CHECK_EQ(GuestBufferViewBytes(7, 3), 8ull);   // AnyPS5's formula, even below bytes + adjustment
    const std::uint64_t page = 0x4000, alloc = 0x10000000;
    // 100 records of 48 bytes ending 40 bytes past a page-aligned allocation end: clipped.
    const auto start = alloc + 0x8000 - 100 * 48 + 40;
    CHECK_EQ(TrimStructuredOverhang(start, 100 * 48, 48, alloc + 0x8000), 100 * 48 - 40ull);
    // Overhang of a whole stride or more, unknown allocation, raw buffers, page-aligned ends: unchanged.
    CHECK_EQ(TrimStructuredOverhang(start - 8, 100 * 48 + 56, 48, alloc + 0x8000), 100 * 48 + 56ull);
    CHECK_EQ(TrimStructuredOverhang(start, 100 * 48, 48, 0), 100 * 48ull);
    CHECK_EQ(TrimStructuredOverhang(start, 100 * 48, 0, alloc + 0x8000), 100 * 48ull);
    CHECK_EQ(TrimStructuredOverhang(alloc, 2 * page, 48, alloc + page), 2 * page);
}
