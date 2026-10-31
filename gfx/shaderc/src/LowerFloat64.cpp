// SPDX-License-Identifier: GPL-2.0-only
#include "LowerFloat64.hpp"

#include "softf64/anyps5_softf64.h"

#include <spirv-tools/libspirv.h>
#include <spirv/unified1/GLSL.std.450.h>
// OpToString for diagnostics.
#define SPV_ENABLE_UTILITY_CODE
#include <spirv/unified1/spirv.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <array>
#include <map>
#include <random>
#include <string>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace shaderc {
namespace {

// One instruction with the positions (word offsets) of its <id> operands.
struct Inst {
    std::vector<std::uint32_t> words;
    std::vector<std::uint16_t> idOperands;  // offsets of every id operand, result id included
    std::uint16_t resultOffset = 0;         // 0: no result id
    std::uint16_t typeOffset = 0;           // 0: no result type
    spv::Op Op() const { return static_cast<spv::Op>(words[0] & 0xffffu); }
    std::uint32_t Result() const { return resultOffset ? words[resultOffset] : 0u; }
    std::uint32_t Type() const { return typeOffset ? words[typeOffset] : 0u; }
};

struct Module {
    std::uint32_t header[5] = {};
    std::vector<Inst> insts;
};

bool IsIdOperand(spv_operand_type_t type) {
    switch (type) {
        case SPV_OPERAND_TYPE_ID:
        case SPV_OPERAND_TYPE_TYPE_ID:
        case SPV_OPERAND_TYPE_RESULT_ID:
        case SPV_OPERAND_TYPE_MEMORY_SEMANTICS_ID:
        case SPV_OPERAND_TYPE_SCOPE_ID:
        case SPV_OPERAND_TYPE_OPTIONAL_ID:
            return true;
        default:
            return false;
    }
}

std::optional<Module> Parse(std::span<const std::uint32_t> words, std::string& error) {
    if (words.size() < 5) {
        error = "module shorter than its header";
        return std::nullopt;
    }
    Module module;
    std::copy(words.begin(), words.begin() + 5, module.header);
    spv_context context = spvContextCreate(SPV_ENV_UNIVERSAL_1_6);
    spv_diagnostic diagnostic = nullptr;
    const auto onInst = [](void* user, const spv_parsed_instruction_t* parsed) -> spv_result_t {
        auto* out = static_cast<Module*>(user);
        Inst inst;
        inst.words.assign(parsed->words, parsed->words + parsed->num_words);
        for (std::uint16_t i = 0; i < parsed->num_operands; ++i) {
            const auto& operand = parsed->operands[i];
            if (!IsIdOperand(operand.type)) continue;
            inst.idOperands.push_back(operand.offset);
            if (operand.type == SPV_OPERAND_TYPE_RESULT_ID) inst.resultOffset = operand.offset;
            if (operand.type == SPV_OPERAND_TYPE_TYPE_ID && i == 0 && parsed->type_id != 0) inst.typeOffset = operand.offset;
        }
        out->insts.push_back(std::move(inst));
        return SPV_SUCCESS;
    };
    const spv_result_t result = spvBinaryParse(context, &module, words.data(), words.size(), nullptr, onInst, &diagnostic);
    if (result != SPV_SUCCESS) {
        error = diagnostic && diagnostic->error ? diagnostic->error : "spvBinaryParse failed";
    }
    spvDiagnosticDestroy(diagnostic);
    spvContextDestroy(context);
    if (result != SPV_SUCCESS) return std::nullopt;
    return module;
}

std::vector<std::uint32_t> Serialize(const Module& module) {
    std::vector<std::uint32_t> out(module.header, module.header + 5);
    for (const auto& inst : module.insts) out.insert(out.end(), inst.words.begin(), inst.words.end());
    return out;
}

std::string LiteralString(const std::vector<std::uint32_t>& words, std::size_t first) {
    std::string text;
    for (std::size_t i = first; i < words.size(); ++i) {
        for (int b = 0; b < 4; ++b) {
            const char c = static_cast<char>((words[i] >> (8 * b)) & 0xffu);
            if (c == '\0') return text;
            text.push_back(c);
        }
    }
    return text;
}

std::vector<std::uint32_t> StringWords(const std::string& text) {
    std::vector<std::uint32_t> words((text.size() + 4) / 4, 0u);
    for (std::size_t i = 0; i < text.size(); ++i) words[i / 4] |= static_cast<std::uint32_t>(static_cast<unsigned char>(text[i])) << (8 * (i % 4));
    return words;
}

std::uint32_t WordHeader(spv::Op op, std::size_t count) { return static_cast<std::uint32_t>(count << 16) | static_cast<std::uint32_t>(op); }

// Builds an instruction from a result type / result / id operands / trailing literals.
Inst Make(spv::Op op, std::uint32_t type, std::uint32_t result, std::initializer_list<std::uint32_t> ids, std::initializer_list<std::uint32_t> literals = {}) {
    Inst inst;
    inst.words.push_back(0u);
    if (type) {
        inst.typeOffset = static_cast<std::uint16_t>(inst.words.size());
        inst.idOperands.push_back(inst.typeOffset);
        inst.words.push_back(type);
    }
    if (result) {
        inst.resultOffset = static_cast<std::uint16_t>(inst.words.size());
        inst.idOperands.push_back(inst.resultOffset);
        inst.words.push_back(result);
    }
    for (const auto id : ids) {
        inst.idOperands.push_back(static_cast<std::uint16_t>(inst.words.size()));
        inst.words.push_back(id);
    }
    for (const auto literal : literals) inst.words.push_back(literal);
    inst.words[0] = WordHeader(op, inst.words.size());
    return inst;
}

bool IsTypeDeclaration(spv::Op op) {
    return (op >= spv::OpTypeVoid && op <= spv::OpTypeForwardPointer) || op == spv::OpTypeAccelerationStructureKHR ||
           op == spv::OpTypeRayQueryKHR || op == spv::OpTypeCooperativeMatrixKHR;
}
bool IsConstantOrGlobal(spv::Op op) {
    return op == spv::OpConstantTrue || op == spv::OpConstantFalse || op == spv::OpConstant || op == spv::OpConstantComposite ||
           op == spv::OpConstantSampler || op == spv::OpConstantNull || op == spv::OpSpecConstantTrue || op == spv::OpSpecConstantFalse ||
           op == spv::OpSpecConstant || op == spv::OpSpecConstantComposite || op == spv::OpSpecConstantOp || op == spv::OpVariable ||
           op == spv::OpUndef || op == spv::OpLine || op == spv::OpNoLine || op == spv::OpExtInst;
}
bool IsAnnotation(spv::Op op) {
    return op == spv::OpDecorate || op == spv::OpMemberDecorate || op == spv::OpDecorationGroup || op == spv::OpGroupDecorate ||
           op == spv::OpGroupMemberDecorate || op == spv::OpDecorateId || op == spv::OpDecorateString || op == spv::OpMemberDecorateString;
}
bool IsDebugName(spv::Op op) { return op == spv::OpName || op == spv::OpMemberName; }

// Type declarations that SPIR-V allows to be declared twice (the validator's uniqueness rule).
bool MayRepeat(spv::Op op) {
    return op == spv::OpTypeStruct || op == spv::OpTypeArray || op == spv::OpTypeRuntimeArray || op == spv::OpTypePointer ||
           op == spv::OpTypeForwardPointer || op == spv::OpTypeOpaque;
}

std::string Describe(spv::Op op) {
    const char* name = spv::OpToString(op);
    return name && *name && std::string(name) != "Unknown" ? std::string(name) : "opcode " + std::to_string(static_cast<unsigned>(op));
}

// Kinds of stub parameters / results.
enum class Kind { U64, U32, I32, F32, Bool };

struct StubSignature {
    Kind result;
    std::vector<Kind> params;
};

const std::map<std::string, StubSignature>& Signatures() {
    static const std::map<std::string, StubSignature> table = [] {
        std::map<std::string, StubSignature> t;
        for (const char* name : {"add", "sub", "mul", "div", "min", "max"}) t[name] = {Kind::U64, {Kind::U64, Kind::U64}};
        for (const char* name : {"fma", "clamp"}) t[name] = {Kind::U64, {Kind::U64, Kind::U64, Kind::U64}};
        for (const char* name : {"neg", "abs", "sign", "trunc", "floor", "ceil", "round", "roundeven", "fract", "sqrt", "rcp", "rsq", "frexp_mant"})
            t[name] = {Kind::U64, {Kind::U64}};
        for (const char* name : {"oeq", "one", "olt", "ole", "ogt", "oge", "ueq", "une", "ult", "ule", "ugt", "uge", "ord", "uno"})
            t[name] = {Kind::Bool, {Kind::U64, Kind::U64}};
        t["isnan"] = {Kind::Bool, {Kind::U64}};
        t["isinf"] = {Kind::Bool, {Kind::U64}};
        t["ldexp"] = {Kind::U64, {Kind::U64, Kind::I32}};
        t["frexp_exp"] = {Kind::I32, {Kind::U64}};
        t["from_f32"] = {Kind::U64, {Kind::F32}};
        t["to_f32"] = {Kind::F32, {Kind::U64}};
        t["from_u32"] = {Kind::U64, {Kind::U32}};
        t["from_i32"] = {Kind::U64, {Kind::U32}};
        t["from_u64"] = {Kind::U64, {Kind::U64}};
        t["from_i64"] = {Kind::U64, {Kind::U64}};
        t["to_u32"] = {Kind::U32, {Kind::U64}};
        t["to_i32"] = {Kind::U32, {Kind::U64}};
        t["to_u64"] = {Kind::U64, {Kind::U64}};
        t["to_i64"] = {Kind::U64, {Kind::U64}};
        t["interp_f16"] = {Kind::U32, {Kind::U32, Kind::U32, Kind::U32}};
        return t;
    }();
    return table;
}

struct TypeInfo {
    spv::Op op = spv::OpNop;
    std::uint32_t width = 0;       // int/float
    bool isSigned = false;         // int
    std::uint32_t component = 0;   // vector/matrix component type, pointer pointee
    std::uint32_t count = 0;       // vector size
    std::vector<std::uint32_t> members;  // struct
};

class Lowerer {
public:
    explicit Lowerer(Module module) : m_(std::move(module)) {}

