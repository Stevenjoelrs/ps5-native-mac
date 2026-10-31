// libSceAgc shader objects (port of AnyPS5 libSceAgc Shader/ + Misc/ShaderFusion): CreateShader, Create/Update
// PrimState, Create/Update InterpolantMapping_0100, GetGsOversubscription, FuseShaderHalves_0200 and
// GetFusedShaderSize_0080, each through its NID export, on hand-built shader headers. Values marked "AnyPS5 golden"
// are the ones AnyPS5's own tests (libSceAgc/tests/*.cpp @5507642) assert.
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "fake_agc_driver.hpp"
#include "minitest.hpp"
#include "nid_pointer.hpp"
#include "prx/libSceAgc/Misc/include/ShaderFusion.hpp"
#include "prx/libSceAgc/Shader/include/ShaderConstants.hpp"
#include "SceShaders.hpp"

extern "C" {
int sceAgcCreateShader(Shader** dst, void* header, const volatile void* code);
int sceAgcCreatePrimState(ShaderRegister* cx_regs, ShaderRegister* uc_regs, const Shader* hs, const Shader* gs, std::uint32_t prim_type);
int sceAgcUpdatePrimState(ShaderRegister* cx_regs, ShaderRegister* uc_regs, std::uint32_t prim_type);
int sceAgcCreateInterpolantMapping_0100(ShaderRegister* regs, const Shader* gs, const Shader* ps);
int sceAgcUpdateInterpolantMapping_0100(ShaderRegister* regs, const Shader* vs, const Shader* ps);
int sceAgcGetGsOversubscription(ShaderRegister* regs, const Shader* gs, std::uint32_t budget, float factor);
}

NID_POINTER(agc_create_shader, "f3dg2CSgRKY");
NID_POINTER(agc_create_prim_state, "D9sr1xGUriE");
NID_POINTER(agc_update_prim_state, "Y3ymLfZ1384");
NID_POINTER(agc_create_interpolant_mapping, "HV4j+E0MBHE");
NID_POINTER(agc_update_interpolant_mapping, "k0E7vkgqAuE");
NID_POINTER(agc_gs_oversubscription, "NKIzURsgV7I");
NID_POINTER(agc_fuse_shader_halves, "fd5Bp5tGTgo");
NID_POINTER(agc_fused_shader_size, "dolOmWH+huQ");

namespace {

using namespace ShaderRegs;

template <class F>
bool Throws(F f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what()[0] != '\0';
    }
    return false;
}

std::size_t RegisteredShaders() {
    auto& log = prxtest::FakeDriver();
    std::lock_guard lock(log.mutex);
    return log.registeredShaders.size();
}

const void* LastRegisteredShader() {
    auto& log = prxtest::FakeDriver();
    std::lock_guard lock(log.mutex);
    return log.registeredShaders.back();
}

// The SDK stores the header's pointer fields as offsets relative to the field itself.
template <class T, class U>
T* Relative(T* const& field, U* target) {
    return reinterpret_cast<T*>(reinterpret_cast<std::uintptr_t>(target) - reinterpret_cast<std::uintptr_t>(&field));
}

ShaderSemantic Semantic(std::uint32_t id, std::uint32_t hardwareMapping, std::uint32_t f16) {
    ShaderSemantic value{};
    value.semantic = id;
    value.hardware_mapping = hardwareMapping;
    value.is_f16 = f16;
    return value;
}

}  // namespace

