#include "prx/libSceAgc/Command/include/RegisterDefaults.hpp"
#include "prx/libSceAgc/Command/include/Packet.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <mutex>
#include <vector>

namespace Agc::Command {

namespace {

struct RegisterDefaults {
    ShaderRegister** tables[4];
    std::uint32_t registerCounts[4];
    std::uint32_t* types;
    std::uint32_t count;
};

static_assert(offsetof(RegisterDefaults, count) == 0x38);

struct CompactBank {
    ShaderRegister* registers;
    std::uint32_t registerCount;
    const std::uint16_t* offsets;
    std::uint32_t pointerCount;
};

struct CompactRegisterDefaults {
    CompactBank banks[4];
    std::uint32_t* types;
    std::uint32_t count;
};

// The generated tables initialize CompactBank members without inner braces (AnyPS5 builds with g++, which does
// not warn); clang's -Wmissing-braces would reject them under -Werror. Data unchanged.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-braces"
#endif
#include "prx/libSceAgc/Command/include/RegisterDefaultsData.hpp"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

struct Storage {
    RegisterDefaults defaults{};
    std::array<std::vector<ShaderRegister*>, 4> pointers;
    bool initialized = false;
};

std::mutex defaultsMutex;
std::array<std::array<Storage, 14>, 2> storage;

}

void* GetRegisterDefaults(std::uint32_t version, bool internal, const char* function) {
    Require(version < 14, function, "unsupported register defaults version");
    const auto* source = internal ? agcInternalRegDefaultsByVersion[version] : agcPublicRegDefaultsByVersion[version];
    std::lock_guard lock(defaultsMutex);
    auto& destination = storage[internal ? 1 : 0][version];
    if (!destination.initialized) {
        std::array<std::vector<ShaderRegister*>, 4> pointers;
        RegisterDefaults defaults{};
        for (std::size_t bank = 0; bank < pointers.size(); ++bank) {
            const auto& input = source->banks[bank];
            Require(input.pointerCount == 0 || (input.registers != nullptr && input.offsets != nullptr), function, "invalid register defaults bank");
            auto& table = pointers[bank];
            table.reserve(input.pointerCount);
            for (std::uint32_t index = 0; index < input.pointerCount; ++index) {
                Require(input.offsets[index] < input.registerCount, function, "register defaults pointer exceeds bank");
                table.push_back(input.registers + input.offsets[index]);
            }
            defaults.tables[bank] = table.empty() ? nullptr : table.data();
            defaults.registerCounts[bank] = input.registerCount;
        }
        Require(source->count == 0 || source->types != nullptr, function, "missing register defaults types");
        defaults.types = source->types;
        defaults.count = source->count;
        destination.pointers = std::move(pointers);
        destination.defaults = defaults;
        destination.initialized = true;
    }
    return &destination.defaults;
}

}

namespace Agc::Command {

namespace {
std::atomic<std::uint32_t> initVersion{~0u};
}

const ShaderRegister* ContextRegisterDefaults(std::uint32_t version, std::uint32_t& count) {
    Require(version < 14, "ContextRegisterDefaults", "unsupported register defaults version");
    const auto& bank = agcPublicRegDefaultsByVersion[version]->banks[0];
    count = bank.registerCount;
    return bank.registers;
}

void RecordInitVersion(std::uint32_t version) { initVersion.store(version, std::memory_order_relaxed); }

std::uint32_t InitVersion(std::uint32_t fallback) {
    const auto version = initVersion.load(std::memory_order_relaxed);
    return version < 14 ? version : fallback;
}

}
