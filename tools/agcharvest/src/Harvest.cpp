// SPDX-License-Identifier: GPL-2.0-only
#include "Harvest.hpp"

#include "MetalSpirvTarget.hpp"
#include "Recompiler.hpp"
#include "RdnaDecoder/include/RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "SceShaders.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderInputState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace agcharvest {
namespace {

using AgcDriver::Registers;
using Stage = ShaderRecompiler::ShaderStage;

struct HarvestError : std::runtime_error {
    std::string phase, code;
    HarvestError(std::string p, std::string c, const std::string& what) : std::runtime_error(what), phase(std::move(p)), code(std::move(c)) {}
};

template <typename T> std::vector<T> ReadHeaderArray(const AgcShader& s, std::uint64_t address, std::size_t count) {
    if (count == 0) return {};
    if (address < s.headerAddress || address - s.headerAddress > s.header.size()) throw HarvestError("plan", "bad-header", "shader metadata is outside the registered header");
    const auto offset = static_cast<std::size_t>(address - s.headerAddress);
    if (count > (s.header.size() - offset) / sizeof(T)) throw HarvestError("plan", "bad-header", "truncated shader metadata");
    std::vector<T> out(count);
    std::memcpy(out.data(), s.header.data() + offset, count * sizeof(T));
    return out;
}

Shader ReadHeader(const AgcShader& s) {
    Shader h;
    std::memcpy(&h, s.header.data(), sizeof(h));
    return h;
}

struct State {
    Registers shader;
    Registers context = AgcDriver::InitialContextRegisters();
    Registers userConfig;
};

// AnyPS5 DecodeRegisteredState.
State DecodeRegisteredState(const AgcShader& s) {
    State state;
    state.userConfig.insert_or_assign(0x24a, 0);
    state.userConfig.insert_or_assign(0x24b, 0);
    const auto h = ReadHeader(s);
    for (const auto r : ReadHeaderArray<ShaderRegister>(s, reinterpret_cast<std::uint64_t>(h.sh_registers), h.num_sh_registers)) state.shader.insert_or_assign(r.offset, r.value);
    for (const auto r : ReadHeaderArray<ShaderRegister>(s, reinterpret_cast<std::uint64_t>(h.cx_registers), h.num_cx_registers)) state.context.insert_or_assign(r.offset, r.value);
    if (h.specials != nullptr) {
        const auto sp = ReadHeaderArray<ShaderSpecialRegs>(s, reinterpret_cast<std::uint64_t>(h.specials), 1).front();
        state.context.insert_or_assign(sp.vgt_shader_stages_en.offset, sp.vgt_shader_stages_en.value);
        if (sp.vgt_gs_out_prim_type.offset != 0) state.context.insert_or_assign(sp.vgt_gs_out_prim_type.offset, sp.vgt_gs_out_prim_type.value);
        state.userConfig.insert_or_assign(sp.ge_cntl.offset, sp.ge_cntl.value);
        state.userConfig.insert_or_assign(sp.ge_user_vgpr_en.offset, sp.ge_user_vgpr_en.value);
    }
    return state;
}

std::uint32_t RegisterValue(const Registers& r, std::uint32_t offset) {
    const auto found = r.find(offset);
    if (found == r.end()) throw HarvestError("plan", "missing-register", "missing static shader ABI register " + std::to_string(offset));
    return found->second;
}

// AnyPS5 RegisteredFloatMode.
std::optional<ShaderRecompiler::ShaderFloatMode> FloatMode(const AgcShader& s, const State& state) {
    std::uint32_t rsrc1, bit;
    switch (s.type) {
    case 0: rsrc1 = 0x212; bit = 26; break;
    case 1: rsrc1 = 0x00a; bit = 29; break;
    case 2: case 4: case 6: rsrc1 = 0x08a; bit = 31; break;
    case 5: case 7: rsrc1 = 0x10a; bit = 30; break;
    default: return std::nullopt;
    }
    const auto found = state.shader.find(rsrc1);
    if (found == state.shader.end()) return std::nullopt;
    const auto v = found->second;
    return ShaderRecompiler::ShaderFloatMode{(v >> 12u) & 0xffu, ((v >> 21u) & 1u) != 0u, ((v >> 23u) & 1u) != 0u, ((v >> bit) & 1u) != 0u};
}

const char* StageName(Stage stage) {
    switch (stage) {
    case Stage::Compute: return "cs";
    case Stage::Vertex: return "vs";
    case Stage::Fragment: return "ps";
    case Stage::Mesh: return "mesh";
    case Stage::TessellationControl: return "tcs";
    case Stage::TessellationEvaluation: return "tes";
    case Stage::Geometry: return "gs";
    case Stage::Local: return "ls";
    }
    return "?";
}

}