TEST(agc_create_shader_resolves_header_and_patches_program_address) {
    alignas(256) static std::uint8_t code[1024];
    Shader header{};
    std::array<ShaderRegister, 3> sh{{{0x00cu, 0x1234u}, {SPI_SHADER_PGM_LO_PS, 0x2u}, {SPI_SHADER_PGM_LO_PS + 1u, 0xabcdef00u}}};
    std::array<ShaderSemantic, 1> inputs{Semantic(1, 0, 0)};
    header.file_header = SHADER_FILE_HEADER_MAGIC;
    header.version = SHADER_VERSION;
    header.type = static_cast<std::uint8_t>(ShaderBinaryType::Ps);
    header.shader_size = 512;
    header.num_sh_registers = 3;
    header.sh_registers = Relative(header.sh_registers, sh.data());
    header.num_input_semantics = 1;
    header.input_semantics = Relative(header.input_semantics, inputs.data());
    const auto before = RegisteredShaders();
    Shader* created = nullptr;
    REQUIRE(Fn<int (*)(Shader**, void*, const volatile void*)>(agc_create_shader)(&created, &header, code) == 0);
    CHECK(created == &header);
    CHECK(created->code == code);
    CHECK(created->sh_registers == sh.data() && created->input_semantics == inputs.data());
    CHECK(created->cx_registers == nullptr && created->user_data == nullptr);
    const std::uint64_t address = reinterpret_cast<std::uintptr_t>(code) + (0x2ull << 8u);
    CHECK(sh[1].value == static_cast<std::uint32_t>(address >> 8u));
    CHECK(sh[2].value == (0xabcdef00u | static_cast<std::uint32_t>((address >> 40u) & 0xffu)));
    CHECK(sh[0].value == 0x1234u);
    CHECK(RegisteredShaders() == before + 1 && LastRegisteredShader() == &header);

    // Malformed binaries keep AnyPS5's Require semantics (host exception, nothing registered).
    Shader bad{};
    bad.file_header = 0x12345678u;
    CHECK(Throws([&] { sceAgcCreateShader(&created, &bad, code); }));
    bad.file_header = SHADER_FILE_HEADER_MAGIC;
    bad.version = SHADER_VERSION;
    bad.shader_size = 16;
    CHECK(Throws([&] { sceAgcCreateShader(&created, &bad, code + 4); }));  // code not 256-byte aligned
    CHECK(Throws([&] { sceAgcCreateShader(nullptr, &bad, code); }));
    bad.type = static_cast<std::uint8_t>(ShaderBinaryType::Cs);
    CHECK(Throws([&] { sceAgcCreateShader(&created, &bad, code); }));  // no COMPUTE_PGM_LO to patch
    CHECK(RegisteredShaders() == before + 1);
}

TEST(agc_prim_state_create_and_update) {
    ShaderSpecialRegs specials{};
    specials.ge_cntl = {GE_CNTL, 0x100u};
    specials.vgt_shader_stages_en = {VGT_SHADER_STAGES_EN, 0x2412010u};
    specials.vgt_gs_out_prim_type = {0x2ceu, 2};
    specials.ge_user_vgpr_en = {GE_USER_VGPR1, 0};
    Shader gs{};
    gs.type = static_cast<std::uint8_t>(ShaderBinaryType::Gs);
    gs.specials = &specials;
    std::array<ShaderRegister, 2> cx{};
    std::array<ShaderRegister, 3> uc{};
    // AnyPS5 golden (tests/ShaderHelpers.cpp HandBuiltUserVgprRegister).
    REQUIRE(Fn<int (*)(ShaderRegister*, ShaderRegister*, const Shader*, const Shader*, std::uint32_t)>(agc_create_prim_state)(cx.data(), uc.data(), nullptr, &gs, 4) == 0);
    CHECK(cx[0].offset == VGT_SHADER_STAGES_EN && cx[0].value == 0x2412010u);
    CHECK(cx[1].offset == VGT_GS_OUT_PRIM_TYPE && cx[1].value == static_cast<std::uint32_t>(GsOutputPrimitiveType::Triangles));
    CHECK(uc[0].offset == GE_CNTL && uc[0].value == 0x100u && uc[1].offset == GE_USER_VGPR1 && uc[2].offset == VGT_PRIMITIVE_TYPE && uc[2].value == 4);
    // Update to a line list: the GS output type follows (no GS/HS stage enabled), the primitive type changes.
    REQUIRE(Fn<int (*)(ShaderRegister*, ShaderRegister*, std::uint32_t)>(agc_update_prim_state)(cx.data(), uc.data(), 2) == 0);
    CHECK(cx[1].value == static_cast<std::uint32_t>(GsOutputPrimitiveType::Lines) && uc[2].value == 2);
    CHECK(sceAgcUpdatePrimState(nullptr, uc.data(), 7) == 0 && uc[2].value == 7);
    CHECK(sceAgcCreatePrimState(nullptr, nullptr, nullptr, nullptr, 4) == 0);  // nothing requested
    CHECK(Throws([&] { sceAgcCreatePrimState(cx.data(), uc.data(), nullptr, nullptr, 4); }));
    specials.ge_cntl.offset = 0x25cu;
    CHECK(Throws([&] { sceAgcCreatePrimState(cx.data(), uc.data(), nullptr, &gs, 4); }));
}