    Float64Lowering Run();

private:
    Module m_;
    std::uint32_t bound_ = 0;
    std::unordered_map<std::uint32_t, TypeInfo> types_;
    std::unordered_map<std::uint32_t, std::uint32_t> typeOf_;  // value id -> type id
    std::uint32_t f64_ = 0;
    std::uint32_t glsl_ = 0;  // GLSL.std.450 import
    // Scalar types used by the stubs (existing or new).
    std::uint32_t u64_ = 0, u32_ = 0, i32_ = 0, f32_ = 0, bool_ = 0;
    std::vector<Inst> newGlobals_;
    std::map<std::string, std::uint32_t> stubs_;  // name -> function id
    std::unordered_set<std::uint32_t> rewritten_; // result ids now produced by calls / bitcasts
    std::string error_;

    std::uint32_t NewId() { return bound_++; }
    bool IsF64(std::uint32_t type) const { return type != 0 && type == f64_; }
    bool ContainsF64(std::uint32_t type, int depth = 0) const {
        if (type == 0 || depth > 16) return false;
        if (type == f64_) return true;
        const auto found = types_.find(type);
        if (found == types_.end()) return false;
        const auto& info = found->second;
        if (info.op == spv::OpTypeVector || info.op == spv::OpTypeMatrix) return ContainsF64(info.component, depth + 1);
        return false;
    }
    // Integer view of a type: the 64-bit float type counts as the ulong it becomes.
    std::optional<TypeInfo> IntInfo(std::uint32_t type) const {
        if (type == f64_) return TypeInfo{spv::OpTypeInt, 64, false, 0, 0, {}};
        const auto found = types_.find(type);
        if (found == types_.end() || found->second.op != spv::OpTypeInt) return std::nullopt;
        return found->second;
    }
    // Same type once double has become ulong.
    bool SameAfterLowering(std::uint32_t a, std::uint32_t b) const {
        if (a == b) return true;
        const auto x = IntInfo(a), y = IntInfo(b);
        return x && y && x->width == 64 && y->width == 64 && !x->isSigned && !y->isSigned;
    }
    std::uint32_t ScalarType(spv::Op op, std::uint32_t width, bool isSigned) {
        for (const auto& [id, info] : types_) {
            if (info.op == op && (op == spv::OpTypeBool || info.width == width) && (op != spv::OpTypeInt || info.isSigned == isSigned)) return id;
        }
        const std::uint32_t id = NewId();
        if (op == spv::OpTypeBool) newGlobals_.push_back(Make(op, 0, id, {}));
        else if (op == spv::OpTypeInt) newGlobals_.push_back(Make(op, 0, id, {}, {width, isSigned ? 1u : 0u}));
        else newGlobals_.push_back(Make(op, 0, id, {}, {width}));
        TypeInfo info;
        info.op = op;
        info.width = width;
        info.isSigned = isSigned;
        types_[id] = info;
        return id;
    }
    std::uint32_t KindType(Kind kind) const {
        switch (kind) {
            case Kind::U64: return u64_;
            case Kind::U32: return u32_;
            case Kind::I32: return i32_;
            case Kind::F32: return f32_;
            case Kind::Bool: return bool_;
        }
        return 0;
    }
    std::uint32_t Stub(const std::string& op) {
        const std::string name = std::string(SoftF64Prefix) + op;
        const auto found = stubs_.find(name);
        if (found != stubs_.end()) return found->second;
        const std::uint32_t id = NewId();
        stubs_[name] = id;
        return id;
    }
    // Converts `value` (of type `from`) to the stub kind's type, appending instructions to out.
    std::optional<std::uint32_t> Coerce(std::uint32_t value, std::uint32_t from, Kind kind, std::vector<Inst>& out) {
        const std::uint32_t to = KindType(kind);
        if (SameAfterLowering(from, to)) return value;
        const auto f = IntInfo(from);
        const auto t = IntInfo(to);
        if (!f || !t) return std::nullopt;
        const std::uint32_t id = NewId();
        if (f->width == t->width) {
            out.push_back(Make(spv::OpBitcast, to, id, {value}));
        } else if (f->width < t->width) {
            out.push_back(Make(f->isSigned || kind == Kind::I32 ? spv::OpSConvert : spv::OpUConvert, to, id, {value}));
        } else {
            return std::nullopt;
        }
        typeOf_[id] = to;
        return id;
    }
    // Emits result = stub(args...) with the stub's result coerced to `resultType` under id `result`.
    bool Call(const std::string& op, std::uint32_t resultType, std::uint32_t result, std::vector<std::uint32_t> args, std::vector<Inst>& out) {
        const auto& sig = Signatures().at(op);
        if (sig.params.size() != args.size()) {
            error_ = "internal: wrong argument count for " + op;
            return false;
        }
        std::vector<std::uint32_t> converted;
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto c = Coerce(args[i], typeOf_[args[i]], sig.params[i], out);
            if (!c) {
                error_ = "operand " + std::to_string(i) + " of " + op + " has an unsupported type";
                return false;
            }
            converted.push_back(*c);
        }
        const std::uint32_t function = Stub(op);
        const std::uint32_t stubResult = KindType(sig.result);
        const bool direct = SameAfterLowering(resultType, stubResult);
        const std::uint32_t callId = direct ? result : NewId();
        Inst call;
        call.words = {0u, direct ? resultType : stubResult, callId, function};
        call.typeOffset = 1;
        call.resultOffset = 2;
        call.idOperands = {1, 2, 3};
        for (const auto a : converted) {
            call.idOperands.push_back(static_cast<std::uint16_t>(call.words.size()));
            call.words.push_back(a);
        }
        call.words[0] = WordHeader(spv::OpFunctionCall, call.words.size());
        out.push_back(std::move(call));
        typeOf_[callId] = direct ? resultType : stubResult;
        if (!direct) {
            const auto r = IntInfo(resultType);
            const auto s = IntInfo(stubResult);
            if (!r || !s) {
                error_ = op + " result type is not supported";
                return false;
            }
            if (r->width == s->width) out.push_back(Make(spv::OpBitcast, resultType, result, {callId}));
            else if (r->width < s->width) out.push_back(Make(spv::OpUConvert, resultType, result, {callId}));
            else out.push_back(Make(r->isSigned ? spv::OpSConvert : spv::OpUConvert, resultType, result, {callId}));
        }
        rewritten_.insert(result);
        return true;
    }

    std::uint32_t FastInterpolate();
    bool RewriteBody(const Inst& inst, std::vector<Inst>& out);
    bool RewriteExtInst(const Inst& inst, std::vector<Inst>& out);
    void Canonicalize();
};

