#include "minitest.hpp"

#include <array>
#include <cstdint>
#include <cstring>

#include "prx/libSceAgc/Agc.hpp"

namespace {

struct BufferFixture {
    std::array<std::uint32_t, 128> words{};
    rt::agc::CommandBuffer buffer{words.data(), words.data() + words.size(), words.data(),
                                  words.data() + words.size(), nullptr, nullptr, 0};
};

std::uint32_t Header(std::uint32_t dwords, std::uint32_t packet, std::uint32_t reg = 0) {
    const auto encoded = static_cast<std::uint16_t>(dwords - 2u);
    return 0xc0000000u | ((static_cast<std::uint32_t>(encoded) & 0x3fffu) << 16u) |
           ((packet & 0xffu) << 8u) | ((reg & 0x3fu) << 2u);
}

} // namespace

TEST(agc_command_buffer_layout_and_nop) {
    BufferFixture f;
    CHECK(AgcInit_nid_postfix(nullptr, 13) == 0);
    CHECK(AgcSuspendPoint_nid_postfix() == 0);
    CHECK(AgcCbNop_nid_postfix(nullptr, 1) == nullptr);
    CHECK(AgcCbNop_nid_postfix(&f.buffer, 0) == nullptr);

    auto* nop = AgcCbNop_nid_postfix(&f.buffer, 1);
    CHECK(nop == f.words.data());
    CHECK(nop[0] == Header(1, 0x10));
    CHECK(AgcGetPacketSize_nid_postfix(nop) == 1);
    CHECK(AgcCbNopGetSize_nid_postfix(3) == 12);
    CHECK(rt::agc::UsedDwords(f.buffer) == 1);
}

TEST(agc_dispatch_register_and_draw_packers) {
    BufferFixture f;
    auto* dispatch = AgcCbDispatch_nid_postfix(&f.buffer, 2, 3, 4, 0xffffu);
    CHECK(dispatch != nullptr);
    CHECK(dispatch[0] == Header(5, 0x15));
    CHECK(dispatch[1] == 2 && dispatch[2] == 3 && dispatch[3] == 4);
    CHECK(dispatch[4] == ((0xffffu & 0xa038u) | 0x41u));
    CHECK(AgcCbDispatchGetSize_nid_postfix() == 20);

    const std::uint32_t values[] = {10, 20, 30};
    auto* range = AgcCbSetShRegisterRangeDirect_nid_postfix(&f.buffer, 0x12345, values, 3);
    CHECK(range != nullptr && range[0] == Header(5, 0x76));
    CHECK(range[1] == 0x2345 && range[2] == 10 && range[4] == 30);
    CHECK(AgcCbSetShRegisterRangeDirectGetSize_nid_postfix(3) == 20);

    const rt::agc::ShaderRegister regs[] = {{4, 0xaa}, {5, 0xbb}, {9, 0xcc}};
    auto* first = AgcCbSetShRegistersDirect_nid_postfix(&f.buffer, regs, 3);
    CHECK(first != nullptr && first[0] == Header(4, 0x76));
    CHECK(first[1] == 4 && first[2] == 0xaa && first[3] == 0xbb);
    auto* second = first + 4;
    CHECK(second[0] == Header(3, 0x76) && second[1] == 9 && second[2] == 0xcc);

    auto* draw = AgcDcbDrawIndexAuto_nid_postfix(&f.buffer, 17, 0x12345678ull);
    CHECK(draw != nullptr && draw[0] == Header(3, 0x2d) && draw[1] == 17);
    CHECK(draw[2] == (((0x12345678u >> 3u) & 0x20u) | 2u));
    CHECK(AgcDcbDrawIndexAutoGetSize_nid_postfix() == 12);

    const std::uint32_t index_words[4] = {};
    auto* indexed = AgcDcbDrawIndex_nid_postfix(&f.buffer, 4, index_words, 0);
    CHECK(indexed != nullptr && indexed[0] == Header(6, 0x27));
    CHECK(indexed[1] == 4 && indexed[2] == static_cast<std::uint32_t>(
                                  reinterpret_cast<std::uintptr_t>(index_words)));
    CHECK(indexed[4] == 4 && indexed[5] == 0);
    CHECK(AgcDcbDrawIndexGetSize_nid_postfix() == 24);
    CHECK(AgcDcbDrawIndex_nid_postfix(&f.buffer, 1, nullptr, 0) == nullptr);

    auto* offset = AgcDcbDrawIndexOffset_nid_postfix(&f.buffer, 12, 8, 0);
    CHECK(offset != nullptr && offset[0] == Header(5, 0x35));
    CHECK(offset[1] == 8 && offset[2] == 12 && offset[3] == 8 && offset[4] == 0);
    CHECK(AgcDcbDrawIndexOffsetGetSize_nid_postfix() == 20);

    auto* base = AgcDcbSetBaseIndirectArgs_nid_postfix(&f.buffer, 3, index_words);
    CHECK(base != nullptr && base[0] == (Header(4, 0x11) | (3u << 1u)) && base[1] == 1);
}