TEST(agc_interpolant_mapping_create_and_update) {
    std::array<ShaderSemantic, 5> inputs{Semantic(1, 0, 2), Semantic(2, 0, 2), Semantic(5, 0, 2), Semantic(3, 0, 0), Semantic(4, 0, 3)};
    inputs[0].is_flat_shaded = 1;
    inputs[0].default_value = 1;
    inputs[0].default_value_hi = 3;
    inputs[1].default_value_hi = 1;
    inputs[2].is_flat_shaded = 1;
    inputs[2].default_value_hi = 2;
    inputs[3].is_flat_shaded = 1;
    inputs[3].default_value = 2;
    std::array<ShaderSemantic, 4> outputs{Semantic(1, 7, 3), Semantic(2, 4, 1), Semantic(3, 9, 0), Semantic(4, 2, 1)};
    Shader gs{};
    gs.output_semantics = outputs.data();
    gs.num_output_semantics = static_cast<std::uint16_t>(outputs.size());
    Shader ps{};
    ps.input_semantics = inputs.data();
    ps.num_input_semantics = static_cast<std::uint32_t>(inputs.size());

    std::array<ShaderRegister, 32> created{};
    std::memset(created.data(), 0xcc, sizeof(created));
    REQUIRE(Fn<int (*)(ShaderRegister*, const Shader*, const Shader*)>(agc_create_interpolant_mapping)(created.data(), &gs, &ps) == 0);
    for (std::uint32_t i = 0; i < 32; ++i) CHECK(created[i].offset == SPI_PS_INPUT_CNTL_0 + i);
    CHECK(created[3].value == 0x00000609u);  // AnyPS5 golden: 32-bit interpolant
    CHECK(created[4].value == 0x03180002u);  // AnyPS5 golden: full f16 interpolant
    for (std::uint32_t i = 5; i < 32; ++i) CHECK(created[i].value == i);  // identity tail

    // Update against another producer rewrites only the pixel shader's inputs, with Create's values.
    std::array<ShaderSemantic, 4> outputs2{Semantic(1, 3, 3), Semantic(2, 11, 1), Semantic(3, 6, 0), Semantic(4, 12, 1)};
    Shader gs2{};
    gs2.output_semantics = outputs2.data();
    gs2.num_output_semantics = static_cast<std::uint16_t>(outputs2.size());
    auto updated = created;
    REQUIRE(Fn<int (*)(ShaderRegister*, const Shader*, const Shader*)>(agc_update_interpolant_mapping)(updated.data(), &gs2, &ps) == 0);
    std::array<ShaderRegister, 32> reference{};
    REQUIRE(sceAgcCreateInterpolantMapping_0100(reference.data(), &gs2, &ps) == 0);
    CHECK(std::memcmp(updated.data(), reference.data(), sizeof(updated)) == 0);
    CHECK(updated[3].value != created[3].value);  // the new producer's hardware mapping (6 vs 9) is used
    REQUIRE(sceAgcUpdateInterpolantMapping_0100(updated.data(), &gs, &ps) == 0);  // back to the first producer
    CHECK(std::memcmp(updated.data(), created.data(), sizeof(updated)) == 0);

    // Update writes nothing past the inputs, and nothing at all for a pixel shader without inputs.
    std::array<ShaderRegister, 32> sentinel{};
    std::memset(sentinel.data(), 0xcc, sizeof(sentinel));
    auto partial = sentinel;
    REQUIRE(sceAgcUpdateInterpolantMapping_0100(partial.data(), &gs, &ps) == 0);
    CHECK(std::memcmp(partial.data(), created.data(), 5 * sizeof(ShaderRegister)) == 0);
    CHECK(std::memcmp(partial.data() + 5, sentinel.data() + 5, 27 * sizeof(ShaderRegister)) == 0);
    Shader noInputs{};
    auto untouched = sentinel;
    CHECK(sceAgcUpdateInterpolantMapping_0100(untouched.data(), &gs, &noInputs) == 0);
    CHECK(std::memcmp(untouched.data(), sentinel.data(), sizeof(sentinel)) == 0);
    CHECK(Throws([&] { sceAgcUpdateInterpolantMapping_0100(untouched.data(), &gs, nullptr); }));
    CHECK(Throws([&] { sceAgcUpdateInterpolantMapping_0100(untouched.data(), nullptr, &ps); }));
    CHECK(Throws([&] { sceAgcUpdateInterpolantMapping_0100(nullptr, &gs, &ps); }));

    // A preparation transaction brackets every call and is committed only on success.
    auto& log = prxtest::FakeDriver();
    std::lock_guard lock(log.mutex);
    CHECK(log.preparationsBegun == log.preparationsEnded);
    CHECK(log.preparationsCommitted > 0 && log.preparationsCommitted < log.preparationsBegun);
}

