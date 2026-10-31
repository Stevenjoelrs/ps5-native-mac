// SPDX-License-Identifier: GPL-2.0-only
// GX-BIND-CACHE: key builder, bounded signature cache, verify comparison and stats line (core/BindCache.hpp).
#include "BindCache.hpp"
#include "TestMain.hpp"

#include <array>
#include <cstring>
#include <string>
#include <vector>

using namespace AgcDriver::Metal::BindCache;

namespace {
std::vector<std::byte> Elements(std::initializer_list<std::uint64_t> values) {
    std::vector<std::byte> out(values.size() * 8);
    std::size_t i = 0;
    for (const auto v : values) std::memcpy(out.data() + 8 * i++, &v, 8);
    return out;
}
}  // namespace

TEST(bind_cache_mode_kill_switch_wins) {
    CHECK(ParseMode(nullptr, nullptr) == Mode::On);
    CHECK(ParseMode("", "") == Mode::On);
    CHECK(ParseMode("0", "0") == Mode::On);
    CHECK(ParseMode(nullptr, "1") == Mode::Verify);
    CHECK(ParseMode("1", nullptr) == Mode::Off);
    CHECK(ParseMode("1", "1") == Mode::Off);  // the kill switch beats verify
}

TEST(bind_cache_max_entries_parse) {
    CHECK_EQ(ParseMaxEntries(nullptr), std::size_t{8192});
    CHECK_EQ(ParseMaxEntries(""), std::size_t{8192});
    CHECK_EQ(ParseMaxEntries("junk"), std::size_t{8192});
    CHECK_EQ(ParseMaxEntries("3"), std::size_t{16});
    CHECK_EQ(ParseMaxEntries("100000"), std::size_t{100000});
}

TEST(bind_cache_key_builder_distinguishes_flags_and_lengths) {
    KeyBuilder a, b;
    a.AddFlags({true, false, true});
    b.AddFlags({true, false, true, false});  // same bits, longer vector: a different key
    CHECK(!std::equal(a.Words().begin(), a.Words().end(), b.Words().begin(), b.Words().end()));
    // 33 flags pack into two words after the length.
    KeyBuilder c;
    std::vector<bool> many(33, false);
    many[32] = true;
    c.AddFlags(many);
    CHECK_EQ(c.Words().size(), std::size_t{3});
    CHECK_EQ(c.Words()[0], 33u);
    CHECK_EQ(c.Words()[1], 0u);
    CHECK_EQ(c.Words()[2], 1u);
    // Word spans carry their length: {1,2},{3} differs from {1},{2,3}.
    KeyBuilder d, e;
    const std::array<std::uint32_t, 2> x{1, 2};
    const std::array<std::uint32_t, 1> y{3};
    const std::array<std::uint32_t, 1> z{1};
    const std::array<std::uint32_t, 2> w{2, 3};
    d.AddWords(x);
    d.AddWords(y);
    e.AddWords(z);
    e.AddWords(w);
    CHECK(d.Hash() != e.Hash());
    d.Reset();
    CHECK(d.Words().empty());
}

TEST(bind_cache_hash_sensitive_to_every_word) {
    std::vector<std::uint32_t> words(37, 0x12345678u);
    const auto base = HashWords(words);
    for (std::size_t i = 0; i < words.size(); ++i) {
        auto changed = words;
        changed[i] ^= 1u << (i % 32);
        CHECK(HashWords(changed) != base);
    }
    CHECK(HashWords(std::span<const std::uint32_t>(words.data(), 36)) != base);
}

TEST(bind_cache_find_compares_whole_key) {
    SignatureCache<int> cache(64);
    const std::vector<std::uint32_t> k1{1, 2, 3}, k2{1, 2, 4};
    CHECK(cache.Find(7, k1) == nullptr);
    cache.Insert(7, k1, 11);
    CHECK(cache.Find(7, k1) != nullptr);
    CHECK_EQ(*cache.Find(7, k1), 11);
    // Same hash, different key (a forced collision): a miss, counted, and never the other key's value.
    CHECK(cache.Find(7, k2) == nullptr);
    CHECK_EQ(cache.Collisions(), std::uint64_t{1});
    cache.Insert(7, k2, 22);  // replaces the slot
    CHECK(cache.Find(7, k1) == nullptr);
    CHECK_EQ(*cache.Find(7, k2), 22);
    CHECK_EQ(cache.Size(), std::size_t{1});
}