bool Lowerer::RewriteExtInst(const Inst& inst, std::vector<Inst>& out) {
    const auto& w = inst.words;
    const std::uint32_t type = w[1], result = w[2];
    if (w[3] != glsl_) {
        error_ = "extended instruction from a set other than GLSL.std.450 on a 64-bit float";
        return false;
    }
    const auto op = static_cast<GLSLstd450>(w[4]);
    std::vector<std::uint32_t> args(w.begin() + 5, w.end());
    const auto unary = [&](const char* name) { return args.size() == 1 && Call(name, type, result, args, out); };
    const auto binary = [&](const char* name) { return args.size() == 2 && Call(name, type, result, args, out); };
    if (!IsF64(type) && !(op == GLSLstd450FrexpStruct || op == GLSLstd450UnpackDouble2x32)) {
        error_ = "GLSL.std.450 instruction " + std::to_string(static_cast<unsigned>(op)) + " on a 64-bit vector or with an unsupported result";
        return false;
    }
    switch (op) {
        case GLSLstd450FAbs: return unary("abs");
        case GLSLstd450FSign: return unary("sign");
        case GLSLstd450Round: return unary("round");
        case GLSLstd450RoundEven: return unary("roundeven");
        case GLSLstd450Trunc: return unary("trunc");
        case GLSLstd450Floor: return unary("floor");
        case GLSLstd450Ceil: return unary("ceil");
        case GLSLstd450Fract: return unary("fract");
        case GLSLstd450Sqrt: return unary("sqrt");
        case GLSLstd450InverseSqrt: return unary("rsq");
        case GLSLstd450FMin:
        case GLSLstd450NMin: return binary("min");
        case GLSLstd450FMax:
        case GLSLstd450NMax: return binary("max");
        case GLSLstd450FClamp:
        case GLSLstd450NClamp: return args.size() == 3 && Call("clamp", type, result, args, out);
        case GLSLstd450Fma: return args.size() == 3 && Call("fma", type, result, args, out);
        case GLSLstd450Ldexp: return binary("ldexp");
        case GLSLstd450Frexp: {
            if (args.size() != 2) return false;
            const std::uint32_t pointer = args[1];
            const auto pointerType = types_.find(typeOf_[pointer]);
            if (pointerType == types_.end() || pointerType->second.op != spv::OpTypePointer) {
                error_ = "Frexp exponent operand is not a pointer";
                return false;
            }
            const std::uint32_t expType = pointerType->second.component;
            const std::uint32_t exp = NewId();
            if (!Call("frexp_mant", type, result, {args[0]}, out)) return false;
            if (!Call("frexp_exp", expType, exp, {args[0]}, out)) return false;
            out.push_back(Make(spv::OpStore, 0, 0, {pointer, exp}));
            return true;
        }
        case GLSLstd450FrexpStruct: {
            const auto structType = types_.find(type);
            if (args.size() != 1 || structType == types_.end() || structType->second.op != spv::OpTypeStruct || structType->second.members.size() != 2 ||
                !IsF64(structType->second.members[0])) {
                error_ = "FrexpStruct result is not { double, int }";
                return false;
            }
            const std::uint32_t mant = NewId(), exp = NewId();
            if (!Call("frexp_mant", structType->second.members[0], mant, {args[0]}, out)) return false;
            if (!Call("frexp_exp", structType->second.members[1], exp, {args[0]}, out)) return false;
            out.push_back(Make(spv::OpCompositeConstruct, type, result, {mant, exp}));
            rewritten_.insert(result);
            return true;
        }
        case GLSLstd450PackDouble2x32:
        case GLSLstd450UnpackDouble2x32:
            if (args.size() != 1) return false;
            out.push_back(Make(spv::OpBitcast, type, result, {args[0]}));
            rewritten_.insert(result);
            return true;
        default:
            error_ = "GLSL.std.450 instruction " + std::to_string(static_cast<unsigned>(op)) + " on a 64-bit float is not lowered";
            return false;
    }
}

bool Lowerer::RewriteBody(const Inst& inst, std::vector<Inst>& out) {
    const spv::Op op = inst.Op();
    const auto& w = inst.words;
    const std::uint32_t type = inst.Type();
    bool touches = ContainsF64(type);
    for (const auto offset : inst.idOperands) {
        if (offset == inst.typeOffset || offset == inst.resultOffset) continue;
        if (ContainsF64(typeOf_[w[offset]])) touches = true;
    }
    if (!touches) {
        out.push_back(inst);
        return true;
    }
    const auto operand = [&](std::size_t index) { return w[3 + index]; };  // after type and result
    const std::uint32_t result = inst.Result();
    const bool scalar = IsF64(type);
    // Scalar-only rewrites: a 64-bit vector here means an op AnyPS5 never emits; refuse it.
    const auto scalarOperands = [&]() {
        for (std::size_t i = 3; i < w.size(); ++i) {
            const std::uint32_t t = typeOf_[w[i]];
            if (ContainsF64(t) && !IsF64(t)) return false;
        }
        return !(ContainsF64(type) && !IsF64(type));
    };
    const auto refuse = [&](const std::string& why) {
        error_ = Describe(op) + " " + why;
        return false;
    };
    switch (op) {
        // Type-agnostic: the 64-bit integer that replaces the double behaves the same.
        case spv::OpSelect:
        case spv::OpPhi:
        case spv::OpCopyObject:
        case spv::OpCompositeConstruct:
        case spv::OpCompositeExtract:
        case spv::OpCompositeInsert:
        case spv::OpVectorShuffle:
        case spv::OpLoad:
        case spv::OpStore:
        case spv::OpVariable:
        case spv::OpUndef:
        case spv::OpFunction:
        case spv::OpFunctionParameter:
        case spv::OpFunctionCall:
        case spv::OpReturnValue:
        case spv::OpConstant:
        case spv::OpConstantComposite:
        case spv::OpConstantNull:
            out.push_back(inst);
            return true;
        case spv::OpBitcast: {
            // double <-> uint2 / long stays a bitcast; double <-> ulong becomes a copy.
            const std::uint32_t from = typeOf_[operand(0)];
            if (SameAfterLowering(from, type)) {
                out.push_back(Make(spv::OpCopyObject, type, result, {operand(0)}));
                rewritten_.insert(result);
                return true;
            }
            if (!scalarOperands()) return refuse("on 64-bit float vectors is not lowered");
            out.push_back(inst);
            rewritten_.insert(result);
            return true;
        }
        case spv::OpFAdd: return scalar && scalarOperands() ? Call("add", type, result, {operand(0), operand(1)}, out) : refuse("on a 64-bit float vector is not lowered");
        case spv::OpFSub: return scalar && scalarOperands() ? Call("sub", type, result, {operand(0), operand(1)}, out) : refuse("on a 64-bit float vector is not lowered");
        case spv::OpFMul: return scalar && scalarOperands() ? Call("mul", type, result, {operand(0), operand(1)}, out) : refuse("on a 64-bit float vector is not lowered");
        case spv::OpFDiv: return scalar && scalarOperands() ? Call("div", type, result, {operand(0), operand(1)}, out) : refuse("on a 64-bit float vector is not lowered");
        case spv::OpFNegate: return scalar && scalarOperands() ? Call("neg", type, result, {operand(0)}, out) : refuse("on a 64-bit float vector is not lowered");
        case spv::OpFOrdEqual:
        case spv::OpFOrdNotEqual:
        case spv::OpFOrdLessThan:
        case spv::OpFOrdLessThanEqual:
        case spv::OpFOrdGreaterThan:
        case spv::OpFOrdGreaterThanEqual:
        case spv::OpFUnordEqual:
        case spv::OpFUnordNotEqual:
        case spv::OpFUnordLessThan:
        case spv::OpFUnordLessThanEqual:
        case spv::OpFUnordGreaterThan:
        case spv::OpFUnordGreaterThanEqual:
        case spv::OpOrdered:
        case spv::OpUnordered: {
            if (!scalarOperands() || type != bool_) return refuse("on 64-bit float vectors is not lowered");
            static const std::map<spv::Op, const char*> names = {
                {spv::OpFOrdEqual, "oeq"}, {spv::OpFOrdNotEqual, "one"}, {spv::OpFOrdLessThan, "olt"}, {spv::OpFOrdLessThanEqual, "ole"},
                {spv::OpFOrdGreaterThan, "ogt"}, {spv::OpFOrdGreaterThanEqual, "oge"}, {spv::OpFUnordEqual, "ueq"}, {spv::OpFUnordNotEqual, "une"},
                {spv::OpFUnordLessThan, "ult"}, {spv::OpFUnordLessThanEqual, "ule"}, {spv::OpFUnordGreaterThan, "ugt"},
                {spv::OpFUnordGreaterThanEqual, "uge"}, {spv::OpOrdered, "ord"}, {spv::OpUnordered, "uno"}};
            return Call(names.at(op), type, result, {operand(0), operand(1)}, out);
        }
        case spv::OpIsNan:
        case spv::OpIsInf:
            if (!scalarOperands() || type != bool_) return refuse("on 64-bit float vectors is not lowered");
            return Call(op == spv::OpIsNan ? "isnan" : "isinf", type, result, {operand(0)}, out);
        case spv::OpFConvert: {
            if (!scalarOperands()) return refuse("on 64-bit float vectors is not lowered");
            const std::uint32_t from = typeOf_[operand(0)];
            const auto& fromInfo = types_[from];
            const auto& toInfo = types_[type];
            if (scalar && fromInfo.op == spv::OpTypeFloat && fromInfo.width == 32) return Call("from_f32", type, result, {operand(0)}, out);
            if (scalar && fromInfo.op == spv::OpTypeFloat && fromInfo.width == 16) {
                const std::uint32_t widened = NewId();
                out.push_back(Make(spv::OpFConvert, f32_, widened, {operand(0)}));
                typeOf_[widened] = f32_;
                return Call("from_f32", type, result, {widened}, out);
            }
            if (IsF64(from) && toInfo.op == spv::OpTypeFloat && toInfo.width == 32) return Call("to_f32", type, result, {operand(0)}, out);
            return refuse("between a 64-bit float and a " + std::to_string(IsF64(from) ? toInfo.width : fromInfo.width) + "-bit float is not lowered");
        }
        case spv::OpConvertSToF:
        case spv::OpConvertUToF: {
            if (!scalar || !scalarOperands()) return refuse("to a 64-bit float vector is not lowered");
            const auto& fromInfo = types_[typeOf_[operand(0)]];
            const bool isSigned = op == spv::OpConvertSToF;
            if (fromInfo.op != spv::OpTypeInt) return refuse("from a non-integer");
            if (fromInfo.width == 64) return Call(isSigned ? "from_i64" : "from_u64", type, result, {operand(0)}, out);
            if (fromInfo.width == 32) return Call(isSigned ? "from_i32" : "from_u32", type, result, {operand(0)}, out);
            // 8/16-bit sources: extend to 32 bits with the conversion's signedness first.
            const std::uint32_t widened = NewId();
            out.push_back(Make(isSigned ? spv::OpSConvert : spv::OpUConvert, u32_, widened, {operand(0)}));
            typeOf_[widened] = u32_;
            return Call(isSigned ? "from_i32" : "from_u32", type, result, {widened}, out);
        }
        case spv::OpConvertFToS:
        case spv::OpConvertFToU: {
            if (!scalarOperands()) return refuse("from a 64-bit float vector is not lowered");
            const auto& toInfo = types_[type];
            const bool isSigned = op == spv::OpConvertFToS;
            if (toInfo.op != spv::OpTypeInt || toInfo.count != 0) return refuse("to a non-scalar integer");
            if (toInfo.width == 64) return Call(isSigned ? "to_i64" : "to_u64", type, result, {operand(0)}, out);
            return Call(isSigned ? "to_i32" : "to_u32", type, result, {operand(0)}, out);
        }
        case spv::OpExtInst:
            return RewriteExtInst(inst, out);
        default:
            return refuse("on a 64-bit float is not lowered (Metal has no double)");
    }
}

