// Argument buffers tier 2 (METAL_DESIGN §4): layouts read from gfx/shaderc reflection, a writer that
// fills 8-byte elements (buffer gpuAddress / texture and sampler MTLResourceID) with placeholders for
// every unused slot, and the per-batch ring the buffers are sub-allocated from.
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_ARGUMENTBUFFERS_HPP
#define ANYPS5_GFX_METAL_CORE_ARGUMENTBUFFERS_HPP

#include "Json.hpp"
#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include <unordered_map>

namespace AgcDriver::Metal {

enum class ArgumentKind : std::uint8_t { Buffer, Texture, StorageTexture, Sampler, BufferSizes };

// Texture shape of a texture element, from its MSL type; selects the placeholder (Metal has no null
// descriptors, so every unused slot must name a real resource of the declared type).
enum class TextureShape : std::uint8_t { Tex1D, Tex1DArray, Tex2D, Tex2DArray, Tex2DMS, Tex2DMSArray, Tex3D, TexCube, TexCubeArray, TexBuffer, Depth2D, Depth2DArray, DepthCube, Depth2DMS, Count };
enum class TextureComponent : std::uint8_t { Float, Half, Uint, Int, Count };
struct TextureClass {
    TextureShape shape;
    TextureComponent component;
    bool writable;  // access::write / read_write
};
TextureClass ClassifyTextureType(const std::string& mslType);

struct ArgumentEntry {
    std::uint32_t binding = 0;  // SPIR-V binding (AnyPS5 RuntimeAbi stageGroup * 63 + kind); UINT32_MAX for buffer sizes
    ArgumentKind kind = ArgumentKind::Buffer;
    std::string name;
    std::string mslType;
    std::uint32_t id = 0;
    std::uint32_t count = 1;
    std::uint32_t byteOffset = 0;
    std::optional<TextureClass> textureClass;
};

struct ArgumentBufferLayout {
    std::uint32_t set = 0;
    std::uint32_t bufferIndex = 0;
    std::uint32_t bytes = 0;
    std::vector<ArgumentEntry> entries;
    std::unordered_map<std::uint32_t, std::size_t> entryIndices;
    const ArgumentEntry* Find(std::uint32_t binding) const;
};

struct FunctionConstantInfo {
    std::uint32_t id;
    std::string name;
    std::string type;
    std::uint32_t defaultBits;
};

struct ShaderReflection {
    std::string stage;
    std::string mslEntry;
    std::string tessellationEntry;
    std::uint32_t tessellationAbi = 0;
    std::string clipSpaceEntry;
    std::array<std::uint32_t, 3> workgroupSize{1, 1, 1};
    std::optional<std::uint32_t> pushConstantBytes;
    std::uint32_t pushConstantIndex = 0;
    std::vector<ArgumentBufferLayout> argumentBuffers;
    std::vector<FunctionConstantInfo> functionConstants;
    bool needsBufferSizeBuffer = false;
    std::uint32_t bufferSizeBufferIndex = 0;
};

// Parses and validates one shaderc reflection object (gfx/shaderc ReflectionJson): ABI version, `ok`,
// 8-byte dense elements (byte_offset == id * 8), buffer indices from MslAbi.
ShaderReflection ParseReflection(const Json::Value& reflection);
// Guest buffer bindings (V#), the parts of AnyPS5's rules the zero-copy binding must keep (review G-1).
// The bound view's byte length: AnyPS5 GuestBufferMemory::ViewBytes, which is what Vulkan's
// OpArrayLength sees (bytes + adjustment, or a whole-dword length when the adjustment is not
// dword-aligned). The buffer-size table (spvBufferSizeConstants) must carry the same length, or bounds
// checks of the recompiled shader differ from the Vulkan backend's on the buffer's last dword.
std::uint64_t GuestBufferViewBytes(std::uint64_t bytes, std::uint32_t adjustment);
// AnyPS5 ShaderResources::addGuestBuffer: a strided buffer whose last record runs past the end of its
// allocation by less than one stride (and whose end is not page aligned) is clipped to the allocation
// end. `allocationEnd`: end of the mapping holding `address` (0: none).
std::uint64_t TrimStructuredOverhang(std::uint64_t address, std::uint64_t bytes, std::uint64_t stride, std::uint64_t allocationEnd);

// Placeholder resource ids per (shape, component, writable), plus the placeholder buffer and sampler.
struct Placeholders {
    std::uint64_t buffer = 0;   // gpuAddress of a small zeroed buffer
    std::uint64_t sampler = 0;  // MTLResourceID of a default sampler
    std::array<std::array<std::array<std::uint64_t, 2>, static_cast<std::size_t>(TextureComponent::Count)>, static_cast<std::size_t>(TextureShape::Count)> textures{};
    std::uint64_t Texture(const TextureClass& c) const { return textures[static_cast<std::size_t>(c.shape)][static_cast<std::size_t>(c.component)][c.writable ? 1 : 0]; }
};

class ArgumentBufferWriter {
public:
    // `destination` must hold layout.bytes bytes (8-byte aligned).
    ArgumentBufferWriter(const ArgumentBufferLayout& layout, std::span<std::byte> destination);
    void SetBuffer(std::uint32_t binding, std::uint32_t element, std::uint64_t gpuAddress);
    void SetTexture(std::uint32_t binding, std::uint32_t element, std::uint64_t resourceId);
    void SetSampler(std::uint32_t binding, std::uint32_t element, std::uint64_t resourceId);
    // spvBufferSizeConstants member (GFX-BUFSIZE): gpuAddress of the size table.
    void SetBufferSizeTable(std::uint64_t gpuAddress);
    // Every element not set yet gets its kind's placeholder. Returns how many were filled.
    std::size_t FillUnset(const Placeholders& placeholders);
    // Throws naming the first element that is still unset.
    void RequireComplete() const;

private:
    void set(std::uint32_t binding, std::uint32_t element, std::uint64_t value, ArgumentKind expected1, ArgumentKind expected2);
    const ArgumentBufferLayout& layout;
    std::span<std::byte> bytes;
    static constexpr std::size_t InlineElements = 512;
    std::array<std::uint8_t, InlineElements> writtenInline{};
    std::vector<std::uint8_t> writtenHeap;
    std::span<std::uint8_t> written;  // per 8-byte element
};

// Per-batch ring over one shared MTLBuffer: allocations are tagged with the batch serial and freed
// in order when that batch completes. Back-pressure: Allocate returns nullopt when the ring is full;
// the recorder then submits and waits for the oldest batch (never grows silently).
class RingAllocator {
public:
    RingAllocator(std::uint64_t capacity, std::uint64_t alignment);
    std::optional<std::uint64_t> Allocate(std::uint64_t bytes, std::uint64_t serial);
    void Retire(std::uint64_t completedSerial);
    std::uint64_t Used() const { return used; }
    std::uint64_t Capacity() const { return capacity; }
    // Oldest serial still holding ring space (0 if empty): what to wait for under back-pressure.
    std::uint64_t OldestSerial() const { return segments.empty() ? 0 : segments.front().serial; }

private:
    struct Segment {
        std::uint64_t begin, end, serial;  // [begin, end) in ring offsets, may be a wrap pad
    };
    std::uint64_t capacity, alignment;
    std::uint64_t head = 0;  // next free offset
    std::uint64_t used = 0;
    std::deque<Segment> segments;
};

}

#endif
