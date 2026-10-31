// AnyPS5 native Metal backend: shared error handling for the platform-independent core.
// SPDX-License-Identifier: GPL-2.0-only (same as AnyPS5)
//
// Rule (the fail-loudly rule, METAL_DESIGN §0): nothing is silently stubbed. A path that is not written yet
// throws NotImplemented naming its open item; a guest request the backend cannot honour throws
// MetalBackendError with the reason. Neither is ever caught and turned into a fallback.
#ifndef ANYPS5_GFX_METAL_CORE_COMMON_HPP
#define ANYPS5_GFX_METAL_CORE_COMMON_HPP

#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace AgcDriver::Metal {

// Lower-case hex digits of v, for diagnostics that print "0x" + HexDigits(address).
inline std::string HexDigits(std::uint64_t v) {
    char text[17];
    int n = 0;
    do text[n++] = "0123456789abcdef"[v & 0xf]; while ((v >>= 4) != 0);
    return std::string(std::make_reverse_iterator(text + n), std::make_reverse_iterator(text));
}

class MetalBackendError : public std::runtime_error {
public:
    explicit MetalBackendError(const std::string& what) : std::runtime_error("AGC Metal: " + what) {}
};

// A path of the backend that is tracked as open in the project open-items list ("Graphics/Metal backend").
class NotImplemented : public MetalBackendError {
public:
    NotImplemented(const char* boardItem, const std::string& what)
        : MetalBackendError(std::string("not implemented [") + boardItem + "]: " + what), item(boardItem) {}
    const char* item;
};

inline void Require(bool condition, const char* reason) {
    if (!condition) throw MetalBackendError(reason);
}
inline void Require(bool condition, const std::string& reason) {
    if (!condition) throw MetalBackendError(reason);
}
// perf (GX-LAZY-REQUIRE): Require(ok, "text " + std::to_string(n) + ...) builds, allocates and frees the message on
// every call, failing or not. On the draw path that was ~350 of 7633 command-processor samples in the q3-data
// gameplay sample (ArgumentBufferWriter::set / RequireComplete, Canonical, TextureCache::at, BindShaderResources).
// Pass a callable returning the message and it runs only when the condition fails:
//     Require(ok, [&] { return "text " + std::to_string(n); });
template <class Reason>
    requires(std::is_invocable_r_v<std::string, Reason&> && !std::is_convertible_v<Reason, const char*> && !std::is_convertible_v<Reason, std::string>)
inline void Require(bool condition, Reason&& reason) {
    if (!condition) throw MetalBackendError(reason());
}

constexpr std::uint64_t AlignDown(std::uint64_t value, std::uint64_t alignment) { return value / alignment * alignment; }
constexpr std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }

// Apple Silicon host page size; newBufferWithBytesNoCopy needs page-aligned pointer and length.
inline constexpr std::uint64_t HostPageBytes = 16 * 1024;
// RDNA 64 KiB swizzle blocks: wrap split points are aligned to this so no tiled block straddles.
inline constexpr std::uint64_t SwizzleBlockBytes = 64 * 1024;

// FNV-1a 64 over bytes; stable across runs and platforms (keys are written into pipeline archives).
struct Fnv1a64 {
    std::uint64_t value = 0xcbf29ce484222325ull;
    void Bytes(const void* data, std::size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(data);
        for (std::size_t i = 0; i < size; ++i) {
            value ^= bytes[i];
            value *= 0x100000001b3ull;
        }
    }
    void U32(std::uint32_t v) { Bytes(&v, sizeof(v)); }
    void U64(std::uint64_t v) { Bytes(&v, sizeof(v)); }
    void F32(float v) { Bytes(&v, sizeof(v)); }
    void Str(const std::string& s) {
        U64(s.size());
        Bytes(s.data(), s.size());
    }
};

}

#endif