// Replaces the 64-bit float type with a 64-bit unsigned integer and removes the duplicate type
// declarations this creates.
void Lowerer::Canonicalize() {
    std::unordered_map<std::uint32_t, std::uint32_t> remap;
    // The first of {OpTypeFloat 64, OpTypeInt 64 0} in the stream becomes OpTypeInt 64 0; the
    // other one is folded into it (so no use precedes its declaration).
    std::optional<std::size_t> firstIndex;
    std::uint32_t canonical = 0;
    std::vector<std::size_t> others;
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        const auto& inst = m_.insts[i];
        const bool isF64 = inst.Op() == spv::OpTypeFloat && inst.words[2] == 64u;
        const bool isU64 = inst.Op() == spv::OpTypeInt && inst.words[2] == 64u && inst.words[3] == 0u;
        if (!isF64 && !isU64) continue;
        if (!firstIndex) {
            firstIndex = i;
            canonical = inst.Result();
        } else {
            others.push_back(i);
            remap[inst.Result()] = canonical;
        }
    }
    if (firstIndex) m_.insts[*firstIndex] = Make(spv::OpTypeInt, 0, canonical, {}, {64u, 0u});
    std::set<std::size_t> dropped(others.begin(), others.end());

    const auto mapId = [&](std::uint32_t id) {
        for (int guard = 0; guard < 64; ++guard) {
            const auto found = remap.find(id);
            if (found == remap.end()) return id;
            id = found->second;
        }
        return id;
    };
    // Deduplicate non-repeatable type declarations, in stream order.
    std::map<std::vector<std::uint32_t>, std::uint32_t> seen;
    std::unordered_set<std::uint32_t> removedIds;
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        if (dropped.count(i)) {
            removedIds.insert(m_.insts[i].Result());
            continue;
        }
        auto& inst = m_.insts[i];
        for (const auto offset : inst.idOperands) {
            if (offset != inst.resultOffset) inst.words[offset] = mapId(inst.words[offset]);
        }
        if (!IsTypeDeclaration(inst.Op()) || MayRepeat(inst.Op())) continue;
        std::vector<std::uint32_t> key;
        key.push_back(inst.words[0]);
        for (std::size_t k = 1; k < inst.words.size(); ++k) {
            if (k != inst.resultOffset) key.push_back(inst.words[k]);
        }
        const auto [it, inserted] = seen.emplace(key, inst.Result());
        if (!inserted) {
            remap[inst.Result()] = it->second;
            removedIds.insert(inst.Result());
            dropped.insert(i);
        }
    }
    // Second pass: ids remapped late (dedup) are used only after their declaration; names and
    // decorations of removed declarations go away.
    std::vector<Inst> kept;
    kept.reserve(m_.insts.size());
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        if (dropped.count(i)) continue;
        auto& inst = m_.insts[i];
        if ((IsDebugName(inst.Op()) || IsAnnotation(inst.Op())) && inst.words.size() > 1 && removedIds.count(inst.words[1])) continue;
        for (const auto offset : inst.idOperands) {
            if (offset != inst.resultOffset) inst.words[offset] = mapId(inst.words[offset]);
        }
        kept.push_back(std::move(inst));
    }
    m_.insts = std::move(kept);
}


// ---------------------------------------------------------------------------------------------------------------
// FastInterpolate: the recompiler (SpirvAluEmitterFloat64.cpp, Interpolate) emulates the exactly rounded f32 fma that
// v_fma_mixlo/hi_f16 and v_interp_p2_f16 perform in binary64: the three f32 operands are widened, multiplied, added with
// round-to-odd (TwoSum), rounded to 10 fraction bits with the add-magic trick (step >= 2^-24: the "SMax x 999" anchor),
// clamped to 65536 and narrowed back to the f32 bit pattern, with a table of NaN/Inf special cases. Lowered to soft
// binary64 that is ~230 SPIR-V instructions and ~hundreds of integer soft-float calls per guest instruction (a
// 4K fullscreen pixel shader with 80 of them took 530 ms per frame on an M5). The same function of three f32 values has an
// exact f32-only implementation (anyps5_sf64_interp_f16 in the soft-f64 header: fma product error + TwoSum + round-to-odd).
//
// The pass finds each instance structurally (anchor -> root f32 bitcast -> backward cone), then *proves it numerically*:
// the cone is interpreted on the build host with random + special operands and must equal the library function on every
// trial under some assignment of the cone's f32 inputs to (delta, coordinate, base). Anything that does not match (other
// rounding modes, a different emitter version) is left alone and keeps going through the soft-f64 path.
// ---------------------------------------------------------------------------------------------------------------
namespace {

enum class VKind { Bool, U32, I32, F32, F64, V2U32, Other };

struct FastCone {
    std::vector<std::size_t> insts;        // module indices, ascending
    std::vector<std::uint32_t> inputs;     // distinct f32 value ids, order of first use
    std::vector<std::uint32_t> constants;  // distinct module-level f32 constants used by the cone, order of first use
    std::string fingerprint;
};

}  // namespace

