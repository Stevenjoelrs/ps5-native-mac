// SPDX-License-Identifier: GPL-2.0-only
// Port of AnyPS5 Graphics/src/TextureDetiler.cpp (rev 7181fe9): BlockBytesFor, PipelineKey, pipeline()
// constant selection, checkWindow and the argument computation of Dispatch/DispatchImage.
#include "Detile.hpp"
#include "Common.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureSwizzleEquations.hpp"
#include <algorithm>
#include <bit>
#include <cstring>

namespace AgcDriver::Metal {

std::uint32_t DetileBlockBytes(TextureTileMode tileMode) {
    switch (tileMode) {
        case TextureTileMode::kLinear: return 0u;
        case TextureTileMode::kStandard256B:
        case TextureTileMode::kD256B: return 256u;
        case TextureTileMode::kStandard4KB:
        case TextureTileMode::kD4KB:
        case TextureTileMode::kS4KBX:
        case TextureTileMode::kD4KBX: return 4096u;
        case TextureTileMode::kStandard64KB:
        case TextureTileMode::kD64KB:
        case TextureTileMode::kS64KBT:
        case TextureTileMode::kD64KBT:
        case TextureTileMode::kZ64KBX:
        case TextureTileMode::kS64KBX:
        case TextureTileMode::kD64KBX:
        case TextureTileMode::kR64KBX: return 65536u;
    }
    throw MetalBackendError("texture detiling encountered an unknown tile mode");
}

std::uint32_t DetilePipelineKey(TextureTileMode tileMode, std::uint32_t elementBytes, bool retile, bool thick, bool image) {
    return (image ? 1u << 18 : 0u) | (thick ? 1u << 17 : 0u) | (retile ? 1u << 16 : 0u) | (static_cast<std::uint32_t>(tileMode) << 8) | elementBytes;
}

const char* DetileKernelName(DetileTarget target, bool retile) {
    if (target == DetileTarget::Buffer) return "anyps5_texture_detile_buffer";
    return retile ? "anyps5_texture_retile_texture" : "anyps5_texture_detile_texture";
}

namespace {

void SetEquation(DetileMath::DetileConstants& c, const Graphics::TextureSwizzleEquation& equation) {
    std::uint32_t* words[16] = {&c.eq0, &c.eq1, &c.eq2, &c.eq3, &c.eq4, &c.eq5, &c.eq6, &c.eq7, &c.eq8, &c.eq9, &c.eq10, &c.eq11, &c.eq12, &c.eq13, &c.eq14, &c.eq15};
    for (std::size_t i = 0; i < 16; ++i) *words[i] = equation.bits[i];
}

void CheckWindow(const TileMipLayout& layout, const DetileWindow& window, std::uint32_t& columnEnd, std::uint32_t& rowEnd) {
    Require(layout.width != 0 && layout.height != 0, "texture detiling requires a non-empty mip layout");
    Require(layout.tiledSize != 0 && layout.linearSize != 0, "texture detiling requires a non-empty mip layout");
    columnEnd = window.columnEnd != 0 ? std::min(window.columnEnd, layout.width) : layout.width;
    rowEnd = window.rowEnd != 0 ? std::min(window.rowEnd, layout.height) : layout.height;
    if (!(window.columnBegin < columnEnd && window.rowBegin < rowEnd))
        throw MetalBackendError("texture detiling window lies outside the mip: columns " + std::to_string(window.columnBegin) + ".." + std::to_string(columnEnd) + ", rows " + std::to_string(window.rowBegin) + ".." + std::to_string(rowEnd) + " of " + std::to_string(layout.width) + "x" + std::to_string(layout.height));
}

DetileMath::DetileParams MakeParams(const TileMipLayout& layout, std::uint32_t elementBytes, std::uint32_t slice, const DetileWindow& window, std::uint32_t sourceBase, std::uint32_t destinationBase) {
    DetileMath::DetileParams p{};
    p.srcBase = sourceBase;
    p.dstBase = destinationBase;
    p.width = layout.width;
    p.height = layout.height;
    p.pitchBytes = layout.pitchBytes;
    p.blocksPerRow = layout.blocksPerRow;
    p.tail = layout.tail ? 1u : 0u;
    p.tailX = layout.tailX;
    p.tailY = layout.tailY;
    p.elementBytes = elementBytes;
    p.slice = slice;
    p.rangeBegin = window.rangeBegin;
    p.rangeEnd = window.rangeEnd;
    p.tiledBase = window.tiledBase;
    p.linearBase = window.linearBase;
    p.columnBegin = window.columnBegin;
    p.rowBegin = window.rowBegin;
    p.pipeBankXor = window.pipeBankXor;
    return p;
}

}

DetileMath::DetileConstants DetileConstantsFor(TextureTileMode tileMode, std::uint32_t elementBytes, bool retile, bool thick) {
    Require(std::has_single_bit(elementBytes) && elementBytes <= 16u, "unsupported element size for texture detiling");
    DetileMath::DetileConstants c{};
    c.elementBytes = elementBytes;
    c.blockBytes = DetileBlockBytes(tileMode);
    c.family = tileMode == TextureTileMode::kLinear ? ADT_FAMILY_LINEAR : ADT_FAMILY_STANDARD;
    c.retile = retile ? 1u : 0u;
    if (thick) {
        const auto thickMode = tileMode == TextureTileMode::kStandard4KB ? 0x105u : tileMode == TextureTileMode::kStandard64KB ? 0x109u : tileMode == TextureTileMode::kS64KBX ? 0x119u : tileMode == TextureTileMode::kD64KBX ? 0x11au : 0u;
        Require(thickMode != 0, "3D textures are only detiled thick from SW_4KB_S, SW_64KB_S, SW_64KB_S_X or SW_64KB_D_X");
        const auto* equation = Graphics::FindTextureSwizzleEquation(thickMode, elementBytes);
        Require(equation != nullptr, "no thick swizzle equation for the element size");
        c.family = ADT_FAMILY_EQUATION;
        SetEquation(c, *equation);
        const auto extent = Graphics::ThickBlockExtent(tileMode, elementBytes);
        c.blockWidth = extent[0];
        c.blockHeight = extent[1];
    } else if (const auto mode = Graphics::EquationSwizzleMode(tileMode); mode != 0) {
        const auto* equation = Graphics::FindTextureSwizzleEquation(mode, elementBytes);
        if (equation == nullptr) throw MetalBackendError("no swizzle equation for tile mode " + std::to_string(mode) + " at " + std::to_string(elementBytes) + " bytes per element");
        c.family = ADT_FAMILY_EQUATION;
        SetEquation(c, *equation);
    }
    return c;
}

DetileDispatch PlanDetile(TextureTileMode tileMode, std::uint32_t elementBytes, std::uint64_t sourceOffset, std::uint64_t destinationOffset, const TileMipLayout& layout, bool retile, std::uint32_t slice, bool thick, const DetileWindow& window) {
    Require(window.rangeBegin < window.rangeEnd && window.tiledBase <= window.rangeBegin, "texture detiling window is empty");
    std::uint32_t columnEnd = 0, rowEnd = 0;
    CheckWindow(layout, window, columnEnd, rowEnd);
    DetileDispatch d;
    d.target = DetileTarget::Buffer;
    d.constants = DetileConstantsFor(tileMode, elementBytes, retile, thick);
    d.pipelineKey = DetilePipelineKey(tileMode, elementBytes, retile, thick, false);
    d.sourceBindOffset = AlignDown(sourceOffset, DetileBindAlignment);
    d.destinationBindOffset = AlignDown(destinationOffset, DetileBindAlignment);
    const auto sourceBase = sourceOffset - d.sourceBindOffset;
    const auto destinationBase = destinationOffset - d.destinationBindOffset;
    // A window covers the mip's bytes from its base to the range's end (tiled) or the last row the
    // range can touch (linear).
    const std::uint64_t tiledBytes = window.rangeEnd == 0xffffffffu ? layout.tiledSize : std::min<std::uint64_t>(layout.tiledSize, window.rangeEnd) - window.tiledBase;
    const std::uint64_t linearBytes = window.linearBytes != 0 ? window.linearBytes : layout.linearSize - std::min<std::uint64_t>(window.linearBase, layout.linearSize);
    d.sourceBytes = AlignUp(sourceBase + (retile ? linearBytes : tiledBytes), 4);
    d.destinationBytes = AlignUp(destinationBase + (retile ? tiledBytes : linearBytes), 4);
    Require(d.sourceBytes <= 0xffffffffull && d.destinationBytes <= 0xffffffffull, "texture detiling buffer range exceeds the kernel's 32-bit byte offsets");
    d.params = MakeParams(layout, elementBytes, slice, window, static_cast<std::uint32_t>(sourceBase), static_cast<std::uint32_t>(destinationBase));
    d.groupsX = (columnEnd - window.columnBegin + DetileThreadgroupWidth - 1u) / DetileThreadgroupWidth;
    d.groupsY = (rowEnd - window.rowBegin + DetileThreadgroupHeight - 1u) / DetileThreadgroupHeight;
    return d;
}

DetileDispatch PlanDetileTexture(TextureTileMode tileMode, std::uint32_t elementBytes, std::uint64_t tiledOffset, const TileMipLayout& layout, bool retile, std::uint32_t slice, const DetileWindow& window) {
    Require(window.rangeBegin < window.rangeEnd && window.tiledBase <= window.rangeBegin, "texture detiling window is empty");
    std::uint32_t columnEnd = 0, rowEnd = 0;
    CheckWindow(layout, window, columnEnd, rowEnd);
    DetileDispatch d;
    d.target = DetileTarget::Texture;
    d.constants = DetileConstantsFor(tileMode, elementBytes, retile, false);
    d.pipelineKey = DetilePipelineKey(tileMode, elementBytes, retile, false, true);
    const auto bind = AlignDown(tiledOffset, DetileBindAlignment);
    const auto base = tiledOffset - bind;
    const std::uint64_t tiledBytes = window.rangeEnd == 0xffffffffu ? layout.tiledSize : std::min<std::uint64_t>(layout.tiledSize, window.rangeEnd) - window.tiledBase;
    const auto bytes = AlignUp(base + tiledBytes, 4);
    Require(bytes <= 0xffffffffull, "texture detiling buffer range exceeds the kernel's 32-bit byte offsets");
    // The tiled buffer is the kernel's buffer(0) in both directions; srcBase/dstBase carry its base.
    if (retile) {
        d.destinationBindOffset = bind;
        d.destinationBytes = bytes;
        d.params = MakeParams(layout, elementBytes, slice, window, 0u, static_cast<std::uint32_t>(base));
    } else {
        d.sourceBindOffset = bind;
        d.sourceBytes = bytes;
        d.params = MakeParams(layout, elementBytes, slice, window, static_cast<std::uint32_t>(base), 0u);
    }
    d.groupsX = (columnEnd - window.columnBegin + DetileThreadgroupWidth - 1u) / DetileThreadgroupWidth;
    d.groupsY = (rowEnd - window.rowBegin + DetileThreadgroupHeight - 1u) / DetileThreadgroupHeight;
    return d;
}

namespace {

std::uint32_t LoadWord(std::span<const std::byte> bytes, std::uint64_t offset) {
    Require(offset + 4 <= bytes.size(), "CPU detile reference read out of range");
    std::uint32_t word;
    std::memcpy(&word, bytes.data() + offset, 4);
    return word;
}
void StoreWord(std::span<std::byte> bytes, std::uint64_t offset, std::uint32_t word) {
    Require(offset + 4 <= bytes.size(), "CPU detile reference write out of range");
    std::memcpy(bytes.data() + offset, &word, 4);
}

}

void ExecuteDetileOnCpu(const DetileDispatch& d, std::span<const std::byte> sourceBuffer, std::span<std::byte> destinationBuffer) {
    Require(d.target == DetileTarget::Buffer, "the CPU reference runs buffer-to-buffer dispatches only");
    const auto source = sourceBuffer.subspan(d.sourceBindOffset, std::min<std::uint64_t>(d.sourceBytes, sourceBuffer.size() - d.sourceBindOffset));
    auto destination = destinationBuffer.subspan(d.destinationBindOffset, std::min<std::uint64_t>(d.destinationBytes, destinationBuffer.size() - d.destinationBindOffset));
    const auto& c = d.constants;
    const auto& p = d.params;
    for (std::uint32_t gy = 0; gy < d.groupsY * DetileThreadgroupHeight; ++gy) {
        for (std::uint32_t gx = 0; gx < d.groupsX * DetileThreadgroupWidth; ++gx) {
            const auto a = DetileMath::adtElementAddress(c, p, gx, gy);
            if (!a.valid) continue;
            const std::uint64_t src = c.retile ? p.srcBase + a.linear : p.srcBase + a.tiled;
            const std::uint64_t dst = c.retile ? p.dstBase + a.tiled : p.dstBase + a.linear;
            if (c.elementBytes >= 4) {
                for (std::uint32_t i = 0; i < c.elementBytes; i += 4) StoreWord(destination, (dst + i) & ~3ull, LoadWord(source, (src + i) & ~3ull));
            } else {
                const std::uint32_t mask = c.elementBytes == 1 ? 0xffu : 0xffffu;
                const std::uint32_t value = (LoadWord(source, src & ~3ull) >> ((src & 3u) * 8u)) & mask;
                const std::uint32_t shift = static_cast<std::uint32_t>(dst & 3u) * 8u;
                auto word = LoadWord(destination, dst & ~3ull);
                word = (word & ~(mask << shift)) | (value << shift);
                StoreWord(destination, dst & ~3ull, word);
            }
        }
    }
}

}
