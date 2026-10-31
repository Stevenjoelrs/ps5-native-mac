#include "ShaderPipeline.hpp"

#include "Json.hpp"
#include "LowerFloat64.hpp"
#include "MslAbi.hpp"

#include <spirv-tools/libspirv.hpp>
#include <spirv_cross/spirv_cross_c.h>
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>

namespace shaderc {
namespace {

void Add(std::vector<Diagnostic>& diagnostics, const std::string& phase, const std::string& message, const std::string& code = {}) {
    diagnostics.push_back({phase, code, message});
}

std::string Trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

// RAII owner of an spvc_context; collects the error callback text.
struct SpvcContext {
    spvc_context context = nullptr;
    std::string lastError;
    SpvcContext() {
        if (spvc_context_create(&context) != SPVC_SUCCESS) context = nullptr;
        if (context) {
            spvc_context_set_error_callback(context, [](void* user, const char* error) {
                auto* self = static_cast<SpvcContext*>(user);
                if (!self->lastError.empty()) self->lastError += "; ";
                self->lastError += error ? error : "(null)";
            }, this);
        }
    }
    ~SpvcContext() {
        if (context) spvc_context_destroy(context);
    }
    SpvcContext(const SpvcContext&) = delete;
    SpvcContext& operator=(const SpvcContext&) = delete;
    std::string Error() const {
        if (!lastError.empty()) return lastError;
        const char* text = context ? spvc_context_get_last_error_string(context) : nullptr;
        return text && *text ? text : "unknown SPIRV-Cross error";
    }
};

enum class BindingKind { Buffer, UniformBuffer, Texture, StorageTexture, Sampler, CombinedImageSampler };

const char* KindName(BindingKind kind) {
    switch (kind) {
        case BindingKind::Buffer: return "buffer";
        case BindingKind::UniformBuffer: return "uniform-buffer";
        case BindingKind::Texture: return "texture";
        case BindingKind::StorageTexture: return "storage-texture";
        case BindingKind::Sampler: return "sampler";
        case BindingKind::CombinedImageSampler: return "combined-image-sampler";
    }
    return "?";
}

struct BindingInfo {
    std::uint32_t set = 0;
    std::uint32_t binding = 0;
    std::uint32_t count = 1;
    BindingKind kind = BindingKind::Buffer;
    std::string name;
    std::uint32_t id = 0;  // first [[id]]
    // Slots consumed: count, or 2 * count for a combined image/sampler (textures then samplers).
    std::uint32_t Slots() const { return kind == BindingKind::CombinedImageSampler ? 2 * count : count; }
};

bool SetOption(spvc_compiler_options options, spvc_compiler_option option, unsigned value, std::string& error) {
    if (spvc_compiler_options_set_uint(options, option, value) != SPVC_SUCCESS) {
        error = "SPIRV-Cross rejected option " + std::to_string(static_cast<unsigned>(option));
        return false;
    }
    return true;
}

bool SetBool(spvc_compiler_options options, spvc_compiler_option option, bool value, std::string& error) {
    if (spvc_compiler_options_set_bool(options, option, value ? SPVC_TRUE : SPVC_FALSE) != SPVC_SUCCESS) {
        error = "SPIRV-Cross rejected option " + std::to_string(static_cast<unsigned>(option));
        return false;
    }
    return true;
}

// Splits "array<T, N>" into T and N (outermost level); false when `type` is not an array<> type.
bool SplitArrayType(const std::string& type, std::string& element, std::uint32_t& count) {
    const std::string prefix = "array<";
    if (type.compare(0, prefix.size(), prefix) != 0 || type.back() != '>') return false;
    const std::string inner = type.substr(prefix.size(), type.size() - prefix.size() - 1);
    int depth = 0;
    std::size_t lastComma = std::string::npos;
    for (std::size_t i = 0; i < inner.size(); ++i) {
        if (inner[i] == '<') ++depth;
        else if (inner[i] == '>') --depth;
        else if (inner[i] == ',' && depth == 0) lastComma = i;
    }
    if (lastComma == std::string::npos) return false;
    element = Trim(inner.substr(0, lastComma));
    const std::string number = Trim(inner.substr(lastComma + 1));
    if (number.empty() || !std::all_of(number.begin(), number.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) return false;
    count = static_cast<std::uint32_t>(std::stoul(number));
    return true;
}

bool IsEightByteElement(const std::string& elementType) {
    if (elementType.find('*') != std::string::npos || elementType.find('&') != std::string::npos) return true;
    std::string base = elementType;
    for (const char* qualifier : {"const ", "metal::"}) {
        while (base.compare(0, std::strlen(qualifier), qualifier) == 0) base = base.substr(std::strlen(qualifier));
    }
    for (const char* prefix : {"texture1d", "texture2d", "texture3d", "texturecube", "texture_buffer", "depth2d", "depthcube", "sampler"}) {
        if (base.compare(0, std::strlen(prefix), prefix) == 0) return true;
    }
    return false;
}

spv_target_env ParseEnv(const std::string& name, bool& ok) {
    spv_target_env env = SPV_ENV_VULKAN_1_3;
    ok = spvParseTargetEnv(name.c_str(), &env);
    return env;
}

std::string BaseTypeName(spvc_basetype type, unsigned width) {
    switch (type) {
        case SPVC_BASETYPE_BOOLEAN: return "bool";
        case SPVC_BASETYPE_INT8: return "int8";
        case SPVC_BASETYPE_UINT8: return "uint8";
        case SPVC_BASETYPE_INT16: return "int16";
        case SPVC_BASETYPE_UINT16: return "uint16";
        case SPVC_BASETYPE_INT32: return "int32";
        case SPVC_BASETYPE_UINT32: return "uint32";
        case SPVC_BASETYPE_INT64: return "int64";
        case SPVC_BASETYPE_UINT64: return "uint64";
        case SPVC_BASETYPE_FP16: return "float16";
        case SPVC_BASETYPE_FP32: return "float32";
        case SPVC_BASETYPE_FP64: return "float64";
        default: return "basetype-" + std::to_string(static_cast<int>(type)) + "-w" + std::to_string(width);
    }
}

// SPIRV-Cross emits its NoContraction arithmetic helpers (spvFMul/spvFAdd/spvFSub, fma(l, r, -0.0),
// fma(1, l, r), fma(-1, r, l)) with [[clang::optnone]], which implies noinline: every float
// add/mul/sub of a NoContraction instruction becomes a real call to an unoptimised body (allocas, no
// inlining on the AGX backend). Measured on an Apple M5 (gpu-shader FINDINGS.md): 4K full-screen passes of
// the menu frame run 3.5-4x faster without optnone (tonemap 13.8 -> 3.5 ms, upscale 3.5 -> 0.9 ms,
// G-buffer ps 7.5 -> 1.9 ms) and the render target is bit-identical. always_inline keeps the contract
// the helper exists for: the body is the same IEEE fma(x, y, -0.0) / fma(1, x, y) with no mul+add fusion,
// because the library is compiled with -fmetal-math-mode=safe (no contract flag on the instructions).
// Kill switch: ANYPS5_KEEP_OPTNONE=1 keeps SPIRV-Cross's text.
void InlineSpirvCrossHelpers(std::string& msl) {
    static const bool keep = std::getenv("ANYPS5_KEEP_OPTNONE") != nullptr;
    if (keep) return;
    static const std::string from = "[[clang::optnone]]";
    static const std::string to = "[[clang::always_inline]]";
    for (std::size_t at = msl.find(from); at != std::string::npos; at = msl.find(from, at + to.size())) msl.replace(at, from.size(), to);
}

// SPIRV-Cross 300681 emits a PerVertexKHR fragment input as three stage-in
// attributes (locnN, locnN+1, locnN+2), while the vertex stage exports only the
// original location.  Metal rejects that interface at render-pipeline creation.
// The native runtime already supplies Metal barycentrics; keep the generated
// array and use the ordinary interpolated value for all three entries until a
// dedicated per-vertex varying path is available.  This is deliberately a
// narrow MSL post-pass: it only collapses complete _0/_1/_2 user-location
// groups, leaving ordinary varyings and all other stages untouched.
void CollapsePerVertexInputs(std::string& msl) {
    struct Group {
        std::string zero, one, two;
    };
    std::map<std::string, Group> groups;
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin <= msl.size()) {
        const auto end = msl.find('\n', begin);
        lines.push_back(msl.substr(begin, end == std::string::npos ? end : end - begin));
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    for (const auto& line : lines) {
        const auto attr = line.find("[[user(locn");
        if (attr == std::string::npos) continue;
        const auto close = line.find(")]]", attr);
        if (close == std::string::npos) continue;
        const auto number = line.substr(attr + 11, close - (attr + 11));
        if (number.empty() || !std::all_of(number.begin(), number.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) continue;
        const auto before = line.substr(0, attr);
        const auto fieldEnd = before.find_last_not_of(" \t");
        if (fieldEnd == std::string::npos) continue;
        const auto fieldBegin = before.find_last_of(" \t", fieldEnd);
        if (fieldBegin == std::string::npos) continue;
        const auto field = before.substr(fieldBegin + 1, fieldEnd - fieldBegin);
        if (field.rfind("in_", 0) != 0) continue;
        if (field.size() < 3 || field[field.size() - 2] != '_') continue;
        const auto suffix = field.back();
        if (suffix < '0' || suffix > '2') continue;
        const auto location = static_cast<unsigned>(std::stoul(number));
        if (location + (2u - static_cast<unsigned>(suffix - '0')) < location) continue;
        auto& group = groups[field.substr(0, field.size() - 2)];
        if (suffix == '0') group.zero = field;
        if (suffix == '1') group.one = field;
        if (suffix == '2') group.two = field;
    }
    std::vector<std::pair<std::string, std::string>> aliases;
    std::set<std::string> remove;
    for (const auto& [prefix, group] : groups) {
        if (group.zero.empty() || group.one.empty() || group.two.empty()) continue;
        aliases.emplace_back(group.one, group.zero);
        aliases.emplace_back(group.two, group.zero);
        remove.insert(group.one);
        remove.insert(group.two);
    }
    if (aliases.empty()) return;
    std::ostringstream out;
    for (const auto& line : lines) {
        bool skip = false;
        for (const auto& field : remove) {
            const auto attr = line.find("[[user(locn");
            if (attr == std::string::npos) continue;
            const auto before = line.substr(0, attr);
            if (before.find(" " + field + " ") != std::string::npos) {
                skip = true;
                break;
            }
        }
        if (skip) continue;
        std::string rewritten = line;
        for (const auto& [from, to] : aliases) {
            const std::string needle = "in." + from;
            const std::string replacement = "in." + to;
            for (std::size_t at = 0; (at = rewritten.find(needle, at)) != std::string::npos; at += replacement.size()) rewritten.replace(at, needle.size(), replacement);
        }
        out << rewritten << '\n';
    }
    msl = out.str();
}

}  // namespace

std::optional<std::vector<std::uint32_t>> ReadSpirvFile(const std::string& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open " + path;
        return std::nullopt;
    }
    std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (bytes.size() % 4 != 0 || bytes.empty()) {
        error = path + ": size " + std::to_string(bytes.size()) + " is not a non-zero multiple of 4";
        return std::nullopt;
    }
    std::vector<std::uint32_t> words(bytes.size() / 4);
    std::memcpy(words.data(), bytes.data(), bytes.size());
    if (words[0] == 0x03022307u) {  // byte-swapped magic
        for (auto& word : words) word = __builtin_bswap32(word);
    }
    return words;
}

bool ValidateSpirv(std::span<const std::uint32_t> words, const ValidateOptions& options, std::vector<Diagnostic>& diagnostics) {
    bool envOk = false;
    const auto env = ParseEnv(options.targetEnv, envOk);
    if (!envOk) {
        Add(diagnostics, "spirv-val", "unknown SPIR-V target environment '" + options.targetEnv + "'");
        return false;
    }
    spvtools::SpirvTools tools(env);
    if (!tools.IsValid()) {
        Add(diagnostics, "spirv-val", "SPIRV-Tools could not be initialised for " + options.targetEnv);
        return false;
    }
    tools.SetMessageConsumer([&diagnostics](spv_message_level_t level, const char*, const spv_position_t& position, const char* message) {
        const char* severity = level <= SPV_MSG_ERROR ? "error" : level == SPV_MSG_WARNING ? "warning" : "info";
        Add(diagnostics, "spirv-val", std::string(severity) + " at word " + std::to_string(position.index) + ": " + (message ? message : ""));
    });
    spvtools::ValidatorOptions validator;
    validator.SetScalarBlockLayout(options.scalarBlockLayout);
    validator.SetRelaxBlockLayout(options.relaxBlockLayout);
    validator.SetUniformBufferStandardLayout(options.uniformBufferStandardLayout);
    validator.SetWorkgroupScalarBlockLayout(options.workgroupScalarBlockLayout);
    return tools.Validate(words.data(), words.size(), validator);
}

std::optional<std::vector<ParsedMember>> ParseArgumentStruct(const std::string& msl, std::uint32_t set, std::string& error) {
    const std::string header = "struct spvDescriptorSetBuffer" + std::to_string(set);
    std::size_t at = std::string::npos;
    for (std::size_t from = 0; (from = msl.find(header, from)) != std::string::npos; from += header.size()) {
        const auto after = from + header.size();
        if (after < msl.size() && (std::isalnum(static_cast<unsigned char>(msl[after])) || msl[after] == '_')) continue;
        at = from;
        break;
    }
    if (at == std::string::npos) {
        error = "no " + header + " in the MSL output";
        return std::nullopt;
    }
    const auto open = msl.find('{', at);
    const auto close = msl.find("};", open);
    if (open == std::string::npos || close == std::string::npos) {
        error = header + " is not terminated";
        return std::nullopt;
    }
    std::vector<ParsedMember> members;
    std::istringstream body(msl.substr(open + 1, close - open - 1));
    std::string line;
    while (std::getline(body, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        bool alias = false;
        if (line.compare(0, 2, "//") == 0) {
            static const std::string overlapping = "// Overlapping binding:";
            if (line.compare(0, overlapping.size(), overlapping) != 0) continue;  // other comments
            line = Trim(line.substr(overlapping.size()));
            alias = true;
        }
        if (line.back() != ';') {
            error = header + ": unexpected member line '" + line + "'";
            return std::nullopt;
        }
        line.pop_back();
        const auto attribute = line.find("[[id(");
        if (attribute == std::string::npos) {
            error = header + ": member without [[id(n)]]: '" + line + "'";
            return std::nullopt;
        }
        const auto declarator = Trim(line.substr(0, attribute));
        std::size_t nameBegin = declarator.size();
        while (nameBegin > 0 && (std::isalnum(static_cast<unsigned char>(declarator[nameBegin - 1])) || declarator[nameBegin - 1] == '_')) --nameBegin;
        ParsedMember member;
        member.name = declarator.substr(nameBegin);
        member.type = Trim(declarator.substr(0, nameBegin));
        if (member.name.empty() || member.type.empty()) {
            error = header + ": cannot split type and name in '" + line + "'";
            return std::nullopt;
        }
        const auto idBegin = attribute + 5;
        const auto idEnd = line.find(")]]", idBegin);
        if (idEnd == std::string::npos) {
            error = header + ": malformed [[id]] in '" + line + "'";
            return std::nullopt;
        }
        member.id = static_cast<std::uint32_t>(std::stoul(line.substr(idBegin, idEnd - idBegin)));
        // Trailing: more [[...]] attributes and/or [N] array dimensions.
        std::string rest = line.substr(idEnd + 3);
        std::uint32_t count = 1;
        for (std::size_t i = 0; i < rest.size();) {
            if (std::isspace(static_cast<unsigned char>(rest[i]))) { ++i; continue; }
            if (rest.compare(i, 2, "[[") == 0) {
                const auto end = rest.find("]]", i + 2);
                if (end == std::string::npos) break;
                i = end + 2;
                continue;
            }
            if (rest[i] == '[') {
                const auto end = rest.find(']', i);
                if (end == std::string::npos) break;
                count *= static_cast<std::uint32_t>(std::stoul(rest.substr(i + 1, end - i - 1)));
                i = end + 1;
                continue;
            }
            error = header + ": unexpected text after [[id]] in '" + line + "'";
            return std::nullopt;
        }
        std::string element = member.type;
        std::uint32_t dimension = 0;
        while (SplitArrayType(element, element, dimension)) count *= dimension;
        member.count = count;
        member.eightByteElement = IsEightByteElement(element);
        member.alias = alias;
        members.push_back(std::move(member));
    }
    return members;
}

namespace {

// Raw stage structs must agree even when a consumer uses only a subset of the
// producer's exports. Reserve every parameter location and the clip-distance tail.
bool TessellationRecord(std::string& msl, const std::string& name) {
    const auto start = msl.find("struct " + name + "\n{");
    if (start == std::string::npos) return true;
    const auto body = msl.find('{', start) + 1;
    const auto end = msl.find("};", body);
    if (end == std::string::npos) return false;
    std::array<std::string, 33> slots{};
    std::string clip;
    unsigned clipCount = 0;
    std::istringstream lines(msl.substr(body, end - body));
    std::string line;
    const std::regex location(R"(float4 anyps5_loc([0-9]+);)");
    const std::regex clips(R"(spvUnsafeArray<float, ([0-9]+)> gl_ClipDistance;)");
    while (std::getline(lines, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        std::smatch match;
        if (line.rfind("float4 gl_Position", 0) == 0) slots[0] = line;
        else if (std::regex_match(line, match, location)) {
            const auto index = std::stoul(match[1]);
            if (index >= 32) return false;
            slots[index + 1] = line;
        } else if (std::regex_match(line, match, clips)) {
            clipCount = std::stoul(match[1]);
            if (clipCount > 8) return false;
            clip = line;
        } else return false;
    }
    std::string replacement = "\n";
    for (unsigned i = 0; i < slots.size(); ++i)
        replacement += "    " + (slots[i].empty() ? "float4 anyps5_padding" + std::to_string(i) + ";" : slots[i]) + "\n";
    if (!clip.empty()) replacement += "    " + clip + "\n";
    if (clipCount < 8) replacement += "    float anyps5_clip_padding[" + std::to_string(8 - clipCount) + "];\n";
    msl.replace(body, end - body, replacement);
    return true;
}

unsigned TessellationInputPoints(std::span<const std::uint32_t> words) {
    std::map<unsigned, unsigned> constants, pointers, arrays, lengths;
    std::set<unsigned> patches;
    std::vector<std::pair<unsigned, unsigned>> inputs;
    for (std::size_t i = 5; i < words.size();) {
        const auto n = words[i] >> 16;
        const auto* w = words.data() + i;
        if (!n || i + n > words.size()) return 0;
        switch (w[0] & 0xffff) {
            case spv::OpConstant: if (n == 4) constants[w[2]] = w[3]; break;
            case spv::OpTypePointer: pointers[w[1]] = w[3]; break;
            case spv::OpTypeArray: arrays[w[1]] = w[2]; lengths[w[1]] = w[3]; break;
            case spv::OpVariable: if (w[3] == spv::StorageClassInput) inputs.emplace_back(w[2], w[1]); break;
            case spv::OpDecorate: if (w[2] == spv::DecorationPatch) patches.insert(w[1]); break;
        }
        i += n;
    }
    unsigned points = 0;
    for (const auto& [id, pointer] : inputs) {
        if (patches.count(id)) continue;
        const auto type = pointers[pointer];
        if (!arrays.count(type)) continue;
        const auto count = constants[lengths[type]];
        if (points && points != count) return 0;
        points = count;
    }
    return points;
}

}

ShaderResult CompileOneToMsl(std::span<const std::uint32_t> words, const std::string& source, const ValidateOptions& validate, const ConvertOptions& convert) {
    ShaderResult result;
    result.source = source;
    auto& diagnostics = result.diagnostics;

    result.scan = ScanSpirv(words);
    if (!result.scan.wellFormed) {
        Add(diagnostics, "parse", result.scan.error);
        return result;
    }
    if (!ValidateSpirv(words, validate, diagnostics)) return result;
    // Validation succeeded: drop informational messages, keep warnings.
    diagnostics.erase(std::remove_if(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& d) { return d.phase == "spirv-val" && d.message.rfind("info", 0) == 0; }), diagnostics.end());

    // Metal has no double: 64-bit float types become ulong and float64 arithmetic becomes calls
    // into the soft-float library (LowerFloat64.hpp). A module the lowering cannot handle is
    // refused here, before SPIRV-Cross would emit `double`.
    std::vector<std::uint32_t> loweredWords;
    if (UsesFloat64(words)) {
        auto lowering = LowerFloat64(words);
        if (!lowering.error.empty()) {
            Add(diagnostics, "metal-gap", "64-bit float lowering: " + lowering.error, "float64-unlowered");
            return result;
        }
        if (lowering.lowered) {
            loweredWords = std::move(lowering.words);
            result.softF64Functions = std::move(lowering.functions);
            std::vector<Diagnostic> lowered;
            if (!ValidateSpirv(loweredWords, validate, lowered)) {
                for (const auto& d : lowered) Add(diagnostics, "f64-lowering", "lowered module is invalid: " + d.message);
                return result;
            }
            words = loweredWords;
            result.scan = ScanSpirv(words);
            if (!result.scan.wellFormed) {
                Add(diagnostics, "f64-lowering", "lowered module: " + result.scan.error);
                return result;
            }
        }
    }
    if (!result.scan.gaps.empty()) {
        for (const auto& gap : result.scan.gaps) Add(diagnostics, "metal-gap", gap.detail, gap.code);
        return result;
    }
    if (result.scan.entryPoints.size() != 1) {
        Add(diagnostics, "spirv-cross", "expected exactly one entry point, found " + std::to_string(result.scan.entryPoints.size()));
        return result;
    }
    const auto entry = result.scan.entryPoints.front();
    const auto model = static_cast<SpvExecutionModel>(entry.executionModel);
    result.stage = ExecutionModelName(entry.executionModel);
    const bool tessellationMode = convert.tessellationMode || model == SpvExecutionModelTessellationControl || model == SpvExecutionModelTessellationEvaluation;

    SpvcContext ctx;
    if (!ctx.context) {
        Add(diagnostics, "spirv-cross", "cannot create SPIRV-Cross context");
        return result;
    }
    spvc_parsed_ir ir = nullptr;
    if (spvc_context_parse_spirv(ctx.context, words.data(), words.size(), &ir) != SPVC_SUCCESS) {
        Add(diagnostics, "spirv-cross", "parse: " + ctx.Error());
        return result;
    }
    spvc_compiler compiler = nullptr;
    if (spvc_context_create_compiler(ctx.context, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &compiler) != SPVC_SUCCESS) {
        Add(diagnostics, "spirv-cross", "create compiler: " + ctx.Error());
        return result;
    }
    if (spvc_compiler_set_entry_point(compiler, entry.name.c_str(), model) != SPVC_SUCCESS) {
        Add(diagnostics, "spirv-cross", "set entry point: " + ctx.Error());
        return result;
    }

    // Descriptor bindings -> dense [[id]] assignment per set.
    spvc_resources resources = nullptr;
    if (spvc_compiler_create_shader_resources(compiler, &resources) != SPVC_SUCCESS) {
        Add(diagnostics, "spirv-cross", "reflect resources: " + ctx.Error());
        return result;
    }
    std::map<std::pair<std::uint32_t, std::uint32_t>, BindingInfo> bindings;
    std::string error;
    if (tessellationMode) {
        for (const auto type : {SPVC_RESOURCE_TYPE_STAGE_INPUT, SPVC_RESOURCE_TYPE_STAGE_OUTPUT}) {
            const spvc_reflected_resource* list = nullptr;
            size_t count = 0;
            spvc_resources_get_resource_list_for_type(resources, type, &list, &count);
            for (size_t i = 0; i < count; ++i) {
                if (!spvc_compiler_has_decoration(compiler, list[i].id, SpvDecorationLocation)) continue;
                const auto location = spvc_compiler_get_decoration(compiler, list[i].id, SpvDecorationLocation);
                const auto name = "anyps5_loc" + std::to_string(location);
                spvc_compiler_set_name(compiler, list[i].id, name.c_str());
            }
        }
        if (model == SpvExecutionModelTessellationEvaluation) {
            const auto points = TessellationInputPoints(words);
            if (points == 0 || points > 32) {
                Add(diagnostics, "layout", "cannot determine tessellation evaluation control-point count");
                return result;
            }
            // SPIRV-Cross uses this internal mode for both the patch attribute and
            // the raw input stride; TES SPIR-V does not itself declare OutputVertices.
            spvc_compiler_set_execution_mode_with_arguments(compiler, SpvExecutionModeOutputVertices, points, 0, 0);
        }
    }
    auto collect = [&](spvc_resource_type type, BindingKind kind) -> bool {
        const spvc_reflected_resource* list = nullptr;
        size_t count = 0;
        if (spvc_resources_get_resource_list_for_type(resources, type, &list, &count) != SPVC_SUCCESS) {
            error = "resource list: " + ctx.Error();
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            BindingInfo info;
            info.kind = kind;
            info.name = list[i].name ? list[i].name : "";
            info.set = spvc_compiler_get_decoration(compiler, list[i].id, SpvDecorationDescriptorSet);
            info.binding = spvc_compiler_get_decoration(compiler, list[i].id, SpvDecorationBinding);
            const auto typeHandle = spvc_compiler_get_type_handle(compiler, list[i].type_id);
            const auto dims = spvc_type_get_num_array_dimensions(typeHandle);
            for (unsigned d = 0; d < dims; ++d) {
                if (!spvc_type_array_dimension_is_literal(typeHandle, d)) {
                    error = "binding (" + std::to_string(info.set) + "," + std::to_string(info.binding) + ") '" + info.name + "' has a specialisation-constant-sized array; argument-buffer layout needs a literal capacity";
                    return false;
                }
                const auto size = spvc_type_get_array_dimension(typeHandle, d);
                if (size == 0) {
                    error = "binding (" + std::to_string(info.set) + "," + std::to_string(info.binding) + ") '" + info.name + "' is a runtime-sized descriptor array; give it a fixed capacity";
                    return false;
                }
                info.count *= size;
            }
            if (info.set >= MslAbi::MaxDescriptorSets) {
                error = "descriptor set " + std::to_string(info.set) + " exceeds the ABI maximum of " + std::to_string(MslAbi::MaxDescriptorSets - 1);
                return false;
            }
            const auto key = std::make_pair(info.set, info.binding);
            const auto found = bindings.find(key);
            if (found != bindings.end()) {
                if (found->second.kind != info.kind || found->second.count != info.count) {
                    error = "binding (" + std::to_string(info.set) + "," + std::to_string(info.binding) + ") is declared twice with different kinds or sizes";
                    return false;
                }
                continue;  // aliases share the binding
            }
            bindings.emplace(key, info);
        }
        return true;
    };
    if (!collect(SPVC_RESOURCE_TYPE_STORAGE_BUFFER, BindingKind::Buffer) ||
        !collect(SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, BindingKind::UniformBuffer) ||
        !collect(SPVC_RESOURCE_TYPE_SEPARATE_IMAGE, BindingKind::Texture) ||
        !collect(SPVC_RESOURCE_TYPE_STORAGE_IMAGE, BindingKind::StorageTexture) ||
        !collect(SPVC_RESOURCE_TYPE_SEPARATE_SAMPLERS, BindingKind::Sampler) ||
        !collect(SPVC_RESOURCE_TYPE_SAMPLED_IMAGE, BindingKind::CombinedImageSampler)) {
        Add(diagnostics, "layout", error);
        return result;
    }
    for (const auto unsupported : {SPVC_RESOURCE_TYPE_SUBPASS_INPUT, SPVC_RESOURCE_TYPE_ACCELERATION_STRUCTURE, SPVC_RESOURCE_TYPE_ATOMIC_COUNTER}) {
        const spvc_reflected_resource* list = nullptr;
        size_t count = 0;
        spvc_resources_get_resource_list_for_type(resources, unsupported, &list, &count);
        if (count != 0) {
            Add(diagnostics, "layout", "resource type " + std::to_string(static_cast<int>(unsupported)) + " is not part of the AnyPS5 runtime ABI");
            return result;
        }
    }
    std::map<std::uint32_t, std::uint32_t> nextId;
    std::vector<std::uint32_t> setsUsed;
    for (auto& [key, info] : bindings) {
        auto& next = nextId[info.set];
        if (std::find(setsUsed.begin(), setsUsed.end(), info.set) == setsUsed.end()) setsUsed.push_back(info.set);
        info.id = next;
        next += info.Slots();
        spvc_msl_resource_binding_2 binding;
        spvc_msl_resource_binding_init_2(&binding);
        binding.stage = model;
        binding.desc_set = info.set;
        binding.binding = info.binding;
        binding.count = info.count;
        binding.msl_buffer = info.id;
        binding.msl_texture = info.id;
        binding.msl_sampler = info.kind == BindingKind::CombinedImageSampler ? info.id + info.count : info.id;
        if (spvc_compiler_msl_add_resource_binding_2(compiler, &binding) != SPVC_SUCCESS) {
            Add(diagnostics, "spirv-cross", "add resource binding: " + ctx.Error());
            return result;
        }
    }
    for (const auto set : setsUsed) {
        spvc_msl_resource_binding_2 binding;
        spvc_msl_resource_binding_init_2(&binding);
        binding.stage = model;
        binding.desc_set = set;
        binding.binding = SPVC_MSL_ARGUMENT_BUFFER_BINDING;
        binding.count = 1;
        binding.msl_buffer = MslAbi::ArgumentBufferIndex(set);
        if (spvc_compiler_msl_add_resource_binding_2(compiler, &binding) != SPVC_SUCCESS) {
            Add(diagnostics, "spirv-cross", "argument buffer binding: " + ctx.Error());
            return result;
        }
        // SPIRV-Cross puts the buffer-size table (OpArrayLength support) into the argument buffer.
        // Without an explicit id it takes [[id(0)]] and overlaps binding 0, so it gets the slot after
        // the last binding of the set. No member is emitted when the shader needs no sizes.
        spvc_msl_resource_binding_2 sizes;
        spvc_msl_resource_binding_init_2(&sizes);
        sizes.stage = model;
        sizes.desc_set = set;
        sizes.binding = SPVC_MSL_BUFFER_SIZE_BUFFER_BINDING;
        sizes.count = 1;
        sizes.msl_buffer = nextId[set];
        if (spvc_compiler_msl_add_resource_binding_2(compiler, &sizes) != SPVC_SUCCESS) {
            Add(diagnostics, "spirv-cross", "buffer-size binding: " + ctx.Error());
            return result;
        }
    }
    {
        const spvc_reflected_resource* list = nullptr;
        size_t count = 0;
        spvc_resources_get_resource_list_for_type(resources, SPVC_RESOURCE_TYPE_PUSH_CONSTANT, &list, &count);
        if (count > 1) {
            Add(diagnostics, "layout", "more than one push-constant block");
            return result;
        }
        if (count == 1) {
            size_t size = 0;
            const auto typeHandle = spvc_compiler_get_type_handle(compiler, list[0].base_type_id);
            if (spvc_compiler_get_declared_struct_size(compiler, typeHandle, &size) != SPVC_SUCCESS) {
                Add(diagnostics, "layout", "push-constant size: " + ctx.Error());
                return result;
            }
            result.pushConstantBytes = static_cast<std::uint32_t>(size);
            spvc_msl_resource_binding_2 binding;
            spvc_msl_resource_binding_init_2(&binding);
            binding.stage = model;
            binding.desc_set = SPVC_MSL_PUSH_CONSTANT_DESC_SET;
            binding.binding = SPVC_MSL_PUSH_CONSTANT_BINDING;
            binding.count = 1;
            binding.msl_buffer = MslAbi::PushConstantBufferIndex;
            if (spvc_compiler_msl_add_resource_binding_2(compiler, &binding) != SPVC_SUCCESS) {
                Add(diagnostics, "spirv-cross", "push-constant binding: " + ctx.Error());
                return result;
            }
        }
    }

    spvc_compiler_options options = nullptr;
    if (spvc_compiler_create_compiler_options(compiler, &options) != SPVC_SUCCESS) {
        Add(diagnostics, "spirv-cross", "options: " + ctx.Error());
        return result;
    }
    const bool optionsOk =
        SetOption(options, SPVC_COMPILER_OPTION_MSL_VERSION, convert.mslVersion, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_PLATFORM, convert.ios ? SPVC_MSL_PLATFORM_IOS : SPVC_MSL_PLATFORM_MACOS, error) &&
        SetBool(options, SPVC_COMPILER_OPTION_MSL_ARGUMENT_BUFFERS, convert.argumentBuffers, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_ARGUMENT_BUFFERS_TIER, convert.argumentBufferTier >= 2 ? 1u : 0u, error) &&
        SetBool(options, SPVC_COMPILER_OPTION_MSL_FORCE_ACTIVE_ARGUMENT_BUFFER_RESOURCES, true, error) &&
        SetBool(options, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, false, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_BUFFER_SIZE_BUFFER_INDEX, MslAbi::BufferSizeBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_SWIZZLE_BUFFER_INDEX, MslAbi::SwizzleBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_INDIRECT_PARAMS_BUFFER_INDEX, MslAbi::IndirectParamsBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_SHADER_OUTPUT_BUFFER_INDEX, MslAbi::ShaderOutputBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_SHADER_PATCH_OUTPUT_BUFFER_INDEX, MslAbi::PatchOutputBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_SHADER_TESS_FACTOR_OUTPUT_BUFFER_INDEX, MslAbi::TessFactorBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_DYNAMIC_OFFSETS_BUFFER_INDEX, MslAbi::DynamicOffsetsBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_VIEW_MASK_BUFFER_INDEX, MslAbi::ViewMaskBufferIndex, error) &&
        SetOption(options, SPVC_COMPILER_OPTION_MSL_SHADER_INPUT_BUFFER_INDEX, MslAbi::ShaderInputBufferIndex, error) &&
         SetOption(options, SPVC_COMPILER_OPTION_MSL_SHADER_INDEX_BUFFER_INDEX, MslAbi::ShaderIndexBufferIndex, error) &&
         SetOption(options, SPVC_COMPILER_OPTION_MSL_SHADER_PATCH_INPUT_BUFFER_INDEX, MslAbi::PatchInputBufferIndex, error) &&
          SetBool(options, SPVC_COMPILER_OPTION_MSL_MULTI_PATCH_WORKGROUP, tessellationMode && model == SpvExecutionModelTessellationControl, error) &&
          SetBool(options, SPVC_COMPILER_OPTION_MSL_RAW_BUFFER_TESE_INPUT, tessellationMode && model == SpvExecutionModelTessellationEvaluation, error) &&
          SetBool(options, SPVC_COMPILER_OPTION_MSL_VERTEX_FOR_TESSELLATION, tessellationMode && model == SpvExecutionModelVertex, error) &&
         SetOption(options, SPVC_COMPILER_OPTION_MSL_VERTEX_INDEX_TYPE, SPVC_MSL_INDEX_TYPE_UINT32, error) &&
         SetOption(options, SPVC_COMPILER_OPTION_MSL_FIXED_SUBGROUP_SIZE, MslAbi::SubgroupSize, error) &&
        SetBool(options, SPVC_COMPILER_OPTION_MSL_PAD_FRAGMENT_OUTPUT_COMPONENTS, true, error) &&
        // GX-TEX-1DMIP: Metal 1D textures have no mipmaps, so every 1D / 1D-array image (sampled and storage) is
        // declared texture2d / texture2d_array and addressed at y = 0 (fetch) / 0.5 (sample); the runtime binds
        // height-1 2D-array host textures for 1D guest surfaces (GuestImage), which keep the guest's mip chain.
        SetBool(options, SPVC_COMPILER_OPTION_MSL_TEXTURE_1D_AS_2D, true, error) &&
        SetBool(options, SPVC_COMPILER_OPTION_FIXUP_DEPTH_CONVENTION, convert.fixupClipSpaceDepth, error) &&
        spvc_compiler_install_compiler_options(compiler, options) == SPVC_SUCCESS;
    if (!optionsOk) {
        Add(diagnostics, "spirv-cross", error.empty() ? "install options: " + ctx.Error() : error);
        return result;
    }
    if (!convert.entryName.empty()) {
        if (spvc_compiler_rename_entry_point(compiler, entry.name.c_str(), convert.entryName.c_str(), model) != SPVC_SUCCESS) {
            Add(diagnostics, "spirv-cross", "rename entry point: " + ctx.Error());
            return result;
        }
    }
    const char* msl = nullptr;
    if (spvc_compiler_compile(compiler, &msl) != SPVC_SUCCESS || msl == nullptr) {
        Add(diagnostics, "spirv-cross", ctx.Error());
        return result;
    }
    result.msl = msl;
    CollapsePerVertexInputs(result.msl);
    InlineSpirvCrossHelpers(result.msl);
    if (!result.softF64Functions.empty()) {
        std::string spliceError;
        if (!SpliceSoftF64(result.msl, result.softF64Functions, spliceError)) {
            Add(diagnostics, "f64-lowering", spliceError);
            return result;
        }
    }
    const char* cleansed = spvc_compiler_get_cleansed_entry_point_name(compiler, convert.entryName.empty() ? entry.name.c_str() : convert.entryName.c_str(), model);
    result.mslEntry = cleansed ? cleansed : "";
    if (tessellationMode) {
        const bool input = model != SpvExecutionModelVertex;
        const bool output = model != SpvExecutionModelTessellationEvaluation;
        if ((input && !TessellationRecord(result.msl, result.mslEntry + "_in")) ||
            (output && !TessellationRecord(result.msl, result.mslEntry + "_out"))) {
            Add(diagnostics, "layout", "unsupported raw tessellation stage interface");
            return result;
        }
        result.tessellationAbi = MslAbi::TessellationAbiVersion;
        if (model == SpvExecutionModelVertex) {
            const std::string origin = "uint3 spvDispatchBase [[grid_origin]]";
            if (const auto at = result.msl.find(origin); at != std::string::npos)
                result.msl.replace(at, origin.size(), "constant uint3& spvDispatchBase [[buffer(" + std::to_string(MslAbi::IndirectParamsBufferIndex) + ")]]");
        }
    }
    result.needsBufferSizeBuffer = spvc_compiler_msl_needs_buffer_size_buffer(compiler);
    result.needsSwizzleBuffer = spvc_compiler_msl_needs_swizzle_buffer(compiler);
    if (result.needsSwizzleBuffer) {
        Add(diagnostics, "layout", "SPIRV-Cross requested a texture swizzle buffer; the runtime expresses swizzles as texture views, so this is unsupported");
        return result;
    }

    // Function constants (SPIR-V specialisation constants).
    {
        const spvc_specialization_constant* constants = nullptr;
        size_t count = 0;
        spvc_compiler_get_specialization_constants(compiler, &constants, &count);
        for (size_t i = 0; i < count; ++i) {
            FunctionConstant constant;
            constant.constantId = constants[i].constant_id;
            const char* name = spvc_compiler_get_name(compiler, constants[i].id);
            constant.name = name ? name : "";
            const auto handle = spvc_compiler_get_constant_handle(compiler, constants[i].id);
            const auto typeHandle = spvc_compiler_get_type_handle(compiler, spvc_constant_get_type(handle));
            const auto base = spvc_type_get_basetype(typeHandle);
            const auto width = spvc_type_get_bit_width(typeHandle);
            constant.type = BaseTypeName(base, width);
            constant.defaultBits = width == 64 ? spvc_constant_get_scalar_u64(handle, 0, 0) : spvc_constant_get_scalar_u32(handle, 0, 0);
            result.functionConstants.push_back(constant);
        }
        std::sort(result.functionConstants.begin(), result.functionConstants.end(), [](const auto& a, const auto& b) { return a.constantId < b.constantId; });
    }
    if (model == SpvExecutionModelGLCompute || model == SpvExecutionModelMeshEXT || model == SpvExecutionModelTaskEXT) {
        for (unsigned i = 0; i < 3; ++i) result.workgroupSize[i] = spvc_compiler_get_execution_mode_argument_by_index(compiler, SpvExecutionModeLocalSize, i);
    }

    // Argument-buffer layout: parse the emitted structs, check the id/offset identity, join bindings.
    std::sort(setsUsed.begin(), setsUsed.end());
    for (const auto set : setsUsed) {
        std::string parseError;
        const auto members = ParseArgumentStruct(result.msl, set, parseError);
        if (!members) {
            Add(diagnostics, "layout", parseError);
            return result;
        }
        ArgumentBufferLayout layout;
        layout.set = set;
        layout.bufferIndex = MslAbi::ArgumentBufferIndex(set);
        std::uint32_t offset = 0;
        std::uint32_t expectedId = 0;
        for (const auto& member : *members) {
            if (member.alias) {
                // Shares the slots of an earlier member: same [[id]], same element count, 8-byte
                // elements. Anything else would make the reinterpret_cast read the wrong slots.
                const auto base = std::find_if(layout.entries.begin(), layout.entries.end(), [&](const ArgumentEntry& e) { return e.id == member.id; });
                if (base == layout.entries.end() || base->count != member.count || !member.eightByteElement) {
                    Add(diagnostics, "layout", "argument buffer " + std::to_string(set) + " alias '" + member.name + "' [[id(" + std::to_string(member.id) + ")]] does not overlay an earlier member with the same element count");
                    return result;
                }
                base->aliases.push_back(member.name);
                continue;
            }
            if (!member.eightByteElement) {
                Add(diagnostics, "layout", "argument buffer " + std::to_string(set) + " member '" + member.name + "' (" + member.type + ") is not an 8-byte tier-2 element");
                return result;
            }
            if (member.id != expectedId || offset != member.id * MslAbi::ArgumentElementBytes) {
                Add(diagnostics, "layout", "argument buffer " + std::to_string(set) + " member '" + member.name + "' has [[id(" + std::to_string(member.id) + ")]] at byte " + std::to_string(offset) + "; expected dense ids in declaration order");
                return result;
            }
            ArgumentEntry entryOut;
            entryOut.set = set;
            entryOut.name = member.name;
            entryOut.mslType = member.type;
            entryOut.id = member.id;
            entryOut.count = member.count;
            entryOut.byteOffset = offset;
            const BindingInfo* owner = nullptr;
            for (const auto& [key, info] : bindings) {
                if (info.set != set) continue;
                if (member.id >= info.id && member.id < info.id + info.Slots()) owner = &info;
            }
            if (owner) {
                entryOut.binding = owner->binding;
                if (owner->kind == BindingKind::CombinedImageSampler) entryOut.kind = member.id == owner->id ? "texture" : "sampler";
                else entryOut.kind = KindName(owner->kind);
                const auto expectedCount = owner->count;
                const bool start = member.id == owner->id || (owner->kind == BindingKind::CombinedImageSampler && member.id == owner->id + owner->count);
                if (!start || member.count != expectedCount) {
                    Add(diagnostics, "layout", "argument buffer " + std::to_string(set) + " member '" + member.name + "' does not match binding " + std::to_string(owner->binding) + " (count " + std::to_string(member.count) + " vs " + std::to_string(expectedCount) + ")");
                    return result;
                }
            } else if (member.name == "spvBufferSizeConstants") {
                entryOut.kind = "buffer-sizes";
            } else {
                Add(diagnostics, "layout", "argument buffer " + std::to_string(set) + " member '" + member.name + "' belongs to no SPIR-V binding");
                return result;
            }
            offset += member.count * MslAbi::ArgumentElementBytes;
            expectedId = member.id + member.count;
            layout.entries.push_back(entryOut);
        }
        for (const auto& [key, info] : bindings) {
            if (info.set != set) continue;
            const bool present = std::any_of(layout.entries.begin(), layout.entries.end(), [&](const ArgumentEntry& e) { return e.binding && *e.binding == info.binding; });
            if (!present) {
                Add(diagnostics, "layout", "binding (" + std::to_string(set) + "," + std::to_string(info.binding) + ") '" + info.name + "' is missing from the emitted argument buffer");
                return result;
            }
        }
        layout.byteSize = offset;
        result.argumentBuffers.push_back(std::move(layout));
    }
    result.ok = true;
    return result;
}

namespace {

// A second SPIRV-Cross conversion has its own helper structs and entry point. Keep it in
// a namespace when joining it to the ordinary vertex conversion so the two complete MSL
// translations can coexist in one AIR input. Metal exposes the qualified entry name to
// newFunction (for example, anyps5_tess::anyps5_shader_tess).
std::string StripMslPreamble(const std::string& msl) {
    const auto usingLine = msl.find("using namespace metal;");
    if (usingLine == std::string::npos) return msl;
    const auto body = msl.find('\n', usingLine);
    return body == std::string::npos ? std::string{} : msl.substr(body + 1);
}

}

ShaderResult CompileToMsl(std::span<const std::uint32_t> words, const std::string& source, const ValidateOptions& validate, const ConvertOptions& convert) {
    ShaderResult result = CompileOneToMsl(words, source, validate, convert);
    if (!result.ok || convert.tessellationMode) return result;

    if (result.stage != "vertex") return result;

    ConvertOptions tess = convert;
    tess.tessellationMode = true;
    tess.entryName = convert.entryName.empty() ? std::string{} : convert.entryName + "_tess";
    tess.tessellationNamespace = convert.entryName.empty() ? "anyps5_tess" : "anyps5_tess_" + convert.entryName;
    const auto tessResult = CompileOneToMsl(words, source, validate, tess);
    if (!tessResult.ok) {
        // Classic vertex modules remain usable on their own. A tessellation draw checks
        // tessellationEntry and reports the missing AOT capability at the draw boundary.
        return result;
    }
    result.tessellationEntry = tess.tessellationNamespace + "::" + tessResult.mslEntry;
    result.tessellationAbi = tessResult.tessellationAbi;
    result.msl += "\nnamespace " + tess.tessellationNamespace + " {\n" + StripMslPreamble(tessResult.msl) + "\n}\n";

    // Keep the -1..1 depth convention as a second entry point in the same library.
    // The draw state selects it when VK_EXT_depth_clip_control is active; compiling
    // it here avoids a runtime Metal shader compile and keeps the ordinary variant
    // byte-for-byte compatible with existing callers.
    ConvertOptions clip = convert;
    clip.fixupClipSpaceDepth = true;
    clip.tessellationMode = false;
    clip.entryName = convert.entryName.empty() ? std::string{} : convert.entryName + "_clip";
    clip.tessellationNamespace = convert.entryName.empty() ? "anyps5_clip" : "anyps5_clip_" + convert.entryName;
    const auto clipResult = CompileOneToMsl(words, source, validate, clip);
    if (clipResult.ok) {
        result.clipSpaceEntry = clip.tessellationNamespace + "::" + clipResult.mslEntry;
        result.msl += "\nnamespace " + clip.tessellationNamespace + " {\n" + StripMslPreamble(clipResult.msl) + "\n}\n";
    }
    return result;
}

std::string ReflectionJson(const ShaderResult& result) {
    json::Writer w;
    w.BeginObject();
    w.Key("abi_version").Uint(MslAbi::AbiVersion);
    w.Key("source").String(result.source);
    w.Key("ok").Bool(result.ok);
    w.Key("stage").String(result.stage);
    w.Key("msl_entry").String(result.mslEntry);
    w.Key("tessellation_entry").String(result.tessellationEntry);
    w.Key("tessellation_abi").Uint(result.tessellationAbi);
    w.Key("clip_space_entry").String(result.clipSpaceEntry);
    w.Key("msl_version").Uint(MslAbi::MslVersion);
    w.Key("tools").String(ToolVersions());
    w.Key("workgroup_size").BeginArray().Uint(result.workgroupSize[0]).Uint(result.workgroupSize[1]).Uint(result.workgroupSize[2]).EndArray();
    w.Key("push_constants");
    if (result.pushConstantBytes) {
        w.BeginObject().Key("buffer_index").Uint(MslAbi::PushConstantBufferIndex).Key("bytes").Uint(*result.pushConstantBytes).EndObject();
    } else {
        w.Null();
    }
    w.Key("argument_buffers").BeginArray();
    for (const auto& layout : result.argumentBuffers) {
        w.BeginObject();
        w.Key("set").Uint(layout.set);
        w.Key("buffer_index").Uint(layout.bufferIndex);
        w.Key("bytes").Uint(layout.byteSize);
        w.Key("entries").BeginArray();
        for (const auto& entry : layout.entries) {
            w.BeginObject();
            w.Key("binding");
            if (entry.binding) w.Uint(*entry.binding); else w.Null();
            w.Key("kind").String(entry.kind);
            w.Key("name").String(entry.name);
            w.Key("msl_type").String(entry.mslType);
            w.Key("id").Uint(entry.id);
            w.Key("count").Uint(entry.count);
            w.Key("byte_offset").Uint(entry.byteOffset);
            if (!entry.aliases.empty()) {
                w.Key("aliases").BeginArray();
                for (const auto& alias : entry.aliases) w.String(alias);
                w.EndArray();
            }
            w.EndObject();
        }
        w.EndArray();
        w.EndObject();
    }
    w.EndArray();
    w.Key("function_constants").BeginArray();
    for (const auto& constant : result.functionConstants) {
        w.BeginObject().Key("id").Uint(constant.constantId).Key("name").String(constant.name).Key("type").String(constant.type).Key("default_bits").Uint(constant.defaultBits).EndObject();
    }
    w.EndArray();
    // When true, the runtime binds the buffer-size table both inside the argument buffer (member
    // "buffer-sizes") and at buffer_size_buffer_index (SPIRV-Cross also declares it as an argument).
    w.Key("needs_buffer_size_buffer").Bool(result.needsBufferSizeBuffer);
    w.Key("buffer_size_buffer_index").Uint(MslAbi::BufferSizeBufferIndex);
    w.Key("capabilities").BeginArray();
    for (const auto capability : result.scan.capabilities) w.Uint(capability);
    w.EndArray();
    w.Key("diagnostics").BeginArray();
    for (const auto& diagnostic : result.diagnostics) {
        w.BeginObject().Key("phase").String(diagnostic.phase).Key("code").String(diagnostic.code).Key("message").String(diagnostic.message).EndObject();
    }
    w.EndArray();
    w.EndObject();
    return w.Text() + "\n";
}

std::string ToolVersions() {
#if ANYPS5_SPIRV_CROSS_PINNED
    std::string text = std::string("SPIRV-Cross ") + ANYPS5_SPIRV_CROSS_COMMIT + " C API " + std::to_string(SPVC_C_API_VERSION_MAJOR) + "." + std::to_string(SPVC_C_API_VERSION_MINOR) + "." + std::to_string(SPVC_C_API_VERSION_PATCH);
#else
    // Unpinned: name the library's own revision (its timestamp is the build time, so the
    // reflection is not byte-reproducible in this mode anyway).
    std::string text = "SPIRV-Cross (unpinned) C API " + std::to_string(SPVC_C_API_VERSION_MAJOR) + "." + std::to_string(SPVC_C_API_VERSION_MINOR) + "." + std::to_string(SPVC_C_API_VERSION_PATCH);
    const char* revision = spvc_get_commit_revision_and_timestamp();
    if (revision && *revision) text += std::string(" (") + revision + ")";
#endif
    text += "; ";
    text += spvSoftwareVersionString();
    return text;
}

}