TEST(agc_gs_oversubscription) {
    // AnyPS5 goldens (tests/GsOversubscription.cpp testBudgetLimits / testVertexBound).
    auto call = Fn<int (*)(ShaderRegister*, const Shader*, std::uint32_t, float)>(agc_gs_oversubscription);
    std::array<ShaderRegister, 2> regs{};
    REQUIRE(call(regs.data(), nullptr, 0, 0.5f) == 0);
    CHECK(regs[0].offset == GE_PC_ALLOC && regs[1].offset == SPI_SHADER_PGM_RSRC4_GS && regs[0].value == 0 && regs[1].value == 0);
    REQUIRE(call(regs.data(), nullptr, std::numeric_limits<std::uint32_t>::max(), 0.5f) == 0);
    CHECK(regs[0].value == 0x7ffu && regs[1].value == 0x7f0000u);
    std::array<ShaderRegister, 5> cx{{{VGT_GS_ONCHIP_CNTL, 2u << 11u}, {GE_NGG_SUBGRP_CNTL, 4}, {SPI_VS_OUT_CONFIG, 3u << 2u}, {PA_CL_VS_OUT_CNTL, 0}, {GE_MAX_OUTPUT_PER_SUBGROUP, 64}}};
    ShaderSpecialRegs specials{};
    specials.vgt_shader_stages_en = {VGT_SHADER_STAGES_EN, 0};
    Shader gs{};
    gs.cx_registers = cx.data();
    gs.num_cx_registers = static_cast<std::uint8_t>(cx.size());
    gs.specials = &specials;
    REQUIRE(sceAgcGetGsOversubscription(regs.data(), &gs, 1u << 20u, 0.5f) == 0);
    CHECK(regs[0].value == 0x3ffu && regs[1].value == 0x7f0000u);
    REQUIRE(sceAgcGetGsOversubscription(regs.data(), &gs, 64, 0.5f) == 0);
    CHECK(regs[0].value == 0 && regs[1].value == 0);
    CHECK(Throws([&] { sceAgcGetGsOversubscription(nullptr, &gs, 64, 0.5f); }));
}

