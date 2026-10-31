// SPDX-License-Identifier: GPL-2.0-only
#include "AgcPayload.hpp"

#include <algorithm>
#include <cstring>

namespace agcharvest {
namespace {

template <typename T> T Load(std::span<const std::byte> bytes, std::size_t offset) {
    if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) throw PayloadError("truncated", "read past the end of the payload");
    T value;
    std::memcpy(&value, bytes.data() + offset, sizeof(T));
    return value;
}

template <typename T> void Store(std::vector<std::byte>& bytes, std::size_t offset, T value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

// sceAgcCreateShader ResolveRelativePtr: a non-null field holds an offset from the field's own address.
std::uint64_t Resolve(std::vector<std::byte>& header, std::uint64_t headerAddress, std::size_t field) {
    const auto relative = Load<std::uint64_t>(header, field);
    if (relative == 0) return 0;
    const auto absolute = headerAddress + field + relative;
    if (absolute < headerAddress || absolute - headerAddress > header.size()) throw PayloadError("bad-pointer", "header pointer at +" + std::to_string(field) + " leaves the header");
    Store<std::uint64_t>(header, field, absolute);
    return absolute;
}

std::uint32_t ProgramLoRegister(std::uint8_t type, bool& has) {
    has = true;
    switch (type) {
    case 0: return 0x20c;  // COMPUTE_PGM_LO
    case 1: return 0x008;  // SPI_SHADER_PGM_LO_PS
    case 2: return 0x0c8;  // SPI_SHADER_PGM_LO_ES
    case 3: return 0x148;  // SPI_SHADER_PGM_LO_LS
    case 6: return 0x088;  // SPI_SHADER_PGM_LO_GS
    case 7: return 0x108;  // SPI_SHADER_PGM_LO_HS
    case 4: case 5: case 8: has = false; return 0;
    default: throw PayloadError("bad-type", "invalid AGC shader binary type " + std::to_string(type));
    }
}

}

AgcShader ParsePayload(std::span<const std::byte> payload) {
    AgcShader out;
    std::size_t found = payload.size();
    for (std::size_t i = 16; i + AgcHeaderLayout::FixedSize <= payload.size(); i += 4) {
        if (Load<std::uint32_t>(payload, i) == AgcFileHeader && Load<std::uint32_t>(payload, i + 4) == AgcVersion) { found = i; break; }
    }
    if (found == payload.size()) throw PayloadError("no-agc-header", "no AGC shader header (\"1234\", version 0x18) in the payload");
    const auto headerSize = Load<std::uint32_t>(payload, found + AgcHeaderLayout::HeaderSize);
    const auto shaderSize = Load<std::uint32_t>(payload, found + AgcHeaderLayout::ShaderSize);
    if (Load<std::uint64_t>(payload, found - 16) != headerSize || Load<std::uint64_t>(payload, found - 8) != shaderSize)
        throw PayloadError("size-mismatch", "UE size prefix does not match the AGC header sizes");
    if (headerSize < AgcHeaderLayout::FixedSize) throw PayloadError("bad-size", "AGC header smaller than its fixed fields");
    if (shaderSize == 0 || (shaderSize & 3u) != 0) throw PayloadError("bad-size", "invalid AGC shader size");
    if (static_cast<std::uint64_t>(found) + headerSize + shaderSize > payload.size()) throw PayloadError("truncated", "AGC header + code exceed the payload");
    out.headerOffset = found;
    out.header.assign(payload.begin() + static_cast<std::ptrdiff_t>(found), payload.begin() + static_cast<std::ptrdiff_t>(found + headerSize));
    out.code.resize(shaderSize / 4);
    std::memcpy(out.code.data(), payload.data() + found + headerSize, shaderSize);
    out.type = std::to_integer<std::uint8_t>(out.header[AgcHeaderLayout::Type]);

    auto& h = out.header;
    const auto userData = Resolve(h, out.headerAddress, AgcHeaderLayout::UserData);
    Resolve(h, out.headerAddress, AgcHeaderLayout::CxRegisters);
    const auto sh = Resolve(h, out.headerAddress, AgcHeaderLayout::ShRegisters);
    Resolve(h, out.headerAddress, AgcHeaderLayout::Specials);
    Resolve(h, out.headerAddress, AgcHeaderLayout::InputSemantics);
    Resolve(h, out.headerAddress, AgcHeaderLayout::OutputSemantics);
    if (userData != 0) {
        const auto base = static_cast<std::size_t>(userData - out.headerAddress);
        if (base + 8 * AgcHeaderLayout::UserDataPointers > h.size()) throw PayloadError("bad-pointer", "user data block leaves the header");
        for (std::size_t k = 0; k < AgcHeaderLayout::UserDataPointers; ++k) Resolve(h, out.headerAddress, base + 8 * k);
    }
    Store<std::uint64_t>(h, AgcHeaderLayout::Code, out.codeAddress);

    // PatchProgramAddressRegister: lo/hi hold the entry offset inside the code; add the code base.
    bool has = false;
    const auto lo = ProgramLoRegister(out.type, has);
    if (has) {
        const auto count = std::to_integer<std::uint8_t>(h[AgcHeaderLayout::NumSh]);
        if (sh == 0 || count == 0) throw PayloadError("program-address", "sh_registers missing for a shader type with a program address");
        const auto base = static_cast<std::size_t>(sh - out.headerAddress);
        if (base + 8u * count > h.size()) throw PayloadError("bad-pointer", "sh_registers leave the header");
        bool patched = false;
        for (std::uint32_t i = 0; i < count && !patched; ++i) {
            if (Load<std::uint32_t>(h, base + 8 * i) != lo) continue;
            if (i + 1 >= count || Load<std::uint32_t>(h, base + 8 * (i + 1)) != lo + 1) throw PayloadError("program-address", "program address hi register missing");
            const auto loValue = Load<std::uint32_t>(h, base + 8 * i + 4);
            const auto hiValue = Load<std::uint32_t>(h, base + 8 * (i + 1) + 4);
            const auto offset = (static_cast<std::uint64_t>(loValue) << 8) | ((static_cast<std::uint64_t>(hiValue) & 0xffu) << 40);
            const auto address = out.codeAddress + offset;
            Store<std::uint32_t>(h, base + 8 * i + 4, static_cast<std::uint32_t>(address >> 8));
            Store<std::uint32_t>(h, base + 8 * (i + 1) + 4, (hiValue & 0xffffff00u) | static_cast<std::uint32_t>((address >> 40) & 0xffu));
            patched = true;
        }
        if (!patched) throw PayloadError("program-address", "program address lo register not found");
    }
    return out;
}

std::vector<std::byte> Lz4BlockDecompress(std::span<const std::byte> src, std::size_t usize) {
    std::vector<std::byte> dst;
    // The size comes from the archive index, not from trusted code. Do not let a malformed
    // index force an allocation of the claimed output before the block has been validated.
    dst.reserve(std::min(usize, src.size()));
    std::size_t i = 0;
    const auto n = src.size();
    auto byte = [&](std::size_t at) {
        if (at >= n) throw PayloadError("lz4", "truncated LZ4 block");
        return std::to_integer<std::uint32_t>(src[at]);
    };
    while (i < n) {
        const auto token = byte(i++);
        std::size_t literals = token >> 4;
        if (literals == 15) for (std::uint32_t b = 255; b == 255;) { b = byte(i++); literals += b; }
        if (literals > n - i) throw PayloadError("lz4", "LZ4 literals past the end");
        if (literals > usize - dst.size()) throw PayloadError("lz4", "LZ4 output exceeds the uncompressed size");
        dst.insert(dst.end(), src.begin() + static_cast<std::ptrdiff_t>(i), src.begin() + static_cast<std::ptrdiff_t>(i + literals));
        i += literals;
        if (i >= n) break;
        const std::size_t offset = byte(i) | (byte(i + 1) << 8);
        i += 2;
        if (offset == 0 || offset > dst.size()) throw PayloadError("lz4", "bad LZ4 match offset");
        std::size_t match = token & 15u;
        if (match == 15) for (std::uint32_t b = 255; b == 255;) { b = byte(i++); match += b; }
        match += 4;
        if (dst.size() + match > usize) throw PayloadError("lz4", "LZ4 output exceeds the uncompressed size");
        const auto start = dst.size() - offset;
        for (std::size_t k = 0; k < match; ++k) dst.push_back(dst[start + k]);
    }
    if (dst.size() != usize) throw PayloadError("lz4", "LZ4 output size " + std::to_string(dst.size()) + " != " + std::to_string(usize));
    return dst;
}

}
