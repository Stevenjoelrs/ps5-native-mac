// The remaining libSceAgc imports (P-2c): DcbSetIndexIndirectArgs(+GetSize), AcbSetFlip, Dcb/Acb workload-stream
// markers, DcbAtomicGds_0900, Begin/EndOcclusionQueryGetSize, DebugRaiseException, GetDefaultCxStateFlat - each
// through its NID export, packet layouts word by word, emitted size == GetSize, and every rejection path.
#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

#include "minitest.hpp"
#include "nid_pointer.hpp"
#include "prx/libSceAgc/AgcPackets.hpp"
#include "prx/libSceAgc/Command/include/RegisterDefaults.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "SceShaders.hpp"
#include "SceTypes.hpp"

extern "C" {
std::uint32_t* sceAgcDcbSetIndexIndirectArgs(CommandBuffer* buf, std::uint32_t dataOffsetInBytes, std::uint32_t reserved);
std::uint32_t sceAgcDcbSetIndexIndirectArgsGetSize();
std::uint32_t* sceAgcAcbSetFlip(CommandBuffer* buf, std::uint32_t videoOutHandle, std::int32_t displayBufferIndex, std::uint32_t flipMode, std::int64_t flipArg);
std::uint32_t* sceAgcDcbSetWorkloadsActive(CommandBuffer* buf, std::uint32_t stream_id, const std::uint32_t* workload_ids, std::uint32_t workload_count);
std::uint32_t* sceAgcDcbSetWorkloadComplete(CommandBuffer* buf, std::uint32_t stream_id, std::uint32_t workload_id);
std::uint32_t* sceAgcDcbSetWorkloadStreamInactive(CommandBuffer* buf, std::uint32_t streamId);
std::uint32_t* sceAgcAcbSetWorkloadsActive(CommandBuffer* buf, std::uint32_t streamId, const std::uint32_t* workloadIds, std::uint32_t workloadCount);
std::uint32_t* sceAgcAcbSetWorkloadComplete(CommandBuffer* buf, std::uint32_t streamId, std::uint32_t workloadId);
std::uint32_t* sceAgcAcbSetWorkloadStreamInactive(CommandBuffer* buf, std::uint32_t streamId);
std::uint32_t* sceAgcDcbAtomicGds_0900(CommandBuffer* buf, std::uint32_t control, std::uint32_t mode, std::uint32_t gdsOp, std::uint32_t src, std::uint16_t offset, std::uint16_t index, std::uint32_t mask, std::uint32_t data, std::uint64_t compareData, std::uint64_t extraData);
std::uint32_t sceAgcDcbBeginOcclusionQueryGetSize();
std::uint32_t sceAgcDcbEndOcclusionQueryGetSize();
int sceAgcDebugRaiseException(std::uint32_t exceptionId);
int sceAgcGetDefaultCxStateFlat(std::uint32_t* out, std::uint32_t first, std::uint32_t end, std::uint32_t state);
int sceAgcDriverRegisterWorkloadStream(std::uint32_t stream_id, const void* stream);
int sceAgcDriverUnregisterWorkloadStream(std::uint32_t stream_id);
}

NID_POINTER(agcm_index_indirect_args, "0o3VDdtA6nM");
NID_POINTER(agcm_index_indirect_args_size, "AFIh8SQkYlQ");
NID_POINTER(agcm_acb_set_flip, "ebixW91gpPw");
NID_POINTER(agcm_dcb_workloads_active, "LFSPFmGc9Hg");
NID_POINTER(agcm_dcb_workload_complete, "hEK26Wdny6s");
NID_POINTER(agcm_dcb_stream_inactive, "FneFypEDRgY");
NID_POINTER(agcm_acb_workloads_active, "rVOmPz2RBlg");
NID_POINTER(agcm_acb_workload_complete, "opR1JeJZCBU");
NID_POINTER(agcm_acb_stream_inactive, "FcgdDM3MB+k");
NID_POINTER(agcm_dcb_atomic_gds, "zARR5aCmkoY");
NID_POINTER(agcm_begin_occlusion_size, "ms1xVoZ-Vwc");
NID_POINTER(agcm_end_occlusion_size, "P1CugZ99Uzc");
NID_POINTER(agcm_debug_raise, "T6xuVw0KUJo");
NID_POINTER(agcm_default_cx_flat, "AAeX-U5-P3M");
NID_POINTER(agcm_init_0090, "23LRUSvYu1M");

