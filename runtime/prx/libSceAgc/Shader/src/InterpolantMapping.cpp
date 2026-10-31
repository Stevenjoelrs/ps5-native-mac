// Port of AnyPS5 libSceAgc/Shader/src/InterpolantMapping.cpp (GPL-2.0, @5507642). Port changes: the AnyPS5-only
// exports sceAgcUnknownCreateInterpolantMapping / sceAgcUnknown_vieBRwlh1Lw (and their split-f16 value helpers) are
// not built (no eboot import); sceAgcUpdateInterpolantMapping_0100 is implemented here (see below). Malformed
// shader input keeps AnyPS5 Require semantics (std::runtime_error), as in the P-2c packet builders.
#include "prx/libSceAgc/Shader/include/InterpolantMapping.hpp"

#include <cstdio>
#include <array>
#include <algorithm>
#include <stdexcept>
#include <prx/libc/include/General.hpp>

#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderPreparationScope.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgc/Shader/include/ShaderUtils.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"

namespace {

constexpr std::uint32_t InterpolantRegisterCount = 32;

using CreateInterpolantValueFn = std::uint32_t (*)(std::uint32_t psWord, const ShaderSemantic* gsSemantic);

std::uint32_t CreateInterpolantValue(std::uint32_t psWord, const ShaderSemantic* gsSemantic) {
    const std::uint32_t value = ((psWord & 0x00300000u) != 0)
        ? CreateInterpolantF16Value(psWord, gsSemantic)
        : CreateInterpolantNonF16Value(psWord, gsSemantic);

    return (gsSemantic == nullptr)
        ? CreateInterpolantDefaultValue(value, psWord)
        : CreateInterpolantMappingValue(value, psWord, ShaderSemanticWord(*gsSemantic));
}

int CreateInterpolantMapping(const char* fn, ShaderRegister* regs, const Shader* gs, const Shader* ps, CreateInterpolantValueFn createValue, bool fillIdentityTail) {
    if (regs == nullptr) {
        throw std::runtime_error(std::string(fn) + ": regs is null");
    }
    if (ps == nullptr && !fillIdentityTail) {
        throw std::runtime_error(std::string(fn) + ": ps is null");
    }
    if (ps != nullptr && ps->num_input_semantics > 32) {
        throw std::runtime_error(std::string(fn) + ": input semantic count exceeds 32");
    }

    AgcDriver::ShaderPreparationScope transaction;
    std::array<ShaderRegister, 32> values{};
    auto* output = regs;
    regs = values.data();
    if (ps == nullptr || ps->num_input_semantics == 0) {
        const std::uint32_t count = fillIdentityTail ? InterpolantRegisterCount : 0;
        if (fillIdentityTail) FillIdentityInterpolants(regs, 0);
        if (ps != nullptr) {
            AgcDriverResolveShaderAbi_nid_postfix(ps, {regs, count}, {});
            if (gs != nullptr) AgcDriverResolveGraphicsAbi_nid_postfix(gs, ps, 0);
        }
        transaction.Commit();
        std::copy_n(values.begin(), count, output);
        return 0;
    }

    if (ps->num_input_semantics != 0 && ps->input_semantics == nullptr) {
        throw std::runtime_error(std::string(fn) + ": ps->input_semantics is null but num_input_semantics != 0");
    }

    if (ps->num_input_semantics > InterpolantRegisterCount) {
        throw std::runtime_error(std::string(fn) + ": ps->num_input_semantics exceeds the interpolant register count");
    }

    if (gs == nullptr) {
        throw std::runtime_error(std::string(fn) + ": gs is null");
    }

    if (gs->num_output_semantics != 0 && gs->output_semantics == nullptr) {
        throw std::runtime_error(std::string(fn) + ": gs->output_semantics is null but num_output_semantics != 0");
    }

    for (std::uint32_t i = 0; i < ps->num_input_semantics; ++i) {
        const ShaderSemantic& psSemantic = ps->input_semantics[i];
        const ShaderSemantic* gsSemantic = FindOutputSemantic(gs, psSemantic.semantic);
        SetInterpolantRegister(regs, i, createValue(ShaderSemanticWord(psSemantic), gsSemantic));
    }

    const std::uint32_t count = fillIdentityTail ? InterpolantRegisterCount : ps->num_input_semantics;
    if (fillIdentityTail) FillIdentityInterpolants(regs, ps->num_input_semantics);
    AgcDriverResolveShaderAbi_nid_postfix(ps, {regs, count}, {});
    AgcDriverResolveGraphicsAbi_nid_postfix(gs, ps, 0);
    transaction.Commit();
    std::copy_n(values.begin(), count, output);
    return 0;
}

}

extern "C" {

int APS5_VABI sceAgcCreateInterpolantMapping_0100(ShaderRegister* regs, const Shader* gs, const Shader* ps) {
    return CreateInterpolantMapping(__func__, regs, gs, ps, CreateInterpolantValue, true);
}

// Port (our reconstruction; AnyPS5 aborted with NotImplemented in Misc/ShaderFusion.cpp): rewrites, in place,
// the SPI_PS_INPUT_CNTL_n registers for the pixel shader's own inputs (n < ps->num_input_semantics) against a new
// producer stage, with the same per-input values sceAgcCreateInterpolantMapping_0100 computes; the identity tail
// (n >= num_input_semantics) that Create wrote is left untouched, so Update(regs, vs2, ps) after Create(regs, vs1,
// ps) leaves regs equal to Create(regs, vs2, ps). Same validation and driver ABI resolution as Create.
// Signature evidence (review, static disassembly of the Silent Hill eboot): the title's SDK wrapper at 0x48f0070
// requires all three pointers (else 0x8A6C000A) and checks Shader+0x5A == 2 (Gs) for the producer and == 1 (Ps)
// for the pixel shader (else 0x8A6C0008) - the Create_0100 wrapper (0x48f0030) checks the same types but lets
// both shaders be null. So the producer is the Gs-type stage, as in Create. The wrapper has no callers in the eboot.
int APS5_VABI sceAgcUpdateInterpolantMapping_0100(ShaderRegister* regs, const Shader* gs, const Shader* ps) {
    return CreateInterpolantMapping(__func__, regs, gs, ps, CreateInterpolantValue, false);
}


}

APS5_EXPORT("HV4j+E0MBHE", sceAgcCreateInterpolantMapping_0100);
APS5_EXPORT("k0E7vkgqAuE", sceAgcUpdateInterpolantMapping_0100);
