// A minimal SPIR-V walker: entry points, capabilities and the Metal feature gaps shaderc refuses
// at build time (project rule: code we cannot compile natively fails loudly at build time).
#ifndef ANYPS5_GFX_SHADERC_SPIRVSCAN_HPP
#define ANYPS5_GFX_SHADERC_SPIRVSCAN_HPP

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace shaderc {

struct EntryPointInfo {
    std::uint32_t executionModel = 0;  // spv::ExecutionModel
    std::uint32_t functionId = 0;
    std::string name;
};

// One Metal feature gap: a stable code (used by tests and reports) and a human-readable detail.
struct FeatureGap {
    std::string code;
    std::string detail;
};

struct ScanResult {
    bool wellFormed = false;
    std::string error;  // why the walk failed when !wellFormed
    std::uint32_t version = 0;
    std::vector<EntryPointInfo> entryPoints;
    std::vector<std::uint32_t> capabilities;
    std::vector<std::string> extensions;
    std::vector<FeatureGap> gaps;
};

// Walks the module. Never throws; a malformed stream sets wellFormed = false.
ScanResult ScanSpirv(std::span<const std::uint32_t> words);

// Name of an execution model as used in reports ("vertex", "fragment", "compute", "mesh", ...).
std::string ExecutionModelName(std::uint32_t model);

}

#endif