namespace {

struct Fx {
    alignas(64) std::array<std::uint32_t, 512> words{};
    CommandBuffer cb{words.data(), words.data() + words.size(), words.data(), words.data() + words.size(), nullptr, nullptr, 0};
    std::size_t used() const { return static_cast<std::size_t>(cb.cursor_up - words.data()); }
};

template <class F>
bool Throws(F f) {
    try {
        f();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

constexpr std::uint32_t Nop(std::uint32_t words) { return 0xc0000000u | ((words - 2u) << 16u) | (0x10u << 8u); }

}  // namespace

TEST(agc_index_indirect_args_offset_mode_packet) {
    Fx f;
    auto* p = Fn<std::uint32_t* (*)(CommandBuffer*, std::uint32_t, std::uint32_t)>(agcm_index_indirect_args)(&f.cb, 0x40, 0);
    REQUIRE(p == f.words.data());
    CHECK(p[0] == 0xc0029100u);  // INDEX_ATTRIBUTES_INDIRECT, 4 dwords
    CHECK(p[1] == (0x40u | 1u) && p[2] == 0 && p[3] == 0);
    CHECK(f.used() * 4 == Fn<std::uint32_t (*)()>(agcm_index_indirect_args_size)());
    CHECK(Throws([&] { sceAgcDcbSetIndexIndirectArgs(&f.cb, 0x44, 0); }));  // records are 16-byte aligned
    CHECK(Throws([&] { sceAgcDcbSetIndexIndirectArgs(&f.cb, 0x40, 1); }));  // unknown third argument
    CHECK(f.used() == 4);
}

TEST(agc_acb_set_flip_matches_dcb_flip_packet) {
    Fx a, d;
    auto* acb = Fn<std::uint32_t* (*)(CommandBuffer*, std::uint32_t, std::int32_t, std::uint32_t, std::int64_t)>(agcm_acb_set_flip)(&a.cb, 3, 1, 2, -5);
    auto* dcb = sceAgcDcbSetFlip(&d.cb, 3, 1, 2, -5);
    REQUIRE(acb != nullptr && dcb != nullptr);
    CHECK(a.used() == AgcDriver::FlipPacketWords && d.used() == AgcDriver::FlipPacketWords);
    CHECK(std::memcmp(acb, dcb, AgcDriver::FlipPacketWords * 4) == 0);
    CHECK(acb[0] == AgcDriver::FlipPacketHeader && acb[1] == 3 && acb[2] == 1 && acb[3] == 2 && acb[4] == 0xfffffffbu && acb[5] == 0xffffffffu);
}

TEST(agc_workload_markers_on_both_queues) {
    using Active = std::uint32_t* (*)(CommandBuffer*, std::uint32_t, const std::uint32_t*, std::uint32_t);
    using Complete = std::uint32_t* (*)(CommandBuffer*, std::uint32_t, std::uint32_t);
    using Inactive = std::uint32_t* (*)(CommandBuffer*, std::uint32_t);
    const int descriptor = 0;
    const std::uint32_t ids[] = {0, 5, 63};
    // Unregistered stream: nothing emitted on either queue.
    Fx none;
    CHECK(Fn<Active>(agcm_dcb_workloads_active)(&none.cb, 9, ids, 3) == nullptr);
    CHECK(Fn<Active>(agcm_acb_workloads_active)(&none.cb, 9, ids, 3) == nullptr);
    CHECK(Fn<Complete>(agcm_dcb_workload_complete)(&none.cb, 9, 5) == nullptr);
    CHECK(Fn<Inactive>(agcm_acb_stream_inactive)(&none.cb, 9) == nullptr);
    CHECK(none.used() == 0);
    REQUIRE(sceAgcDriverRegisterWorkloadStream(9, &descriptor) == 0);
    for (int queue = 0; queue < 2; ++queue) {
        Fx f;
        auto active = Fn<Active>(queue == 0 ? agcm_dcb_workloads_active : agcm_acb_workloads_active);
        auto complete = Fn<Complete>(queue == 0 ? agcm_dcb_workload_complete : agcm_acb_workload_complete);
        auto inactive = Fn<Inactive>(queue == 0 ? agcm_dcb_stream_inactive : agcm_acb_stream_inactive);
        auto* a = active(&f.cb, 9, ids, 3);
        REQUIRE(a != nullptr);
        CHECK(a[0] == Nop(18) && a[1] == 9 && a[2] == ((1u << 0) | (1u << 5)) && a[3] == 0x80000000u);
        for (int i = 4; i < 18; ++i) CHECK(a[i] == 0);
        auto* c = complete(&f.cb, 9, 5);
        REQUIRE(c == a + 18);
        CHECK(c[0] == Nop(12) && c[1] == 9 && c[2] == 5 && c[3] == ~(1u << 5) && c[4] == 0xffffffffu);
        auto* n = inactive(&f.cb, 9);
        REQUIRE(n == c + 12);
        CHECK(n[0] == Nop(12) && n[1] == 9 && n[2] == 0xffffffffu && n[3] == 0 && n[4] == 0);
        CHECK(f.used() == 18 + 12 + 12);
        // Rejections emit nothing.
        const std::uint32_t dup[] = {4, 4};
        const std::uint32_t big[] = {64};
        CHECK(active(&f.cb, 9, dup, 2) == nullptr && active(&f.cb, 9, big, 1) == nullptr);
        CHECK(active(&f.cb, 9, ids, 0) == nullptr && active(&f.cb, 9, nullptr, 1) == nullptr);
        CHECK(complete(&f.cb, 9, 64) == nullptr && complete(nullptr, 9, 1) == nullptr && inactive(nullptr, 9) == nullptr);
        CHECK(f.used() == 42);
    }
    CHECK(sceAgcDriverUnregisterWorkloadStream(9) == 0);
    Fx after;
    CHECK(sceAgcDcbSetWorkloadStreamInactive(&after.cb, 9) == nullptr && after.used() == 0);
}

TEST(agc_dcb_atomic_gds_matches_acb_packet) {
    Fx d, a;
    auto* dcb = Fn<std::uint32_t* (*)(CommandBuffer*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint16_t, std::uint16_t, std::uint32_t, std::uint32_t, std::uint64_t, std::uint64_t)>(agcm_dcb_atomic_gds)(&d.cb, 0x261, 1, 1, 0x7f, 0x40, 2, 0xffffffffu, 7, 0x1122334455667788ull, 0x99aabbccddeeff00ull);
    auto* acb = sceAgcAcbAtomicGds_0900(&a.cb, 0x261, 1, 1, 0x7f, 0x40, 2, 0xffffffffu, 7, 0x1122334455667788ull, 0x99aabbccddeeff00ull);
    REQUIRE(dcb != nullptr && acb != nullptr && d.used() == a.used() && d.used() == 11);
    CHECK(std::memcmp(dcb, acb, d.used() * 4) == 0);
    CHECK(d.used() * 4 == sceAgcDcbAtomicGdsGetSize());  // 44 B (REVIEW_AGC_NET F1)
    CHECK(((dcb[0] >> 8u) & 0xffu) == 0x1du && dcb[2] == ((1u << 8u) | 0x3fu) && dcb[5] == 0x00ff00ffu && dcb[7] == 0x55667788u && dcb[10] == 0x99aabbccu);
}

TEST(agc_occlusion_sizes_debug_exception) {
    CHECK(Fn<std::uint32_t (*)()>(agcm_begin_occlusion_size)() == 16);
    CHECK(Fn<std::uint32_t (*)()>(agcm_end_occlusion_size)() == 16);
    CHECK(Fn<int (*)(std::uint32_t)>(agcm_debug_raise)(0x1234) == 0);
}

TEST(agc_default_cx_state_flat) {
    std::uint32_t state = 0;
    REQUIRE(Fn<int (*)(std::uint32_t*, std::uint32_t)>(agcm_init_0090)(&state, 10) == 0);
    std::array<std::uint32_t, 0x400> flat{};
    flat.fill(0xdeadbeefu);
    auto call = Fn<int (*)(std::uint32_t*, std::uint32_t, std::uint32_t, std::uint32_t)>(agcm_default_cx_flat);
    REQUIRE(call(flat.data(), 0, 0x400, state) == 0);
    std::uint32_t count = 0;
    const ShaderRegister* defaults = Agc::Command::ContextRegisterDefaults(10, count);
    REQUIRE(count > 0);
    std::array<bool, 0x400> listed{};
    for (std::uint32_t i = 0; i < count; ++i) {
        if (defaults[i].offset >= 0x400 || listed[defaults[i].offset]) continue;
        listed[defaults[i].offset] = true;
        CHECK(flat[defaults[i].offset] == defaults[i].value);
    }
    std::uint32_t unlisted = 0;
    for (std::uint32_t i = 0; i < 0x400; ++i) {
        CHECK(flat[i] != 0xdeadbeefu);  // every slot written
        if (!listed[i]) { CHECK(flat[i] == 0); ++unlisted; }
    }
    CHECK(unlisted > 0 && unlisted < 0x400);
    // A sub-range writes exactly end - first slots, relative to first.
    std::array<std::uint32_t, 0x20> part{};
    part.fill(0xdeadbeefu);
    REQUIRE(sceAgcGetDefaultCxStateFlat(part.data(), 0x200, 0x210, state) == 0);
    for (std::uint32_t i = 0; i < 0x10; ++i) CHECK(part[i] == flat[0x200 + i]);
    for (std::uint32_t i = 0x10; i < 0x20; ++i) CHECK(part[i] == 0xdeadbeefu);
    // The title's wrapper bounds (eboot 0x48efbb0): 0x8A6C0044 otherwise.
    constexpr int Bad = static_cast<int>(0x8A6C0044u);
    CHECK(sceAgcGetDefaultCxStateFlat(flat.data(), 0, 0x401, state) == Bad);
    CHECK(sceAgcGetDefaultCxStateFlat(flat.data(), 0x400, 0x400, state) == Bad);
    CHECK(sceAgcGetDefaultCxStateFlat(flat.data(), 5, 5, state) == Bad);
    CHECK(sceAgcGetDefaultCxStateFlat(nullptr, 0, 0x400, state) == Bad);
}
