// TEST SHIM: generated from AnyPS5 Graphics/src/TextureFormat.cpp kFormatLookup (rev 7181fe9);
// VkFormat numbers from Khronos vulkan_core.h. Never shipped.
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include <stdexcept>
#include <string>
namespace AgcDriver::Graphics {
namespace {
struct Row { std::uint32_t guest, vk, bytes; bool bc; };
constexpr Row kRows[] = {
    {1, 9, 1, false}, // VK_FORMAT_R8_UNORM
    {2, 10, 1, false}, // VK_FORMAT_R8_SNORM
    {5, 13, 1, false}, // VK_FORMAT_R8_UINT
    {6, 14, 1, false}, // VK_FORMAT_R8_SINT
    {7, 70, 2, false}, // VK_FORMAT_R16_UNORM
    {8, 71, 2, false}, // VK_FORMAT_R16_SNORM
    {11, 74, 2, false}, // VK_FORMAT_R16_UINT
    {12, 75, 2, false}, // VK_FORMAT_R16_SINT
    {13, 76, 2, false}, // VK_FORMAT_R16_SFLOAT
    {14, 16, 2, false}, // VK_FORMAT_R8G8_UNORM
    {15, 17, 2, false}, // VK_FORMAT_R8G8_SNORM
    {18, 20, 2, false}, // VK_FORMAT_R8G8_UINT
    {19, 21, 2, false}, // VK_FORMAT_R8G8_SINT
    {20, 98, 4, false}, // VK_FORMAT_R32_UINT
    {21, 99, 4, false}, // VK_FORMAT_R32_SINT
    {22, 100, 4, false}, // VK_FORMAT_R32_SFLOAT
    {23, 77, 4, false}, // VK_FORMAT_R16G16_UNORM
    {24, 78, 4, false}, // VK_FORMAT_R16G16_SNORM
    {27, 81, 4, false}, // VK_FORMAT_R16G16_UINT
    {28, 82, 4, false}, // VK_FORMAT_R16G16_SINT
    {29, 83, 4, false}, // VK_FORMAT_R16G16_SFLOAT
    {36, 122, 4, false}, // VK_FORMAT_B10G11R11_UFLOAT_PACK32
    {50, 64, 4, false}, // VK_FORMAT_A2B10G10R10_UNORM_PACK32
    {51, 65, 4, false}, // VK_FORMAT_A2B10G10R10_SNORM_PACK32
    {54, 68, 4, false}, // VK_FORMAT_A2B10G10R10_UINT_PACK32
    {55, 69, 4, false}, // VK_FORMAT_A2B10G10R10_SINT_PACK32
    {56, 37, 4, false}, // VK_FORMAT_R8G8B8A8_UNORM
    {57, 38, 4, false}, // VK_FORMAT_R8G8B8A8_SNORM
    {60, 41, 4, false}, // VK_FORMAT_R8G8B8A8_UINT
    {61, 42, 4, false}, // VK_FORMAT_R8G8B8A8_SINT
    {62, 101, 8, false}, // VK_FORMAT_R32G32_UINT
    {63, 102, 8, false}, // VK_FORMAT_R32G32_SINT
    {64, 103, 8, false}, // VK_FORMAT_R32G32_SFLOAT
    {65, 91, 8, false}, // VK_FORMAT_R16G16B16A16_UNORM
    {66, 92, 8, false}, // VK_FORMAT_R16G16B16A16_SNORM
    {69, 95, 8, false}, // VK_FORMAT_R16G16B16A16_UINT
    {70, 96, 8, false}, // VK_FORMAT_R16G16B16A16_SINT
    {71, 97, 8, false}, // VK_FORMAT_R16G16B16A16_SFLOAT
    {72, 104, 12, false}, // VK_FORMAT_R32G32B32_UINT
    {73, 105, 12, false}, // VK_FORMAT_R32G32B32_SINT
    {74, 106, 12, false}, // VK_FORMAT_R32G32B32_SFLOAT
    {75, 107, 16, false}, // VK_FORMAT_R32G32B32A32_UINT
    {76, 108, 16, false}, // VK_FORMAT_R32G32B32A32_SINT
    {77, 109, 16, false}, // VK_FORMAT_R32G32B32A32_SFLOAT
    {128, 15, 1, false}, // VK_FORMAT_R8_SRGB
    {129, 22, 2, false}, // VK_FORMAT_R8G8_SRGB
    {130, 43, 4, false}, // VK_FORMAT_R8G8B8A8_SRGB
    {132, 123, 4, false}, // VK_FORMAT_E5B9G9R9_UFLOAT_PACK32
    {133, 4, 2, false}, // VK_FORMAT_R5G6B5_UNORM_PACK16
    {134, 8, 2, false}, // VK_FORMAT_A1R5G5B5_UNORM_PACK16
    {136, 3, 2, false}, // VK_FORMAT_B4G4R4A4_UNORM_PACK16
    {169, 133, 8, true}, // VK_FORMAT_BC1_RGBA_UNORM_BLOCK
    {170, 134, 8, true}, // VK_FORMAT_BC1_RGBA_SRGB_BLOCK
    {171, 135, 16, true}, // VK_FORMAT_BC2_UNORM_BLOCK
    {172, 136, 16, true}, // VK_FORMAT_BC2_SRGB_BLOCK
    {173, 137, 16, true}, // VK_FORMAT_BC3_UNORM_BLOCK
    {174, 138, 16, true}, // VK_FORMAT_BC3_SRGB_BLOCK
    {175, 139, 8, true}, // VK_FORMAT_BC4_UNORM_BLOCK
    {176, 140, 8, true}, // VK_FORMAT_BC4_SNORM_BLOCK
    {177, 141, 16, true}, // VK_FORMAT_BC5_UNORM_BLOCK
    {178, 142, 16, true}, // VK_FORMAT_BC5_SNORM_BLOCK
    {179, 143, 16, true}, // VK_FORMAT_BC6H_UFLOAT_BLOCK
    {180, 144, 16, true}, // VK_FORMAT_BC6H_SFLOAT_BLOCK
    {181, 145, 16, true}, // VK_FORMAT_BC7_UNORM_BLOCK
    {182, 146, 16, true}, // VK_FORMAT_BC7_SRGB_BLOCK
};
const Row& find(std::uint32_t guest) {
    const auto remapped = guest == 30 || guest == 34 || guest == 43 ? 20u : guest;
    for (const auto& row : kRows) if (row.guest == remapped) return row;
    throw std::runtime_error("AGC graphics: unsupported guest texture format " + std::to_string(guest));
}
}
std::uint32_t BytesPerElement(std::uint32_t g) { return find(g).bytes; }
bool IsBlockCompressed(std::uint32_t g) { return find(g).bc; }
std::uint32_t BlockWidth(std::uint32_t g) { return IsBlockCompressed(g) ? 4u : 1u; }
std::uint32_t BlockHeight(std::uint32_t g) { return IsBlockCompressed(g) ? 4u : 1u; }
std::uint32_t ResolveTextureFormatValue(std::uint32_t g) { return find(g).vk; }
}
