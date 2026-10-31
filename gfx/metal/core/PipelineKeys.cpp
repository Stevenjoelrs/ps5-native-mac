// SPDX-License-Identifier: GPL-2.0-only
#include "PipelineKeys.hpp"
#include "Common.hpp"
#include "FixedFunction.hpp"
#include <algorithm>

namespace AgcDriver::Metal {

namespace {

std::vector<FunctionConstant> Canonical(std::vector<FunctionConstant> constants) {
    std::sort(constants.begin(), constants.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    for (std::size_t i = 1; i < constants.size(); ++i)
        Require(constants[i].id != constants[i - 1].id, [&] { return "function constant " + std::to_string(constants[i].id) + " given twice"; });
    return constants;
}

void HashConstants(Fnv1a64& h, const std::vector<FunctionConstant>& constants) {
    h.U64(constants.size());
    for (const auto& c : constants) {
        h.U32(c.id);
        h.U32(c.bits);
    }
}

}

RenderPipelineKey MakeRenderPipelineKey(const RenderPipelineInput& in) {
    RenderPipelineKey k{};
    k.kind = in.kind;
    k.vertexOrMesh = in.vertexOrMesh;
    k.object = in.kind == PipelineKind::Mesh ? in.object : 0;
    k.fragment = in.rasterizationEnabled ? in.fragment : 0;
    Require(k.vertexOrMesh != 0, "a render pipeline needs a vertex or mesh function");
    Require(in.sampleCount == 1 || in.sampleCount == 2 || in.sampleCount == 4 || in.sampleCount == 8, "Metal supports 1, 2, 4 or 8 samples per pixel");
    for (std::size_t i = 0; i < MaxColorAttachments; ++i) {
        k.colorFormats[i] = in.colorFormats[i];
        BlendKey b{};
        if (in.colorFormats[i] != 0) {
            const auto& s = in.blends[i];
            b.writeMask = static_cast<std::uint8_t>(MapColorWriteMask(s.writeMask));
            b.enable = s.enable ? 1 : 0;
            if (s.enable) {
                b.srcColor = static_cast<std::uint8_t>(MapBlendFactor(s.srcColor));
                b.dstColor = static_cast<std::uint8_t>(MapBlendFactor(s.dstColor));
                b.colorOp = static_cast<std::uint8_t>(MapBlendOp(s.colorOp));
                b.srcAlpha = static_cast<std::uint8_t>(MapBlendFactor(s.srcAlpha));
                b.dstAlpha = static_cast<std::uint8_t>(MapBlendFactor(s.dstAlpha));
                b.alphaOp = static_cast<std::uint8_t>(MapBlendOp(s.alphaOp));
            } else {
                // Disabled blending: factors are irrelevant; canonical values keep the key stable.
                b.srcColor = b.srcAlpha = Mtl::BlendFactorOne;
                b.dstColor = b.dstAlpha = Mtl::BlendFactorZero;
                b.colorOp = b.alphaOp = Mtl::BlendOperationAdd;
            }
        }
        k.blends[i] = b;
    }
    k.depthFormat = in.depthFormat;
    k.stencilFormat = in.stencilFormat;
    k.sampleCount = in.sampleCount;
    k.alphaToCoverage = in.alphaToCoverage;
    k.rasterizationEnabled = in.rasterizationEnabled;
    k.topologyClass = in.topologyClass;
    k.tessellationControlPoints = in.kind == PipelineKind::Tessellation ? in.tessellationControlPoints : 0;
    k.tessellationPartitionMode = in.kind == PipelineKind::Tessellation ? in.tessellationPartitionMode : 0;
    k.tessellationWinding = in.kind == PipelineKind::Tessellation ? in.tessellationWinding : 0;
    k.negativeOneToOne = in.kind == PipelineKind::Classic && in.negativeOneToOne;
    if (k.kind == PipelineKind::Classic) k.vertex = in.vertex;
    k.constants = Canonical(in.constants);
    Fnv1a64 h;
    h.U32(static_cast<std::uint32_t>(k.kind));
    h.U64(k.vertexOrMesh);
    h.U64(k.object);
    h.U64(k.fragment);
    for (std::size_t i = 0; i < MaxColorAttachments; ++i) {
        h.U32(k.colorFormats[i]);
        h.Bytes(&k.blends[i], sizeof(BlendKey));
    }
    h.U32(k.depthFormat);
    h.U32(k.stencilFormat);
    h.U32(k.sampleCount);
    h.U32(k.alphaToCoverage);
    h.U32(k.rasterizationEnabled);
    h.U32(k.topologyClass);
    h.U32(k.tessellationControlPoints);
    h.U32(k.tessellationPartitionMode);
    h.U32(k.tessellationWinding);
    h.U32(k.negativeOneToOne);
    h.U64(k.vertex.attributes.size());
    for (const auto& a : k.vertex.attributes) {
        h.U32(a.location);
        h.U32(a.format);
        h.U32(a.offset);
        h.U32(a.slot);
    }
    h.U64(k.vertex.layouts.size());
    for (const auto& l : k.vertex.layouts) {
        h.U32(l.slot);
        h.U32(l.stride);
        h.U32(l.step);
    }
    HashConstants(h, k.constants);
    k.hash = h.value;
    return k;
}

bool RenderPipelineKey::operator==(const RenderPipelineKey& o) const {
    return hash == o.hash && kind == o.kind && vertexOrMesh == o.vertexOrMesh && object == o.object && fragment == o.fragment && colorFormats == o.colorFormats && blends == o.blends && depthFormat == o.depthFormat && stencilFormat == o.stencilFormat && sampleCount == o.sampleCount && alphaToCoverage == o.alphaToCoverage && rasterizationEnabled == o.rasterizationEnabled && topologyClass == o.topologyClass && tessellationControlPoints == o.tessellationControlPoints && tessellationPartitionMode == o.tessellationPartitionMode && tessellationWinding == o.tessellationWinding && negativeOneToOne == o.negativeOneToOne && vertex == o.vertex && constants == o.constants;
}

ComputePipelineKey MakeComputePipelineKey(std::uint64_t function, std::vector<FunctionConstant> constants) {
    ComputePipelineKey k{function, Canonical(std::move(constants)), 0};
    Fnv1a64 h;
    h.U64(function);
    HashConstants(h, k.constants);
    k.hash = h.value;
    return k;
}

bool ComputePipelineKey::operator==(const ComputePipelineKey& o) const {
    return hash == o.hash && function == o.function && constants == o.constants;
}

std::uint64_t InternalKernelKey(const char* name) {
    Fnv1a64 h;
    h.Bytes(name, std::char_traits<char>::length(name));
    return h.value | (1ull << 63);
}

DepthStencilKey MakeDepthStencilKey(const DepthStencilInput& in) {
    DepthStencilKey k{};
    k.depthCompare = static_cast<std::uint8_t>(in.depthTest ? MapCompare(in.depthCompare) : Mtl::CompareFunctionAlways);
    // Vulkan: depth writes happen only when the depth test is enabled.
    k.depthWrite = in.depthTest && in.depthWrite;
    k.stencilEnabled = in.stencilTest;
    const auto face = [&](const StencilFaceInput& f, std::array<std::uint8_t, 4>& ops, std::array<std::uint8_t, 2>& masks) {
        if (!in.stencilTest) {
            ops = {Mtl::StencilOperationKeep, Mtl::StencilOperationKeep, Mtl::StencilOperationKeep, Mtl::CompareFunctionAlways};
            masks = {0xff, 0xff};
            return;
        }
        ops = {static_cast<std::uint8_t>(MapStencilOp(f.failOp)), static_cast<std::uint8_t>(MapStencilOp(f.depthFailOp)), static_cast<std::uint8_t>(MapStencilOp(f.passOp)), static_cast<std::uint8_t>(MapCompare(f.compareOp))};
        masks = {static_cast<std::uint8_t>(f.compareMask & 0xff), static_cast<std::uint8_t>(f.writeMask & 0xff)};
    };
    face(in.front, k.front, k.frontMasks);
    face(in.back, k.back, k.backMasks);
    Fnv1a64 h;
    h.U32(k.depthCompare);
    h.U32(k.depthWrite);
    h.U32(k.stencilEnabled);
    h.Bytes(k.front.data(), 4);
    h.Bytes(k.back.data(), 4);
    h.Bytes(k.frontMasks.data(), 2);
    h.Bytes(k.backMasks.data(), 2);
    k.hash = h.value;
    return k;
}

FunctionConstantValue EncodeFunctionConstant(std::string_view type, std::uint32_t bits) {
    const auto value = [&](Mtl::DataType t, std::size_t size) {
        FunctionConstantValue v{t, {}, size};
        for (std::size_t i = 0; i < size; ++i) v.bytes[i] = static_cast<std::uint8_t>(bits >> (8 * i));
        return v;
    };
    if (type == "bool") return FunctionConstantValue{Mtl::DataTypeBool, {static_cast<std::uint8_t>(bits != 0 ? 1 : 0), 0, 0, 0}, 1};
    if (type == "int32") return value(Mtl::DataTypeInt, 4);
    if (type == "uint32") return value(Mtl::DataTypeUInt, 4);
    if (type == "float32") return value(Mtl::DataTypeFloat, 4);
    if (type == "int16") return value(Mtl::DataTypeShort, 2);
    if (type == "uint16") return value(Mtl::DataTypeUShort, 2);
    if (type == "float16") return value(Mtl::DataTypeHalf, 2);
    if (type == "int8") return value(Mtl::DataTypeChar, 1);
    if (type == "uint8") return value(Mtl::DataTypeUChar, 1);
    throw MetalBackendError("function constant of reflection type '" + std::string(type) + "' has no 32-bit specialisation encoding (64-bit constants need a wider AnyPS5 specialisation word)");
}

}
