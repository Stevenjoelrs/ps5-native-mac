// SPDX-License-Identifier: GPL-2.0-only
#include "ArgumentBuffers.hpp"
#include "Common.hpp"
#include "MslAbi.hpp"
#include <cstring>

namespace AgcDriver::Metal {

namespace MslAbi = shaderc::MslAbi;

TextureClass ClassifyTextureType(const std::string& t) {
    // shaderc emits "texture2d<float>", "array<texture2d<float, access::write>, 16>", "depth2d<float>"...
    std::string type = t;
    if (type.rfind("array<", 0) == 0) type = type.substr(6);
    const auto starts = [&](const char* p) { return type.rfind(p, 0) == 0; };
    TextureClass c{};
    // Longest prefixes first.
    if (starts("texture2d_ms_array")) c.shape = TextureShape::Tex2DMSArray;
    else if (starts("texture2d_ms")) c.shape = TextureShape::Tex2DMS;
    else if (starts("texture2d_array")) c.shape = TextureShape::Tex2DArray;
    else if (starts("texture2d")) c.shape = TextureShape::Tex2D;
    else if (starts("texture1d_array")) c.shape = TextureShape::Tex1DArray;
    else if (starts("texture1d")) c.shape = TextureShape::Tex1D;
    else if (starts("texture3d")) c.shape = TextureShape::Tex3D;
    else if (starts("texturecube_array")) c.shape = TextureShape::TexCubeArray;
    else if (starts("texturecube")) c.shape = TextureShape::TexCube;
    else if (starts("texture_buffer")) c.shape = TextureShape::TexBuffer;
    else if (starts("depth2d_ms")) c.shape = TextureShape::Depth2DMS;
    else if (starts("depth2d_array")) c.shape = TextureShape::Depth2DArray;
    else if (starts("depth2d")) c.shape = TextureShape::Depth2D;
    else if (starts("depthcube")) c.shape = TextureShape::DepthCube;
    else throw MetalBackendError("argument buffer: unknown texture type '" + t + "'");
    const auto lt = type.find('<');
    Require(lt != std::string::npos, "argument buffer: texture type without template arguments '" + t + "'");
    const auto args = type.substr(lt + 1);
    if (args.rfind("float", 0) == 0) c.component = TextureComponent::Float;
    else if (args.rfind("half", 0) == 0) c.component = TextureComponent::Half;
    else if (args.rfind("uint", 0) == 0) c.component = TextureComponent::Uint;
    else if (args.rfind("int", 0) == 0) c.component = TextureComponent::Int;
    else throw MetalBackendError("argument buffer: unknown texture component in '" + t + "'");
    c.writable = args.find("access::write") != std::string::npos || args.find("access::read_write") != std::string::npos;
    return c;
}

const ArgumentEntry* ArgumentBufferLayout::Find(std::uint32_t binding) const {
    if (const auto found = entryIndices.find(binding); found != entryIndices.end()) return &entries[found->second];
    for (const auto& e : entries)
        if (e.binding == binding) return &e;
    return nullptr;
}

namespace {
ArgumentKind KindFromString(const std::string& kind) {
    if (kind == "buffer") return ArgumentKind::Buffer;
    if (kind == "texture") return ArgumentKind::Texture;
    if (kind == "storage-texture") return ArgumentKind::StorageTexture;
    if (kind == "sampler") return ArgumentKind::Sampler;
    if (kind == "buffer-sizes") return ArgumentKind::BufferSizes;
    throw MetalBackendError("reflection: unknown argument kind '" + kind + "'");
}
}

ShaderReflection ParseReflection(const Json::Value& j) {
    Require(j["abi_version"].AsU32() == MslAbi::AbiVersion, "reflection ABI version " + std::to_string(j["abi_version"].AsU32()) + " does not match the runtime's MslAbi::AbiVersion " + std::to_string(MslAbi::AbiVersion));
    Require(j["ok"].AsBool(), "reflection of a shader that failed to compile");
    ShaderReflection r;
    r.stage = j["stage"].AsString();
    r.mslEntry = j["msl_entry"].AsString();
    Require(!r.mslEntry.empty(), "reflection without an MSL entry point");
    if (const auto* tess = j.Find("tessellation_entry"); tess != nullptr && !tess->IsNull()) r.tessellationEntry = tess->AsString();
    if (const auto* abi = j.Find("tessellation_abi")) r.tessellationAbi = abi->AsU32();
    if (const auto* clip = j.Find("clip_space_entry"); clip != nullptr && !clip->IsNull()) r.clipSpaceEntry = clip->AsString();
    const auto& wg = j["workgroup_size"].AsArray();
    Require(wg.size() == 3, "workgroup_size must have three elements");
    for (std::size_t i = 0; i < 3; ++i) r.workgroupSize[i] = wg[i].AsU32();
    if (const auto& push = j["push_constants"]; !push.IsNull()) {
        r.pushConstantBytes = push["bytes"].AsU32();
        r.pushConstantIndex = push["buffer_index"].AsU32();
        Require(r.pushConstantIndex == MslAbi::PushConstantBufferIndex, "push constants at an unexpected buffer index");
        Require(*r.pushConstantBytes <= 4096, "push constants above setBytes' 4 KiB limit");
    }
    for (const auto& ab : j["argument_buffers"].AsArray()) {
        ArgumentBufferLayout layout;
        layout.set = ab["set"].AsU32();
        layout.bufferIndex = ab["buffer_index"].AsU32();
        layout.bytes = ab["bytes"].AsU32();
        Require(layout.set < MslAbi::MaxDescriptorSets && layout.bufferIndex == MslAbi::ArgumentBufferIndex(layout.set), "argument buffer at an unexpected buffer index");
        std::uint32_t expectedId = 0;
        for (const auto& e : ab["entries"].AsArray()) {
            ArgumentEntry entry;
            entry.kind = KindFromString(e["kind"].AsString());
            const auto& binding = e["binding"];
            entry.binding = binding.IsNull() ? UINT32_MAX : binding.AsU32();
            entry.name = e["name"].AsString();
            entry.mslType = e["msl_type"].AsString();
            entry.id = e["id"].AsU32();
            entry.count = e["count"].AsU32();
            entry.byteOffset = e["byte_offset"].AsU32();
            Require(entry.count >= 1, "argument entry with zero elements");
            Require(entry.id >= expectedId, "argument entries are not in ascending id order");
            Require(entry.byteOffset == entry.id * MslAbi::ArgumentElementBytes, "argument entry '" + entry.name + "' is not a dense 8-byte tier-2 element");
            if (entry.kind == ArgumentKind::Texture || entry.kind == ArgumentKind::StorageTexture)
                entry.textureClass = ClassifyTextureType(entry.mslType);
            expectedId = entry.id + entry.count;
            const auto index = layout.entries.size();
            layout.entries.push_back(std::move(entry));
            layout.entryIndices[layout.entries.back().binding] = index;
        }
        Require(layout.bytes >= expectedId * MslAbi::ArgumentElementBytes, "argument buffer byte size smaller than its elements");
        r.argumentBuffers.push_back(std::move(layout));
    }
    for (const auto& fc : j["function_constants"].AsArray())
        r.functionConstants.push_back({fc["id"].AsU32(), fc["name"].AsString(), fc["type"].AsString(), fc["default_bits"].AsU32()});
    r.needsBufferSizeBuffer = j["needs_buffer_size_buffer"].AsBool();
    r.bufferSizeBufferIndex = j["buffer_size_buffer_index"].AsU32();
    Require(r.bufferSizeBufferIndex == MslAbi::BufferSizeBufferIndex, "buffer-size table at an unexpected buffer index");
    return r;
}

ArgumentBufferWriter::ArgumentBufferWriter(const ArgumentBufferLayout& l, std::span<std::byte> destination) : layout(l), bytes(destination) {
    Require(destination.size() >= l.bytes, "argument buffer destination smaller than the layout");
    Require(reinterpret_cast<std::uintptr_t>(destination.data()) % 8 == 0, "argument buffer destination not 8-byte aligned");
    const auto elements = static_cast<std::size_t>(l.bytes / 8);
    if (elements <= InlineElements) written = std::span<std::uint8_t>(writtenInline.data(), elements);
    else {
        writtenHeap.resize(elements);
        written = std::span<std::uint8_t>(writtenHeap.data(), writtenHeap.size());
    }
    std::fill(written.begin(), written.end(), std::uint8_t{0});
}

void ArgumentBufferWriter::set(std::uint32_t binding, std::uint32_t element, std::uint64_t value, ArgumentKind a, ArgumentKind b) {
    const auto* entry = layout.Find(binding);
    Require(entry != nullptr, [&] { return "argument buffer: binding " + std::to_string(binding) + " is not in the layout"; });
    Require(entry->kind == a || entry->kind == b, [&] { return "argument buffer: binding " + std::to_string(binding) + " has another kind"; });
    Require(element < entry->count, [&] { return "argument buffer: element " + std::to_string(element) + " beyond binding " + std::to_string(binding) + "'s " + std::to_string(entry->count); });
    Require(value != 0, "argument buffer: a zero gpuAddress/resourceID is not a valid descriptor (use a placeholder)");
    const auto index = entry->id + element;
    std::memcpy(bytes.data() + index * 8, &value, 8);
    written[index] = true;
}

void ArgumentBufferWriter::SetBuffer(std::uint32_t binding, std::uint32_t element, std::uint64_t gpuAddress) { set(binding, element, gpuAddress, ArgumentKind::Buffer, ArgumentKind::Buffer); }
void ArgumentBufferWriter::SetTexture(std::uint32_t binding, std::uint32_t element, std::uint64_t id) { set(binding, element, id, ArgumentKind::Texture, ArgumentKind::StorageTexture); }
void ArgumentBufferWriter::SetSampler(std::uint32_t binding, std::uint32_t element, std::uint64_t id) { set(binding, element, id, ArgumentKind::Sampler, ArgumentKind::Sampler); }

void ArgumentBufferWriter::SetBufferSizeTable(std::uint64_t gpuAddress) {
    for (const auto& e : layout.entries) {
        if (e.kind != ArgumentKind::BufferSizes) continue;
        Require(gpuAddress != 0, "argument buffer: null buffer-size table");
        std::memcpy(bytes.data() + e.id * 8, &gpuAddress, 8);
        written[e.id] = true;
        return;
    }
    throw MetalBackendError("argument buffer: the layout has no buffer-size table member");
}

std::size_t ArgumentBufferWriter::FillUnset(const Placeholders& p) {
    std::size_t filled = 0;
    for (const auto& e : layout.entries) {
        std::uint64_t value = 0;
        switch (e.kind) {
            case ArgumentKind::Buffer:
            case ArgumentKind::BufferSizes: value = p.buffer; break;
            case ArgumentKind::Sampler: value = p.sampler; break;
            case ArgumentKind::Texture:
            case ArgumentKind::StorageTexture: value = p.Texture(e.textureClass ? *e.textureClass : ClassifyTextureType(e.mslType)); break;  // value_or(...) parsed the MSL type name on every call
        }
        for (std::uint32_t i = 0; i < e.count; ++i) {
            if (written[e.id + i]) continue;
            Require(value != 0, [&] { return "argument buffer: no placeholder for '" + e.name + "' (" + e.mslType + ")"; });
            std::memcpy(bytes.data() + (e.id + i) * 8, &value, 8);
            written[e.id + i] = true;
            ++filled;
        }
    }
    return filled;
}

void ArgumentBufferWriter::RequireComplete() const {
    for (const auto& e : layout.entries)
        for (std::uint32_t i = 0; i < e.count; ++i)
            Require(written[e.id + i], [&] { return "argument buffer: '" + e.name + "' element " + std::to_string(i) + " was never written"; });
}

RingAllocator::RingAllocator(std::uint64_t cap, std::uint64_t align) : capacity(cap), alignment(align) {
    Require(alignment != 0 && (alignment & (alignment - 1)) == 0, "ring alignment must be a power of two");
    Require(capacity % alignment == 0 && capacity != 0, "ring capacity must be a non-zero multiple of the alignment");
}

std::optional<std::uint64_t> RingAllocator::Allocate(std::uint64_t bytes, std::uint64_t serial) {
    Require(bytes != 0 && bytes <= capacity, "ring allocation size out of range");
    Require(segments.empty() || serial >= segments.back().serial, "ring allocations must come in serial order");
    const auto size = AlignUp(bytes, alignment);
    if (segments.empty()) head = 0;
    if (used == capacity) return std::nullopt;
    const auto tail = segments.empty() ? head : segments.front().begin;  // oldest live byte
    std::uint64_t start = 0;
    if (head >= tail) {
        // Free space is [head, capacity) followed by [0, tail).
        if (capacity - head >= size) {
            start = head;
        } else if (tail >= size) {
            // Pad the end so the allocation starts at 0; the pad retires with this batch.
            segments.push_back({head, capacity, serial});
            used += capacity - head;
            start = 0;
        } else {
            return std::nullopt;
        }
    } else {
        // Free space is [head, tail).
        if (tail - head < size) return std::nullopt;
        start = head;
    }
    segments.push_back({start, start + size, serial});
    used += size;
    head = start + size == capacity ? 0 : start + size;
    return start;
}

void RingAllocator::Retire(std::uint64_t completedSerial) {
    while (!segments.empty() && segments.front().serial <= completedSerial) {
        used -= segments.front().end - segments.front().begin;
        segments.pop_front();
    }
    if (segments.empty()) {
        head = 0;
        used = 0;
    }
}

std::uint64_t GuestBufferViewBytes(std::uint64_t bytes, std::uint32_t adjustment) {
    return adjustment % 4 == 0 ? bytes + adjustment : 4 * (adjustment / 4 + bytes / 4 + 1);
}

std::uint64_t TrimStructuredOverhang(std::uint64_t address, std::uint64_t bytes, std::uint64_t stride, std::uint64_t allocationEnd) {
    constexpr std::uint64_t GuestPageBytes = 0x4000;
    if (stride == 0) return bytes;
    const auto end = address + bytes;
    const auto overhang = end % GuestPageBytes;
    if (overhang != 0 && overhang < stride && allocationEnd > address && allocationEnd < end && end - allocationEnd < stride) return allocationEnd - address;
    return bytes;
}

}
