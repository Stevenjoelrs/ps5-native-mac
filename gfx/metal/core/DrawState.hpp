// Graphics draw state -> Metal (GX-DRAW): the API-neutral half of AnyPS5's graphics pipeline and draw
// recording (Graphics/src/Pipeline.cpp Pipeline::Pipeline / Begin / Continue / ContinueSecondChannel /
// ContinueBackFaces, Draw.cpp maskedState / prepareDrawInputs / recordDrawCommands, rev 7181fe9), as data
// the Metal layer executes.
// SPDX-License-Identifier: GPL-2.0-only
//
// Inputs are Vulkan-valued, exactly as AnyPS5's Graphics::State carries them (the device layer copies the
// fields; this core never sees Vulkan headers). Outputs:
//  - one or more DrawPassState records: AnyPS5 builds up to three Vulkan pipelines per draw and records the
//    draw once per pipeline (main; `secondChannel` for the 8_8 alternate-order separate-alpha blend;
//    `backFaces` for per-face depth bias). The same records here, each with its own blend/cull/bias;
//  - everything that is encoder state on Metal (viewport, scissor, cull, winding, depth clip, depth bias,
//    depth bounds, stencil references, blend colour) and the depth/stencil state object input;
//  - the vertex descriptor of the render pipeline (one buffer slot per fetch range, zero copy over the
//    guest windows) and the index rewrites Metal needs (fans, strips without restart, lists with restart).
// State Metal cannot express aborts loudly (NotImplemented naming its tracker item), never silently.
#ifndef ANYPS5_GFX_METAL_CORE_DRAWSTATE_HPP
#define ANYPS5_GFX_METAL_CORE_DRAWSTATE_HPP

