// The two AnyPS5 driver symbols Graphics/src/ShaderInputState.cpp needs besides its own code, defined for the
// offline harvester instead of linking the whole driver (State.cpp pulls the Vulkan device):
//  - RegisterReadLog: AnyPS5 State.cpp verbatim (thread-local recording log, null unless a verifier sets it).
//  - GuestMemory::Read: the harvester has no guest memory. DecodeVertexStageInfo only reads it on the dynamic
//    (draw-time) path and the harvester always passes staticAbi = true, like AnyPS5's registration, so a read is
//    a harvester bug and fails loudly instead of returning invented bytes.
// SPDX-License-Identifier: GPL-2.0-only
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"

#include <stdexcept>
#include <string>

namespace AgcDriver::Graphics {

std::vector<RegisterRead>*& RegisterReadLog() {
    static thread_local std::vector<RegisterRead>* log = nullptr;
    return log;
}

}

namespace AgcDriver::GuestMemory {

void Read(std::uint64_t address, std::span<std::byte>, std::size_t) {
    throw std::runtime_error("agc-harvest: offline harvest read guest memory at " + std::to_string(address) + " (no guest memory offline)");
}

}