std::uint32_t Lowerer::FastInterpolate() {
    if (std::getenv("ANYPS5_NO_F64_FAST") != nullptr || glsl_ == 0 || f64_ == 0) return 0;
    std::size_t firstFunction = m_.insts.size();
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        if (m_.insts[i].Op() == spv::OpFunction) {
            firstFunction = i;
            break;
        }
    }
    // 32-bit int constants equal to 999 (the smallest-step operand of the half-precision rounding).
    std::unordered_set<std::uint32_t> c999;
    for (std::size_t i = 0; i < firstFunction; ++i) {
        const auto& inst = m_.insts[i];
        if (inst.Op() != spv::OpConstant || inst.words.size() != 4 || inst.words[3] != 999u) continue;
        const auto t = types_.find(inst.Type());
        if (t != types_.end() && t->second.op == spv::OpTypeInt && t->second.width == 32) c999.insert(inst.Result());
    }
    if (c999.empty()) return 0;

    std::unordered_map<std::uint32_t, std::size_t> def;
    std::unordered_map<std::uint32_t, std::vector<std::size_t>> users;
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        const auto& inst = m_.insts[i];
        if (inst.Result()) def[inst.Result()] = i;
        if (i < firstFunction) continue;
        for (const auto offset : inst.idOperands) {
            if (offset == inst.typeOffset || offset == inst.resultOffset) continue;
            users[inst.words[offset]].push_back(i);
        }
    }

    const auto kindOf = [&](std::uint32_t type) {
        if (type == f64_) return VKind::F64;
        const auto t = types_.find(type);
        if (t == types_.end()) return VKind::Other;
        const auto& info = t->second;
        if (info.op == spv::OpTypeBool) return VKind::Bool;
        if (info.op == spv::OpTypeFloat && info.width == 32) return VKind::F32;
        if (info.op == spv::OpTypeInt && info.width == 32) return info.isSigned ? VKind::I32 : VKind::U32;
        if (info.op == spv::OpTypeVector && info.count == 2) {
            const auto c = types_.find(info.component);
            if (c != types_.end() && c->second.op == spv::OpTypeInt && c->second.width == 32 && !c->second.isSigned) return VKind::V2U32;
        }
        return VKind::Other;
    };
    // Raw bits of a module-level constant (v2uint packs lo | hi << 32, the layout of the double it bitcasts to).
    const std::function<std::optional<std::uint64_t>(std::uint32_t, int)> constantBits = [&](std::uint32_t id, int depth) -> std::optional<std::uint64_t> {
        const auto f = def.find(id);
        if (f == def.end() || f->second >= firstFunction || depth > 4) return std::nullopt;
        const auto& inst = m_.insts[f->second];
        const auto& w = inst.words;
        switch (inst.Op()) {
            case spv::OpConstantTrue: return 1u;
            case spv::OpConstantFalse:
            case spv::OpConstantNull: return 0u;
            case spv::OpConstant:
                if (w.size() == 4) return w[3];
                if (w.size() == 5) return static_cast<std::uint64_t>(w[3]) | (static_cast<std::uint64_t>(w[4]) << 32);
                return std::nullopt;
            case spv::OpConstantComposite: {
                if (w.size() != 5 || kindOf(inst.Type()) != VKind::V2U32) return std::nullopt;
                const auto lo = constantBits(w[3], depth + 1), hi = constantBits(w[4], depth + 1);
                if (!lo || !hi) return std::nullopt;
                return (*lo & 0xffffffffu) | (*hi << 32);
            }
            default: return std::nullopt;
        }
    };
    const auto whitelisted = [&](const Inst& inst) {
        switch (inst.Op()) {
            case spv::OpBitcast: case spv::OpConvertUToF: case spv::OpConvertFToU:
            case spv::OpFMul: case spv::OpFAdd: case spv::OpFSub: case spv::OpFUnordNotEqual:
            case spv::OpSelect: case spv::OpCompositeConstruct: case spv::OpCompositeExtract:
            case spv::OpIAdd: case spv::OpISub: case spv::OpIEqual: case spv::OpINotEqual:
            case spv::OpULessThan: case spv::OpUGreaterThan: case spv::OpULessThanEqual: case spv::OpUGreaterThanEqual:
            case spv::OpShiftLeftLogical: case spv::OpShiftRightLogical:
            case spv::OpBitwiseAnd: case spv::OpBitwiseOr: case spv::OpBitwiseXor:
            case spv::OpLogicalAnd: case spv::OpLogicalOr: case spv::OpLogicalNot:
                return true;
            case spv::OpExtInst: {
                if (inst.words.size() < 5 || inst.words[3] != glsl_) return false;
                const auto op = inst.words[4];
                return op == GLSLstd450SMax || op == GLSLstd450SMin || op == GLSLstd450UMax || op == GLSLstd450UMin;
            }
            default: return false;
        }
    };
    const auto operandsOf = [&](const Inst& inst) {
        std::vector<std::uint32_t> ids;
        for (const auto offset : inst.idOperands) {
            if (offset == inst.typeOffset || offset == inst.resultOffset) continue;
            if (inst.Op() == spv::OpExtInst && offset == 3) continue;  // the instruction-set id
            ids.push_back(inst.words[offset]);
        }
        return ids;
    };

    // Backward cone of `start`; fails when it leaves the pure subgraph (loads, calls, phis, ...).
    const auto buildCone = [&](std::uint32_t start, std::size_t anchorIndex) -> std::optional<FastCone> {
        FastCone cone;
        std::set<std::size_t> members;
        std::vector<std::uint32_t> stack{start};
        std::unordered_set<std::uint32_t> inputSet, visited, constantSet;
        while (!stack.empty()) {
            const std::uint32_t id = stack.back();
            stack.pop_back();
            if (!visited.insert(id).second) continue;
            const auto f = def.find(id);
            if (f == def.end()) return std::nullopt;
            const auto& inst = m_.insts[f->second];
            if (f->second < firstFunction) {
                if (!constantBits(id, 0)) return std::nullopt;
                if (kindOf(inst.Type()) == VKind::F32) constantSet.insert(id);
                continue;
            }
            if (kindOf(inst.Type()) == VKind::F32) {
                inputSet.insert(id);
                continue;
            }
            if (!whitelisted(inst) || members.size() > 600) return std::nullopt;
            members.insert(f->second);
            for (const auto operand : operandsOf(inst)) stack.push_back(operand);
        }
        if (!members.count(anchorIndex) || inputSet.size() + constantSet.size() == 0 || inputSet.size() + constantSet.size() > 3) return std::nullopt;
        cone.insts.assign(members.begin(), members.end());
        // Inputs ordered by first use, fingerprint: instruction shapes with ids replaced by cone-relative tokens.
        std::unordered_map<std::uint32_t, std::size_t> coneIndex;
        for (std::size_t n = 0; n < cone.insts.size(); ++n) coneIndex[m_.insts[cone.insts[n]].Result()] = n;
        std::unordered_map<std::uint32_t, std::size_t> inputIndex;
        std::string key;
        for (std::size_t n = 0; n < cone.insts.size(); ++n) {
            const auto& inst = m_.insts[cone.insts[n]];
            key += std::to_string(inst.words[0] & 0xffffu) + ":" + std::to_string(static_cast<int>(kindOf(inst.Type()))) + "(";
            for (std::size_t k = 3; k < inst.words.size(); ++k) {
                const std::uint32_t word = inst.words[k];
                const bool isId = std::find(inst.idOperands.begin(), inst.idOperands.end(), static_cast<std::uint16_t>(k)) != inst.idOperands.end();
                if (inst.Op() == spv::OpExtInst && k == 3) { key += "g,"; continue; }
                if (!isId) { key += "#" + std::to_string(word) + ","; continue; }
                if (coneIndex.count(word)) key += "c" + std::to_string(coneIndex[word]) + ",";
                else if (inputSet.count(word)) {
                    if (!inputIndex.count(word)) {
                        inputIndex[word] = cone.inputs.size();
                        cone.inputs.push_back(word);
                    }
                    key += "i" + std::to_string(inputIndex[word]) + ",";
                } else {
                    if (constantSet.count(word) && std::find(cone.constants.begin(), cone.constants.end(), word) == cone.constants.end()) cone.constants.push_back(word);
                    key += "k" + std::to_string(*constantBits(word, 0)) + ",";
                }
            }
            key += ");";
        }
        if (cone.inputs.size() != inputSet.size() || cone.constants.size() != constantSet.size()) return std::nullopt;
        cone.fingerprint = key;
        return cone;
    };

    // Interprets the cone for one operand triple; nullopt: an operation the interpreter does not know.
    const auto evaluate = [&](const FastCone& cone, std::uint32_t resultId, const std::vector<std::uint32_t>& inputBits) -> std::optional<std::uint32_t> {
        std::unordered_map<std::uint32_t, std::uint64_t> value;
        for (std::size_t k = 0; k < cone.inputs.size(); ++k) value[cone.inputs[k]] = inputBits[k];
        const auto get = [&](std::uint32_t id) -> std::uint64_t {
            const auto f = value.find(id);
            if (f != value.end()) return f->second;
            return *constantBits(id, 0);
        };
        const auto dbl = [](std::uint64_t b) { double d; std::memcpy(&d, &b, 8); return d; };
        const auto bits = [](double d) { std::uint64_t b; std::memcpy(&b, &d, 8); return b; };
        const std::uint64_t m32 = 0xffffffffull;
        for (const auto index : cone.insts) {
            const auto& inst = m_.insts[index];
            const auto& w = inst.words;
            const VKind rk = kindOf(inst.Type());
            const auto ops = operandsOf(inst);
            std::uint64_t r = 0;
            const auto a = [&](std::size_t n) { return get(ops[n]); };
            switch (inst.Op()) {
                case spv::OpBitcast: r = rk == VKind::F64 || rk == VKind::V2U32 ? a(0) : a(0) & m32; break;
                case spv::OpConvertUToF: r = bits(static_cast<double>(static_cast<std::uint32_t>(a(0)))); break;
                case spv::OpConvertFToU: r = anyps5_sf64_to_u32(a(0)); break;
                case spv::OpFMul: r = bits(dbl(a(0)) * dbl(a(1))); break;
                case spv::OpFAdd: r = bits(dbl(a(0)) + dbl(a(1))); break;
                case spv::OpFSub: r = bits(dbl(a(0)) - dbl(a(1))); break;
                case spv::OpFUnordNotEqual: r = !(dbl(a(0)) == dbl(a(1))); break;
                case spv::OpSelect: r = a(0) ? a(1) : a(2); break;
                case spv::OpCompositeConstruct: r = (a(0) & m32) | (a(1) << 32); break;
                case spv::OpCompositeExtract: r = w[w.size() - 1] == 0 ? a(0) & m32 : a(0) >> 32; break;
                case spv::OpIAdd: r = (a(0) + a(1)) & m32; break;
                case spv::OpISub: r = (a(0) - a(1)) & m32; break;
                case spv::OpIEqual: r = a(0) == a(1); break;
                case spv::OpINotEqual: r = a(0) != a(1); break;
                case spv::OpULessThan: r = a(0) < a(1); break;
                case spv::OpUGreaterThan: r = a(0) > a(1); break;
                case spv::OpULessThanEqual: r = a(0) <= a(1); break;
                case spv::OpUGreaterThanEqual: r = a(0) >= a(1); break;
                case spv::OpShiftLeftLogical: r = a(1) >= 32 ? 0 : (a(0) << a(1)) & m32; break;
                case spv::OpShiftRightLogical: r = a(1) >= 32 ? 0 : (a(0) & m32) >> a(1); break;
                case spv::OpBitwiseAnd: r = a(0) & a(1); break;
                case spv::OpBitwiseOr: r = a(0) | a(1); break;
                case spv::OpBitwiseXor: r = a(0) ^ a(1); break;
                case spv::OpLogicalAnd: r = a(0) && a(1); break;
                case spv::OpLogicalOr: r = a(0) || a(1); break;
                case spv::OpLogicalNot: r = !a(0); break;
                case spv::OpExtInst: {
                    const auto x = static_cast<std::int32_t>(a(0)), y = static_cast<std::int32_t>(a(1));
                    const auto ux = static_cast<std::uint32_t>(a(0)), uy = static_cast<std::uint32_t>(a(1));
                    switch (w[4]) {
                        case GLSLstd450SMax: r = static_cast<std::uint32_t>(std::max(x, y)); break;
                        case GLSLstd450SMin: r = static_cast<std::uint32_t>(std::min(x, y)); break;
                        case GLSLstd450UMax: r = std::max(ux, uy); break;
                        case GLSLstd450UMin: r = std::min(ux, uy); break;
                        default: return std::nullopt;
                    }
                    break;
                }
                default: return std::nullopt;
            }
            value[inst.Result()] = r;
        }
        const auto f = value.find(resultId);
        if (f == value.end()) return std::nullopt;
        return static_cast<std::uint32_t>(f->second);
    };

    // Operand generator for the numeric proof: uniform bits, f16-like values, specials, near-cancellation and
    // near-midpoint cases. f32 denormal operands and |a*b|, |c| both < 2^-76 are left out (the documented limits of the
    // f32 function: the GPU flushes denormals, the product error term is not representable).
    struct Gen {
        std::mt19937_64 rng{0x5eed1234abcdULL};
        static std::uint32_t Bits(float f) { std::uint32_t b; std::memcpy(&b, &f, 4); return b; }
        static float F(std::uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
        std::uint32_t One(int mode) {
            const std::uint64_t r = rng();
            switch (mode) {
                case 0: return static_cast<std::uint32_t>(r);
                case 1: return Bits(std::ldexp(1.0f + static_cast<float>((r >> 8) % 2048) / 2048.0f, static_cast<int>(r % 40) - 24) * ((r >> 63) ? -1.0f : 1.0f));
                case 2: return (static_cast<std::uint32_t>(r) & 0x807fffffu) | ((127u - 12u + static_cast<std::uint32_t>((r >> 40) % 30)) << 23);
                case 3: return (static_cast<std::uint32_t>(r) & 0x80000000u) | ((127u - 20u + static_cast<std::uint32_t>((r >> 50) % 36)) << 23) | (static_cast<std::uint32_t>((r >> 8) & 0xfff) << 11);
                default: {
                    static const std::uint32_t special[] = {0u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u, 0xffc00000u,
                        0x477fe000u, 0x47800000u, 0x477ff000u, 0x33000000u, 0x33800000u, 0x7f7fffffu, 0xff7fffffu, 0x38800000u, 0x387fc000u, 0x00800000u};
                    return special[r % (sizeof(special) / 4)];
                }
            }
        }
        bool Triple(std::uint32_t out[3]) {
            std::uint32_t a = One(static_cast<int>(rng() % 5)), b = One(static_cast<int>(rng() % 5)), c = One(static_cast<int>(rng() % 5));
            const auto kind = rng() % 6;
            if (kind == 0) {  // cancellation
                float p = F(a) * F(b);
                if (rng() % 2) p = std::nextafter(p, 0.0f);
                if (rng() % 4 == 0) p = std::nextafter(p, 1e30f);
                c = Bits(-p);
            } else if (kind == 1) {  // f16-like operands with a sum near a rounding midpoint
                a = One(1);
                b = One(1);
                const int e = static_cast<int>(rng() % 30) - 20;
                float m = std::ldexp(1.0f + static_cast<float>(((rng() >> 5) % 4096) * 2 + 1) / 8192.0f, e);
                if (rng() % 2) m = -m;
                float fc = m - F(a) * F(b);
                const auto k = rng() % 6;
                if (k == 1) fc = std::nextafter(fc, 1e30f);
                if (k == 2) fc = std::nextafter(fc, -1e30f);
                c = Bits(fc);
            }
            out[0] = a; out[1] = b; out[2] = c;
            return Admissible(out);
        }
        static bool Admissible(const std::uint32_t t[3]) {
            const auto denormal = [](std::uint32_t x) { return (x & 0x7f800000u) == 0u && (x & 0x007fffffu) != 0u; };
            if (denormal(t[0]) || denormal(t[1]) || denormal(t[2])) return false;
            const double pa = std::fabs(static_cast<double>(F(t[0])) * static_cast<double>(F(t[1]))), pc = std::fabs(static_cast<double>(F(t[2])));
            return !(pa < 0x1p-76 && pc < 0x1p-76);
        }
    };

    const bool trace = std::getenv("ANYPS5_F64_FAST_TRACE") != nullptr;
    // A role (delta, coordinate, base) is one of the cone's variable inputs [0, n) or one of its f32 constants [n, n + m).
    std::map<std::string, std::optional<std::array<int, 3>>> proven;
    const auto prove = [&](const FastCone& cone, std::uint32_t resultId) -> std::optional<std::array<int, 3>> {
        const auto cached = proven.find(cone.fingerprint);
        if (cached != proven.end()) return cached->second;
        std::optional<std::array<int, 3>> found;
        const int n = static_cast<int>(cone.inputs.size()), m = static_cast<int>(cone.constants.size());
        for (int ia = 0; ia < n + m && !found; ++ia) {
            for (int ib = 0; ib < n + m && !found; ++ib) {
                for (int ic = 0; ic < n + m && !found; ++ic) {
                    bool ok = true;
                    for (int k = 0; k < n + m && ok; ++k) ok = k == ia || k == ib || k == ic;  // every input / constant is used by a role
                    if (!ok) continue;
                    Gen gen;
                    const std::array<int, 3> roles{ia, ib, ic};
                    for (int trial = 0, attempts = 0; trial < 8000 && ok;) {
                        if (++attempts > 400000) {
                            ok = false;  // roles that cannot be exercised (e.g. a denormal constant) are not proven
                            break;
                        }
                        std::uint32_t t[3];
                        if (!gen.Triple(t)) continue;
                        std::vector<std::uint32_t> in(static_cast<std::size_t>(n), 0u);
                        std::vector<bool> assigned(static_cast<std::size_t>(n + m), false);
                        // Roles sharing one cone input see the same operand; constant roles see the constant.
                        for (int role = 0; role < 3; ++role) {
                            const auto slot = static_cast<std::size_t>(roles[static_cast<std::size_t>(role)]);
                            if (slot >= static_cast<std::size_t>(n)) {
                                t[role] = static_cast<std::uint32_t>(*constantBits(cone.constants[slot - static_cast<std::size_t>(n)], 0));
                                continue;
                            }
                            if (assigned[slot]) t[role] = in[slot];
                            in[slot] = t[role];
                            assigned[slot] = true;
                        }
                        if (!Gen::Admissible(t)) continue;
                        ++trial;
                        const auto expected = anyps5_sf64_interp_f16(t[0], t[1], t[2]);
                        const auto got = evaluate(cone, resultId, in);
                        ok = got && *got == expected;
                    }
                    if (ok) found = roles;
                }
            }
        }
        proven[cone.fingerprint] = found;
        return found;
    };

    // Find every instance.
    struct Site {
        std::size_t root;
        std::array<std::uint32_t, 3> args;
        FastCone cone;
    };
    std::vector<Site> sites;
    std::unordered_set<std::size_t> claimedRoots;
    for (std::size_t i = firstFunction; i < m_.insts.size(); ++i) {
        const auto& anchor = m_.insts[i];
        if (anchor.Op() != spv::OpExtInst || anchor.words.size() != 7 || anchor.words[3] != glsl_ || anchor.words[4] != GLSLstd450SMax) continue;
        if (!c999.count(anchor.words[5]) && !c999.count(anchor.words[6])) continue;
        // Forward from the anchor to the first f32 bitcast.
        std::vector<std::size_t> roots;
        std::unordered_set<std::size_t> seen{i};
        std::vector<std::size_t> stack{i};
        bool tooBig = false;
        while (!stack.empty() && !tooBig) {
            const std::size_t at = stack.back();
            stack.pop_back();
            const std::uint32_t id = m_.insts[at].Result();
            const auto u = users.find(id);
            if (u == users.end()) continue;
            for (const auto user : u->second) {
                const auto& ui = m_.insts[user];
                if (!ui.Result() || !seen.insert(user).second) continue;
                if (ui.Op() == spv::OpBitcast && kindOf(ui.Type()) == VKind::F32) {
                    roots.push_back(user);
                    continue;
                }
                stack.push_back(user);
                if (seen.size() > 3000) tooBig = true;
            }
        }
        if (tooBig || roots.size() != 1 || !claimedRoots.insert(roots[0]).second) {
            if (trace) std::fprintf(stderr, "f64-fast: anchor %u: %s\n", anchor.Result(), tooBig ? "forward walk too large" : roots.size() != 1 ? "no unique root" : "root claimed twice");
            continue;
        }
        const auto& root = m_.insts[roots[0]];
        const auto cone = buildCone(root.words[3], i);
        if (!cone) {
            if (trace) std::fprintf(stderr, "f64-fast: anchor %u: cone is not a pure subgraph with <= 3 f32 inputs\n", anchor.Result());
            continue;
        }
        const auto roles = prove(*cone, root.words[3]);
        if (!roles) {
            if (trace) std::fprintf(stderr, "f64-fast: anchor %u: cone (%zu inputs, %zu instructions) does not match anyps5_sf64_interp_f16\n", anchor.Result(), cone->inputs.size(), cone->insts.size());
            continue;
        }
        std::array<std::uint32_t, 3> args{};
        for (std::size_t role = 0; role < 3; ++role) {
            const auto slot = static_cast<std::size_t>((*roles)[role]);
            args[role] = slot < cone->inputs.size() ? cone->inputs[slot] : cone->constants[slot - cone->inputs.size()];
        }
        sites.push_back({roots[0], args, *cone});
    }
    if (sites.empty()) return 0;

    // Rewrite: root = bitcast(stub(bits(a), bits(b), bits(c))).
    std::unordered_map<std::size_t, std::vector<Inst>> replacement;
    std::unordered_set<std::uint32_t> candidates;
    const std::uint32_t stub = Stub("interp_f16");
    for (const auto& site : sites) {
        const auto& root = m_.insts[site.root];
        std::vector<Inst> seq;
        std::uint32_t bitsId[3];
        for (int k = 0; k < 3; ++k) {
            bitsId[k] = NewId();
            seq.push_back(Make(spv::OpBitcast, u32_, bitsId[k], {site.args[static_cast<std::size_t>(k)]}));
            typeOf_[bitsId[k]] = u32_;
        }
        const std::uint32_t call = NewId();
        seq.push_back(Make(spv::OpFunctionCall, u32_, call, {stub, bitsId[0], bitsId[1], bitsId[2]}));
        typeOf_[call] = u32_;
        seq.push_back(Make(spv::OpBitcast, root.Type(), root.Result(), {call}));
        replacement[site.root] = std::move(seq);
        for (const auto index : site.cone.insts) candidates.insert(m_.insts[index].Result());
    }
    std::vector<Inst> rewritten;
    rewritten.reserve(m_.insts.size());
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        const auto r = replacement.find(i);
        if (r == replacement.end()) {
            rewritten.push_back(std::move(m_.insts[i]));
        } else {
            for (auto& inst : r->second) rewritten.push_back(std::move(inst));
        }
    }
    m_.insts = std::move(rewritten);

    // Dead-code elimination of the now unused cone instructions (shared ones stay while another user remains).
    std::unordered_map<std::uint32_t, std::size_t> defAfter;
    std::unordered_map<std::uint32_t, int> uses;
    const auto countUses = [&](const Inst& inst, int delta) {
        if (IsAnnotation(inst.Op()) || IsDebugName(inst.Op())) return;
        for (const auto offset : inst.idOperands) {
            if (offset == inst.typeOffset || offset == inst.resultOffset) continue;
            uses[inst.words[offset]] += delta;
        }
    };
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        if (m_.insts[i].Result()) defAfter[m_.insts[i].Result()] = i;
        countUses(m_.insts[i], 1);
    }
    std::unordered_set<std::size_t> dead;
    std::vector<std::uint32_t> work(candidates.begin(), candidates.end());
    while (!work.empty()) {
        const std::uint32_t id = work.back();
        work.pop_back();
        const auto d = defAfter.find(id);
        if (d == defAfter.end() || dead.count(d->second) || uses[id] != 0) continue;
        dead.insert(d->second);
        const auto& inst = m_.insts[d->second];
        countUses(inst, -1);
        for (const auto offset : inst.idOperands) {
            if (offset == inst.typeOffset || offset == inst.resultOffset) continue;
            if (candidates.count(inst.words[offset])) work.push_back(inst.words[offset]);
        }
    }
    std::unordered_set<std::uint32_t> deadIds;
    for (const auto index : dead) deadIds.insert(m_.insts[index].Result());
    std::vector<Inst> kept;
    kept.reserve(m_.insts.size());
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        if (dead.count(i)) continue;
        const auto& inst = m_.insts[i];
        if ((IsDebugName(inst.Op()) || IsAnnotation(inst.Op())) && inst.words.size() > 1 && deadIds.count(inst.words[1])) continue;
        kept.push_back(std::move(m_.insts[i]));
    }
    m_.insts = std::move(kept);
    return static_cast<std::uint32_t>(sites.size());
}

