// SPDX-License-Identifier: GPL-2.0-only
// GX-EARLY-RETIRE: register filter, program store cache and verify classification (core/EarlyRetire.hpp).
#include "EarlyRetire.hpp"
#include "TestMain.hpp"
#include <string>
#include <vector>

using namespace AgcDriver::Metal::EarlyRetire;

namespace {

// A UE-style occlusion-query box: CB normal mode with every channel masked, depth test (LEQUAL) without depth
// write on a D32 surface, stencil off, NGG-less vertex routing (PRIMGEN_EN), triangle list.
DrawRegisters OcclusionBox() {
    DrawRegisters r;
    r.renderControl = 0;
    r.depthView = 0;
    r.zInfo = 3;                   // Z_32_FLOAT
    r.stencilInfo = 0;             // no stencil plane
    r.targetMask = 0;              // CB_TARGET_MASK: nothing written
    r.shaderMask = 0xf;            // the pixel shader exports MRT0
    r.stencilRefMask = 0x00ff0000; // a write mask that only matters with a stencil test
    r.stencilRefMaskBack = 0x00ff0000;
    r.depthControl = 0x2u | (3u << 4u);  // Z_ENABLE, ZFUNC LEQUAL, no Z_WRITE
    r.colorControl = 0xcc0010u;    // MODE normal, ROP3 copy
    r.shaderStages = 0x2000u;      // PRIMGEN_EN
    r.primitiveType = 4;           // triangle list
    r.colorInfo[0] = 0xa << 2;     // a valid format
    return r;
}

std::string Verdict(const DrawRegisters& r) { return Name(ClassifyRegisters(r)); }

}

TEST(EarlyRetireOcclusionBoxIsACandidate) {
    CHECK_EQ(Verdict(OcclusionBox()), std::string("candidate"));
}

TEST(EarlyRetireColourWrites) {
    auto r = OcclusionBox();
    r.targetMask = 0xf;
    CHECK_EQ(Verdict(r), std::string("colour_writes"));
    // A slot the shader does not export is never written (ColorWriteMask = target & shader mask).
    r.shaderMask = 0xf0;
    CHECK_EQ(Verdict(r), std::string("candidate"));
    // A written slot with an INVALID CB_COLOR_INFO format is not bound.
    r.shaderMask = 0xf;
    r.colorInfo[0] = 0;
    CHECK_EQ(Verdict(r), std::string("candidate"));
    // An absent CB_COLOR_INFO keeps the slot (conservative, as ColorWriteMask).
    r.colorInfo[0].reset();
    CHECK_EQ(Verdict(r), std::string("colour_writes"));
    // CB_COLOR_CONTROL.MODE 0 disables colour writes whatever the masks.
    r.colorControl = 0xcc0000u;
    CHECK_EQ(Verdict(r), std::string("candidate"));
    // Normal mode without the mask registers: unknown.
    r = OcclusionBox();
    r.targetMask.reset();
    CHECK_EQ(Verdict(r), std::string("unknown_register"));
}

TEST(EarlyRetireColourMetadataPasses) {
    for (const std::uint32_t mode : {2u, 3u, 4u, 5u, 6u, 7u}) {
        auto r = OcclusionBox();
        r.colorControl = 0xcc0000u | (mode << 4u);
        CHECK_EQ(Verdict(r), std::string("colour_metadata_pass"));
    }
}

TEST(EarlyRetireDepthWrites) {
    auto r = OcclusionBox();
    r.depthControl = *r.depthControl | 4u;  // Z_WRITE_ENABLE
    CHECK_EQ(Verdict(r), std::string("depth_writes"));
    r.depthView = 0x01000000u;  // Z_READ_ONLY
    CHECK_EQ(Verdict(r), std::string("candidate"));
    r.depthView = 0;
    r.zInfo = 0;  // no depth plane
    CHECK_EQ(Verdict(r), std::string("candidate"));
    r.zInfo = 3;
    r.depthControl = 4u;  // Z_WRITE without Z_ENABLE: decodeDepth writes depth only with the test on
    CHECK_EQ(Verdict(r), std::string("candidate"));
}

TEST(EarlyRetireStencilWrites) {
    auto r = OcclusionBox();
    r.stencilInfo = 1;  // a stencil plane
    r.depthControl = *r.depthControl | 1u;  // STENCIL_ENABLE
    CHECK_EQ(Verdict(r), std::string("stencil_writes"));
    r.stencilRefMask = 0x0000ff00u;  // compare mask only
    CHECK_EQ(Verdict(r), std::string("candidate"));
    r.depthControl = *r.depthControl | 0x80u;  // BACKFACE_ENABLE: the back face's write mask counts
    CHECK_EQ(Verdict(r), std::string("stencil_writes"));
    r.stencilRefMaskBack = 0;
    CHECK_EQ(Verdict(r), std::string("candidate"));
    r.stencilRefMaskBack.reset();  // absent: counts as writing
    CHECK_EQ(Verdict(r), std::string("stencil_writes"));
    r.depthView = 0x02000000u;  // STENCIL_READ_ONLY
    CHECK_EQ(Verdict(r), std::string("candidate"));
    r.depthView = 0;
    r.stencilInfo = 0;  // no stencil plane: the test is off
    CHECK_EQ(Verdict(r), std::string("candidate"));
}