TEST(agc_index_event_and_markers) {
    BufferFixture f;
    auto* index_type = AgcDcbSetIndexSize_nid_postfix(&f.buffer, 2, 1);
    CHECK(index_type != nullptr && index_type[0] == Header(3, 0x7a));
    CHECK(index_type[1] == (0x20000000u | 0x243u));
    CHECK(index_type[2] == (0x400u | 2u | (1u << 6u)));

    auto* index_base = AgcDcbSetIndexBuffer_nid_postfix(&f.buffer, 0x1122334455667788ull);
    CHECK(index_base != nullptr && index_base[0] == Header(3, 0x26));
    CHECK(index_base[1] == 0x55667788u && index_base[2] == 0x11223344u);
    CHECK(AgcDcbSetIndexBuffer_nid_postfix(&f.buffer, 3) == nullptr);

    auto* index_count = AgcDcbSetIndexCount_nid_postfix(&f.buffer, 99);
    CHECK(index_count != nullptr && index_count[0] == Header(2, 0x13) && index_count[1] == 99);
    auto* instances = AgcDcbSetNumInstances_nid_postfix(&f.buffer, 7);
    CHECK(instances != nullptr && instances[0] == Header(2, 0x2f) && instances[1] == 7);
    CHECK(AgcDcbSetNumInstancesGetSize_nid_postfix() == 8);

    auto* event = AgcDcbEventWrite_nid_postfix(&f.buffer, 7, nullptr);
    CHECK(event != nullptr && event[0] == Header(2, 0x46) && event[1] == 0x407);
    CHECK(AgcDcbEventWriteGetSize_nid_postfix(7) == 8);
    CHECK(AgcDcbEventWrite_nid_postfix(&f.buffer, 0x38, f.words.data()) != nullptr);
    CHECK(AgcDcbEventWriteGetSize_nid_postfix(0x38) == 16);
    CHECK(AgcDcbEventWrite_nid_postfix(&f.buffer, 0x40, nullptr) == nullptr);

    auto* marker = AgcDcbPushMarker_nid_postfix(&f.buffer, "scene", 0xff00ff00u);
    CHECK(marker != nullptr && marker[0] == Header(3, 0x10, 0x0b));
    CHECK(std::memcmp(marker + 1, "scene", 5) == 0);
    CHECK(AgcDcbSetMarker_nid_postfix(&f.buffer, "set", 0) != nullptr);
    CHECK(AgcDcbPopMarker_nid_postfix(&f.buffer) != nullptr);
    CHECK(AgcAcbPushMarker_nid_postfix(&f.buffer, "acb", 0) != nullptr);
    CHECK(AgcAcbSetMarker_nid_postfix(&f.buffer, "acb2", 0) != nullptr);
    CHECK(AgcAcbPopMarker_nid_postfix(&f.buffer) != nullptr);
    CHECK(AgcDcbStallCommandBufferParser_nid_postfix(&f.buffer) != nullptr);
}

TEST(agc_packet_predication_and_direct_registers) {
    BufferFixture f;
    auto* sh = AgcDcbSetShRegisterDirect_nid_postfix(&f.buffer, {0x10001, 0x1234});
    auto* cx = AgcDcbSetCxRegisterDirect_nid_postfix(&f.buffer, {0x10002, 0x5678});
    auto* uc = AgcDcbSetUcRegisterDirect_nid_postfix(&f.buffer, {0x10003, 0x9abc});
    CHECK(sh && cx && uc);
    CHECK(sh[0] == Header(3, 0x76) && sh[1] == 1 && sh[2] == 0x1234);
    CHECK(cx[0] == Header(3, 0x69) && cx[1] == 2 && cx[2] == 0x5678);
    CHECK(uc[0] == Header(3, 0x79) && uc[1] == 3 && uc[2] == 0x9abc);
    CHECK(AgcDcbSetCxRegisterDirectGetSize_nid_postfix() == 12);
    CHECK(AgcSetPacketPredication_nid_postfix(cx, 1) == 0 && (cx[0] & 1u) == 1u);
    CHECK(AgcSetPacketPredication_nid_postfix(cx, 0) == 0 && (cx[0] & 1u) == 0u);
    CHECK(AgcSetPacketPredication_nid_postfix(nullptr, 1) == -1);
}

