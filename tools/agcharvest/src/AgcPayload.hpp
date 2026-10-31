// AgcPayload: the PS5 shader entry of an Unreal Engine 4.26/4.27 shader archive, decompressed, split into the
// AGC shader header (sce::Agc::Shader, file header "1234", version 0x18) and its RDNA2 code, and laid out at
// fixed fake guest addresses the way sceAgcCreateShader leaves it (relative header pointers resolved to absolute
// addresses, the program address register patched), so AnyPS5's registration path can read it unchanged.
// SPDX-License-Identifier: GPL-2.0-only
//
// UE payload layout (verified on all 11,850 entries of PPSA10112, 2026-10-15):
//   [UE PS5 resource prefix, variable size] [u64 headerSize] [u64 codeSize] [AGC header: headerSize bytes]
//   [code: codeSize bytes] [UE optional data] [i32 optional data size]
// The AGC header is found by its file header + version and checked against the two u64 that precede it.
#ifndef ANYPS5_GFX_AGCHARVEST_AGCPAYLOAD_HPP
#define ANYPS5_GFX_AGCHARVEST_AGCPAYLOAD_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace agcharvest {

inline constexpr std::uint32_t AgcFileHeader = 0x34333231u;  // "1234"
inline constexpr std::uint32_t AgcVersion = 0x18u;
// Fake guest addresses: 256-byte aligned, inside 48 bits (AnyPS5 SHADER_BASE_ALIGN_MASK), header and code apart.
inline constexpr std::uint64_t FakeHeaderAddress = 0x0000001000000000ull;
inline constexpr std::uint64_t FakeCodeAddress = 0x0000002000000000ull;
// AGC program-address HI registers carry only address bits 40..47. Any upper
// bits are reserved and the registration path must refuse them.
inline constexpr std::uint32_t ProgramAddressHighMask = 0xffu;

struct PayloadError : std::runtime_error {
    std::string code;  // stable bucket name for the coverage report
    PayloadError(std::string c, const std::string& what) : std::runtime_error(what), code(std::move(c)) {}
};

// Header field offsets inside sce::Agc::Shader (runtime prx/common/include/SceShaders.hpp, LP64).
struct AgcHeaderLayout {
    static constexpr std::size_t UserData = 0x08, Code = 0x10, CxRegisters = 0x18, ShRegisters = 0x20, Specials = 0x28,
                                 InputSemantics = 0x30, OutputSemantics = 0x38, HeaderSize = 0x40, ShaderSize = 0x44,
                                 Type = 0x5a, NumCx = 0x5b, NumSh = 0x5c, FixedSize = 0x60;
    // ShaderUserData: direct_resource_offset (ptr) + sharp_resource_offset[4] (ptrs)
    static constexpr std::size_t UserDataPointers = 5;
};

struct AgcShader {
    std::size_t headerOffset = 0;      // offset of the AGC header inside the payload
    std::uint8_t type = 0;             // AnyPS5 ShaderBinaryType: 0 Cs, 1 Ps, 2 Gs, 3 Hs, 4 GsFront, 5 HsFront, 6 GsBack, 7 HsBack, 8 Fs
    std::vector<std::byte> header;     // header_size bytes, pointers absolute (FakeHeaderAddress based)
    std::vector<std::uint32_t> code;   // shader_size / 4 words
    std::uint64_t headerAddress = FakeHeaderAddress;
    std::uint64_t codeAddress = FakeCodeAddress;
};

// Parses a decompressed payload. Throws PayloadError (codes: no-agc-header, size-mismatch, truncated,
// bad-pointer, bad-size, program-address).
AgcShader ParsePayload(std::span<const std::byte> payload);

// LZ4 block decompression (UE shader-library codec of this title). Throws PayloadError("lz4", ...).
std::vector<std::byte> Lz4BlockDecompress(std::span<const std::byte> source, std::size_t uncompressedSize);

}

#endif