TEST(agc_fuse_hull_shader_halves) {
    alignas(256) static std::uint8_t frontCode[256];
    ShaderSpecialRegs frontSpecials{}, backSpecials{};
    frontSpecials.vgt_shader_stages_en = {VGT_SHADER_STAGES_EN, 0};
    backSpecials.vgt_shader_stages_en = {VGT_SHADER_STAGES_EN, 0};
    constexpr std::uint32_t Chksum = 0x100u, Rsrc1 = 0x10Au, Rsrc2 = 0x10Bu;
    std::array<ShaderRegister, 4> frontSh{{{Chksum, 0x11u}, {Chksum, 0x22u}, {Rsrc1, 0x3u}, {Rsrc2, 0x0800000au}}};
    std::array<ShaderRegister, 6> backSh{{{Chksum, 0}, {Chksum, 0}, {Rsrc1, 0x1u}, {Rsrc2, 0x4u}, {SPI_SHADER_PGM_LO_LS, 0}, {SPI_SHADER_PGM_LO_LS + 1u, 0x55aa0000u}}};
    Shader front{}, back{};
    front.type = static_cast<std::uint8_t>(ShaderBinaryType::HsFront);
    front.specials = &frontSpecials;
    front.sh_registers = frontSh.data();
    front.num_sh_registers = static_cast<std::uint8_t>(frontSh.size());
    front.code = frontCode;
    back.type = static_cast<std::uint8_t>(ShaderBinaryType::HsBack);
    back.specials = &backSpecials;
    back.sh_registers = backSh.data();
    back.num_sh_registers = static_cast<std::uint8_t>(backSh.size());

    SizeAlign size{};
    REQUIRE(Fn<int (*)(SizeAlign*, const Shader*, const Shader*)>(agc_fused_shader_size)(&size, &front, &back) == 0);
    CHECK(size.m_size == backSh.size() * sizeof(ShaderRegister) && size.m_align == 4);

    std::array<ShaderRegister, 6> scratch{};
    Shader fused{};
    REQUIRE(Fn<int (*)(Shader*, const Shader*, const Shader*, void*)>(agc_fuse_shader_halves)(&fused, &front, &back, scratch.data()) == 0);
    CHECK(fused.type == static_cast<std::uint8_t>(ShaderBinaryType::Hs));
    CHECK(fused.sh_registers == scratch.data() && fused.num_sh_registers == backSh.size());
    CHECK(scratch[0].value == 0x11u && scratch[1].value == 0x22u);  // checksums from the front half
    CHECK((scratch[2].value & 0x3fu) == 0x3u);                       // VGPR count: max of both halves
    const auto address = reinterpret_cast<std::uint64_t>(frontCode);
    CHECK(scratch[4].value == static_cast<std::uint32_t>(address >> 8u));
    CHECK(scratch[5].value == (0x55aa0000u | static_cast<std::uint32_t>((address >> 40u) & 0xffu)));
    CHECK(backSh[0].value == 0 && backSh[4].value == 0);  // the back half itself is untouched
    CHECK(fused.user_data == nullptr);

    // Mismatched halves: GRAPHICS5_ERROR_INVALID_SHADER_HALVES (0x8A6C0008).
    Shader wrong = back;
    wrong.type = static_cast<std::uint8_t>(ShaderBinaryType::GsBack);
    CHECK(sceAgcFuseShaderHalves_0200(&fused, &front, &wrong, scratch.data()) == static_cast<int>(0x8a6c0008u));
    CHECK(sceAgcGetFusedShaderSize_0080(&size, &front, &wrong) == static_cast<int>(0x8a6c0008u));
    backSpecials.vgt_shader_stages_en.value = 1u << 21u;  // the halves disagree on the stage's wave size
    CHECK(sceAgcFuseShaderHalves_0200(&fused, &front, &back, scratch.data()) == static_cast<int>(0x8a6c0008u));
}