TEST(agc_indirect_register_packers_and_patches) {
    BufferFixture f;
    constexpr int kInvalidPacket = static_cast<int>(0x8a6c000cu);
    const rt::agc::ShaderRegister regs[] = {{4, 0xaa}, {5, 0xbb}};
    auto* cx = AgcDcbSetCxRegistersIndirect_nid_postfix(&f.buffer, regs, 2);
    auto* sh = AgcDcbSetShRegistersIndirect_nid_postfix(&f.buffer, regs, 3);
    auto* uc = AgcDcbSetUcRegistersIndirect_nid_postfix(&f.buffer, regs, 4);
    CHECK(cx && sh && uc);
    CHECK(cx[0] == Header(5, 0x9f) && cx[3] == 0x80000000u && cx[4] == 2);
    CHECK(sh[0] == Header(5, 0x63) && sh[3] == 0x80000000u && sh[4] == 3);
    CHECK(uc[0] == Header(5, 0x64) && uc[3] == 0x80000000u && uc[4] == 4);
    CHECK(AgcDcbSetCxRegistersIndirectGetSize_nid_postfix() == 20);
    CHECK(AgcDcbSetShRegistersIndirectGetSize_nid_postfix() == 20);

    CHECK(AgcSetCxRegIndirectPatchSetNumRegisters_nid_postfix(cx, 7) == 0 && cx[4] == 7);
    CHECK(AgcSetCxRegIndirectPatchAddRegisters_nid_postfix(cx, 3) == 0 && cx[4] == 10);
    CHECK(AgcSetShRegIndirectPatchSetNumRegisters_nid_postfix(sh, 9) == 0 && sh[4] == 9);
    CHECK(AgcSetUcRegIndirectPatchAddRegisters_nid_postfix(uc, 5) == 0 && uc[4] == 9);
    CHECK(AgcSetCxRegIndirectPatchSetAddress_nid_postfix(cx, regs) == 0);
    CHECK(AgcSetShRegIndirectPatchSetAddress_nid_postfix(sh, regs) == 0);
    CHECK(AgcSetUcRegIndirectPatchSetAddress_nid_postfix(uc, regs) == 0);
    CHECK(AgcSetCxRegIndirectPatchSetNumRegisters_nid_postfix(sh, 1) == kInvalidPacket);
    std::uint32_t invalid[5]{};
    CHECK(AgcSetCxRegIndirectPatchSetNumRegisters_nid_postfix(invalid, 1) == kInvalidPacket);
}

// REVIEW_AGC_NET F2: a command buffer without a down cursor (cursor_down == nullptr) has its whole
// [cursor_up, top) range available, as the AnyPS5 packet builders (Agc::Command::Allocate) treat it; the Agc.cpp
// packers refused it (nullptr) or called the out-of-space callback for every packet.
TEST(agc_packers_accept_buffer_without_down_cursor) {
    BufferFixture f;
    f.buffer.cursor_down = nullptr;
    auto* draw = AgcDcbDrawIndexAuto_nid_postfix(&f.buffer, 3, 0);
    CHECK(draw == f.words.data() && draw[0] == Header(3, 0x2d) && draw[1] == 3);
    auto* count = AgcDcbSetIndexCount_nid_postfix(&f.buffer, 9);
    CHECK(count == f.words.data() + 3 && rt::agc::UsedDwords(f.buffer) == 5);

    // Exactly to `top`, then exhausted (no callback: nullptr, nothing written past top).
    BufferFixture g;
    g.buffer.cursor_down = nullptr;
    g.buffer.top = g.words.data() + 5;
    g.words[5] = 0xdeadbeefu;
    CHECK(AgcCbDispatch_nid_postfix(&g.buffer, 1, 1, 1, 0) == g.words.data());
    CHECK(AgcCbNop_nid_postfix(&g.buffer, 1) == nullptr && g.words[5] == 0xdeadbeefu && rt::agc::UsedDwords(g.buffer) == 5);

    // reserved_dw still applies to the [cursor_up, top) range.
    BufferFixture r;
    r.buffer.cursor_down = nullptr;
    r.buffer.top = r.words.data() + 4;
    r.buffer.reserved_dw = 2;
    CHECK(AgcDcbSetIndexCount_nid_postfix(&r.buffer, 1) != nullptr && AgcDcbSetIndexCount_nid_postfix(&r.buffer, 1) == nullptr);
}
