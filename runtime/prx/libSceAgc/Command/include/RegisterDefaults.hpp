#ifndef CORE_LIBS_PRX_LIBSCEAGC_COMMAND_INCLUDE_REGISTERDEFAULTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGC_COMMAND_INCLUDE_REGISTERDEFAULTS_HPP

#include <cstdint>
#include "SceShaders.hpp"

namespace Agc::Command {

void* GetRegisterDefaults(std::uint32_t version, bool internal, const char* function);
// Port: the public context-register defaults (bank 0, offsets relative to 0xA000) of a defaults version.
const ShaderRegister* ContextRegisterDefaults(std::uint32_t version, std::uint32_t& count);
// Port: the version the title passed to sceAgcInit_0090 (recorded by Agc.cpp), or `fallback` before any init.
void RecordInitVersion(std::uint32_t version);
std::uint32_t InitVersion(std::uint32_t fallback);

}

#endif
