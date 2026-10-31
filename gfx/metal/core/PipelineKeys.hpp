// Pipeline-state keys (METAL_DESIGN §2 graphics/compute pipeline rows, §8.5 binary archives).
// SPDX-License-Identifier: GPL-2.0-only
//
// A Metal render pipeline bakes less than a Vulkan pipeline: viewport, scissor, cull, winding, depth
// bias, depth/stencil state, stencil reference and blend constants are encoder state. The key holds
// exactly what MTLRenderPipelineDescriptor needs, derived from the fields AnyPS5 keys its Vulkan
// pipelines on (Graphics/src/Pipeline.cpp: stage variants, attachment formats, blend states, samples,
// alpha-to-coverage, topology class) plus the function-constant values chosen for the draw.
#ifndef ANYPS5_GFX_METAL_CORE_PIPELINEKEYS_HPP
#define ANYPS5_GFX_METAL_CORE_PIPELINEKEYS_HPP

#include "ApiValues.hpp"
#include <array>
#include <cstdint>
#include <list>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace AgcDriver::Metal {

inline constexpr std::size_t MaxColorAttachments = 8;

struct FunctionConstant {
    std::uint32_t id;
    std::uint32_t bits;  // 32-bit value (uint/int/float/bool as 0/1)
    bool operator==(const FunctionConstant&) const = default;
};

// A function-constant value as setConstantValue(_:type:index:) takes it: the MTLDataType the function
// declares and the value's bytes in that type. `reflectionType` is the type string gfx/shaderc writes
// into the reflection JSON (ShaderPipeline.cpp BaseTypeName: "bool", "int32", "uint32", "float32",
// "int16", "uint16", "float16", "int8", "uint8"); `bits` is the 32-bit specialisation word AnyPS5 passes
// (a narrower constant in its low bits, a bool as zero/non-zero, as VkSpecializationInfo would read it).
// 64-bit and unknown types throw: setConstantValue with a type the function does not declare is
// rejected or misread (review G-1).
struct FunctionConstantValue {
    Mtl::DataType type;
    std::array<std::uint8_t, 4> bytes;  // little endian, `size` bytes used
    std::size_t size;
};
FunctionConstantValue EncodeFunctionConstant(std::string_view reflectionType, std::uint32_t bits);

// Vulkan-valued inputs, filled from Graphics::State + the draw's compiled stages by the device layer.
struct BlendInput {
    bool enable = false;
    std::uint32_t srcColor = Vk::BLEND_FACTOR_ONE, dstColor = Vk::BLEND_FACTOR_ZERO, colorOp = Vk::BLEND_OP_ADD;
    std::uint32_t srcAlpha = Vk::BLEND_FACTOR_ONE, dstAlpha = Vk::BLEND_FACTOR_ZERO, alphaOp = Vk::BLEND_OP_ADD;
    std::uint32_t writeMask = 0xf;  // VkColorComponentFlags
};
// MTLVertexDescriptor of a classic render pipeline (GX-DRAW, core/DrawState PlanVertexLayout): attributes
// by shader location (format MTLVertexFormat, offset, buffer slot) and per-slot layouts (stride, MTLVertexStepFunction).
struct VertexDescriptorKey {
    struct Attribute {
        std::uint32_t location, format, offset, slot;
        bool operator==(const Attribute&) const = default;
    };
    struct Layout {
        std::uint32_t slot, stride, step;
        bool operator==(const Layout&) const = default;
    };
    std::vector<Attribute> attributes;
    std::vector<Layout> layouts;
    bool operator==(const VertexDescriptorKey&) const = default;
};
enum class PipelineKind : std::uint8_t { Classic, Mesh, Tessellation };
struct RenderPipelineInput {
    PipelineKind kind = PipelineKind::Classic;
    // Variant keys of the AOT functions (VariantManifest), 0 for an absent stage. For Classic: vertex +
    // fragment; Mesh: object (optional) + mesh + fragment; Tessellation: post-tess vertex + fragment.
    std::uint64_t vertexOrMesh = 0;
    std::uint64_t object = 0;
    std::uint64_t fragment = 0;
    std::array<std::uint32_t, MaxColorAttachments> colorFormats{};   // MTLPixelFormat, 0 = unused slot
    std::array<BlendInput, MaxColorAttachments> blends{};
    std::uint32_t depthFormat = 0;    // MTLPixelFormat
    std::uint32_t stencilFormat = 0;  // MTLPixelFormat (same as depth for packed depth+stencil)
    std::uint32_t sampleCount = 1;
    bool alphaToCoverage = false;
    bool rasterizationEnabled = true;
    std::uint32_t topologyClass = Mtl::PrimitiveTopologyClassUnspecified;
    std::uint32_t tessellationControlPoints = 0;
    std::uint32_t tessellationPartitionMode = 0;
    std::uint32_t tessellationWinding = 0;
    bool negativeOneToOne = false;
    VertexDescriptorKey vertex;  // Classic only (ignored for mesh pipelines)
    std::vector<FunctionConstant> constants;
};

