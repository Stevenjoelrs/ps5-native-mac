// Numeric values of the Vulkan enums AnyPS5's API-neutral state uses as data (Graphics::State,
// GuestSamplerResource, TextureFormat) and of the Metal enums the backend produces.
// SPDX-License-Identifier: GPL-2.0-only
//
// Why numbers instead of headers: the platform-independent core must build and be unit-tested in the
// Linux sandbox without the macOS SDK, and must not link or load Vulkan (the no-run-time-translation rule; the Vulkan
// values are plain data, METAL_DESIGN §1.2). Both sides are checked:
//  - Vk*: tests/check_vk_values.py compares every constant with Khronos vulkan_core.h
//    (tests/data/vulkan_core.h, Apache-2.0/MIT, used only by that check).
//  - Mtl*: device/MetalEnumChecks.cpp static_asserts every constant against metal-cpp's MTL:: enums
//    and is part of the macOS syntax check.
#ifndef ANYPS5_GFX_METAL_CORE_APIVALUES_HPP
#define ANYPS5_GFX_METAL_CORE_APIVALUES_HPP

#include <cstdint>

namespace AgcDriver::Metal {

namespace Vk {
// VkFormat
enum Format : std::uint32_t {
    FORMAT_UNDEFINED = 0,
    FORMAT_R4G4B4A4_UNORM_PACK16 = 2,
    FORMAT_B4G4R4A4_UNORM_PACK16 = 3,
    FORMAT_R5G6B5_UNORM_PACK16 = 4,
    FORMAT_B5G6R5_UNORM_PACK16 = 5,
    FORMAT_R5G5B5A1_UNORM_PACK16 = 6,
    FORMAT_B5G5R5A1_UNORM_PACK16 = 7,
    FORMAT_A1R5G5B5_UNORM_PACK16 = 8,
    FORMAT_R8_UNORM = 9,
    FORMAT_R8_SNORM = 10,
    FORMAT_R8_UINT = 13,
    FORMAT_R8_SINT = 14,
    FORMAT_R8_SRGB = 15,
    FORMAT_R8G8_UNORM = 16,
    FORMAT_R8G8_SNORM = 17,
    FORMAT_R8G8_UINT = 20,
    FORMAT_R8G8_SINT = 21,
    FORMAT_R8G8_SRGB = 22,
    FORMAT_R8G8B8A8_UNORM = 37,
    FORMAT_R8G8B8A8_SNORM = 38,
    FORMAT_R8G8B8A8_UINT = 41,
    FORMAT_R8G8B8A8_SINT = 42,
    FORMAT_R8G8B8A8_SRGB = 43,
    FORMAT_B8G8R8A8_UNORM = 44,
    FORMAT_B8G8R8A8_SRGB = 50,
    FORMAT_A2R10G10B10_UNORM_PACK32 = 58,
    FORMAT_A2B10G10R10_UNORM_PACK32 = 64,
    FORMAT_A2B10G10R10_SNORM_PACK32 = 65,
    FORMAT_A2B10G10R10_UINT_PACK32 = 68,
    FORMAT_A2B10G10R10_SINT_PACK32 = 69,
    FORMAT_R16_UNORM = 70,
    FORMAT_R16_SNORM = 71,
    FORMAT_R16_UINT = 74,
    FORMAT_R16_SINT = 75,
    FORMAT_R16_SFLOAT = 76,
    FORMAT_R16G16_UNORM = 77,
    FORMAT_R16G16_SNORM = 78,
    FORMAT_R16G16_UINT = 81,
    FORMAT_R16G16_SINT = 82,
    FORMAT_R16G16_SFLOAT = 83,
    FORMAT_R16G16B16A16_UNORM = 91,
    FORMAT_R16G16B16A16_SNORM = 92,
    FORMAT_R16G16B16A16_UINT = 95,
    FORMAT_R16G16B16A16_SINT = 96,
    FORMAT_R16G16B16A16_SFLOAT = 97,
    FORMAT_R32_UINT = 98,
    FORMAT_R32_SINT = 99,
    FORMAT_R32_SFLOAT = 100,
    FORMAT_R32G32_UINT = 101,
    FORMAT_R32G32_SINT = 102,
    FORMAT_R32G32_SFLOAT = 103,
    FORMAT_R32G32B32_UINT = 104,
    FORMAT_R32G32B32_SINT = 105,
    FORMAT_R32G32B32_SFLOAT = 106,
    FORMAT_R32G32B32A32_UINT = 107,
    FORMAT_R32G32B32A32_SINT = 108,
    FORMAT_R32G32B32A32_SFLOAT = 109,
    FORMAT_B10G11R11_UFLOAT_PACK32 = 122,
    FORMAT_E5B9G9R9_UFLOAT_PACK32 = 123,
    FORMAT_D16_UNORM = 124,
    FORMAT_X8_D24_UNORM_PACK32 = 125,
    FORMAT_D32_SFLOAT = 126,
    FORMAT_S8_UINT = 127,
    FORMAT_D16_UNORM_S8_UINT = 128,
    FORMAT_D24_UNORM_S8_UINT = 129,
    FORMAT_D32_SFLOAT_S8_UINT = 130,
    FORMAT_BC1_RGB_UNORM_BLOCK = 131,
    FORMAT_BC1_RGB_SRGB_BLOCK = 132,
    FORMAT_BC1_RGBA_UNORM_BLOCK = 133,
    FORMAT_BC1_RGBA_SRGB_BLOCK = 134,
    FORMAT_BC2_UNORM_BLOCK = 135,
    FORMAT_BC2_SRGB_BLOCK = 136,
    FORMAT_BC3_UNORM_BLOCK = 137,
    FORMAT_BC3_SRGB_BLOCK = 138,
    FORMAT_BC4_UNORM_BLOCK = 139,
    FORMAT_BC4_SNORM_BLOCK = 140,
    FORMAT_BC5_UNORM_BLOCK = 141,
    FORMAT_BC5_SNORM_BLOCK = 142,
    FORMAT_BC6H_UFLOAT_BLOCK = 143,
    FORMAT_BC6H_SFLOAT_BLOCK = 144,
    FORMAT_BC7_UNORM_BLOCK = 145,
    FORMAT_BC7_SRGB_BLOCK = 146,
};
// VkFormat values only vertex fetch uses (AnyPS5 DecodeVertexFormat, Graphics/include/VertexInput.hpp)
enum VertexOnlyFormat : std::uint32_t {
    FORMAT_R8_USCALED = 11, FORMAT_R8_SSCALED = 12, FORMAT_R8G8_USCALED = 18, FORMAT_R8G8_SSCALED = 19,
    FORMAT_R8G8B8_UNORM = 23, FORMAT_R8G8B8_SNORM = 24, FORMAT_R8G8B8_USCALED = 25, FORMAT_R8G8B8_SSCALED = 26, FORMAT_R8G8B8_UINT = 27, FORMAT_R8G8B8_SINT = 28,
    FORMAT_R8G8B8A8_USCALED = 39, FORMAT_R8G8B8A8_SSCALED = 40,
    FORMAT_A2B10G10R10_USCALED_PACK32 = 66, FORMAT_A2B10G10R10_SSCALED_PACK32 = 67,
    FORMAT_R16_USCALED = 72, FORMAT_R16_SSCALED = 73, FORMAT_R16G16_USCALED = 79, FORMAT_R16G16_SSCALED = 80,
    FORMAT_R16G16B16_UNORM = 84, FORMAT_R16G16B16_SNORM = 85, FORMAT_R16G16B16_USCALED = 86, FORMAT_R16G16B16_SSCALED = 87, FORMAT_R16G16B16_UINT = 88, FORMAT_R16G16B16_SINT = 89, FORMAT_R16G16B16_SFLOAT = 90,
    FORMAT_R16G16B16A16_USCALED = 93, FORMAT_R16G16B16A16_SSCALED = 94,
};
// VkCompareOp
enum CompareOp : std::uint32_t { COMPARE_OP_NEVER = 0, COMPARE_OP_LESS = 1, COMPARE_OP_EQUAL = 2, COMPARE_OP_LESS_OR_EQUAL = 3, COMPARE_OP_GREATER = 4, COMPARE_OP_NOT_EQUAL = 5, COMPARE_OP_GREATER_OR_EQUAL = 6, COMPARE_OP_ALWAYS = 7 };
// VkStencilOp
enum StencilOp : std::uint32_t { STENCIL_OP_KEEP = 0, STENCIL_OP_ZERO = 1, STENCIL_OP_REPLACE = 2, STENCIL_OP_INCREMENT_AND_CLAMP = 3, STENCIL_OP_DECREMENT_AND_CLAMP = 4, STENCIL_OP_INVERT = 5, STENCIL_OP_INCREMENT_AND_WRAP = 6, STENCIL_OP_DECREMENT_AND_WRAP = 7 };
// VkBlendFactor
enum BlendFactor : std::uint32_t {
    BLEND_FACTOR_ZERO = 0, BLEND_FACTOR_ONE = 1, BLEND_FACTOR_SRC_COLOR = 2, BLEND_FACTOR_ONE_MINUS_SRC_COLOR = 3, BLEND_FACTOR_DST_COLOR = 4,
    BLEND_FACTOR_ONE_MINUS_DST_COLOR = 5, BLEND_FACTOR_SRC_ALPHA = 6, BLEND_FACTOR_ONE_MINUS_SRC_ALPHA = 7, BLEND_FACTOR_DST_ALPHA = 8,
    BLEND_FACTOR_ONE_MINUS_DST_ALPHA = 9, BLEND_FACTOR_CONSTANT_COLOR = 10, BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR = 11, BLEND_FACTOR_CONSTANT_ALPHA = 12,
    BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA = 13, BLEND_FACTOR_SRC_ALPHA_SATURATE = 14, BLEND_FACTOR_SRC1_COLOR = 15, BLEND_FACTOR_ONE_MINUS_SRC1_COLOR = 16,
    BLEND_FACTOR_SRC1_ALPHA = 17, BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA = 18
};
// VkBlendOp (core values only; AnyPS5 decodes CB_BLEND COMB_FCN to these five)
enum BlendOp : std::uint32_t { BLEND_OP_ADD = 0, BLEND_OP_SUBTRACT = 1, BLEND_OP_REVERSE_SUBTRACT = 2, BLEND_OP_MIN = 3, BLEND_OP_MAX = 4 };
// VkPrimitiveTopology
enum PrimitiveTopology : std::uint32_t {
    PRIMITIVE_TOPOLOGY_POINT_LIST = 0, PRIMITIVE_TOPOLOGY_LINE_LIST = 1, PRIMITIVE_TOPOLOGY_LINE_STRIP = 2, PRIMITIVE_TOPOLOGY_TRIANGLE_LIST = 3,
    PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP = 4, PRIMITIVE_TOPOLOGY_TRIANGLE_FAN = 5, PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY = 6,
    PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY = 7, PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY = 8,
    PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY = 9, PRIMITIVE_TOPOLOGY_PATCH_LIST = 10
};
// VkCullModeFlagBits / VkFrontFace
enum CullMode : std::uint32_t { CULL_MODE_NONE = 0, CULL_MODE_FRONT_BIT = 1, CULL_MODE_BACK_BIT = 2, CULL_MODE_FRONT_AND_BACK = 3 };
enum FrontFace : std::uint32_t { FRONT_FACE_COUNTER_CLOCKWISE = 0, FRONT_FACE_CLOCKWISE = 1 };
// VkFilter / VkSamplerMipmapMode / VkSamplerAddressMode / VkBorderColor / VkSamplerReductionMode
enum Filter : std::uint32_t { FILTER_NEAREST = 0, FILTER_LINEAR = 1 };
enum SamplerMipmapMode : std::uint32_t { SAMPLER_MIPMAP_MODE_NEAREST = 0, SAMPLER_MIPMAP_MODE_LINEAR = 1 };
enum SamplerAddressMode : std::uint32_t { SAMPLER_ADDRESS_MODE_REPEAT = 0, SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT = 1, SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE = 2, SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER = 3, SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE = 4 };
enum BorderColor : std::uint32_t { BORDER_COLOR_FLOAT_TRANSPARENT_BLACK = 0, BORDER_COLOR_INT_TRANSPARENT_BLACK = 1, BORDER_COLOR_FLOAT_OPAQUE_BLACK = 2, BORDER_COLOR_INT_OPAQUE_BLACK = 3, BORDER_COLOR_FLOAT_OPAQUE_WHITE = 4, BORDER_COLOR_INT_OPAQUE_WHITE = 5 };
enum SamplerReductionMode : std::uint32_t { SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE = 0, SAMPLER_REDUCTION_MODE_MIN = 1, SAMPLER_REDUCTION_MODE_MAX = 2 };
// VkComponentSwizzle
enum ComponentSwizzle : std::uint32_t { COMPONENT_SWIZZLE_IDENTITY = 0, COMPONENT_SWIZZLE_ZERO = 1, COMPONENT_SWIZZLE_ONE = 2, COMPONENT_SWIZZLE_R = 3, COMPONENT_SWIZZLE_G = 4, COMPONENT_SWIZZLE_B = 5, COMPONENT_SWIZZLE_A = 6 };
// VkColorComponentFlagBits
enum ColorComponent : std::uint32_t { COLOR_COMPONENT_R_BIT = 1, COLOR_COMPONENT_G_BIT = 2, COLOR_COMPONENT_B_BIT = 4, COLOR_COMPONENT_A_BIT = 8 };
// VkIndexType
enum IndexType : std::uint32_t { INDEX_TYPE_UINT16 = 0, INDEX_TYPE_UINT32 = 1, INDEX_TYPE_UINT8_EXT = 1000265000 };
}

namespace Mtl {
// MTLPixelFormat (subset used)
enum PixelFormat : std::uint32_t {
    PixelFormatInvalid = 0,
    PixelFormatA8Unorm = 1,
    PixelFormatR8Unorm = 10, PixelFormatR8Unorm_sRGB = 11, PixelFormatR8Snorm = 12, PixelFormatR8Uint = 13, PixelFormatR8Sint = 14,
    PixelFormatR16Unorm = 20, PixelFormatR16Snorm = 22, PixelFormatR16Uint = 23, PixelFormatR16Sint = 24, PixelFormatR16Float = 25,
    PixelFormatRG8Unorm = 30, PixelFormatRG8Unorm_sRGB = 31, PixelFormatRG8Snorm = 32, PixelFormatRG8Uint = 33, PixelFormatRG8Sint = 34,
    PixelFormatB5G6R5Unorm = 40, PixelFormatA1BGR5Unorm = 41, PixelFormatABGR4Unorm = 42, PixelFormatBGR5A1Unorm = 43,
    PixelFormatR32Uint = 53, PixelFormatR32Sint = 54, PixelFormatR32Float = 55,
    PixelFormatRG16Unorm = 60, PixelFormatRG16Snorm = 62, PixelFormatRG16Uint = 63, PixelFormatRG16Sint = 64, PixelFormatRG16Float = 65,
    PixelFormatRGBA8Unorm = 70, PixelFormatRGBA8Unorm_sRGB = 71, PixelFormatRGBA8Snorm = 72, PixelFormatRGBA8Uint = 73, PixelFormatRGBA8Sint = 74,
    PixelFormatBGRA8Unorm = 80, PixelFormatBGRA8Unorm_sRGB = 81,
    PixelFormatRGB10A2Unorm = 90, PixelFormatRGB10A2Uint = 91, PixelFormatRG11B10Float = 92, PixelFormatRGB9E5Float = 93, PixelFormatBGR10A2Unorm = 94,
    PixelFormatRG32Uint = 103, PixelFormatRG32Sint = 104, PixelFormatRG32Float = 105,
    PixelFormatRGBA16Unorm = 110, PixelFormatRGBA16Snorm = 112, PixelFormatRGBA16Uint = 113, PixelFormatRGBA16Sint = 114, PixelFormatRGBA16Float = 115,
    PixelFormatRGBA32Uint = 123, PixelFormatRGBA32Sint = 124, PixelFormatRGBA32Float = 125,
    PixelFormatBC1_RGBA = 130, PixelFormatBC1_RGBA_sRGB = 131, PixelFormatBC2_RGBA = 132, PixelFormatBC2_RGBA_sRGB = 133, PixelFormatBC3_RGBA = 134, PixelFormatBC3_RGBA_sRGB = 135,
    PixelFormatBC4_RUnorm = 140, PixelFormatBC4_RSnorm = 141, PixelFormatBC5_RGUnorm = 142, PixelFormatBC5_RGSnorm = 143,
    PixelFormatBC6H_RGBFloat = 150, PixelFormatBC6H_RGBUfloat = 151, PixelFormatBC7_RGBAUnorm = 152, PixelFormatBC7_RGBAUnorm_sRGB = 153,
    PixelFormatDepth16Unorm = 250, PixelFormatDepth32Float = 252, PixelFormatStencil8 = 253, PixelFormatDepth24Unorm_Stencil8 = 255,
    PixelFormatDepth32Float_Stencil8 = 260, PixelFormatX32_Stencil8 = 261,
};
enum CompareFunction : std::uint32_t { CompareFunctionNever = 0, CompareFunctionLess = 1, CompareFunctionEqual = 2, CompareFunctionLessEqual = 3, CompareFunctionGreater = 4, CompareFunctionNotEqual = 5, CompareFunctionGreaterEqual = 6, CompareFunctionAlways = 7 };
enum StencilOperation : std::uint32_t { StencilOperationKeep = 0, StencilOperationZero = 1, StencilOperationReplace = 2, StencilOperationIncrementClamp = 3, StencilOperationDecrementClamp = 4, StencilOperationInvert = 5, StencilOperationIncrementWrap = 6, StencilOperationDecrementWrap = 7 };
enum BlendFactor : std::uint32_t {
    BlendFactorZero = 0, BlendFactorOne = 1, BlendFactorSourceColor = 2, BlendFactorOneMinusSourceColor = 3, BlendFactorSourceAlpha = 4, BlendFactorOneMinusSourceAlpha = 5,
    BlendFactorDestinationColor = 6, BlendFactorOneMinusDestinationColor = 7, BlendFactorDestinationAlpha = 8, BlendFactorOneMinusDestinationAlpha = 9,
    BlendFactorSourceAlphaSaturated = 10, BlendFactorBlendColor = 11, BlendFactorOneMinusBlendColor = 12, BlendFactorBlendAlpha = 13, BlendFactorOneMinusBlendAlpha = 14,
    BlendFactorSource1Color = 15, BlendFactorOneMinusSource1Color = 16, BlendFactorSource1Alpha = 17, BlendFactorOneMinusSource1Alpha = 18
};
enum BlendOperation : std::uint32_t { BlendOperationAdd = 0, BlendOperationSubtract = 1, BlendOperationReverseSubtract = 2, BlendOperationMin = 3, BlendOperationMax = 4 };
enum PrimitiveType : std::uint32_t { PrimitiveTypePoint = 0, PrimitiveTypeLine = 1, PrimitiveTypeLineStrip = 2, PrimitiveTypeTriangle = 3, PrimitiveTypeTriangleStrip = 4 };
enum PrimitiveTopologyClass : std::uint32_t { PrimitiveTopologyClassUnspecified = 0, PrimitiveTopologyClassPoint = 1, PrimitiveTopologyClassLine = 2, PrimitiveTopologyClassTriangle = 3 };
enum CullMode : std::uint32_t { CullModeNone = 0, CullModeFront = 1, CullModeBack = 2 };
enum Winding : std::uint32_t { WindingClockwise = 0, WindingCounterClockwise = 1 };
enum DepthClipMode : std::uint32_t { DepthClipModeClip = 0, DepthClipModeClamp = 1 };
enum SamplerMinMagFilter : std::uint32_t { SamplerMinMagFilterNearest = 0, SamplerMinMagFilterLinear = 1 };
enum SamplerMipFilter : std::uint32_t { SamplerMipFilterNotMipmapped = 0, SamplerMipFilterNearest = 1, SamplerMipFilterLinear = 2 };
enum SamplerAddressMode : std::uint32_t { SamplerAddressModeClampToEdge = 0, SamplerAddressModeMirrorClampToEdge = 1, SamplerAddressModeRepeat = 2, SamplerAddressModeMirrorRepeat = 3, SamplerAddressModeClampToZero = 4, SamplerAddressModeClampToBorderColor = 5 };
enum SamplerBorderColor : std::uint32_t { SamplerBorderColorTransparentBlack = 0, SamplerBorderColorOpaqueBlack = 1, SamplerBorderColorOpaqueWhite = 2 };
enum SamplerReductionMode : std::uint32_t { SamplerReductionModeWeightedAverage = 0, SamplerReductionModeMinimum = 1, SamplerReductionModeMaximum = 2 };
enum TextureSwizzle : std::uint8_t { TextureSwizzleZero = 0, TextureSwizzleOne = 1, TextureSwizzleRed = 2, TextureSwizzleGreen = 3, TextureSwizzleBlue = 4, TextureSwizzleAlpha = 5 };
enum LoadAction : std::uint32_t { LoadActionDontCare = 0, LoadActionLoad = 1, LoadActionClear = 2 };
enum StoreAction : std::uint32_t { StoreActionDontCare = 0, StoreActionStore = 1, StoreActionMultisampleResolve = 2, StoreActionStoreAndMultisampleResolve = 3 };
enum IndexType : std::uint32_t { IndexTypeUInt16 = 0, IndexTypeUInt32 = 1 };
enum TextureType : std::uint32_t { TextureType1D = 0, TextureType1DArray = 1, TextureType2D = 2, TextureType2DArray = 3, TextureType2DMultisample = 4, TextureTypeCube = 5, TextureTypeCubeArray = 6, TextureType3D = 7, TextureType2DMultisampleArray = 8, TextureTypeTextureBuffer = 9 };
// MTLRenderStages (fence/barrier stage masks; review G-1)
enum RenderStages : std::uint32_t { RenderStageVertex = 1, RenderStageFragment = 1u << 1, RenderStageTile = 1u << 2, RenderStageObject = 1u << 3, RenderStageMesh = 1u << 4 };
// MTLDataType (function-constant scalar types; review G-1)
enum DataType : std::uint32_t { DataTypeFloat = 3, DataTypeHalf = 16, DataTypeInt = 29, DataTypeUInt = 33, DataTypeShort = 37, DataTypeUShort = 41, DataTypeChar = 45, DataTypeUChar = 49, DataTypeBool = 53 };
// MTLVertexFormat / MTLVertexStepFunction (vertex descriptors, GX-DRAW)
enum VertexFormat : std::uint32_t {
    VertexFormatInvalid = 0, VertexFormatUChar2 = 1, VertexFormatUChar3 = 2, VertexFormatUChar4 = 3, VertexFormatChar2 = 4, VertexFormatChar3 = 5, VertexFormatChar4 = 6,
    VertexFormatUChar2Normalized = 7, VertexFormatUChar3Normalized = 8, VertexFormatUChar4Normalized = 9, VertexFormatChar2Normalized = 10, VertexFormatChar3Normalized = 11, VertexFormatChar4Normalized = 12,
    VertexFormatUShort2 = 13, VertexFormatUShort3 = 14, VertexFormatUShort4 = 15, VertexFormatShort2 = 16, VertexFormatShort3 = 17, VertexFormatShort4 = 18,
    VertexFormatUShort2Normalized = 19, VertexFormatUShort3Normalized = 20, VertexFormatUShort4Normalized = 21, VertexFormatShort2Normalized = 22, VertexFormatShort3Normalized = 23, VertexFormatShort4Normalized = 24,
    VertexFormatHalf2 = 25, VertexFormatHalf3 = 26, VertexFormatHalf4 = 27, VertexFormatFloat = 28, VertexFormatFloat2 = 29, VertexFormatFloat3 = 30, VertexFormatFloat4 = 31,
    VertexFormatInt = 32, VertexFormatInt2 = 33, VertexFormatInt3 = 34, VertexFormatInt4 = 35, VertexFormatUInt = 36, VertexFormatUInt2 = 37, VertexFormatUInt3 = 38, VertexFormatUInt4 = 39,
    VertexFormatInt1010102Normalized = 40, VertexFormatUInt1010102Normalized = 41,
    VertexFormatUChar = 45, VertexFormatChar = 46, VertexFormatUCharNormalized = 47, VertexFormatCharNormalized = 48, VertexFormatUShort = 49, VertexFormatShort = 50,
    VertexFormatUShortNormalized = 51, VertexFormatShortNormalized = 52, VertexFormatHalf = 53, VertexFormatFloatRG11B10 = 54,
};
enum VertexStepFunction : std::uint32_t { VertexStepFunctionConstant = 0, VertexStepFunctionPerVertex = 1, VertexStepFunctionPerInstance = 2 };
// MTLVisibilityResultMode (occlusion counters, GX-OCCLUSION)
enum VisibilityResultMode : std::uint32_t { VisibilityResultModeDisabled = 0, VisibilityResultModeBoolean = 1, VisibilityResultModeCounting = 2 };
enum ColorWriteMask : std::uint32_t { ColorWriteMaskNone = 0, ColorWriteMaskRed = 1u << 3, ColorWriteMaskGreen = 1u << 2, ColorWriteMaskBlue = 1u << 1, ColorWriteMaskAlpha = 1u, ColorWriteMaskAll = 15 };
}

}

#endif
