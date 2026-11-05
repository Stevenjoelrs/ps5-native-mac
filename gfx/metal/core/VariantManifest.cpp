// SPDX-License-Identifier: GPL-2.0-only
#include "VariantManifest.hpp"
#include "Common.hpp"
#include "MslAbi.hpp"
#include <atomic>
#include <mutex>

namespace AgcDriver::Metal {

namespace {
std::string Hex(std::span<const std::byte> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto b : bytes) {
        out += digits[static_cast<unsigned>(b) >> 4];
        out += digits[static_cast<unsigned>(b) & 15];
    }
    return out;
}
std::string KeyHex(std::uint64_t key) {
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i, key >>= 4) s[static_cast<std::size_t>(i)] = "0123456789abcdef"[key & 15];
    return s;
}
std::uint64_t ParseKey(const std::string& text) {
    Metal::Require(text.size() == 16, "variant key '" + text + "' is not 16 hex digits");
    std::uint64_t key = 0;
    for (const char c : text) {
        key <<= 4;
        if (c >= '0' && c <= '9') key |= static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') key |= static_cast<std::uint64_t>(c - 'a' + 10);
        else throw MetalBackendError("variant key '" + text + "' is not lowercase hex");
    }
    Metal::Require((key >> 63) == 0, "variant key '" + text + "' uses the internal-kernel range");
    return key;
}
}

VariantMissing::VariantMissing(std::uint64_t k, std::string request)
    : MetalBackendError("shader variant " + KeyHex(k) + " is not in the AOT manifest; add this request to the harvest and rebuild game.metallib (no runtime compilation): " + request), key(k), requestHex(std::move(request)) {}

std::uint64_t VariantKeyOf(std::span<const std::byte> request) {
    Fnv1a64 h;
    h.Bytes(request.data(), request.size());
    return h.value & ~(1ull << 63);
}

std::uint64_t SpirvVariantKey(std::span<const std::uint32_t> words) {
    Fnv1a64 h;
    for (const auto w : words) {
        const unsigned char bytes[4] = {static_cast<unsigned char>(w), static_cast<unsigned char>(w >> 8), static_cast<unsigned char>(w >> 16), static_cast<unsigned char>(w >> 24)};
        h.Bytes(bytes, 4);
    }
    return h.value & ~(1ull << 63);
}

VariantManifest VariantManifest::Parse(std::string_view text) {
    const auto doc = Json::Parse(text);
    Metal::Require(doc["abi_version"].AsU32() == shaderc::MslAbi::AbiVersion, "variant manifest ABI version does not match the runtime");
    VariantManifest m;
    m.live = std::make_shared<Live>();
    for (const auto& lib : doc["libraries"].AsArray()) m.libraries.push_back(lib.AsString());
    Metal::Require(!m.libraries.empty(), "variant manifest lists no metallib");
    for (const auto& v : doc["variants"].AsArray()) {
        ShaderVariant variant;
        variant.key = ParseKey(v["key"].AsString());
        variant.library = v["library"].AsU32();
        Metal::Require(variant.library < m.libraries.size(), "variant " + KeyHex(variant.key) + " names a library index out of range");
        variant.reflection = ParseReflection(v["reflection"]);
        const auto key = variant.key;
        Metal::Require(m.variants.emplace(key, std::move(variant)).second, "variant " + KeyHex(key) + " listed twice");
    }
    return m;
}

struct VariantManifest::Live {
    std::mutex mutex;
    std::atomic<std::size_t> count{0};
    std::unordered_map<std::uint64_t, std::unique_ptr<ShaderVariant>> variants;
};

const ShaderVariant* VariantManifest::Find(std::uint64_t key) const {
    const auto found = variants.find(key);
    if (found != variants.end()) return &found->second;
    if (!live || live->count.load(std::memory_order_acquire) == 0) return nullptr;
    const std::lock_guard lock(live->mutex);
    const auto l = live->variants.find(key);
    return l != live->variants.end() ? l->second.get() : nullptr;
}

const ShaderVariant* VariantManifest::AddLive(std::uint64_t key, std::uint32_t library, std::string_view reflectionJson) {
    auto variant = std::make_unique<ShaderVariant>();
    variant->key = key;
    variant->library = library;
    variant->reflection = ParseReflection(Json::Parse(reflectionJson));
    if (!live) live = std::make_shared<Live>();
    const std::lock_guard lock(live->mutex);
    auto [it, added] = live->variants.emplace(key, std::move(variant));
    if (added) live->count.fetch_add(1, std::memory_order_release);
    return it->second.get();
}

const ShaderVariant& VariantManifest::Require(std::uint64_t key, std::span<const std::byte> request) const {
    if (const auto* v = Find(key)) return *v;
    throw VariantMissing(key, Hex(request));
}

}