struct BlendKey {
    std::uint8_t enable, srcColor, dstColor, colorOp, srcAlpha, dstAlpha, alphaOp, writeMask;  // Metal values
    bool operator==(const BlendKey&) const = default;
};
struct RenderPipelineKey {
    PipelineKind kind;
    std::uint64_t vertexOrMesh, object, fragment;
    std::array<std::uint32_t, MaxColorAttachments> colorFormats;
    std::array<BlendKey, MaxColorAttachments> blends;
    std::uint32_t depthFormat, stencilFormat, sampleCount;
    bool alphaToCoverage, rasterizationEnabled;
    std::uint32_t topologyClass;
    std::uint32_t tessellationControlPoints, tessellationPartitionMode, tessellationWinding;
    bool negativeOneToOne;
    VertexDescriptorKey vertex;
    std::vector<FunctionConstant> constants;  // sorted by id, unique
    std::uint64_t hash;
    bool operator==(const RenderPipelineKey& o) const;
};
// Maps Vulkan blend values to Metal, canonicalises (disabled blend -> fixed factors, unused slots
// cleared, constants sorted) and hashes. Throws for constants with duplicate ids.
RenderPipelineKey MakeRenderPipelineKey(const RenderPipelineInput& input);

struct ComputePipelineKey {
    std::uint64_t function;  // variant key, or an internal kernel id (InternalKernelKey)
    std::vector<FunctionConstant> constants;
    std::uint64_t hash;
    bool operator==(const ComputePipelineKey& o) const;
};
ComputePipelineKey MakeComputePipelineKey(std::uint64_t function, std::vector<FunctionConstant> constants);
// Internal kernels (kernels/*.metal) are keyed by their name hashed into the top-bit-set range so
// they never collide with variant keys (which the manifest keeps below 2^63).
std::uint64_t InternalKernelKey(const char* functionName);

struct StencilFaceInput {
    std::uint32_t failOp = Vk::STENCIL_OP_KEEP, passOp = Vk::STENCIL_OP_KEEP, depthFailOp = Vk::STENCIL_OP_KEEP;
    std::uint32_t compareOp = Vk::COMPARE_OP_ALWAYS;
    std::uint32_t compareMask = 0xff, writeMask = 0xff;  // reference is encoder state
};
struct DepthStencilInput {
    bool depthTest = false, depthWrite = false;
    std::uint32_t depthCompare = Vk::COMPARE_OP_ALWAYS;
    bool stencilTest = false;
    StencilFaceInput front, back;
};
struct DepthStencilKey {
    std::uint8_t depthCompare;  // Metal; Always when the test is off
    bool depthWrite;
    bool stencilEnabled;
    std::array<std::uint8_t, 4> front, back;  // fail, depthFail, pass, compare (Metal)
    std::array<std::uint8_t, 2> frontMasks, backMasks;  // read, write
    std::uint64_t hash;
    bool operator==(const DepthStencilKey&) const = default;
};
DepthStencilKey MakeDepthStencilKey(const DepthStencilInput& input);

template <typename Key>
struct KeyHash {
    std::size_t operator()(const Key& k) const { return static_cast<std::size_t>(k.hash); }
};

// Bounded LRU map for pipeline objects. `Put` returns the evicted value (the caller releases it after
// the batches using it complete).
template <typename Key, typename Value>
class LruCache {
public:
    explicit LruCache(std::size_t capacity) : capacity(capacity) {}
    Value* Get(const Key& key) {
        const auto found = index.find(key);
        if (found == index.end()) return nullptr;
        order.splice(order.begin(), order, found->second);
        return &found->second->second;
    }
    std::optional<Value> Put(const Key& key, Value value) {
        if (auto* existing = Get(key)) {
            *existing = std::move(value);
            return std::nullopt;
        }
        order.emplace_front(key, std::move(value));
        index.emplace(key, order.begin());
        if (order.size() <= capacity) return std::nullopt;
        auto last = std::prev(order.end());
        std::optional<Value> evicted(std::move(last->second));
        index.erase(last->first);
        order.erase(last);
        return evicted;
    }
    std::size_t Size() const { return order.size(); }
    template <typename F>
    void ForEach(F&& f) {
        for (auto& [k, v] : order) f(k, v);
    }

private:
    std::size_t capacity;
    std::list<std::pair<Key, Value>> order;
    std::unordered_map<Key, typename std::list<std::pair<Key, Value>>::iterator, KeyHash<Key>> index;
};

}

#endif