Float64Lowering Lowerer::Run() {
    Float64Lowering out;
    bound_ = m_.header[3];
    // Pass 1: types, value types, GLSL import.
    for (const auto& inst : m_.insts) {
        const auto& w = inst.words;
        if (inst.Result() && inst.Type()) typeOf_[inst.Result()] = inst.Type();
        switch (inst.Op()) {
            case spv::OpExtInstImport:
                if (LiteralString(w, 2) == "GLSL.std.450") glsl_ = w[1];
                break;
            case spv::OpTypeInt: types_[w[1]] = TypeInfo{spv::OpTypeInt, w[2], w[3] != 0u, 0, 0, {}}; break;
            case spv::OpTypeFloat:
                types_[w[1]] = TypeInfo{spv::OpTypeFloat, w[2], false, 0, 0, {}};
                if (w[2] == 64u) f64_ = w[1];
                break;
            case spv::OpTypeBool: types_[w[1]] = TypeInfo{spv::OpTypeBool, 0, false, 0, 0, {}}; break;
            case spv::OpTypeVector: types_[w[1]] = TypeInfo{spv::OpTypeVector, 0, false, w[2], w[3], {}}; break;
            case spv::OpTypeMatrix: types_[w[1]] = TypeInfo{spv::OpTypeMatrix, 0, false, w[2], w[3], {}}; break;
            case spv::OpTypePointer: types_[w[1]] = TypeInfo{spv::OpTypePointer, 0, false, w[3], 0, {}}; break;
            case spv::OpTypeStruct: types_[w[1]] = TypeInfo{spv::OpTypeStruct, 0, false, 0, 0, std::vector<std::uint32_t>(w.begin() + 2, w.end())}; break;
            default: break;
        }
    }
    if (f64_ == 0) {
        // Float64 capability without any double: just drop the capability.
        bool any = false;
        std::vector<Inst> kept;
        for (auto& inst : m_.insts) {
            if (inst.Op() == spv::OpCapability && inst.words[1] == spv::CapabilityFloat64) {
                any = true;
                continue;
            }
            kept.push_back(std::move(inst));
        }
        if (!any) return out;
        m_.insts = std::move(kept);
        out.lowered = true;
        out.words = Serialize(m_);
        return out;
    }
    // Stub scalar types. ulong is the f64 type itself until Canonicalize folds them.
    u64_ = f64_;
    u32_ = ScalarType(spv::OpTypeInt, 32, false);
    i32_ = ScalarType(spv::OpTypeInt, 32, true);
    f32_ = ScalarType(spv::OpTypeFloat, 32, false);
    bool_ = ScalarType(spv::OpTypeBool, 0, false);

    out.fastInterpolateSites = FastInterpolate();

    // Pass 2: function bodies and module-level instructions.
    std::vector<Inst> body;
    std::size_t firstFunction = m_.insts.size();
    for (std::size_t i = 0; i < m_.insts.size(); ++i) {
        if (m_.insts[i].Op() == spv::OpFunction) {
            firstFunction = i;
            break;
        }
    }
    std::vector<Inst> header;
    for (std::size_t i = 0; i < firstFunction; ++i) {
        const auto& inst = m_.insts[i];
        const auto& w = inst.words;
        switch (inst.Op()) {
            case spv::OpCapability:
                if (w[1] == spv::CapabilityFloat64) continue;
                break;
            case spv::OpExecutionMode:
            case spv::OpExecutionModeId: {
                // Float-controls modes for 64-bit floats name a width that no longer exists.
                if (w.size() >= 4 && (w[2] == spv::ExecutionModeDenormPreserve || w[2] == spv::ExecutionModeDenormFlushToZero ||
                                      w[2] == spv::ExecutionModeSignedZeroInfNanPreserve || w[2] == spv::ExecutionModeRoundingModeRTE ||
                                      w[2] == spv::ExecutionModeRoundingModeRTZ) && w[3] == 64u) continue;
                if (w.size() >= 4 && w[2] == spv::ExecutionModeFPFastMathDefault && w[3] == f64_) continue;
                break;
            }
            case spv::OpSpecConstant:
            case spv::OpSpecConstantOp:
                if (ContainsF64(inst.Type())) {
                    out.error = Describe(inst.Op()) + " of a 64-bit float is not lowered";
                    return out;
                }
                break;
            default:
                break;
        }
        header.push_back(inst);
    }
    for (std::size_t i = firstFunction; i < m_.insts.size(); ++i) {
        if (!RewriteBody(m_.insts[i], body)) {
            out.error = error_.empty() ? "float64 lowering failed" : error_;
            return out;
        }
    }

    // Capability Int64 (ulong) is needed now.
    bool hasInt64 = false;
    for (const auto& inst : header) hasInt64 = hasInt64 || (inst.Op() == spv::OpCapability && inst.words[1] == spv::CapabilityInt64);
    if (!hasInt64) {
        const auto pos = std::find_if(header.begin(), header.end(), [](const Inst& inst) { return inst.Op() == spv::OpCapability; });
        header.insert(pos == header.end() ? header.begin() : pos + 1, Make(spv::OpCapability, 0, 0, {}, {static_cast<std::uint32_t>(spv::CapabilityInt64)}));
    }
    // Decorations that only make sense on float arithmetic go with the instructions they were on.
    header.erase(std::remove_if(header.begin(), header.end(), [&](const Inst& inst) {
        if (inst.Op() != spv::OpDecorate || inst.words.size() < 3 || !rewritten_.count(inst.words[1])) return false;
        const auto decoration = inst.words[2];
        return decoration == spv::DecorationNoContraction || decoration == spv::DecorationFPRoundingMode || decoration == spv::DecorationFPFastMathMode ||
               decoration == spv::DecorationRelaxedPrecision;
    }), header.end());

    // Stub functions: function types, null return values, bodies and names.
    //
    // Each stub body holds an OpMemoryBarrier (Device scope, AcquireRelease | UniformMemory: what
    // GLSL memoryBarrierBuffer() produces, valid in every stage), which makes
    // SPIRV-Cross treat the call as impure. A pure call's result is forwarded as an expression to
    // its first use, but SPIRV-Cross does not carry the dependencies of the call's arguments: an
    // argument derived from a buffer load (load -> extract -> call) would then be re-read after a
    // later store to that buffer (seen with the pinned SPIRV-Cross 300681bb). Impure calls are
    // emitted in program order into temporaries. The body is replaced by the library in the MSL,
    // so the barrier never reaches Metal.
    std::vector<Inst> stubBodies;
    const std::uint32_t barrierScope = NewId(), barrierSemantics = NewId();
    if (!stubs_.empty()) {
        newGlobals_.push_back(Make(spv::OpConstant, u32_, barrierScope, {}, {static_cast<std::uint32_t>(spv::ScopeDevice)}));
        newGlobals_.push_back(Make(spv::OpConstant, u32_, barrierSemantics, {},
            {static_cast<std::uint32_t>(spv::MemorySemanticsAcquireReleaseMask | spv::MemorySemanticsUniformMemoryMask)}));
    }
    std::vector<Inst> names;
    std::map<Kind, std::uint32_t> nullOf;
    for (const auto& [name, function] : stubs_) {
        const auto& sig = Signatures().at(name.substr(SoftF64Prefix.size()));
        const std::uint32_t ret = KindType(sig.result);
        const std::uint32_t fnType = NewId();
        Inst typeInst = Make(spv::OpTypeFunction, 0, fnType, {ret});
        for (const auto p : sig.params) {
            typeInst.idOperands.push_back(static_cast<std::uint16_t>(typeInst.words.size()));
            typeInst.words.push_back(KindType(p));
        }
        typeInst.words[0] = WordHeader(spv::OpTypeFunction, typeInst.words.size());
        newGlobals_.push_back(typeInst);
        if (!nullOf.count(sig.result)) {
            nullOf[sig.result] = NewId();
            newGlobals_.push_back(Make(spv::OpConstantNull, ret, nullOf[sig.result], {}));
        }
        stubBodies.push_back(Make(spv::OpFunction, ret, function, {fnType}, {}));
        // OpFunction: result type, result, function control (literal), function type (id).
        stubBodies.back().words = {WordHeader(spv::OpFunction, 5), ret, function, spv::FunctionControlDontInlineMask, fnType};
        stubBodies.back().idOperands = {1, 2, 4};
        for (const auto p : sig.params) stubBodies.push_back(Make(spv::OpFunctionParameter, KindType(p), NewId(), {}));
        stubBodies.push_back(Make(spv::OpLabel, 0, NewId(), {}));
        stubBodies.push_back(Make(spv::OpMemoryBarrier, 0, 0, {barrierScope, barrierSemantics}));
        stubBodies.push_back(Make(spv::OpReturnValue, 0, 0, {nullOf[sig.result]}));
        stubBodies.push_back(Make(spv::OpFunctionEnd, 0, 0, {}));
        Inst nameInst = Make(spv::OpName, 0, 0, {function});
        const auto text = StringWords(name);
        nameInst.words.insert(nameInst.words.end(), text.begin(), text.end());
        nameInst.words[0] = WordHeader(spv::OpName, nameInst.words.size());
        names.push_back(nameInst);
        out.functions.push_back(name);
    }
    // Names go before the first annotation / OpModuleProcessed / declaration.
    const auto namePos = std::find_if(header.begin(), header.end(), [](const Inst& inst) {
        const auto op = inst.Op();
        return op == spv::OpModuleProcessed || IsAnnotation(op) || IsTypeDeclaration(op) || IsConstantOrGlobal(op);
    });
    header.insert(namePos, names.begin(), names.end());

    std::vector<Inst> insts = std::move(header);
    insts.insert(insts.end(), newGlobals_.begin(), newGlobals_.end());
    insts.insert(insts.end(), body.begin(), body.end());
    insts.insert(insts.end(), stubBodies.begin(), stubBodies.end());
    m_.insts = std::move(insts);
    m_.header[3] = bound_;
    Canonicalize();
    out.lowered = true;
    out.words = Serialize(m_);
    return out;
}

}  // namespace