TEST(EarlyRetireDepthMaintenance) {
    for (const std::uint32_t bits : {1u, 2u, 4u, 8u, 0x10u, 0x80u, 0x1000u}) {
        auto r = OcclusionBox();
        r.renderControl = bits;
        CHECK_EQ(Verdict(r), std::string("depth_maintenance"));
    }
    auto r = OcclusionBox();
    r.renderControl = 0x2060u;  // compression disables: no maintenance work
    CHECK_EQ(Verdict(r), std::string("candidate"));
}

TEST(EarlyRetireStagePathAndStreamout) {
    auto r = OcclusionBox();
    r.shaderStages = 0x2020u;  // GS_EN: NGG geometry path (mesh on Metal)
    CHECK_EQ(Verdict(r), std::string("stage_path"));
    r.shaderStages = 0x2004u;  // HS_EN
    CHECK_EQ(Verdict(r), std::string("stage_path"));
    for (const std::uint32_t primitive : {7u, 9u, 17u}) {
        r = OcclusionBox();
        r.primitiveType = primitive;
        CHECK_EQ(Verdict(r), std::string("stage_path"));
    }
    r = OcclusionBox();
    r.streamoutConfig = 1;
    CHECK_EQ(Verdict(r), std::string("streamout"));
    r = OcclusionBox();
    r.streamoutBufferConfig = 0xf;
    CHECK_EQ(Verdict(r), std::string("streamout"));
}

TEST(EarlyRetireRequiredRegisters) {
    auto r = OcclusionBox();
    r.shaderStages.reset();
    CHECK_EQ(Verdict(r), std::string("unknown_register"));
    r = OcclusionBox();
    r.primitiveType.reset();
    CHECK_EQ(Verdict(r), std::string("unknown_register"));
    r = OcclusionBox();
    r.colorControl.reset();
    CHECK_EQ(Verdict(r), std::string("unknown_register"));
    r = OcclusionBox();
    r.depthControl.reset();
    CHECK_EQ(Verdict(r), std::string("unknown_register"));
}

TEST(EarlyRetireCodeHash) {
    std::vector<std::uint32_t> code(300);
    for (std::size_t i = 0; i < code.size(); ++i) code[i] = static_cast<std::uint32_t>(i * 2654435761u);
    const auto base = CodeHash(code);
    CHECK_EQ(CodeHash(code), base);
    auto other = code;
    other[0] ^= 1;  // first 64 dwords
    CHECK(CodeHash(other) != base);
    other = code;
    other[299] ^= 1;  // last 64 dwords
    CHECK(CodeHash(other) != base);
    other = code;
    other.push_back(0);  // length
    CHECK(CodeHash(other) != base);
    // Short programs: every dword counts once (head and tail overlap).
    std::vector<std::uint32_t> small{1, 2, 3};
    std::vector<std::uint32_t> smallOther{1, 2, 4};
    CHECK(CodeHash(small) != CodeHash(smallOther));
    CHECK(CodeHash(std::span<const std::uint32_t>{}) != CodeHash(small));
}

TEST(EarlyRetireProgramStoreCache) {
    ProgramStoreCache cache(4);
    const ProgramKey vs{0x1000, 11}, ps{0x2000, 22};
    CHECK(cache.Lookup(vs) == StoreKnowledge::Unknown);
    cache.Learn(vs, false);
    CHECK(cache.Lookup(vs) == StoreKnowledge::NoStores);
    // Same address, other code: a new program.
    CHECK(cache.Lookup(ProgramKey{0x1000, 12}) == StoreKnowledge::Unknown);
    // A store is sticky: a later store-free observation (another variant) does not undo it.
    cache.Learn(ps, true);
    CHECK(cache.Lookup(ps) == StoreKnowledge::MayStore);
    cache.Learn(ps, false);
    CHECK(cache.Lookup(ps) == StoreKnowledge::MayStore);
    cache.Learn(vs, true);
    CHECK(cache.Lookup(vs) == StoreKnowledge::MayStore);
    // At capacity a new key forgets everything (Unknown: conservative).
    cache.Learn(ProgramKey{3, 3}, false);
    cache.Learn(ProgramKey{4, 4}, false);
    CHECK_EQ(cache.Size(), std::size_t{4});
    cache.Learn(ProgramKey{5, 5}, false);
    CHECK_EQ(cache.Size(), std::size_t{1});
    CHECK(cache.Lookup(vs) == StoreKnowledge::Unknown);
    CHECK(cache.Lookup(ps) == StoreKnowledge::Unknown);
    CHECK(cache.Lookup(ProgramKey{5, 5}) == StoreKnowledge::NoStores);
}

TEST(EarlyRetireVerifyOutcome) {
    LateObservation late;
    CHECK(Verify(late) == VerifyOutcome::Unreached);
    CHECK(!Learnable(late));
    late.evaluations = 1;
    late.retired = true;
    CHECK(Verify(late) == VerifyOutcome::Agree);
    CHECK(Learnable(late));
    late.retired = false;
    CHECK(Verify(late) == VerifyOutcome::Disagree);
    late.evaluations = 2;
    CHECK(Verify(late) == VerifyOutcome::Ambiguous);
    CHECK(!Learnable(late));
}
