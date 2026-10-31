// TEST SHIM (gfx/metal unit tests only): the Vulkan-free part of AnyPS5's TextureFormat.hpp that
// TextureTiling.cpp calls (BytesPerElement, BlockWidth, BlockHeight, IsBlockCompressed), backed by
// tests/anyps5_shim/TextureFormatShim.cpp which copies the bytes/compressed columns of AnyPS5's
// kFormatLookup table (Graphics/src/TextureFormat.cpp rev 7181fe9). Never shipped.
#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_TEXTUREFORMAT_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_TEXTUREFORMAT_HPP
#include <cstdint>
namespace AgcDriver::Graphics {
std::uint32_t BytesPerElement(std::uint32_t guestFormat);
bool IsBlockCompressed(std::uint32_t guestFormat);
std::uint32_t BlockWidth(std::uint32_t guestFormat);
std::uint32_t BlockHeight(std::uint32_t guestFormat);
// Shim extra: the VkFormat value AnyPS5 resolves the guest format to (ResolveTextureFormat), as a number.
std::uint32_t ResolveTextureFormatValue(std::uint32_t guestFormat);
}
#endif
