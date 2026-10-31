#define SPV_ENABLE_UTILITY_CODE
#include "SpirvScan.hpp"

#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <unordered_map>

namespace shaderc {
namespace {

std::string LiteralString(std::span<const std::uint32_t> operands, std::size_t& consumed) {
    std::string text;
    consumed = 0;
    for (const auto word : operands) {
        ++consumed;
        for (int byte = 0; byte < 4; ++byte) {
            const char c = static_cast<char>((word >> (8 * byte)) & 0xffu);
            if (c == '\0') return text;
            text.push_back(c);
        }
    }
    return text;
}

bool IsAtomicOp(spv::Op op) {
    switch (op) {
        case spv::OpAtomicLoad: case spv::OpAtomicStore: case spv::OpAtomicExchange:
        case spv::OpAtomicCompareExchange: case spv::OpAtomicCompareExchangeWeak:
        case spv::OpAtomicIIncrement: case spv::OpAtomicIDecrement: case spv::OpAtomicIAdd:
        case spv::OpAtomicISub: case spv::OpAtomicSMin: case spv::OpAtomicUMin: case spv::OpAtomicSMax:
        case spv::OpAtomicUMax: case spv::OpAtomicAnd: case spv::OpAtomicOr: case spv::OpAtomicXor:
        case spv::OpAtomicFAddEXT: case spv::OpAtomicFMinEXT: case spv::OpAtomicFMaxEXT:
            return true;
        default:
            return false;
    }
}

const char* AtomicName(spv::Op op) {
    switch (op) {
        case spv::OpAtomicLoad: return "load";
        case spv::OpAtomicStore: return "store";
        case spv::OpAtomicExchange: return "exchange";
        case spv::OpAtomicCompareExchange: return "compare-exchange";
        case spv::OpAtomicCompareExchangeWeak: return "compare-exchange-weak";
        case spv::OpAtomicIIncrement: return "increment";
        case spv::OpAtomicIDecrement: return "decrement";
        case spv::OpAtomicIAdd: return "add";
        case spv::OpAtomicISub: return "sub";
        case spv::OpAtomicSMin: return "smin";
        case spv::OpAtomicUMin: return "umin";
        case spv::OpAtomicSMax: return "smax";
        case spv::OpAtomicUMax: return "umax";
        case spv::OpAtomicAnd: return "and";
        case spv::OpAtomicOr: return "or";
        case spv::OpAtomicXor: return "xor";
        case spv::OpAtomicFAddEXT: return "fadd";
        case spv::OpAtomicFMinEXT: return "fmin";
        case spv::OpAtomicFMaxEXT: return "fmax";
        default: return "unknown";
    }
}

// Instructions whose trailing operands are literals or names, not ids: skipped when counting uses
// so a literal that happens to equal an id is not mistaken for a use.
bool OperandsAreLiterals(spv::Op op) {
    switch (op) {
        case spv::OpConstant: case spv::OpSpecConstant: case spv::OpName: case spv::OpMemberName:
        case spv::OpString: case spv::OpSource: case spv::OpSourceExtension: case spv::OpLine:
        case spv::OpExtInstImport: case spv::OpExtension: case spv::OpCapability: case spv::OpMemoryModel:
        case spv::OpExecutionMode: case spv::OpExecutionModeId: case spv::OpEntryPoint:
        case spv::OpDecorate: case spv::OpMemberDecorate: case spv::OpDecorateString:
        case spv::OpMemberDecorateString: case spv::OpTypeInt: case spv::OpTypeFloat:
        case spv::OpModuleProcessed: case spv::OpNoLine:
            return true;
        default:
            return false;
    }
}

}  // namespace

std::string ExecutionModelName(std::uint32_t model) {
    switch (static_cast<spv::ExecutionModel>(model)) {
        case spv::ExecutionModelVertex: return "vertex";
        case spv::ExecutionModelTessellationControl: return "tessellation-control";
        case spv::ExecutionModelTessellationEvaluation: return "tessellation-evaluation";
        case spv::ExecutionModelGeometry: return "geometry";
        case spv::ExecutionModelFragment: return "fragment";
        case spv::ExecutionModelGLCompute: return "compute";
        case spv::ExecutionModelKernel: return "opencl-kernel";
        case spv::ExecutionModelTaskEXT: return "task";
        case spv::ExecutionModelMeshEXT: return "mesh";
        default: return "model-" + std::to_string(model);
    }
}

ScanResult ScanSpirv(std::span<const std::uint32_t> words) {
    ScanResult result;
    if (words.size() < 5) {
        result.error = "module shorter than the 5-word SPIR-V header";
        return result;
    }
    if (words[0] != spv::MagicNumber) {
        result.error = "bad SPIR-V magic number (byte-swapped or not SPIR-V)";
        return result;
    }
    result.version = words[1];

    struct Instruction {
        spv::Op op;
        std::span<const std::uint32_t> words;
    };
    std::vector<Instruction> instructions;
    for (std::size_t cursor = 5; cursor < words.size();) {
        const auto count = words[cursor] >> 16u;
        const auto op = static_cast<spv::Op>(words[cursor] & 0xffffu);
        if (count == 0 || cursor + count > words.size()) {
            result.error = "instruction at word " + std::to_string(cursor) + " has an invalid word count";
            return result;
        }
        instructions.push_back({op, words.subspan(cursor, count)});
        cursor += count;
    }

    std::unordered_map<std::uint32_t, std::uint32_t> intWidth;    // type id -> width
    std::unordered_map<std::uint32_t, std::uint32_t> floatWidth;  // type id -> width
    std::unordered_map<std::uint32_t, std::uint32_t> resultType;  // value id -> type id
    std::unordered_map<std::uint32_t, std::uint32_t> uses;        // id -> operand uses
    auto gap = [&](const std::string& code, const std::string& detail) {
        for (const auto& existing : result.gaps) {
            if (existing.code == code) return;
        }
        result.gaps.push_back({code, detail});
    };

    for (const auto& instruction : instructions) {
        const auto& w = instruction.words;
        bool hasResult = false;
        bool hasResultType = false;
        spv::HasResultAndType(instruction.op, &hasResult, &hasResultType);
        std::size_t first = 1;
        if (hasResultType) ++first;
        if (hasResult) ++first;
        if (hasResultType && hasResult && w.size() >= 3) resultType[w[2]] = w[1];
        if (!OperandsAreLiterals(instruction.op)) {
            for (std::size_t i = first; i < w.size(); ++i) ++uses[w[i]];
        }
        switch (instruction.op) {
            case spv::OpCapability:
                if (w.size() >= 2) result.capabilities.push_back(w[1]);
                break;
            case spv::OpExtension: {
                std::size_t consumed = 0;
                if (w.size() >= 2) result.extensions.push_back(LiteralString(w.subspan(1), consumed));
                break;
            }
            case spv::OpEntryPoint: {
                if (w.size() < 4) break;
                std::size_t consumed = 0;
                result.entryPoints.push_back({w[1], w[2], LiteralString(w.subspan(3), consumed)});
                break;
            }
            case spv::OpTypeInt:
                if (w.size() >= 3) intWidth[w[1]] = w[2];
                break;
            case spv::OpTypeFloat:
                if (w.size() >= 3) floatWidth[w[1]] = w[2];
                break;
            default:
                break;
        }
    }

    // Capability-level gaps.
    for (const auto capability : result.capabilities) {
        switch (static_cast<spv::Capability>(capability)) {
            case spv::CapabilityFloat64:
                gap("float64", "Metal has no 64-bit floating point; CompileToMsl lowers it to soft-f64 calls first (LowerFloat64.hpp)");
                break;
            case spv::CapabilityGeometry:
                // Fragment, vertex and mesh stages declare Geometry only to read or export gl_Layer /
                // gl_PrimitiveID / gl_ViewportIndex, which Metal has ([[render_target_array_index]],
                // [[primitive_id]], [[viewport_array_index]]). Only a geometry entry point (below) or a
                // module without entry points is a gap.
                if (result.entryPoints.empty() || std::any_of(result.entryPoints.begin(), result.entryPoints.end(), [](const auto& e) { return e.executionModel == spv::ExecutionModelGeometry; }))
                    gap("geometry-stage", "Metal has no geometry stage; needs the mesh/compute GS emulation path");
                break;
            case spv::CapabilityShaderClockKHR:
                gap("shader-clock", "Metal has no shader clock read; needs lowering in the recompiler");
                break;
            case spv::CapabilityComputeDerivativeGroupQuadsKHR:
            case spv::CapabilityComputeDerivativeGroupLinearKHR:
                gap("compute-derivatives", "Metal kernels have no implicit derivatives; needs quad-shuffle gradient lowering");
                break;
            case spv::CapabilityTessellation:
                // SPIRV-Cross's new-style Metal path handles TCS/TES and vertex_for_tessellation.
                break;
            default:
                break;
        }
    }
    for (const auto& [type, width] : floatWidth) {
        if (width == 64) gap("float64", "Metal has no 64-bit floating point; CompileToMsl lowers it to soft-f64 calls first (LowerFloat64.hpp)");
    }
    for (const auto& entry : result.entryPoints) {
        if (entry.executionModel == spv::ExecutionModelGeometry) {
            gap("geometry-stage", "Metal has no geometry stage; needs the mesh/compute GS emulation path");
        }
        if (entry.executionModel == spv::ExecutionModelKernel) {
            gap("opencl-kernel", "OpenCL kernels are not a Metal shader source here");
        }
    }

    // 64-bit atomics: Metal accepts only void-returning atomic_min/max_explicit on device
    // atomic_ulong (and ulong texture atomic_min/max) on Apple8+ under macOS. Every 64-bit atomic
    // is therefore a build-time gap in stage 1; the code says which kind.
    for (const auto& instruction : instructions) {
        if (instruction.op == spv::OpReadClockKHR) {
            gap("shader-clock", "Metal has no shader clock read; needs lowering in the recompiler");
        }
        if (!IsAtomicOp(instruction.op)) continue;
        const auto& w = instruction.words;
        std::uint32_t valueType = 0;
        std::uint32_t resultId = 0;
        if (instruction.op == spv::OpAtomicStore) {
            if (w.size() >= 5) {
                const auto found = resultType.find(w[4]);
                if (found != resultType.end()) valueType = found->second;
            }
        } else if (w.size() >= 3) {
            valueType = w[1];
            resultId = w[2];
        }
        const auto width = intWidth.find(valueType);
        if (width == intWidth.end() || width->second != 64) continue;
        const bool unsignedMinMax = instruction.op == spv::OpAtomicUMin || instruction.op == spv::OpAtomicUMax;
        if (!unsignedMinMax) {
            gap(std::string("int64-atomic-") + AtomicName(instruction.op),
                std::string("Metal supports only unsigned 64-bit atomic min/max; 64-bit atomic ") + AtomicName(instruction.op) + " needs emulation");
            continue;
        }
        if (resultId != 0 && uses[resultId] != 0) {
            gap("int64-atomic-minmax-result", "Metal's 64-bit atomic min/max return no value; this shader uses the returned value");
            continue;
        }
        // Expressible in Metal (void atomic_min/max on atomic_ulong or a ulong texture), but
        // SPIRV-Cross throws "MSL currently does not support 64-bit atomics" for every 64-bit
        // atomic (checked up to its 2026-10-14 main). Stage 2 (IR -> MSL) emits these directly.
        gap("int64-atomic-minmax-stage2", "unsigned 64-bit atomic min/max is expressible in Metal but SPIRV-Cross cannot emit it; needs the stage-2 IR->MSL backend");
    }
    result.wellFormed = true;
    return result;
}

}
