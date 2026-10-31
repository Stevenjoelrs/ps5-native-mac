// Offline SPIR-V -> MSL pipeline: spirv-val, Metal feature-gap scan, SPIRV-Cross conversion with the
// fixed binding ABI (MslAbi.hpp), argument-buffer layout reflection.
#ifndef ANYPS5_GFX_SHADERC_SHADERPIPELINE_HPP
#define ANYPS5_GFX_SHADERC_SHADERPIPELINE_HPP

#include "SpirvScan.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace shaderc {

struct ValidateOptions {
    // SPIRV-Tools target environment name as spirv-val spells it ("vulkan1.3", "spv1.6", ...).
    std::string targetEnv = "vulkan1.3";
    bool scalarBlockLayout = false;
    bool relaxBlockLayout = false;
    bool uniformBufferStandardLayout = false;
    bool workgroupScalarBlockLayout = false;
};

struct ConvertOptions {
    std::uint32_t mslVersion = 30100;
    bool ios = false;
    bool argumentBuffers = true;
    std::uint32_t argumentBufferTier = 2;  // 1 or 2 (Metal naming)
    // Name given to the MSL entry point; empty keeps SPIRV-Cross's choice ("main0").
    std::string entryName;
    // Clip-space z fix-up for guests that use -1..1 depth (VK_EXT_depth_clip_control).
    bool fixupClipSpaceDepth = false;
    // Internal second conversion for a vertex module used as the pre-tessellation compute stage.
    bool tessellationMode = false;
    // Namespace used when the tessellation-mode vertex entry is joined to the classic entry.
    std::string tessellationNamespace;
};

// One element group of an argument buffer, joined from the SPIR-V binding and the emitted MSL struct.
struct ArgumentEntry {
    std::uint32_t set = 0;
    std::optional<std::uint32_t> binding;  // empty for SPIRV-Cross's own members (buffer sizes)
    std::string kind;     // "buffer", "uniform-buffer", "texture", "storage-texture", "sampler", "buffer-sizes"
    std::string name;     // member name in the MSL struct
    std::string mslType;  // element type as emitted
    std::uint32_t id = 0;         // [[id(n)]] of element 0
    std::uint32_t count = 1;      // array elements
    std::uint32_t byteOffset = 0; // offset of element 0 in the argument buffer
    std::vector<std::string> aliases;  // SPIR-V Aliased resources overlaying these slots
};

struct ArgumentBufferLayout {
    std::uint32_t set = 0;
    std::uint32_t bufferIndex = 0;
    std::uint32_t byteSize = 0;
    std::vector<ArgumentEntry> entries;
};

struct FunctionConstant {
    std::uint32_t constantId = 0;
    std::string name;
    std::string type;
    std::uint64_t defaultBits = 0;
};

struct Diagnostic {
    std::string phase;  // "parse", "spirv-val", "metal-gap", "f64-lowering", "spirv-cross", "layout", "syntax"
    std::string code;   // stable code for metal-gap, else empty
    std::string message;
};

struct ShaderResult {
    std::string source;  // input identifier
    bool ok = false;
    ScanResult scan;
    std::string stage;
    std::string mslEntry;
    // Vertex modules carry both the ordinary render entry and this optional new-style
    // vertex_for_tessellation entry in the same MSL source.
    std::string tessellationEntry;
    std::uint32_t tessellationAbi = 0;
    // Vertex modules also carry a depth-convention variant for VK_EXT_depth_clip_control.
    std::string clipSpaceEntry;
    std::string msl;
    std::vector<ArgumentBufferLayout> argumentBuffers;
    std::optional<std::uint32_t> pushConstantBytes;
    std::vector<FunctionConstant> functionConstants;
    std::uint32_t workgroupSize[3] = {0, 0, 0};
    bool needsBufferSizeBuffer = false;
    bool needsSwizzleBuffer = false;
    // Soft-float library entry points the MSL calls (empty unless the module used 64-bit floats).
    std::vector<std::string> softF64Functions;
    std::vector<Diagnostic> diagnostics;
};

// spirv-val with the given options; appends diagnostics, returns true when valid.
bool ValidateSpirv(std::span<const std::uint32_t> words, const ValidateOptions& options, std::vector<Diagnostic>& diagnostics);

// Full pipeline for one module (validation, gap scan, conversion, layout). Never throws.
ShaderResult CompileToMsl(std::span<const std::uint32_t> words, const std::string& source, const ValidateOptions& validate, const ConvertOptions& convert);

// Parses `struct spvDescriptorSetBuffer<set> { ... };` out of MSL text into ordered members.
// Exposed for unit tests.
struct ParsedMember {
    std::string type;
    std::string name;
    std::uint32_t id = 0;
    std::uint32_t count = 1;
    bool eightByteElement = false;
    // SPIRV-Cross writes a resource that shares (set, binding) with an earlier member (SPIR-V
    // Aliased descriptors such as AnyPS5's buffers / buffers_u8 / buffers_coherent) as a comment
    // line "// Overlapping binding: <member>;" and reinterpret_casts the earlier member. Such an
    // alias occupies no slot of its own.
    bool alias = false;
};
std::optional<std::vector<ParsedMember>> ParseArgumentStruct(const std::string& msl, std::uint32_t set, std::string& error);

// Reflection as JSON (stable key order).
std::string ReflectionJson(const ShaderResult& result);

// Version string of the linked SPIRV-Cross and SPIRV-Tools.
std::string ToolVersions();

std::optional<std::vector<std::uint32_t>> ReadSpirvFile(const std::string& path, std::string& error);

}

#endif