TEST(bind_cache_clears_when_full) {
    SignatureCache<int> cache(16);
    for (std::uint32_t i = 0; i < 16; ++i) cache.Insert(i, std::vector<std::uint32_t>{i}, static_cast<int>(i));
    CHECK_EQ(cache.Size(), std::size_t{16});
    CHECK_EQ(cache.Clears(), std::uint64_t{0});
    cache.Insert(3, std::vector<std::uint32_t>{3}, 33);  // replacing an existing slot never clears
    CHECK_EQ(cache.Clears(), std::uint64_t{0});
    cache.Insert(100, std::vector<std::uint32_t>{100}, 100);
    CHECK_EQ(cache.Clears(), std::uint64_t{1});
    CHECK_EQ(cache.Size(), std::size_t{1});
    CHECK(cache.Find(3, std::vector<std::uint32_t>{3}) == nullptr);
    CHECK_EQ(*cache.Find(100, std::vector<std::uint32_t>{100}), 100);
}

TEST(bind_cache_argument_difference_honours_mask) {
    const auto a = Elements({10, 20, 30, 40});
    auto b = Elements({10, 20, 30, 40});
    CHECK(!FirstArgumentDifference(a, b, {}).has_value());
    b = Elements({10, 21, 30, 41});
    CHECK_EQ(FirstArgumentDifference(a, b, {}).value(), std::size_t{1});
    const std::array<std::uint32_t, 1> mask1{1};
    CHECK_EQ(FirstArgumentDifference(a, b, mask1).value(), std::size_t{3});
    const std::array<std::uint32_t, 2> mask13{3, 1};
    CHECK(!FirstArgumentDifference(a, b, mask13).has_value());
    const auto shorter = Elements({10, 20, 30});
    CHECK_EQ(FirstArgumentDifference(a, shorter, {}).value(), std::size_t{3});
}

TEST(bind_cache_stats_line_and_reporter) {
    Stats w;
    w.lookups = 200;
    w.hits = 150;
    w.missNew = 40;
    w.missDcc = 10;
    w.hitImages = 600;
    w.hitImagesStable = 540;
    w.hitsAllStable = 120;
    w.hitBuffers = 300;
    w.hitBuffersMemo = 75;
    w.hitNs = 4000 * 3;
    w.hitTimed = 3;
    w.missNs = 12000 * 2;
    w.missTimed = 2;
    Stats total;
    total.Add(w);
    total.Add(w);
    CHECK_EQ(total.lookups, std::uint64_t{400});
    const auto line = FormatStats(w, total, 321, 2, 1, 10.0);
    CHECK(line.find("[bind-cache] 10.0s: lookups 200 hit 75.0% (miss new 40 dcc 10)") == 0);
    CHECK(line.find("images/hit 4.00 stable 90.0% all-stable hits 80.0% prepare memo 0.0%") != std::string::npos);
    CHECK(line.find("V#/hit 2.00 memo 25.0%") != std::string::npos);
    CHECK(line.find("us/bind hit 4.00 miss 12.00 (x3.00)") != std::string::npos);
    CHECK(line.find("entries 321 clears 2 collisions 1") != std::string::npos);
    CHECK(line.find("total lookups 400 hit 75.0%") != std::string::npos);

    Reporter r(10000);
    CHECK(!r.Due(5));      // first call starts the window
    CHECK(!r.Due(9000));
    CHECK(r.Due(10006));
    CHECK_EQ(r.LastWindowMs(), std::uint64_t{10001});
    CHECK(!r.Due(15000));
    CHECK(r.Due(20006));
}