std::uint64_t SpirvVariantKey(std::span<const std::uint32_t> words) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (const auto w : words) {
        for (int k = 0; k < 4; ++k) {
            h ^= (w >> (8 * k)) & 0xffu;
            h *= 0x100000001b3ull;
        }
    }
    // Bit 63 is reserved for backend/internal kernels, exactly as in
    // metal/core/VariantManifest.cpp. Keep game variants in the lower key space.
    return h & ~(1ull << 63);
}

std::string ClassifyRecompileError(const std::string& m) {
    auto has = [&](const char* s) { return m.find(s) != std::string::npos; };
    if (has("nsupported instruction") || has("nsupported opcode") || has("Unsupported RDNA") || has("unknown opcode") || has("not implemented for opcode")) return "unsupported-opcode";
    if (has("swappc") || has("s_setpc") || has("computed target")) return "indirect-branch";
    if (has("image") || has("Image") || has("T#")) return "image-resource";
    if (has("sampler") || has("S#")) return "sampler-resource";
    if (has("buffer") || has("V#")) return "buffer-resource";
    if (has("user data") || has("userData") || has("SRT") || has("srt")) return "user-data";
    if (has("structur") || has("control flow") || has("Control flow") || has("loop")) return "control-flow";
    if (has("LDS") || has("lds") || has("workgroup")) return "lds-workgroup";
    if (has("export") || has("Export")) return "export";
    if (has("interpol")) return "interpolation";
    if (has("capabilit") || has("Capabilit")) return "capability";
    if (has("spirv-val") || has("validat")) return "spirv-validation";
    return "other";
}

