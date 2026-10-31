// TEST SHIM (gfx/metal unit tests only): stands in for AnyPS5's Vulkan Graphics::Context header so
// AnyPS5's own Graphics/src/TextureTiling.cpp compiles unchanged in the Linux sandbox without Vulkan
// headers. TextureTiling.cpp only uses Require() from it. Never part of a shipped build: on the Mac the
// AnyPS5 driver library compiles TextureTiling.cpp against its real headers.
#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_CONTEXT_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_GRAPHICS_INCLUDE_CONTEXT_HPP
#include <stdexcept>
#include <string>
namespace AgcDriver::Graphics {
inline void Require(bool condition, const std::string& reason) {
    if (!condition) throw std::runtime_error("AGC graphics: " + reason);
}
inline void Require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(std::string("AGC graphics: ") + reason);
}
}
#endif