namespace {
using ShaderRecompiler::DescriptorBinding;
using ShaderRecompiler::DescriptorKind;
using ShaderRecompiler::DescriptorRole;

// A stage like UE's material pixel shaders: two sampled images paired with one sampler, two V#, shader data.
std::vector<DescriptorBinding> MaterialStage() {
    std::vector<DescriptorBinding> b(5);
    b[0].kind = DescriptorKind::SampledImage;
    b[0].role = DescriptorRole::GuestImages;
    b[0].descriptorSet = 1;
    b[0].binding = 64;
    b[0].count = 2;
    b[0].guestDescriptor = std::vector<std::uint32_t>(16, 0x11111111u);
    b[0].imageShape = ShaderRecompiler::DescriptorImageShape::Image2D;
    b[0].imageSamplers = std::vector<std::uint32_t>{1u, 1u};
    b[0].imageWritten = std::vector<bool>{false, false};
    b[1].kind = DescriptorKind::Sampler;
    b[1].role = DescriptorRole::GuestSamplers;
    b[1].descriptorSet = 1;
    b[1].binding = 120;
    b[1].count = 1;
    b[1].guestDescriptor = std::vector<std::uint32_t>{1, 2, 3, 4};
    b[1].samplerUnnormalized = std::vector<bool>{false};
    b[2].kind = DescriptorKind::StorageBuffer;
    b[2].role = DescriptorRole::GuestBuffers;
    b[2].descriptorSet = 1;
    b[2].binding = 63;
    b[2].count = 2;
    b[2].guestDescriptor = std::vector<std::uint32_t>{0x10cd800u, 0x74u, 5776u, 0x27facu, 0x132af0000u & 0xffffffffu, 0x81u, 4718592u, 0x27fac};
    b[2].bufferWritten = std::vector<bool>{false, false};
    b[3].kind = DescriptorKind::StorageBuffer;
    b[3].role = DescriptorRole::ShaderData;
    b[3].descriptorSet = 1;
    b[3].binding = 125;
    b[3].count = 1;
    b[3].guestDescriptor = std::vector<std::uint32_t>(24, 7u);
    b[4].kind = DescriptorKind::StorageBuffer;
    b[4].role = DescriptorRole::BdaPagetable;
    b[4].descriptorSet = 1;
    b[4].binding = 122;
    b[4].count = 1;
    return b;
}
std::vector<std::uint32_t> Signature(std::uint64_t variant, const std::vector<DescriptorBinding>& b) {
    KeyBuilder k;
    BuildSignature(k, variant, b);
    return {k.Words().begin(), k.Words().end()};
}
}  // namespace

TEST(bind_cache_signature_ignores_volatile_inputs) {
    const auto base = MaterialStage();
    const auto key = Signature(0x1000, base);
    // Per-draw uniform-ring V# addresses and sizes, the copied constant data, the V# written flags (read live by the
    // V# path on every bind): never part of the signature.
    auto b = base;
    b[2].guestDescriptor[0] += 0x2000;
    b[2].guestDescriptor[6] = 1234;
    b[2].bufferWritten = std::vector<bool>{true, false};
    b[3].guestDescriptor[5] = 99u;
    CHECK(Signature(0x1000, b) == key);
}

TEST(bind_cache_signature_covers_every_plan_input) {
    const auto base = MaterialStage();
    const auto key = Signature(0x1000, base);
    const auto differs = [&](auto&& mutate) {
        auto b = base;
        mutate(b);
        return Signature(0x1000, b) != key;
    };
    CHECK(Signature(0x2000, base) != key);  // another variant (layouts, MSL types)
    CHECK(differs([](auto& b) { b[0].guestDescriptor[9] ^= 1u; }));                                   // a T# word (second element)
    CHECK(differs([](auto& b) { b[0].imageSamplers = std::vector<std::uint32_t>{1u, 2u}; }));        // image-sampler pairing
    CHECK(differs([](auto& b) { b[0].imageWritten = std::vector<bool>{false, true}; }));             // storage write flag
    CHECK(differs([](auto& b) { b[0].imageAtomic = std::vector<bool>{true, false}; }));
    CHECK(differs([](auto& b) { b[0].imageAtomic64 = std::vector<bool>{false, true}; }));
    CHECK(differs([](auto& b) { b[0].imageDepthCompare = std::vector<bool>{true, false}; }));
    CHECK(differs([](auto& b) { b[0].imageUnnormalized = std::vector<bool>{false, true}; }));
    CHECK(differs([](auto& b) { b[0].imageUnnormalizedBaseLevel = std::vector<bool>{true, true}; }));
    CHECK(differs([](auto& b) { b[0].imageShape = ShaderRecompiler::DescriptorImageShape::Image2DArray; }));
    CHECK(differs([](auto& b) { b[0].kind = DescriptorKind::StorageImage; }));
    CHECK(differs([](auto& b) { b[0].binding = 65; }));
    CHECK(differs([](auto& b) { b[0].descriptorSet = 0; }));
    CHECK(differs([](auto& b) { b[1].guestDescriptor[2] ^= 0x100u; }));                               // an S# word (force-degamma, border, LOD)
    CHECK(differs([](auto& b) { b[1].samplerUnnormalized = std::vector<bool>{true}; }));
    CHECK(differs([](auto& b) { b[1].samplerDepthCompare = std::vector<bool>{true}; }));
    CHECK(differs([](auto& b) { b[1].samplerIntegerBorder = std::vector<bool>{true}; }));
    CHECK(differs([](auto& b) { b[2].count = 3; }));                                                  // V# slot structure
    CHECK(differs([](auto& b) { b.pop_back(); }));                                                    // a binding less
}
