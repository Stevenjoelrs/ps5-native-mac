// SPDX-License-Identifier: GPL-2.0-only
#include "TestMain.hpp"
#include "VariantManifest.hpp"
#include <string>
#include <vector>

using namespace AgcDriver::Metal;

namespace {
const char* kReflection = R"({"abi_version":1,"source":"a.spv","ok":true,"stage":"compute","msl_entry":"anyps5_a","msl_version":30100,"tools":"t","workgroup_size":[64,1,1],"push_constants":{"buffer_index":4,"bytes":128},"argument_buffers":[{"set":0,"buffer_index":0,"bytes":16,"entries":[{"binding":0,"kind":"buffer","name":"Buffers","msl_type":"device Words*","id":0,"count":2,"byte_offset":0}]}],"function_constants":[],"needs_buffer_size_buffer":false,"buffer_size_buffer_index":5,"capabilities":[],"diagnostics":[]})";
std::string Manifest(const std::string& key, int library = 0) {
    return std::string(R"({"abi_version":1,"libraries":["game.metallib"],"variants":[{"key":")") + key + "\",\"library\":" + std::to_string(library) + ",\"reflection\":" + kReflection + "}]}";
}
}

TEST(manifest_parse_and_lookup) {
    const auto m = VariantManifest::Parse(Manifest("00000000deadbeef"));
    CHECK_EQ(m.Size(), std::size_t(1));
    CHECK_EQ(m.Libraries()[0], std::string("game.metallib"));
    const auto* v = m.Find(0xdeadbeef);
    CHECK(v != nullptr);
    CHECK_EQ(v->reflection.mslEntry, std::string("anyps5_a"));
    CHECK_EQ(*v->reflection.pushConstantBytes, 128u);
    CHECK(m.Find(1) == nullptr);
}

TEST(manifest_miss_is_a_hard_error_with_the_request) {
    const auto m = VariantManifest::Parse(Manifest("00000000deadbeef"));
    const std::vector<std::byte> request{std::byte{0x01}, std::byte{0xab}, std::byte{0xff}};
    bool thrown = false;
    try {
        (void)m.Require(0x1234, request);
    } catch (const VariantMissing& e) {
        thrown = true;
        CHECK_EQ(e.key, 0x1234ull);
        CHECK_EQ(e.requestHex, std::string("01abff"));
        CHECK(std::string(e.what()).find("no runtime compilation") != std::string::npos);
    }
    CHECK(thrown);
    CHECK_EQ(&m.Require(0xdeadbeef, request), m.Find(0xdeadbeef));
}

TEST(manifest_validation_and_keys) {
    CHECK_THROWS(VariantManifest::Parse(Manifest("deadbeef")));            // not 16 digits
    CHECK_THROWS(VariantManifest::Parse(Manifest("8000000000000001")));    // internal-kernel range
    CHECK_THROWS(VariantManifest::Parse(Manifest("00000000DEADBEEF")));    // not lowercase
    CHECK_THROWS(VariantManifest::Parse(Manifest("00000000deadbeef", 1)));  // library index
    const std::vector<std::byte> a{std::byte{1}, std::byte{2}}, b{std::byte{2}, std::byte{1}};
    CHECK(VariantKeyOf(a) != VariantKeyOf(b));
    CHECK((VariantKeyOf(a) >> 63) == 0);
    CHECK_EQ(VariantKeyOf(a), VariantKeyOf(a));
}

TEST(manifest_spirv_variant_key) {
    const std::uint32_t module[] = {0x07230203u, 0x00010400u, 0u, 5u, 0u};
    const std::uint32_t other[] = {0x07230203u, 0x00010400u, 0u, 6u, 0u};
    const auto key = SpirvVariantKey(module);
    CHECK_EQ(key >> 63, 0ull);
    CHECK(key != SpirvVariantKey(other));
    // Same bytes, same key: the words are hashed as their little-endian bytes (FNV-1a 64).
    std::byte bytes[sizeof(module)];
    for (std::size_t i = 0; i < 5; ++i)
        for (int b = 0; b < 4; ++b) bytes[i * 4 + b] = static_cast<std::byte>(module[i] >> (8 * b));
    CHECK_EQ(key, VariantKeyOf(bytes));
    CHECK_EQ(SpirvVariantKey({}), 0xcbf29ce484222325ull & ~(1ull << 63));
}
