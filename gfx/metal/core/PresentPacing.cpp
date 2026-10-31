// SPDX-License-Identifier: GPL-2.0-only
#include "PresentPacing.hpp"
#include "Common.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace AgcDriver::Metal {

std::size_t ParseFlipInFlight(const char* value, const char* syncFlip) {
    if (syncFlip != nullptr && std::strcmp(syncFlip, "0") != 0) return 0;
    if (value == nullptr || *value == '\0') return 1;
    char* end = nullptr;
    const auto n = std::strtoul(value, &end, 10);
    Require(end != value && *end == '\0', std::string("APS5_FLIP_INFLIGHT='") + value + "' is not a number");
    Require(n <= 2, std::string("APS5_FLIP_INFLIGHT=") + value + " is refused (0, 1 or 2)");
    return n;
}

std::size_t DrawableCountFor(std::size_t inFlight) { return std::clamp<std::size_t>(inFlight + 1, 2, 3); }

void PresentSlots::Submitted(std::uint64_t serial) {
    Require(CanRecord(), "a presentation was recorded with every slot busy");
    Require(busy.empty() || serial >= busy.back(), "presentations must be submitted in serial order");
    busy.push_back(serial);
}

std::size_t PresentSlots::Retire(std::uint64_t completedSerial) {
    std::size_t retired = 0;
    while (!busy.empty() && busy.front() <= completedSerial) {
        busy.pop_front();
        ++retired;
    }
    return retired;
}

std::optional<std::uint64_t> PresentSlots::WaitTarget(std::size_t keep) const {
    if (busy.size() <= keep) return std::nullopt;
    return busy[busy.size() - keep - 1];
}

}
