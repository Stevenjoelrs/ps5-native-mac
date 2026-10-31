// Draw dispatch (GX-DRAW-DISPATCH): see DrawDispatch.hpp.
// SPDX-License-Identifier: GPL-2.0-only
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include "DrawDispatch.hpp"
#include <algorithm>
#include "Common.hpp"
#include <cstring>
#include <limits>
#include <string>

namespace AgcDriver::Metal {

namespace {

std::uint32_t ReadIndex(const std::byte* indices, std::uint32_t indexBytes, std::size_t i) {
    if (indexBytes == 1) return std::to_integer<std::uint32_t>(indices[i]);
    if (indexBytes == 2) {
        std::uint16_t v;
        std::memcpy(&v, indices + i * 2, 2);
        return v;
    }
    std::uint32_t v;
    std::memcpy(&v, indices + i * 4, 4);
    return v;
}

std::uint32_t RestartValue(std::uint32_t indexBytes) { return indexBytes == 1 ? 0xffu : indexBytes == 2 ? 0xffffu : 0xffffffffu; }

template <typename T>
std::vector<std::byte> Bytes(const std::vector<T>& values) {
    std::vector<std::byte> out(values.size() * sizeof(T));
    if (!values.empty()) std::memcpy(out.data(), values.data(), out.size());
    return out;
}

HostIndices Host32(const std::vector<std::uint32_t>& indices) {
    return HostIndices{Bytes(indices), Mtl::IndexTypeUInt32, static_cast<std::uint32_t>(indices.size())};
}

}

std::uint32_t GuestPrimitiveTopology(std::uint32_t primitiveType) {
    switch (primitiveType) {
        case 0x01: return Vk::PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 0x02: return Vk::PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 0x03: return Vk::PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 0x04: return Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case 0x05: return Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        case 0x06: return Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case 0x07:
        case 0x11: return Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST;
        case 0x09: return Vk::PRIMITIVE_TOPOLOGY_PATCH_LIST;
        case 0x0a:
        case 0x0b:
        case 0x0c:
        case 0x0d: throw NotImplemented("GX-GS", "adjacency primitive type " + std::to_string(primitiveType) + " (geometry-shader emulation)");
        case 0x13:
        case 0x14: throw NotImplemented("GX-QUADS", "quad list/strip primitive type " + std::to_string(primitiveType) + " (Metal has no quads; needs an index rewrite to triangles with AMD's quad split)");
        default: throw MetalBackendError("unsupported primitive type " + std::to_string(primitiveType));
    }
}

DrawCommandPlan PlanDrawCommand(const DrawCallInput& call, const DrawPlan& draw, bool restartEnabled, bool meshPath) {
    if (call.indirect) throw NotImplemented("GX-DRAW-INDIRECT", "indirect draws (drawPrimitives/drawIndexedPrimitives with an indirect buffer, ICB for multi/count draws)");
    if (meshPath) throw NotImplemented("GX-DRAW-MESH", "NGG/mesh-path draws (drawMeshThreadgroups with the mesh draw push block)");
    switch (draw.topology.path) {
        case TopologyPath::Native:
        case TopologyPath::FanToList: break;
        case TopologyPath::RectList:
        case TopologyPath::PatchList: break;
        case TopologyPath::Adjacency: throw NotImplemented("GX-GS", "adjacency draws (geometry-shader emulation)");
    }
    // AnyPS5 prepareDrawInputs: draw modifiers and index-buffer contracts.
    Require(call.indexed ? call.flags == 0 : (call.flags & ~0x20u) == 0, "draw modifiers are unsupported");
    if (call.indexed) {
        Require(call.indexSize == 1 || call.indexSize == 2 || call.indexSize == 4, "index size must be 1, 2 or 4 bytes");
        Require(call.indexAddress != 0 && call.indexAddress % call.indexSize == 0, "null or misaligned index base");
        Require(static_cast<std::uint64_t>(call.count) * call.indexSize <= std::numeric_limits<std::uint64_t>::max() - call.indexAddress, "index address overflow");
    } else {
        Require(call.indexAddress == 0 && call.indexSize == 0, "auto draw must not reference an index buffer");
    }
    DrawCommandPlan plan;
    const bool patches = draw.topology.path == TopologyPath::RectList || draw.topology.path == TopologyPath::PatchList;
    const auto patchPoints = patches ? draw.patchInputControlPoints : 0u;
    Require(!patches || patchPoints >= 1, "patch draw without an input control-point count");
    const auto usableCount = patches ? (call.count / patchPoints) * patchPoints : call.count;
    if (usableCount == 0 || call.instanceCount == 0) {
        plan.nothing = true;
        return plan;
    }
    if (patches) {
        plan.patchControlPoints = patchPoints;
        plan.patchCount = usableCount / patchPoints;
    }
    Require(call.firstInstance <= std::numeric_limits<std::uint32_t>::max() - (call.instanceCount - 1u), "draw instance range overflow");
    plan.primitive = draw.topology.primitive;
    plan.instanceCount = call.instanceCount;
    plan.baseInstance = call.firstInstance;

    if (!call.indexed) {
        Require(call.firstVertex <= std::numeric_limits<std::uint32_t>::max() - (usableCount - 1u), "auto draw vertex range overflow");
        if (draw.topology.path == TopologyPath::FanToList) {
            // Indices 0..count-1 rewritten to a list; vkCmdDraw's firstVertex becomes the base vertex.
            plan.indexedCall = true;
            plan.generatedFan = true;
            plan.rewrite = IndexRewrite::FanToList;
            plan.guestIndexCount = usableCount;
            plan.baseVertex = call.firstVertex;
        } else {
            plan.vertexStart = call.firstVertex;
            plan.vertexCount = usableCount;
        }
        return plan;
    }

    plan.indexedCall = true;
    plan.indexAddress = call.indexAddress;
    plan.indexBytes = static_cast<std::uint64_t>(usableCount) * call.indexSize;
    plan.guestIndexSize = call.indexSize;
    plan.guestIndexCount = usableCount;
    plan.restart = restartEnabled;
    // vkCmdDrawIndexed(..., vertexOffset = static_cast<int32_t>(firstVertex), ...) in AnyPS5.
    plan.baseVertex = static_cast<std::int32_t>(call.firstVertex);
    const bool aligned = call.indexAddress % IndexBufferOffsetAlignment == 0;
    const auto listVertices = [&]() -> std::uint32_t {
        switch (plan.primitive) {
            case Mtl::PrimitiveTypePoint: return 1;
            case Mtl::PrimitiveTypeLine: return 2;
            case Mtl::PrimitiveTypeTriangle: return 3;
            default: throw MetalBackendError("restart compaction of a non-list primitive");
        }
    };
    if (draw.topology.path == TopologyPath::FanToList) {
        plan.rewrite = IndexRewrite::FanToList;
    } else if (draw.restart == RestartWork::CompactList) {
        plan.rewrite = IndexRewrite::CompactList;
        plan.listVertices = listVertices();
    } else if (call.indexSize == 1) {
        // A widened strip without restart never holds 0xffff, so no scan is needed.
        plan.rewrite = IndexRewrite::Widen8;
    } else {
        plan.scanAllOnes = draw.restart == RestartWork::ScanForAllOnes;
        plan.triangles = plan.primitive == Mtl::PrimitiveTypeTriangleStrip;
        if (aligned) {
            plan.inPlace = true;
            plan.inPlaceType = call.indexSize == 2 ? Mtl::IndexTypeUInt16 : Mtl::IndexTypeUInt32;
        } else {
            plan.rewrite = IndexRewrite::Copy;
        }
    }
    return plan;
}

std::vector<std::uint16_t> WidenIndices8(std::span<const std::uint8_t> indices, bool restart) {
    std::vector<std::uint16_t> out(indices.size());
    for (std::size_t i = 0; i < indices.size(); ++i) out[i] = restart && indices[i] == 0xffu ? std::uint16_t{0xffff} : std::uint16_t{indices[i]};
    return out;
}

std::optional<HostIndices> TranslateIndices(const DrawCommandPlan& plan, std::span<const std::byte> guest) {
    if (plan.nothing || !plan.indexedCall) return std::nullopt;
    if (plan.generatedFan) return Host32(FanToList(nullptr, 0, plan.guestIndexCount, false));
    if (plan.rewrite == IndexRewrite::None && !plan.scanAllOnes) return std::nullopt;
    Require(guest.size() == plan.indexBytes, "index bytes do not match the draw's index range");
    const std::byte* src = guest.data();
    std::uint32_t size = plan.guestIndexSize;
    const auto count = plan.guestIndexCount;
    std::vector<std::uint16_t> widened;
    if (size == 1) {
        widened = WidenIndices8(std::span(reinterpret_cast<const std::uint8_t*>(guest.data()), guest.size()), plan.restart);
        src = reinterpret_cast<const std::byte*>(widened.data());
        size = 2;
    }
    if (plan.scanAllOnes && ContainsAllOnes(src, size, count)) return Host32(StripToList(src, size, count, plan.triangles));
    switch (plan.rewrite) {
        case IndexRewrite::None: return std::nullopt;  // scanned: no all-ones index, drawn in place
        case IndexRewrite::Copy: return HostIndices{std::vector<std::byte>(guest.begin(), guest.end()), size == 2 ? Mtl::IndexTypeUInt16 : Mtl::IndexTypeUInt32, count};
        case IndexRewrite::Widen8: return HostIndices{Bytes(widened), Mtl::IndexTypeUInt16, count};
        case IndexRewrite::FanToList: return Host32(FanToList(src, size, count, plan.restart));
        case IndexRewrite::CompactList: return Host32(CompactRestartList(src, size, count, plan.listVertices));
        case IndexRewrite::StripToList: return Host32(StripToList(src, size, count, plan.triangles));
    }
    throw MetalBackendError("invalid index rewrite");
}

std::optional<std::uint32_t> HighestIndex(std::span<const std::byte> indices, std::uint32_t indexSize, bool skipRestart) {
    Require(indexSize == 1 || indexSize == 2 || indexSize == 4, "unsupported index size");
    const auto restart = RestartValue(indexSize);
    std::optional<std::uint32_t> highest;
    for (std::size_t i = 0; i < indices.size() / indexSize; ++i) {
        const auto v = ReadIndex(indices.data(), indexSize, i);
        if (skipRestart && v == restart) continue;
        if (!highest || v > *highest) highest = v;
    }
    return highest;
}


std::uint32_t IndirectRecordCount(const IndirectDrawInput& in, std::optional<std::uint32_t> countWord) {
    return countWord ? std::min(*countWord, in.count) : in.count;
}

std::uint64_t IndirectRangeBytes(const IndirectDrawInput& in, std::uint32_t records) {
    Require(in.recordBytes == (in.indexed ? 20u : 16u), "indirect record size does not match the draw kind");
    Require(in.stride >= in.recordBytes && in.stride % 4 == 0, "invalid indirect draw stride");
    return records == 0 ? 0 : static_cast<std::uint64_t>(records - 1) * in.stride + in.recordBytes;
}

IndirectRecord ReadIndirectRecord(const IndirectDrawInput& in, std::span<const std::byte> range, std::uint32_t record) {
    const auto offset = static_cast<std::uint64_t>(record) * in.stride;
    Require(record < in.count && offset + in.recordBytes <= range.size(), "indirect record outside the read range");
    std::uint32_t w[5]{};
    std::memcpy(w, range.data() + offset, in.recordBytes);
    if (in.indexed) return {w[0], w[1], w[2], w[3], w[4]};
    return {w[0], w[1], w[2], 0, w[3]};
}

std::optional<DrawCallInput> ExpandIndirectRecord(const IndirectDrawInput& in, const IndirectRecord& record) {
    if (record.count == 0 || record.instances == 0) return std::nullopt;
    // GX-INDIRECT-SANITY: a GPU-written record with garbage counts (e.g. 0xFFFFFFFF instances, or a huge vertex count
    // for a draw that fetches no vertex buffer) turned into a draw that ran until the GPU watchdog fired
    // (kIOGPUCommandBufferCallbackErrorHang). Records above APS5_INDIRECT_MAX_INVOCATIONS (default 2^26 vertex
    // invocations) are dropped and logged.
    static const std::uint64_t maxInvocations = [] {
        const char* v = std::getenv("APS5_INDIRECT_MAX_INVOCATIONS");
        return v != nullptr ? std::strtoull(v, nullptr, 0) : (1ull << 26);
    }();
    if (static_cast<std::uint64_t>(record.count) * record.instances > maxInvocations) {
        static std::atomic<std::uint64_t> dropped{0};
        const auto n = dropped.fetch_add(1, std::memory_order_relaxed);
        if (n < 8 || n % 1000 == 0)
            std::fprintf(stderr, "[gpu] dropped indirect record #%llu (GX-INDIRECT-SANITY): count %u instances %u first %u\n", static_cast<unsigned long long>(n), record.count, record.instances, record.first);
        return std::nullopt;
    }
    DrawCallInput call;
    call.indexed = in.indexed;
    call.instanceCount = record.instances;
    call.firstInstance = in.instanceInPlace ? record.firstInstance : in.instanceConstant;
    call.flags = in.flags;
    if (in.indexed) {
        if (record.first >= in.indexCount) return std::nullopt;  // the CP clamps to INDEX_BUFFER_SIZE
        call.indexAddress = in.indexAddress + static_cast<std::uint64_t>(record.first) * in.indexSize;
        call.count = std::min(record.count, in.indexCount - record.first);
        call.indexSize = in.indexSize;
        call.firstVertex = in.vertexInPlace ? record.vertexOffset : in.vertexConstant;  // base vertex (int32 bits)
    } else {
        call.count = record.count;
        call.firstVertex = in.vertexInPlace ? record.first : in.vertexConstant;
    }
    return call;
}

std::vector<DrawCallInput> ExpandIndirectDraw(const IndirectDrawInput& in, std::span<const std::byte> range, std::uint32_t records) {
    Require(records <= in.count && range.size() >= IndirectRangeBytes(in, records), "indirect records outside the read range");
    std::vector<DrawCallInput> out;
    for (std::uint32_t i = 0; i < records; ++i)
        if (auto call = ExpandIndirectRecord(in, ReadIndirectRecord(in, range, i))) out.push_back(*call);
    return out;
}


MeshDrawArgs PlanMeshDraw(const MeshPlanConfig& mesh, std::uint32_t indexCount, const MeshRecord& record, std::uint32_t maxGroups) {
    const auto inputSize = mesh.InputSize();
    const auto step = mesh.Step();
    const auto first = record.first;
    const auto effective = first < indexCount ? std::min(record.count, indexCount - first) : 0u;
    std::uint32_t groups = 0;
    if (effective >= inputSize && record.instances != 0 && mesh.primitivesPerGroup != 0) {
        groups = (effective - inputSize) / step / mesh.primitivesPerGroup + 1u;
        if (maxGroups != 0 && groups > maxGroups) groups = 0;
    }
    return {groups, groups != 0 ? record.instances : 0u, groups != 0 ? 1u : 0u, effective, first};
}

std::uint32_t MeshChunkCount(const MeshDrawArgs& whole, std::uint32_t groupsPerChunk) {
    if (whole.groups == 0 || groupsPerChunk == 0) return 0;
    return (whole.groups - 1u) / groupsPerChunk + 1u;
}

MeshDrawArgs PlanMeshChunk(const MeshPlanConfig& mesh, const MeshDrawArgs& whole, std::uint32_t groupsPerChunk, std::uint32_t chunk) {
    const std::uint64_t startGroup = static_cast<std::uint64_t>(chunk) * groupsPerChunk;
    if (startGroup >= whole.groups) return {0, 0, 0, 0, whole.firstIndex};
    const auto consumed = static_cast<std::uint32_t>(startGroup * mesh.primitivesPerGroup * mesh.Step());
    return {static_cast<std::uint32_t>(std::min<std::uint64_t>(groupsPerChunk, whole.groups - startGroup)), whole.instances, whole.layers, whole.indexCount - consumed, whole.firstIndex + consumed};
}

}