HarvestResult Harvest(const AgcShader& s) {
    HarvestResult out;
    try {
        const auto header = ReadHeader(s);
        const auto state = DecodeRegisteredState(s);
        std::uint32_t programRegister, resourceRegister, firstUser = 0;
        Stage stage;
        switch (s.type) {
        case 0: stage = Stage::Compute; programRegister = 0x20c; resourceRegister = 0x213; break;
        case 1: stage = Stage::Fragment; programRegister = 0x008; resourceRegister = 0x00b; break;
        case 2: stage = Stage::Vertex; programRegister = 0x0c8; resourceRegister = 0x08b; firstUser = 8; break;
        case 4: stage = Stage::Mesh; programRegister = 0x0c8; resourceRegister = 0x08b; break;
        case 6: stage = Stage::Mesh; programRegister = 0x088; resourceRegister = 0x08b; break;
        case 7: stage = Stage::TessellationControl; programRegister = 0x108; resourceRegister = 0x10b; break;
        default: throw HarvestError("plan", "unsupported-shader-type", "AnyPS5 has no registered path for AGC shader type " + std::to_string(s.type));
        }
        out.stage = StageName(stage);
        const auto high = RegisterValue(state.shader, programRegister + 1);
        // Match AnyPS5's registered path: only address bits 40..47 are valid;
        // reserved high bits must refuse instead of being silently folded.
        if ((high & ~ProgramAddressHighMask) != 0) throw HarvestError("plan", "program-address", "invalid registered program address");
        const auto address = (static_cast<std::uint64_t>(RegisterValue(state.shader, programRegister)) << 8u) | (static_cast<std::uint64_t>(high) << 40u);
        if (address < s.codeAddress || address - s.codeAddress >= s.code.size() * 4u) throw HarvestError("plan", "program-address", "registered entry point is outside shader code");
        const auto codeOffset = static_cast<std::size_t>((address - s.codeAddress) / 4u);
        const auto code = std::span<const std::uint32_t>(s.code).subspan(codeOffset);

        std::optional<ShaderRecompiler::ShaderComputeStageInfo> compute;
        std::optional<ShaderRecompiler::ShaderPixelStageInfo> pixel;
        std::optional<ShaderRecompiler::ShaderVertexStageInfo> vertex;
        std::optional<ShaderRecompiler::GraphicsCompileContext> graphics;
        std::uint32_t wave;
        const auto resources = RegisterValue(state.shader, resourceRegister);
        auto userCount = (resources >> 1u) & 0x1fu;
        if (stage != Stage::Compute) userCount |= ((resources >> 27u) & 1u) << 5u;
        if (userCount > 32) throw HarvestError("plan", "user-data", "static user SGPR count exceeds the register bank");
        if (stage == Stage::Compute) {
            compute = AgcDriver::Graphics::DecodeComputeStageInfo(state.shader, s.header);
            if (header.specials == nullptr) throw HarvestError("plan", "no-specials", "compute header has no specials to give its wave size");
            const auto special = ReadHeaderArray<ShaderSpecialRegs>(s, reinterpret_cast<std::uint64_t>(header.specials), 1).front();
            wave = (special.dispatch_modifier & 0x8000u) != 0 ? 32u : 64u;
        } else if (stage == Stage::Fragment) {
            pixel = AgcDriver::Graphics::DecodePixelStageInfo(state.context, {});
            wave = pixel->wave32 ? 32u : 64u;
        } else {
            const auto routing = RegisterValue(state.context, 0x2d5);
            wave = (routing & 0x00400000u) != 0 ? 32u : 64u;
            if ((routing & 0x20u) != 0 || stage == Stage::Mesh || (routing & 4u) != 0 || ((routing >> 3u) & 3u) == 1u)
                throw HarvestError("plan", "needs-ngg-state", "NGG/mesh or tessellation program: AnyPS5 decodes its stage configuration from the draw's QueueState (Graphics::DecodeShaderStages), not ported to the harvester yet");
            if (firstUser == 0) userCount += 8;
        }
        std::vector<std::uint32_t> userData(userCount);
        if (stage != Stage::Compute && stage != Stage::Fragment && s.type != 6) {
            vertex = AgcDriver::Graphics::DecodeVertexStageInfo(s.header, s.headerAddress, userData, nullptr, true, 8u - firstUser);
            // AnyPS5 PositionExportLayout (no user-data-tail continuation at registration).
            const auto outputs = state.context.find(0x207u);
            if (vertex && outputs != state.context.end()) {
                const auto bits = outputs->second & AgcDriver::Graphics::PositionExportLayoutBits;
                bool used = false;
                if (bits != 0) {
                    const auto decoded = ShaderRecompiler::RdnaInstructionDecoder{}.Decode(code);
                    used = std::any_of(decoded.instructions.begin(), decoded.instructions.end(), [](const auto& i) {
                        return i.family == ShaderRecompiler::RdnaInstructionFamily::EXP && i.exportTarget >= 0x0du && i.exportTarget <= 0x0fu && i.exportEnableMask != 0;
                    });
                }
                vertex->paClVsOutCntl = used ? bits : 0;
            }
        }
        const std::array<ShaderRecompiler::MemoryRegion, 2> memory{{{s.codeAddress, std::as_bytes(std::span(s.code))}, {s.headerAddress, std::span<const std::byte>(s.header)}}};
        ShaderRecompiler::RecompileRequest request{
            {stage, address, code, s.headerAddress, std::span<const std::byte>(s.header)},
            {wave, firstUser, userData, compute, pixel, vertex, memory, FloatMode(s, state)},
            stage == Stage::Compute ? AgcDriver::Metal::MetalComputeSpirvTarget(wave) : AgcDriver::Metal::MetalSpirvTarget(),
            {0, 0, 0, 128},
            graphics};
        request.useCache = false;
        ShaderRecompiler::RecompileResult result;
        try {
            result = ShaderRecompiler::Recompile(request);
        } catch (const std::exception& e) {
            throw HarvestError("recompile", ClassifyRecompileError(e.what()), e.what());
        }
        if (result.spirv.empty()) throw HarvestError("recompile", "no-spirv", "recompiler returned no SPIR-V");
        out.spirv = result.spirv.Copy();
        out.variantKey = SpirvVariantKey(out.spirv);
        out.ok = true;
        out.phase = "ok";
    } catch (const HarvestError& e) {
        out.phase = e.phase; out.code = e.code; out.message = e.what();
    } catch (const PayloadError& e) {
        out.phase = "payload"; out.code = e.code; out.message = e.what();
    } catch (const std::exception& e) {
        out.phase = out.phase.empty() ? "decode" : out.phase; out.code = "decode-" + ClassifyRecompileError(e.what()); out.message = e.what();
    }
    return out;
}

}