bool UsesFloat64(std::span<const std::uint32_t> words) {
    std::size_t i = 5;
    while (i < words.size()) {
        const std::uint32_t count = words[i] >> 16;
        const auto op = static_cast<spv::Op>(words[i] & 0xffffu);
        if (count == 0 || i + count > words.size()) return false;
        if (op == spv::OpCapability && count >= 2 && words[i + 1] == spv::CapabilityFloat64) return true;
        if (op == spv::OpTypeFloat && count >= 3 && words[i + 2] == 64u) return true;
        if (op == spv::OpFunction) return false;
        i += count;
    }
    return false;
}

Float64Lowering LowerFloat64(std::span<const std::uint32_t> words) {
    Float64Lowering out;
    if (!UsesFloat64(words)) return out;
    std::string error;
    auto module = Parse(words, error);
    if (!module) {
        out.error = "parse: " + error;
        return out;
    }
    try {
        Lowerer lowerer(std::move(*module));
        return lowerer.Run();
    } catch (const std::exception& e) {
        out = Float64Lowering{};
        out.error = std::string("internal: ") + e.what();
        return out;
    }
}

bool SpliceSoftF64(std::string& msl, const std::vector<std::string>& functions, std::string& error) {
    if (functions.empty()) return true;
    // Remove each stub definition: an optional attribute line, the signature line containing
    // " <name>(", a line "{", the body, and the matching "}" line.
    for (const auto& name : functions) {
        const std::string marker = " " + name + "(";
        std::size_t pos = 0;
        bool removed = false;
        while ((pos = msl.find(marker, pos)) != std::string::npos) {
            const std::size_t lineStart = msl.rfind('\n', pos) == std::string::npos ? 0 : msl.rfind('\n', pos) + 1;
            const std::size_t lineEnd = msl.find('\n', pos);
            if (lineEnd == std::string::npos) break;
            // A definition: the next line is exactly "{" and the signature line starts at column 0.
            const bool definition = msl.compare(lineEnd + 1, 2, "{\n") == 0 && lineStart < msl.size() && msl[lineStart] != ' ';
            if (!definition) {
                pos = lineEnd;
                continue;
            }
            std::size_t depth = 0;
            std::size_t i = lineEnd + 1;
            std::size_t end = std::string::npos;
            for (; i < msl.size(); ++i) {
                if (msl[i] == '{') ++depth;
                else if (msl[i] == '}' && --depth == 0) {
                    end = i;
                    break;
                }
            }
            if (end == std::string::npos) {
                error = "unterminated stub " + name;
                return false;
            }
            std::size_t cutEnd = msl.find('\n', end);
            cutEnd = cutEnd == std::string::npos ? msl.size() : cutEnd + 1;
            if (cutEnd < msl.size() && msl[cutEnd] == '\n') ++cutEnd;  // the blank line after it
            std::size_t cutStart = lineStart;
            // The attribute line SPIRV-Cross puts above helper functions.
            if (cutStart > 0) {
                const std::size_t prevStart = msl.rfind('\n', cutStart - 2) == std::string::npos ? 0 : msl.rfind('\n', cutStart - 2) + 1;
                const std::string prev = msl.substr(prevStart, cutStart - prevStart);
                if (prev.find("__attribute__") != std::string::npos || prev.rfind("static inline", 0) == 0) cutStart = prevStart;
            }
            msl.erase(cutStart, cutEnd - cutStart);
            removed = true;
            break;
        }
        if (!removed) {
            error = "SPIRV-Cross output has no definition of stub " + name;
            return false;
        }
    }
    // Insert the library after the last top-level #include / using line.
    std::size_t insertAt = 0;
    for (std::size_t lineStart = 0; lineStart < msl.size();) {
        std::size_t lineEnd = msl.find('\n', lineStart);
        lineEnd = lineEnd == std::string::npos ? msl.size() : lineEnd + 1;
        const std::string_view line(msl.data() + lineStart, lineEnd - lineStart);
        if (line.rfind("#include", 0) == 0 || line.rfind("using namespace metal;", 0) == 0) insertAt = lineEnd;
        lineStart = lineEnd;
    }
    std::string library = "\n// ---- anyps5 soft-f64 library (gfx/shaderc/src/softf64/anyps5_softf64.h) ----\n";
    library += SoftF64Library();
    library += "// ---- end soft-f64 library ----\n\n";
    msl.insert(insertAt, library);
    return true;
}

}  // namespace shaderc
