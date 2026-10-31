// Fixed-function state mapping, Vulkan values (as AnyPS5's Graphics::State carries them) -> Metal
// (METAL_DESIGN §6.1, §6.2, §6.4).
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_CORE_FIXEDFUNCTION_HPP
#define ANYPS5_GFX_METAL_CORE_FIXEDFUNCTION_HPP

#include "ApiValues.hpp"
#include <cstdint>
#include <optional>
#include <vector>

namespace AgcDriver::Metal {

Mtl::CompareFunction MapCompare(std::uint32_t vkCompareOp);
Mtl::StencilOperation MapStencilOp(std::uint32_t vkStencilOp);
Mtl::BlendFactor MapBlendFactor(std::uint32_t vkBlendFactor);
Mtl::BlendOperation MapBlendOp(std::uint32_t vkBlendOp);
// VkColorComponentFlags -> MTLColorWriteMask (Metal's bit order is A=1, B=2, G=4, R=8).
std::uint32_t MapColorWriteMask(std::uint32_t vkMask);
// Vulkan's CULL_MODE_FRONT_AND_BACK culls every polygon; Metal has no such mode, so the draw's
// triangles produce no fragments: the caller skips rasterising triangles (points/lines still draw).
struct CullMapping {
    Mtl::CullMode mode;
    bool cullsAllTriangles;
};
CullMapping MapCull(std::uint32_t vkCullMode);
Mtl::Winding MapWinding(std::uint32_t vkFrontFace);

// Primitive topology (§6.1). `Native` draws need no rewrite.
enum class TopologyPath : std::uint8_t {
    Native,         // MTLPrimitiveType directly
    FanToList,      // compute kernel rewrites a fan to a list (restart honoured), then indexed draw
    RectList,       // mesh pipeline, one rect per primitive group (AMD rule v3 = v1 + v2 - v0)
    PatchList,      // tessellation pipeline
    Adjacency,      // GS-only topologies: through the mesh-shader GS emulation
};
struct TopologyMapping {
    TopologyPath path;
    Mtl::PrimitiveType primitive;       // the type the final draw uses
    Mtl::PrimitiveTopologyClass topologyClass;  // for the render pipeline descriptor
    bool strip;                         // strip topology: Metal always restarts at all-ones indices
};
TopologyMapping MapTopology(std::uint32_t vkTopology, bool rectList);

// What an indexed draw needs before Metal can execute it with primitive restart semantics.
enum class RestartWork : std::uint8_t {
    None,
    // Strip with restart disabled: Metal restarts strips at 0xFFFF/0xFFFFFFFF unconditionally, so an
    // all-ones index in the range must be found (scan) and the strip split.
    ScanForAllOnes,
    // List with restart enabled: AMD drops the incomplete primitive before a restart index; Metal
    // treats the index as a vertex. Compact the indices (compute) first.
    CompactList,
};
RestartWork RestartFor(const TopologyMapping& topology, bool indexed, bool restartEnabled);

// Index type: Metal has 16- and 32-bit indices only; 8-bit indices are widened by a kernel.
struct IndexMapping {
    Mtl::IndexType type;
    std::uint32_t bytes;
    bool widenFrom8;
};
IndexMapping MapIndexType(std::uint32_t indexBytes);

// Vulkan viewport (x, y, width, height may be negative, minDepth, maxDepth), as AnyPS5 decodes
// PA_CL_VPORT_* into Graphics::State::viewport.
struct VulkanViewport {
    float x, y, width, height, minDepth, maxDepth;
};
// Metal viewport plus the vertex-stage y negation that makes window coordinates identical to Vulkan's.
// Derivation (§6.2): Vulkan y_w = y + h/2 + (h/2)*y_ndc; Metal y_w = oy + H/2 - (H/2)*y_ndc.
// Equal for every y_ndc iff H = -h and oy = y + h. When that H would be negative (Vulkan height > 0)
// the last pre-raster stage negates y_ndc (function constant) and then H = h, oy = y. Window
// coordinates, and therefore facing, are identical to Vulkan's in both cases, so the winding is not
// flipped (METAL_DESIGN §6.2 says "flipped accordingly"; this derivation shows identical window
// coordinates need no flip; verify on the Mac: item GX-VERIFY-YFLIP).
struct MetalViewport {
    double originX, originY, width, height, znear, zfar;
    bool negateY;
};
MetalViewport MapViewport(const VulkanViewport& viewport);

// Metal requires the scissor rectangle to lie inside the render pass attachments.
struct ScissorRect {
    std::uint32_t x, y, width, height;
};
ScissorRect ClampScissor(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height, std::uint32_t targetWidth, std::uint32_t targetHeight);

// Depth bounds test (DB_DEPTH_BOUNDS_*): native on Apple10/M5 (feature table p.6, review G-0) through
// MTLRenderCommandEncoder::setDepthTestBounds. A disabled test is expressed as the full [0, 1] range,
// which passes every stored depth of the clamped depth range (verify on the Mac that this is a no-op
// and that bounds compare the stored attachment value like AMD DB: item GX-VERIFY-DEPTHBOUNDS).
struct DepthBounds {
    float minBound, maxBound;
};
DepthBounds MapDepthBounds(bool enabled, float minBound, float maxBound);

// Samplers (§6.4). Inputs are the VkSamplerCreateInfo-like fields of AnyPS5 GuestSamplerResource.
struct SamplerInput {
    std::uint32_t magFilter = Vk::FILTER_NEAREST;
    std::uint32_t minFilter = Vk::FILTER_NEAREST;
    std::uint32_t mipmapMode = Vk::SAMPLER_MIPMAP_MODE_NEAREST;
    bool mipmapsDisabled = false;
    std::uint32_t addressU = Vk::SAMPLER_ADDRESS_MODE_REPEAT;
    std::uint32_t addressV = Vk::SAMPLER_ADDRESS_MODE_REPEAT;
    std::uint32_t addressW = Vk::SAMPLER_ADDRESS_MODE_REPEAT;
    float maxAnisotropy = 1.0f;
    bool compareEnable = false;
    std::uint32_t compareOp = Vk::COMPARE_OP_NEVER;
    float minLod = 0.0f;
    float maxLod = 1000.0f;
    float mipLodBias = 0.0f;
    std::uint32_t borderColor = Vk::BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    bool unnormalizedCoordinates = false;
    std::uint32_t reductionMode = Vk::SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
};
struct SamplerDescription {
    Mtl::SamplerMinMagFilter minFilter, magFilter;
    Mtl::SamplerMipFilter mipFilter;
    Mtl::SamplerAddressMode s, t, r;
    std::uint32_t maxAnisotropy;
    bool compare;
    Mtl::CompareFunction compareFunction;
    float lodMinClamp, lodMaxClamp;
    Mtl::SamplerBorderColor borderColor;
    bool normalizedCoordinates;
    // Native on Apple10/M5 (MTLSamplerDescriptor lodBias / reductionMode; review G-0 corrected the
    // earlier "not available" plan that applied both in the shader).
    float lodBias;
    Mtl::SamplerReductionMode reductionMode;
    bool operator==(const SamplerDescription&) const = default;
};
SamplerDescription DescribeSampler(const SamplerInput& input);

// GX-TEX-MINLOD: a T# minimum-LOD clamp (AnyPS5 EffectiveMinLod -> VK_EXT_image_view_min_lod) folded into the
// sampler, since Metal views have no min LOD. Vulkan selects d' = max(level_base + clamp(lambda, 0, q), minLod_view)
// with lambda already clamped to the sampler's [minLod, maxLod]; Metal selects base + clamp(lambda, lodMinClamp,
// lodMaxClamp) relative to the view's base level. With `viewMinLod` = minLod_view - level_base (> 0) the two agree
// for every lambda: lodMinClamp' = max(lodMinClamp, viewMinLod) and lodMaxClamp' = max(lodMaxClamp, lodMinClamp')
// (a sampler maxLod below the clamp still lands on the clamp level, as Vulkan's outer max does). 0 = no clamp.
SamplerDescription ClampToViewMinLod(SamplerDescription sampler, float viewMinLod);

// The clamp each sampler element of one shader needs, from the sampled images it is paired with. A sampler
// shared by images that need different clamps (one of them none) cannot carry both: NotImplemented
// GX-TEX-MINLOD-SHARED.
class SamplerViewMinLods {
public:
    void Note(std::uint32_t sampler, float viewMinLod);
    float For(std::uint32_t sampler) const;

private:
    std::vector<std::optional<float>> lods;
};

}

#endif