#include "ApiValues.hpp"
#include "FixedFunction.hpp"
#include "Formats.hpp"
#include "PipelineKeys.hpp"
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace AgcDriver::Metal {

// VkStencilOpState (reference included: it is encoder state on Metal).
struct StencilFaceState {
    std::uint32_t failOp = Vk::STENCIL_OP_KEEP, passOp = Vk::STENCIL_OP_KEEP, depthFailOp = Vk::STENCIL_OP_KEEP;
    std::uint32_t compareOp = Vk::COMPARE_OP_ALWAYS;
    std::uint32_t compareMask = 0xff, writeMask = 0xff, reference = 0;
};
// VkPipelineColorBlendAttachmentState.
struct VkBlendState {
    bool enable = false;
    std::uint32_t srcColor = Vk::BLEND_FACTOR_ONE, dstColor = Vk::BLEND_FACTOR_ZERO, colorOp = Vk::BLEND_OP_ADD;
    std::uint32_t srcAlpha = Vk::BLEND_FACTOR_ONE, dstAlpha = Vk::BLEND_FACTOR_ZERO, alphaOp = Vk::BLEND_OP_ADD;
    std::uint32_t writeMask = 0xf;
};
// One Graphics::ColorTarget as the pipeline sees it.
struct ColorAttachmentState {
    std::uint32_t exportIndex = 0;       // the attachment slot (MRT index) of the fragment output
    std::uint32_t pixelFormat = 0;       // MTLPixelFormat of the host attachment (after any proxy format)
    std::uint8_t componentMapping = 0;   // ColorTarget::componentMapping (0xec = 8_8 alternate order)
    bool proxied = false;                // AnyPS5 attachment proxy: only the red channel is written
};

enum class DrawPath : std::uint8_t { Vertex, Mesh, Tessellation, Geometry };

struct DrawStateInput {
    DrawPath path = DrawPath::Vertex;
    std::uint32_t topology = Vk::PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool rectList = false;
    bool primitiveRestart = false;
    bool indexed = false;
    // Depth target (Graphics::DepthTarget): format and whether it has a stencil plane (stencilAddress != 0).
    bool hasDepth = false;
    std::uint32_t depthVkFormat = 0;
    bool stencilPlane = false;
    bool depthTest = false, depthWrite = false;
    std::uint32_t depthCompare = Vk::COMPARE_OP_ALWAYS;
    bool depthBoundsTest = false;
    float minDepthBounds = 0.0f, maxDepthBounds = 1.0f;
    bool depthBias = false;
    float depthBiasConstant = 0.0f, depthBiasSlope = 0.0f, depthBiasClamp = 0.0f;
    bool depthBiasPerFace = false;
    float backDepthBiasConstant = 0.0f, backDepthBiasSlope = 0.0f;
    bool stencilTest = false;
    StencilFaceState stencilFront, stencilBack;
    std::vector<ColorAttachmentState> colors;  // Graphics::State::colors, in order
    std::vector<VkBlendState> blends;          // Graphics::State::blends, indexed by export slot
    bool dualSourceBlend = false;
    // The fragment stage's colour outputs (Draw.cpp CachedFragmentOutputs): bit i = export slot i written.
    // A slot the shader never writes gets write mask 0 (maskedState).
    std::uint32_t fragmentOutputs = 0xffu;
    bool fragmentStage = true;  // a pixel program is bound (rasterisation produces fragments)
    VulkanViewport viewport{};
    bool negativeOneToOne = false;
    bool depthClamp = false;
    bool alphaToCoverage = false;
    bool ditheredAlphaToCoverage = false;
    bool conservativeRasterization = false;
    bool provokingVertexLast = false;
    bool customSampleLocations = false;
    std::int32_t scissorX = 0, scissorY = 0;
    std::uint32_t scissorWidth = 0, scissorHeight = 0;
    std::uint32_t cullMode = Vk::CULL_MODE_NONE;
    std::uint32_t frontFace = Vk::FRONT_FACE_COUNTER_CLOCKWISE;
    std::array<float, 4> blendConstants{};
    std::uint32_t samples = 1;
    std::uint32_t renderWidth = 0, renderHeight = 0, renderLayers = 1;
    std::uint32_t patchInputControlPoints = 0;
    std::uint32_t patchOutputControlPoints = 0;
};

// One recording of the draw (AnyPS5: main pipeline, then second channel / back faces).
struct DrawPassState {
    std::array<BlendInput, MaxColorAttachments> blends{};  // by attachment slot
    Mtl::CullMode cull = Mtl::CullModeNone;
    DepthBiasPlan bias{};
};

struct DrawPlan {
    std::vector<DrawPassState> passes;  // 1..2 recordings
    // Fixed per draw.
    std::array<std::uint32_t, MaxColorAttachments> colorFormats{};  // MTLPixelFormat by slot, 0 = none
    HostDepthFormat depthFormat{};       // depthFormat.depthFormat == Invalid: no depth target
    DepthStencilInput depthStencil{};
    std::uint32_t stencilFrontReference = 0, stencilBackReference = 0;
    MetalViewport viewport{};
    ScissorRect scissor{};
    Mtl::DepthClipMode depthClip = Mtl::DepthClipModeClip;
    DepthBounds depthBounds{0.0f, 1.0f};
    bool depthBoundsTest = false;
    Mtl::Winding winding = Mtl::WindingCounterClockwise;
    std::array<float, 4> blendColor{};
    TopologyMapping topology{};
    RestartWork restart = RestartWork::None;
    bool skipTriangles = false;          // CULL_MODE_FRONT_AND_BACK on a triangle topology: nothing rasterised
    bool rasterizationEnabled = true;
    bool alphaToCoverage = false;
    std::uint32_t sampleCount = 1;
    std::uint32_t renderWidth = 0, renderHeight = 0, renderLayers = 1;
    std::uint32_t patchInputControlPoints = 0;
    std::uint32_t patchOutputControlPoints = 0;
};

// Throws NotImplemented (tracker item named) for state the Metal path does not express yet, MetalBackendError
// for state AnyPS5 also refuses.
DrawPlan PlanDraw(const DrawStateInput& input);

// ---- Vertex input (AnyPS5 BuildVertexInputLayout / prepareDrawInputs, zero copy) ----

// AnyPS5 DecodeVertexFormat's VkFormat -> MTLVertexFormat; nullopt when Metal has no vertex format with
// the same conversion (USCALED/SSCALED: integer -> float without normalisation; A2B10G10R10 UINT/SINT).
std::optional<Mtl::VertexFormat> MapVertexFormat(std::uint32_t vkFormat);

// One vertex attribute as AnyPS5 decodes its V# (VertexAttribute + DecodeVertexFormat).
struct VertexAttributeInput {
    std::uint32_t location = 0;
    std::uint32_t vkFormat = 0;
    std::uint32_t formatBytes = 0;     // VertexFormat::bytes
    std::uint64_t address = 0;         // V# base (0 with null = true)
    std::uint32_t stride = 0;          // V# stride
    std::uint32_t records = 0;         // V# num_records
    bool perInstance = false;          // fetchIndex == 1
    bool null = false;                 // NullVertexDescriptor or VertexFetchOutOfRange: reads zero
};
// Byte range the draw fetches from one attribute (computed by the device with AnyPS5's
// VertexBufferReadSize/Extent and VertexBufferReadOffset rules): [begin, end) in guest addresses, and the
// valid bytes before zero padding (AnyPS5 fetchValid; less than end - begin when the fetch reaches past
// the V# records and must read zeros there).
struct VertexFetchRange {
    std::uint64_t begin = 0, end = 0;
    std::uint64_t valid = 0;
};

struct VertexBinding {
    std::uint32_t slot = 0;              // MTL buffer index (FirstVertexBufferIndex + n)
    std::uint32_t stride = 0;            // layout stride (0 with Constant step)
    Mtl::VertexStepFunction step = Mtl::VertexStepFunctionPerVertex;
    // Source: zero copy over the guest (address = guest address the buffer offset points at, which is
    // the V# base: Metal adds stride * index itself), or a host copy (padded/repacked/zero) the device
    // stages: `copy` describes it.
    std::uint64_t guestAddress = 0;      // zero copy
    std::uint64_t guestEnd = 0;          // end of the fetched range (resource use)
    bool copy = false;
    // Copy: bytes [copyBegin, copyBegin + copyValid) of the guest followed by zeros up to copyBytes, laid
    // out with `stride` (repacked from `sourceStride` when the guest stride is not 4-byte aligned).
    std::uint64_t copyBegin = 0, copyValid = 0, copyBytes = 0;
    std::uint32_t sourceStride = 0, elementBytes = 0;
    std::uint64_t copyRecords = 0;
    bool zero = false;                   // a null attribute: one zero element, Constant step
};
struct VertexAttributeBinding {
    std::uint32_t location = 0;
    Mtl::VertexFormat format = Mtl::VertexFormatInvalid;
    std::uint32_t offset = 0;
    std::uint32_t binding = 0;           // index into VertexLayoutPlan::bindings
};
struct VertexLayoutPlan {
    std::vector<VertexBinding> bindings;
    std::vector<VertexAttributeBinding> attributes;
};
// `ranges[i]` belongs to `attributes[i]` (ignored for null attributes). Attributes sharing one buffer with
// the same stride and step whose begins lie within one stride share a binding (AnyPS5 PlanVertexCopies
// joins them the same way); a binding is zero copy when its base and stride meet Metal's 4-byte rules and
// no zero padding is needed, else a host copy. Throws for formats Metal cannot fetch (GX-VERTEX-SCALED)
// and for more bindings than buffer slots (GX-VERTEX-SLOTS).
VertexLayoutPlan PlanVertexLayout(std::span<const VertexAttributeInput> attributes, std::span<const VertexFetchRange> ranges, std::uint32_t firstSlot, std::uint32_t lastSlot);

// Vertex descriptor of the render pipeline key (PipelineKeys.hpp VertexDescriptorKey).
VertexDescriptorKey DescribeVertexLayout(const VertexLayoutPlan& plan);

// ---- Index rewrites Metal needs (CPU, over the guest index bytes the device read after their writers) ----

// Triangle fan -> list (Vulkan fan semantics: triangle i = (v0, v[i+1], v[i+2]); a restart index begins a
// new fan when `restart`). `indices` null: a non-indexed fan of `count` vertices (indices 0..count-1, the
// draw's first vertex becomes the base vertex). Output 32-bit indices.
std::vector<std::uint32_t> FanToList(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count, bool restart);
// A strip drawn with restart DISABLED whose indices contain the all-ones value (Metal restarts strips there
// unconditionally): rewrite to the equivalent list, the all-ones index kept as a vertex (32-bit output,
// 0xffff widened, so Metal never sees a restart value). `triangles` false: line strip.
std::vector<std::uint32_t> StripToList(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count, bool triangles);
// A list drawn with restart ENABLED (AMD: the incomplete primitive before a restart index is dropped and
// assembly restarts after it): compact to a plain list. `vertices` = 1, 2 or 3 per primitive.
std::vector<std::uint32_t> CompactRestartList(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count, std::uint32_t vertices);
// Whether a range of indices holds the all-ones value of its index size.
bool ContainsAllOnes(const std::byte* indices, std::uint32_t indexBytes, std::uint32_t count);

}

#endif
