// libSceAgc packet builders (port of AnyPS5 libSceAgc Acb/Cb/DcbDraw/DcbFlow/DcbState/Misc/Patch/Predication):
// every packet is checked word by word where the layout matters, its size against the matching *GetSize, and
// round-tripped through AnyPS5's reference PM4 decoder (anyps5_pm4_ref.cpp: Validate, Execute into a
// QueueState, ResolveDraw, DecodeWait, DecodeLabelWrite, DecodeMemoryCopy, ...), the decoder the gfx side
// consumes command buffers with. Packets the reference decoder does not accept yet (ATOMIC_MEM, ATOMIC_GDS,
// MEM_SEMAPHORE, INDIRECT_BUFFER, SET_CONFIG_REG) are checked for layout and for the decoder's stated reason,
// so a decoder change that starts accepting them shows up here.
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

#include "minitest.hpp"
#include "native_bridge.hpp"
#include "nid_pointer.hpp"
#include "prx/libSceAgc/Agc.hpp"
#include "prx/libSceAgc/AgcPackets.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"

namespace {

namespace Pm4 = AgcDriver::Pm4;
using AgcDriver::QueueState;

struct Fx {
    alignas(64) std::array<std::uint32_t, 2048> words{};
    CommandBuffer cb{words.data(), words.data() + words.size(), words.data(), words.data() + words.size(), nullptr, nullptr, 0};
    std::size_t used() const { return static_cast<std::size_t>(cb.cursor_up - words.data()); }
    rt::agc::CommandBuffer* rt() { return reinterpret_cast<rt::agc::CommandBuffer*>(&cb); }
};

template <class T>
std::uint64_t A(T* p) { return reinterpret_cast<std::uintptr_t>(p); }

std::span<const std::uint32_t> P(const std::uint32_t* p) { return {p, Pm4::PacketWords(p[0])}; }

std::uint32_t Op(const std::uint32_t* p) { return (p[0] >> 8u) & 0xffu; }

// Validates every packet in [begin, end) on `queue` (0 graphics, 1 compute); false if one is rejected.
bool ValidRange(const std::uint32_t* begin, const std::uint32_t* end, std::uint32_t queue) {
    try {
        while (begin < end) {
            const auto packet = P(begin);
            Pm4::Validate(packet, queue);
            begin += packet.size();
        }
        return begin == end;
    } catch (const std::exception& error) {
        std::printf("  decoder rejected packet 0x%08x: %s\n", begin[0], error.what());
        return false;
    }
}

bool Valid(const std::uint32_t* packet, std::uint32_t queue) { return ValidRange(packet, packet + P(packet).size(), queue); }

template <class F>
bool Throws(F&& f) {
    try {
        f();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

// Bytes the builder call `emit` appended to f's buffer.
template <class F>
std::size_t Emitted(Fx& f, F&& emit) {
    const auto before = f.used();
    emit();
    return (f.used() - before) * 4u;
}

}  // namespace

TEST(agc_packets_dma_copy_write_data_roundtrip) {
    Fx f;
    alignas(256) static std::uint32_t src[16], dst[16], dst2[16];
    for (std::uint32_t i = 0; i < 16; ++i) src[i] = 0x1000u + i;
    std::memset(dst, 0, sizeof(dst));

    // DMA_DATA memory -> memory on the graphics queue.
    std::uint32_t* dma = nullptr;
    CHECK(Emitted(f, [&] { dma = sceAgcDcbDmaData(&f.cb, 0, 0, 0, A(dst), 0, 0, A(src), 64, 0, 0, 0); }) == sceAgcDcbDmaDataGetSize());
    CHECK(Op(dma) == 0x50 && P(dma).size() == 7 && dma[6] == 64);
    CHECK(Valid(dma, 0));
    auto copy = Pm4::DecodeMemoryCopy(P(dma));
    CHECK(copy.has_value() && copy->source == A(src) && copy->destination == A(dst) && copy->bytes == 64);
    QueueState q;
    Pm4::Execute(P(dma), q);
    CHECK(std::memcmp(src, dst, 64) == 0);
    // Patch both addresses (sceAgcDmaDataPatchSet*), the decoder sees the new range.
    CHECK(sceAgcDmaDataPatchSetDstAddressOrOffset(dma, A(dst2)) == 0);
    CHECK(sceAgcDmaDataPatchSetSrcAddressOrOffsetOrImmediate(dma, A(src + 4)) == 0);
    copy = Pm4::DecodeMemoryCopy(P(dma));
    CHECK(copy.has_value() && copy->source == A(src + 4) && copy->destination == A(dst2));

    // DMA_DATA immediate pattern on the compute queue.
    std::uint32_t* fill = nullptr;
    CHECK(Emitted(f, [&] { fill = sceAgcAcbDmaData(&f.cb, 0, 0, A(dst), 2, 0, 0xabcd1234u, 16, 0, 0); }) == sceAgcAcbDmaDataGetSize());
    CHECK(Valid(fill, 1) && Pm4::DmaSource(P(fill)) == Pm4::DmaSourceData);
    Pm4::Execute(P(fill), q);
    CHECK(dst[0] == 0xabcd1234u && dst[3] == 0xabcd1234u && dst[4] == src[4]);

    // COPY_DATA immediate -> memory: the Agc graphics selectors are the decoder's (src 10 = immediate, dst 4 =
    // memory); compute selectors are half (src 5, dst 2).
    std::uint32_t* cp = nullptr;
    CHECK(Emitted(f, [&] { cp = sceAgcDcbCopyData(&f.cb, 4, 0, A(dst + 8), 10, 0, 0x55aa, 0, 0); }) == sceAgcDcbCopyDataGetSize());
    CHECK(Op(cp) == 0x40 && Valid(cp, 0) && Pm4::CopyDataSource(P(cp)) == 10);
    Pm4::Execute(P(cp), q);
    CHECK(dst[8] == 0x55aau);
    CHECK(Emitted(f, [&] { cp = sceAgcAcbCopyData(&f.cb, 2, 0, A(dst + 9), 5, 0, 0x66bb, 0, 0); }) == sceAgcAcbCopyDataGetSize());
    CHECK(Valid(cp, 1) && Pm4::CopyDataSource(P(cp)) == 10);
    Pm4::Execute(P(cp), q);
    CHECK(dst[9] == 0x66bbu);

    // WRITE_DATA to memory (graphics dst 10 / compute dst 5 = MEM): size, decode as a label write, execute,
    // then sceAgc*WriteDataPatch* rewrite address, destination and cache policy.
    const std::uint32_t payload[3] = {7, 8, 9};
    std::uint32_t* wd = nullptr;
    CHECK(Emitted(f, [&] { wd = sceAgcDcbWriteData(&f.cb, 10, 0, A(dst + 12), payload, 3, 0, 1); }) == sceAgcDcbWriteDataGetSize(3));
    CHECK(Op(wd) == 0x37 && ((wd[1] >> 8u) & 0xfu) == 5 && Valid(wd, 0));
    auto label = Pm4::DecodeLabelWrite(P(wd));
    CHECK(label.has_value() && label->address == A(dst + 12) && label->Bytes().size() == 12);
    Pm4::Execute(P(wd), q);
    CHECK(dst[12] == 7 && dst[14] == 9);
    CHECK(sceAgcWriteDataPatchSetAddressOrOffset(wd, A(dst2)) == 0 && Pm4::DecodeLabelWrite(P(wd))->address == A(dst2));
    CHECK(sceAgcWriteDataPatchSetCachePolicy(wd, 2) == 0 && ((wd[1] >> 25u) & 3u) == 2 && Valid(wd, 0));
    CHECK(sceAgcWriteDataPatchSetDst(wd, 4) == 0 && ((wd[1] >> 8u) & 0xfu) == 2 && Valid(wd, 0));
    wd = sceAgcAcbWriteData(&f.cb, 5, 0, A(dst + 15), payload, 1, 0, 0);
    CHECK(((wd[1] >> 8u) & 0xfu) == 5 && Valid(wd, 1));
    CHECK(sceAgcAsyncWriteDataPatchSetDst(wd, 2) == 0 && ((wd[1] >> 8u) & 0xfu) == 2);
    CHECK(sceAgcAsyncWriteDataPatchSetAddressOrOffset(wd, A(dst2 + 1)) == 0 && wd[2] == static_cast<std::uint32_t>(A(dst2 + 1)));
    CHECK(sceAgcAsyncWriteDataPatchSetCachePolicy(wd, 1) == 0 && ((wd[1] >> 25u) & 3u) == 1);

    // Loud on bad input (AnyPS5 Require): null payload, byte count over 26 bits.
    CHECK(Throws([&] { sceAgcDcbWriteData(&f.cb, 10, 0, A(dst), nullptr, 1, 0, 0); }));
    CHECK(Throws([&] { sceAgcDcbDmaData(&f.cb, 0, 0, 0, A(dst), 0, 0, A(src), 0x4000000u, 0, 0, 0); }));
}

TEST(agc_packets_acquire_prime_atomic) {
    Fx f;
    std::uint32_t* acq = nullptr;
    CHECK(Emitted(f, [&] { acq = sceAgcDcbAcquireMem(&f.cb, 0, 0, 0x100, reinterpret_cast<void*>(0x123400), 0x1000, 400); }) == sceAgcDcbAcquireMemGetSize());
    CHECK(Op(acq) == 0x58 && acq[2] == 0x10 && acq[4] == 0x1234 && acq[6] == 10 && acq[7] == 0x100 && Valid(acq, 0));
    // An unaligned range is rounded outward to 256 bytes; a whole-address-space range has base 0.
    acq = sceAgcDcbAcquireMem(&f.cb, 0, 0, 0, reinterpret_cast<void*>(0x123480), 0x100, 0);
    CHECK(acq[4] == 0x1234 && acq[2] == 2 && Valid(acq, 0));
    acq = sceAgcDcbAcquireMem(&f.cb, 0, 0, 0, nullptr, ~0ull, 0);
    CHECK(acq[2] == 0 && acq[4] == 0 && Valid(acq, 0));
    CHECK(Emitted(f, [&] { acq = sceAgcAcbAcquireMem(&f.cb, 0x100, reinterpret_cast<void*>(0x200000), 0x100, 0); }) == sceAgcAcbAcquireMemGetSize());
    CHECK((acq[1] >> 31u) == 1 && Valid(acq, 1));

    alignas(64) static std::uint32_t region[16];
    std::uint32_t* prime = nullptr;
    CHECK(Emitted(f, [&] { prime = sceAgcDcbPrimeUtcl2(&f.cb, region, 64); }) == sceAgcDcbPrimeUtcl2GetSize());
    CHECK(Op(prime) == 0x10 && prime[2] == static_cast<std::uint32_t>(A(region)) && prime[4] == 64 && Valid(prime, 0));
    CHECK(Emitted(f, [&] { prime = sceAgcAcbPrimeUtcl2(&f.cb, region, 64); }) == sceAgcAcbPrimeUtcl2GetSize());
    CHECK(Valid(prime, 1));

    // ATOMIC_MEM (0x1e): 9 dwords = GetSize; the reference decoder does not know the opcode yet (gfx gap).
    alignas(8) static std::uint64_t counter = 0;
    std::uint32_t* atom = nullptr;
    CHECK(Emitted(f, [&] { atom = sceAgcDcbAtomicMem(&f.cb, 0x6f, 0, 0, &counter, 5, 3, 16); }) == sceAgcDcbAtomicMemGetSize());
    CHECK(Op(atom) == 0x1e && atom[1] == 0x6f && atom[2] == static_cast<std::uint32_t>(A(&counter)) && atom[4] == 5 && atom[6] == 3 && atom[8] == 16);
    CHECK(!Pm4::UnsupportedReason(atom[0]).empty());
    CHECK(Emitted(f, [&] { atom = sceAgcAcbAtomicMem(&f.cb, 0x2f, 1, 2, &counter, 1, 0, 0); }) == sceAgcAcbAtomicMemGetSize());
    CHECK(atom[1] == (0x2fu | (1u << 8u) | (2u << 25u)));
    // ATOMIC_GDS (0x1d) on the compute queue: 11 dwords (header count field 9) = both AtomicGdsGetSize
    // (REVIEW_AGC_NET F1: AnyPS5's 36 under-reported the packet by 8 bytes).
    CHECK(Emitted(f, [&] { atom = sceAgcAcbAtomicGds_0900(&f.cb, 0x20, 0, 1, 2, 4, 0, 0x00ff00ffu, 9, 0, 0); }) == sceAgcAcbAtomicGdsGetSize());
    CHECK(Op(atom) == 0x1d && atom[3] == 4 && atom[6] == 9 && sceAgcAcbAtomicGdsGetSize() == 44 && sceAgcDcbAtomicGdsGetSize() == 44);
    CHECK(Pm4::PacketWords(atom[0]) * 4u == sceAgcAcbAtomicGdsGetSize());
    {
        // A guest that reserves exactly GetSize bytes (cursor_down at the reservation end) gets the whole
        // packet inside it and nothing past it.
        Fx exact;
        exact.cb.cursor_down = exact.words.data() + sceAgcAcbAtomicGdsGetSize() / 4u;
        exact.words[sceAgcAcbAtomicGdsGetSize() / 4u] = 0xdeadbeefu;
        CHECK(!Throws([&] { sceAgcAcbAtomicGds_0900(&exact.cb, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0); }));
        CHECK(exact.used() * 4u == sceAgcAcbAtomicGdsGetSize() && exact.words[sceAgcAcbAtomicGdsGetSize() / 4u] == 0xdeadbeefu);
    }
    CHECK(!Pm4::UnsupportedReason(atom[0]).empty());
}

TEST(agc_packets_wait_cond_release_semaphore) {
    Fx f;
    QueueState q;
    alignas(8) static std::uint32_t label32 = 5;
    alignas(8) static std::uint64_t label64 = 0x1122334455667788ull;

    // 32-bit WAIT_REG_MEM: predicated tag write, the wait, end tag (14 dwords = WaitOnAddressGetSize(0)).
    std::uint32_t* wait = nullptr;
    CHECK(Emitted(f, [&] { wait = sceAgcDcbWaitRegMem(&f.cb, 0, 3, 0, 0, &label32, 5, ~0ull, 0x100); }) == sceAgcDcbWaitOnAddressGetSize(0));
    CHECK(ValidRange(wait, f.words.data() + f.used(), 0));
    CHECK(Pm4::IsTagMarker(P(wait)) && Op(wait + 4) == 0x3c);
    auto fields = Pm4::DecodeWait(P(wait + 4));
    CHECK(fields.function == 3 && fields.address == A(&label32) && fields.reference == 5 && fields.mask == 0xffffffffu && fields.poll == 0x10 && fields.bytes == 4);
    CHECK(Pm4::WaitComparesValue(P(wait + 4), 5) && !Pm4::WaitComparesValue(P(wait + 4), 4));
    Pm4::Execute(P(wait + 4), q);  // satisfied: returns at once
    CHECK(sceAgcWaitRegMemPatchReference(wait, 6) == 0 && sceAgcWaitRegMemPatchCompareFunction(wait, 4) == 0 && sceAgcWaitRegMemPatchMask(wait, 0xff) == 0);
    fields = Pm4::DecodeWait(P(wait + 4));
    CHECK(fields.function == 4 && fields.reference == 6 && fields.mask == 0xff);

    // 64-bit wait recorded with a null address, patched later (sceAgcWaitRegMemPatchAddress).
    CHECK(Emitted(f, [&] { wait = sceAgcAcbWaitRegMem(&f.cb, 1, 3, 0, nullptr, 0x55667788, ~0ull, 0); }) == sceAgcAcbWaitOnAddressGetSize(1));
    CHECK(sceAgcWaitRegMemPatchAddress(wait, &label64) == 0);
    CHECK(ValidRange(wait, wait + 16, 1) && Op(wait + 4) == 0x93);
    fields = Pm4::DecodeWait(P(wait + 4));
    CHECK(fields.address == A(&label64) && fields.bytes == 8 && (wait[2] & 0xffffu) == static_cast<std::uint32_t>(A(&label64) >> 32u));
    CHECK(Throws([&] { sceAgcWaitRegMemPatchAddress(wait + 4, &label64); }));  // the inner wait is not the wrapper

    // COND_EXEC: skip count and condition address, patched by sceAgc(Async)CondExecPatch*.
    alignas(4) static std::uint32_t cond = 1, cond2 = 0;
    std::uint32_t* ce = nullptr;
    CHECK(Emitted(f, [&] { ce = sceAgcDcbCondExec(&f.cb, &cond, 4); }) == sceAgcDcbCondExecGetSize());
    CHECK(Valid(ce, 0) && Pm4::ConditionalWords(P(ce)) == 4 && Pm4::ReadCondition(P(ce)) == 1);
    CHECK(sceAgcCondExecPatchSetCommandAddress(ce, &cond2) == 0 && Pm4::ReadCondition(P(ce)) == 0);
    CHECK(sceAgcCondExecPatchSetEnd(ce, ce + 5 + 7) == 0 && Pm4::ConditionalWords(P(ce)) == 7 && Valid(ce, 0));
    CHECK(Emitted(f, [&] { ce = sceAgcAcbCondExec(&f.cb, &cond, 2); }) == sceAgcAcbCondExecGetSize());
    CHECK(sceAgcAsyncCondExecPatchSetCommandAddress(ce, &cond2) == 0 && sceAgcAsyncCondExecPatchSetEnd(ce, ce + 5) == 0);
    CHECK(Valid(ce, 1) && Pm4::ConditionalWords(P(ce)) == 0 && Pm4::ReadCondition(P(ce)) == 0);

    // COND_WRITE: writes 0x77 when *poll == 9.
    alignas(4) static std::uint32_t poll = 9, target = 0;
    std::uint32_t* cw = nullptr;
    CHECK(Emitted(f, [&] { cw = sceAgcCbCondWrite(&f.cb, 3, 1, &target, 0x77, &poll, 9, ~0u); }) == sceAgcCbCondWriteGetSize());
    CHECK(Valid(cw, 0));
    const auto write = Pm4::DecodeConditionalWrite(P(cw));
    CHECK(write.compared == A(&poll) && write.destination == A(&target) && write.value == 0x77);
    Pm4::Execute(P(cw), q);
    CHECK(target == 0x77);

    // RELEASE_MEM (end-of-pipe label) and its sceAgcQueueEndOfPipeActionPatch* edits.
    alignas(8) static std::uint64_t eop = 0, eop2 = 0;
    std::uint32_t* rel = nullptr;
    CHECK(Emitted(f, [&] { rel = sceAgcCbReleaseMem(&f.cb, 0x28, 0, 0, 0, reinterpret_cast<Label*>(&eop), 2, 0xabcdef0012345678ull, 0, 0, 0, 0); }) == sceAgcCbQueueEndOfPipeActionGetSize());
    CHECK(Op(rel) == 0x49 && Valid(rel, 0) && ((rel[1] >> 8u) & 0xfu) == 5);
    auto eopLabel = Pm4::DecodeLabelWrite(P(rel));
    CHECK(eopLabel.has_value() && eopLabel->address == A(&eop) && eopLabel->Bytes().size() == 8);
    Pm4::Execute(P(rel), q);
    CHECK(eop == 0xabcdef0012345678ull);
    CHECK(sceAgcQueueEndOfPipeActionPatchAddress(rel, reinterpret_cast<Label*>(&eop2)) == 0);
    CHECK(sceAgcQueueEndOfPipeActionPatchData(rel, 0x99) == 0);
    CHECK(sceAgcQueueEndOfPipeActionPatchType(rel, 0x30) == 0 && (rel[1] & 0x3fu) == 0x30 && ((rel[1] >> 8u) & 0xfu) == 6);
    CHECK(sceAgcQueueEndOfPipeActionPatchGcrCntl(rel, 0x100) == 0 && ((rel[1] >> 12u) & 0xfffu) == 0x300);
    CHECK(Valid(rel, 0));
    Pm4::Execute(P(rel), q);
    CHECK(eop2 == 0x99);

    // MEM_SEMAPHORE: layout only (the reference decoder rejects cooperative queue waits: gfx gap).
    alignas(8) static std::uint64_t sem = 0;
    std::uint32_t* ms = sceAgcDcbMemSemaphore(&f.cb, 1, 3, &sem);
    CHECK(Op(ms) == 0x39 && ms[1] == static_cast<std::uint32_t>(A(&sem)) && ms[3] == ((7u << 29u) | (1u << 20u) | (1u << 16u)));
    CHECK(!Pm4::UnsupportedReason(ms[0]).empty());
    ms = sceAgcAcbMemSemaphore(&f.cb, 0, 0, &sem);
    CHECK(ms[3] == (6u << 29u));

    // Compute EVENT_WRITE (CS partial flush carries event index 4).
    std::uint32_t* ev = nullptr;
    CHECK(Emitted(f, [&] { ev = sceAgcAcbEventWrite(&f.cb, 7, nullptr); }) == sceAgcAcbEventWriteGetSize(7));
    CHECK(ev[1] == 0x407u && Valid(ev, 1));
    CHECK(Throws([&] { sceAgcAcbEventWrite(&f.cb, 7, &sem); }));
}

TEST(agc_packets_control_flow_rewind_jump_branch) {
    Fx f;
    QueueState q;
    std::uint32_t* rw = nullptr;
    CHECK(Emitted(f, [&] { rw = sceAgcDcbRewind(&f.cb, 0); }) == sceAgcDcbRewindGetSize());
    CHECK(Op(rw) == 0x59 && rw[1] == 0 && Valid(rw, 0));
    CHECK(sceAgcRewindPatchSetRewindState(rw, 1) == 0 && rw[1] == Pm4::RewindValid && Valid(rw, 0));
    CHECK(Emitted(f, [&] { rw = sceAgcAcbRewind(&f.cb, 1); }) == sceAgcAcbRewindGetSize());
    CHECK(rw[1] == Pm4::RewindValid && sceAgcAsyncRewindPatchSetRewindState(rw, 0) == 0 && rw[1] == 0 && Valid(rw, 1));

    alignas(4) static std::uint32_t target[64];
    std::uint32_t* jump = nullptr;
    CHECK(Emitted(f, [&] { jump = sceAgcDcbJump(&f.cb, 0, 1, target, 32); }) == sceAgcDcbJumpGetSize());
    CHECK(Op(jump) == 0x3f && jump[1] == static_cast<std::uint32_t>(A(target)) && jump[3] == (0x0f200000u | (1u << 28u) | 32u));
    CHECK(Emitted(f, [&] { jump = sceAgcAcbJump(&f.cb, 0, target, 16); }) == sceAgcAcbJumpGetSize());
    CHECK(jump[3] == (0x0f200000u | (1u << 20u) | 16u));
    CHECK(sceAgcJumpPatchSetTarget_0300(jump, 2, target + 8, 8) == 0 && jump[1] == static_cast<std::uint32_t>(A(target + 8)) && jump[3] == (0x0f200000u | (2u << 28u) | (1u << 20u) | 8u));
    CHECK(sceAgcJumpPatchSetTarget(jump, target, 4) == 0 && (jump[3] & 0xfffffu) == 4);
    // The reference decoder runs no nested command buffers yet (gfx gap): it names the reason.
    CHECK(!Pm4::UnsupportedReason(jump[0]).empty());

    alignas(8) static std::uint64_t compare = 0, compare2 = 0;
    std::uint32_t* br = nullptr;
    CHECK(Emitted(f, [&] { br = sceAgcCbBranch(&f.cb, 0, 3, &compare, ~0ull, 1, 0, target, 8, 1, target + 16, 4); }) == sceAgcCbBranchGetSize());
    CHECK(Op(br) == 0x3f && P(br).size() == 14 && br[1] == (3u << 8u) && br[10] == 8u && br[13] == (4u | (1u << 28u)));
    CHECK(sceAgcBranchPatchSetCompareAddress(br, &compare2) == 0 && br[2] == static_cast<std::uint32_t>(A(&compare2)));
    CHECK(sceAgcBranchPatchSetThenTarget_0300(br, 2, target + 32, 6) == 0 && br[8] == static_cast<std::uint32_t>(A(target + 32)) && br[10] == (6u | (2u << 28u)));
    CHECK(sceAgcBranchPatchSetElseTarget_0300(br, 3, target + 40, 2) == 0 && br[11] == static_cast<std::uint32_t>(A(target + 40)) && br[13] == (2u | (3u << 28u)));
    CHECK(sceAgcBranchPatchSetThenTarget(br, target, 1) == 0 && br[10] == (1u | (2u << 28u)));
    CHECK(sceAgcBranchPatchSetElseTarget(br, target, 1) == 0 && br[13] == (1u | (3u << 28u)));
    CHECK(Throws([&] { sceAgcBranchPatchSetCompareAddress(jump, &compare); }));  // a 4-dword jump is not a branch

    // Queue resets: graphics CLEAR_STATE, compute DISPATCH_RESET custom NOP.
    std::uint32_t* reset = sceAgcDcbResetQueue(&f.cb, 0, 0);
    CHECK(Op(reset) == 0x12 && Valid(reset, 0));
    q.context.insert_or_assign(0x100, 5);
    Pm4::Execute(P(reset), q);
    CHECK(!q.context.contains(0x100) || q.context.at(0x100) != 5);
    CHECK(Valid(sceAgcDcbClearState(&f.cb, 1), 0));
    reset = sceAgcAcbResetQueue(&f.cb, 3, 0);
    CHECK(Pm4::Name(reset[0]) == "DISPATCH_RESET" && reset[1] == 3 && Valid(reset, 1));
    q.instanceCount = 9;
    Pm4::Execute(P(reset), q);
    CHECK(q.instanceCount == 1);
}

TEST(agc_packets_draw_indirect_resolve) {
    Fx f;
    QueueState q;
    alignas(16) static std::uint32_t args[64];
    alignas(4) static std::uint32_t indices[16];
    alignas(4) static std::uint32_t drawCount = 3;
    for (std::uint32_t i = 0; i < 64; ++i) args[i] = i;

    // State through the existing packers, executed into the reference queue state.
    for (auto* packet : {AgcDcbSetBaseIndirectArgs_nid_postfix(f.rt(), 0, args), AgcDcbSetIndexSize_nid_postfix(f.rt(), 1, 0),
                         AgcDcbSetIndexBuffer_nid_postfix(f.rt(), A(indices)), AgcDcbSetIndexCount_nid_postfix(f.rt(), 16)}) {
        CHECK(Valid(packet, 0));
        Pm4::Execute(P(packet), q);
    }
    CHECK(q.drawIndirectBase == A(args) && q.indexType == 1 && q.indexBase == A(indices) && q.indexBufferSize == 16);
    CHECK(sceAgcDcbSetBaseDrawIndirectArgsGetSize() == 16 && sceAgcDcbSetBaseDispatchIndirectArgsGetSize() == 16);
    CHECK(sceAgcDcbSetIndexSizeGetSize() == 12 && sceAgcDcbSetIndexBufferGetSize() == 12 && sceAgcDcbSetIndexCountGetSize() == 8);

    // DRAW_INDEX_INDIRECT with base-vertex / start-instance user-data patches (s[0x8c+2], s[0x8c+3]).
    const std::uint64_t patches = 1u | (2u << 9u) | 4u | (3u << 19u);
    std::uint32_t* draw = nullptr;
    CHECK(Emitted(f, [&] { draw = sceAgcDcbDrawIndexIndirect(&f.cb, 16, patches); }) == sceAgcDcbDrawIndexIndirectGetSize());
    auto resolved = Pm4::ResolveDraw(P(draw), q);
    CHECK(resolved.indexed && resolved.indirect.has_value());
    CHECK(resolved.indirect->arguments == A(args) + 16 && resolved.indirect->recordBytes == 20 && resolved.indirect->count == 1);
    CHECK(resolved.indirect->baseVertexLocation == 0x8e && resolved.indirect->startInstanceLocation == 0x8f);
    CHECK(resolved.indexAddress == A(indices) && resolved.indexSize == 4 && resolved.indexCount == 16);
    const auto record = Pm4::ReadDrawArguments(*resolved.indirect, 0);
    CHECK(record.count == 4 && record.instances == 5 && record.firstInstance == 8);

    // DRAW_INDEX_INDIRECT_MULTI with an indirect count and a draw-index patch at s[0x8c+5].
    const std::uint64_t multi = 8u | (5u << 24u);
    CHECK(Emitted(f, [&] { draw = sceAgcDcbDrawIndexIndirectMulti(&f.cb, 0, 1, 8, &drawCount, 32, multi); }) == sceAgcDcbDrawIndexIndirectMultiGetSize());
    resolved = Pm4::ResolveDraw(P(draw), q);
    CHECK(resolved.indirect->opcode == 0x38 && resolved.indirect->count == 8 && resolved.indirect->stride == 32);
    CHECK(resolved.indirect->countIndirect && resolved.indirect->countAddress == A(&drawCount) && Pm4::ReadDrawCount(*resolved.indirect) == 3);
    CHECK(resolved.indirect->drawIndexEnabled && resolved.indirect->drawIndexLocation == 0x91);
    CHECK(Throws([&] { sceAgcDcbDrawIndexIndirectMulti(&f.cb, 0, 0, 8, &drawCount, 32, 0); }));  // count address without count_indirect

    // Non-indexed DRAW_INDIRECT / DRAW_INDIRECT_MULTI (16-byte records, GE_INDX_OFFSET from the queue).
    CHECK(Emitted(f, [&] { draw = sceAgcDcbDrawIndirect(&f.cb, 32, 0); }) == sceAgcDcbDrawIndirectGetSize());
    resolved = Pm4::ResolveDraw(P(draw), q);
    CHECK(!resolved.indexed && resolved.indirect->recordBytes == 16 && resolved.indirect->arguments == A(args) + 32 && resolved.indirect->baseVertexLocation == 0x280);
    // AnyPS5 brackets the multi draw with predicated tag writes of 0xc6000008 / 0xc6000000 to 0x342 (16 dwords).
    CHECK(Emitted(f, [&] { draw = sceAgcDcbDrawIndirectMulti(&f.cb, 0, 0, 2, nullptr, 16, 0); }) == sceAgcDcbDrawIndirectMultiGetSize());
    CHECK(ValidRange(draw, draw + 16, 0) && Pm4::IsTagMarker(P(draw)) && Pm4::IsTagMarker(P(draw + 13)) && draw[2] == 0xc6000008u);
    resolved = Pm4::ResolveDraw(P(draw + 3), q);
    CHECK(resolved.indirect->opcode == 0x2c && resolved.indirect->count == 2 && !resolved.indirect->countIndirect);

    // DrawIndexMultiInstanced = NUM_INSTANCES + DRAW_INDEX_2.
    CHECK(Emitted(f, [&] { draw = sceAgcDcbDrawIndexMultiInstanced(&f.cb, 6, indices, nullptr, 3, 0); }) == sceAgcDcbDrawIndexMultiInstancedGetSize());
    CHECK(ValidRange(draw, draw + 8, 0) && Op(draw) == 0x2f && Op(draw + 2) == 0x27);
    Pm4::Execute(P(draw), q);
    resolved = Pm4::ResolveDraw(P(draw + 2), q);
    CHECK(resolved.indexCount == 6 && resolved.instanceCount == 3 && resolved.indexAddress == A(indices));
    CHECK(Throws([&] { sceAgcDcbDrawIndexMultiInstanced(&f.cb, 6, indices, args, 3, 0); }));  // per-object ids: no contract
}

TEST(agc_packets_state_registers_predication_context) {
    Fx f;
    QueueState q;
    const std::uint32_t values[2] = {7, 8};
    std::uint32_t* reg = nullptr;
    CHECK(Emitted(f, [&] { reg = sceAgcCbSetUcRegisterRangeDirect(&f.cb, 0x24a, values, 2); }) == sceAgcCbSetUcRegisterRangeDirectGetSize(2));
    CHECK(Valid(reg, 0));
    Pm4::Execute(P(reg), q);
    CHECK(q.userConfig.at(0x24a) == 7 && q.userConfig.at(0x24b) == 8);

    // Register-list sizes are the worst case (one 3-dword packet per register).
    const rt::agc::ShaderRegister regs[3] = {{4, 1}, {5, 2}, {9, 3}};
    CHECK(Emitted(f, [&] { AgcCbSetShRegistersDirect_nid_postfix(f.rt(), regs, 3); }) <= sceAgcCbSetShRegistersDirectGetSize(3));
    const rt::agc::ShaderRegister spread[3] = {{4, 1}, {6, 2}, {9, 3}};
    CHECK(Emitted(f, [&] { AgcCbSetUcRegistersDirect_nid_postfix(f.rt(), spread, 3); }) == sceAgcCbSetUcRegistersDirectGetSize(3));
    CHECK(Emitted(f, [&] { AgcDcbSetShRegisterDirect_nid_postfix(f.rt(), {0x10, 1}); }) == sceAgcDcbSetShRegisterDirectGetSize());
    CHECK(Emitted(f, [&] { AgcDcbSetUcRegisterDirect_nid_postfix(f.rt(), {0x10, 1}); }) == sceAgcDcbSetUcRegisterDirectGetSize());
    CHECK(Emitted(f, [&] { AgcDcbSetUcRegistersIndirect_nid_postfix(f.rt(), regs, 3); }) == sceAgcDcbSetUcRegistersIndirectGetSize(3));
    // SET_CONFIG_REG (0x68): layout only, the reference decoder has no handler for it yet.
    reg = sceAgcDcbSetCfRegisterDirect(&f.cb, {0x2a, 0x55});
    CHECK(Op(reg) == 0x68 && reg[1] == 0x2a && reg[2] == 0x55 && !Pm4::UnsupportedReason(reg[0]).empty());
    reg = sceAgcDcbSetCfRegisterRangeDirect(&f.cb, 0x30, values, 2);
    CHECK(P(reg).size() == 4 && reg[3] == 8);

    // SET_PREDICATION on a 64-bit value; disabled by operation 0.
    alignas(16) static std::uint64_t predicate = 1;
    std::uint32_t* pred = nullptr;
    CHECK(Emitted(f, [&] { pred = sceAgcDcbSetPredication(&f.cb, 1, 3, 0, &predicate, 0); }) == sceAgcDcbSetBoolPredicationEnableGetSize());
    CHECK(Valid(pred, 0));
    Pm4::Execute(P(pred), q);
    CHECK(q.predication.operation == 3 && q.predication.address == A(&predicate) && q.predication.executeWhenSet && Pm4::PredicationPasses(q));
    predicate = 0;
    CHECK(!Pm4::PredicationPasses(q));
    CHECK(Emitted(f, [&] { pred = sceAgcDcbSetPredication(&f.cb, 0, 0, 0, nullptr, 0); }) == sceAgcDcbSetPredicationDisableGetSize());
    Pm4::Execute(P(pred), q);
    CHECK(q.predication.operation == 0 && Pm4::PredicationPasses(q) && sceAgcDcbSetZPassPredicationEnableGetSize() == 16);

    // CONTEXT_STATE operations: emitted size = ContextStateOpGetSize(op); push (1) then pop (2) round-trips.
    for (std::uint32_t op = 0; op < 4; ++op) {
        std::uint32_t* first = nullptr;
        CHECK(Emitted(f, [&] { first = sceAgcDcbContextStateOp_0100(&f.cb, op); }) == sceAgcDcbContextStateOpGetSize(op));
        CHECK(Pm4::Name(first[0]) == "CONTEXT_STATE" && first[1] == op && ValidRange(first, f.words.data() + f.used(), 0));
    }
    q.context.insert_or_assign(0x200, 0x1234);
    auto* push = sceAgcDcbContextStateOp_0100(&f.cb, 1);
    Pm4::Execute(P(push), q);
    q.context.insert_or_assign(0x200, 0x9999);
    auto* pop = sceAgcDcbContextStateOp_0100(&f.cb, 2);
    Pm4::Execute(P(pop), q);
    CHECK(q.context.at(0x200) == 0x1234 && !q.savedContext.has_value());
    CHECK(Throws([&] { sceAgcDcbContextStateOp_0100(&f.cb, 4); }));
}

TEST(agc_packets_display_markers_nop_payload) {
    Fx f;
    QueueState q;
    std::uint32_t* flip = sceAgcDcbSetFlip(&f.cb, 1, 2, 1, 0x123456789ll);
    CHECK(flip[0] == AgcDriver::FlipPacketHeader && Pm4::Name(flip[0]) == "FLIP" && flip[4] == 0x23456789u && flip[5] == 1 && Valid(flip, 0));
    for (auto* wait : {sceAgcDcbWaitUntilSafeForRendering(&f.cb, 1, 2), sceAgcAcbWaitUntilSafeForRendering(&f.cb, 1, 2)}) {
        CHECK(wait[0] == AgcDriver::RenderingWaitPacketHeader && wait[1] == 1 && wait[2] == 2 && wait[3] == 0 && Valid(wait, 0));
    }

    // sceAgcSetNop: a one-dword filler or a zero-filled NOP the decoder skips.
    CHECK(sceAgcSetNop(&f.cb, 1)[0] == 0xffff1000u);
    f.words.fill(0x68750000u);  // stale words that would read as a typed user-data marker
    f.cb.cursor_up = f.words.data();
    auto* nop = sceAgcSetNop(&f.cb, 4);
    CHECK(nop[1] == 0 && nop[3] == 0 && Valid(nop, 0));
    nop = AgcCbNop_nid_postfix(f.rt(), 3);  // the Agc.cpp packer zero-fills too (review fix)
    CHECK(nop[1] == 0 && nop[2] == 0 && Valid(nop, 0));

    // LOD statistics: IT_GET_LOD_STATS (0x8E, 5 dwords = GetLodStatsGetSize); the gfx command processor writes the
    // report (P-AGC-LODSTATS, gfx test mip_stats_get_lod_stats_report), the reference decoder does not know it (gap).
    alignas(64) static std::uint8_t stats[256];
    std::uint32_t* lod = nullptr;
    CHECK(Emitted(f, [&] { lod = sceAgcDcbGetLodStats(&f.cb, 2, stats, 256, 0, 1, 1, 0); }) == sceAgcDcbGetLodStatsGetSize());
    CHECK(lod[0] == 0xc0038e00u && lod[1] == 256 && lod[2] == static_cast<std::uint32_t>(A(stats)) && lod[3] == static_cast<std::uint32_t>(A(stats) >> 32u));
    CHECK(lod[4] == ((2u << 28u) | (1u << 19u) | (1u << 18u)));
    CHECK(!Pm4::UnsupportedReason(lod[0]).empty());

    // Set markers are push + pop, so the driver's marker stack stays balanced (Agc.cpp review fix).
    const auto before = f.used();
    AgcDcbSetMarker_nid_postfix(f.rt(), "frame", 0);
    AgcAcbSetMarker_nid_postfix(f.rt(), "async", 0);
    const auto* p = f.words.data() + before;
    while (p < f.words.data() + f.used()) {
        CHECK(Valid(p, 0));
        Pm4::Execute(P(p), q);
        p += P(p).size();
    }
    CHECK(q.markers.empty());

    // sceAgcSetRangePredication sets the predicate bit of every type-3 packet in the range, skipping fillers.
    auto* first = sceAgcSetNop(&f.cb, 1);
    sceAgcDcbRewind(&f.cb, 0);
    sceAgcCbSetUcRegisterRangeDirect(&f.cb, 0x24a, std::array<std::uint32_t, 1>{1}.data(), 1);
    auto* end = f.words.data() + f.used();
    CHECK(sceAgcSetRangePredication(first, end, 1) == 0);
    CHECK(first[0] == 0xffff1000u && Pm4::Predicated(first[1]) && Pm4::Predicated(first[3]) && ValidRange(first, end, 0));
    CHECK(Throws([&] { sceAgcSetRangePredication(first, end - 1, 0); }));  // range ends inside a packet

    // Payload helpers.
    nop = sceAgcSetNop(&f.cb, 4);
    std::uint32_t* payload = nullptr;
    CHECK(sceAgcGetDataPacketPayloadAddress_0090(&payload, nop, 0) == 0 && payload == nop + 1);
    CHECK(sceAgcGetDataPacketPayloadAddress_0090(&payload, nop, 1) == 0 && payload == nop + 2);
    SceAgcMemoryRange range{};
    CHECK(sceAgcGetDataPacketPayloadRange(&range, nop, 0) == 0 && range.base == nop + 1 && range.size == 12);
    CHECK(sceAgcGetDataPacketPayloadRange(&range, nop, 1) == 0 && range.base == nop + 2 && range.size == 8);
    std::uint32_t version = 0;
    nop[1] = 0x0a000000u;
    CHECK(sceAgcDcbGetSystemSoftwareVersion(&version, nop) == 0 && version == 0x0a000000u);
}

TEST(agc_packets_get_size_constants) {
    CHECK(sceAgcDcbQueueEndOfShaderActionGetSize() == 32 && sceAgcAcbQueueEndOfShaderActionGetSize() == 32);
    CHECK(sceAgcDcbStallCommandBufferParserGetSize() == 8);
    Fx f;
    CHECK(Emitted(f, [&] { AgcDcbStallCommandBufferParser_nid_postfix(f.rt()); }) == sceAgcDcbStallCommandBufferParserGetSize());
    alignas(4) static std::uint32_t args[4];
    std::uint32_t* d = nullptr;
    CHECK(Emitted(f, [&] { d = sceAgcAcbDispatchIndirect(&f.cb, args, 0); }) == sceAgcAcbDispatchIndirectGetSize());
    CHECK(Op(d) == 0x16 && d[1] == static_cast<std::uint32_t>(A(args)) && d[3] == 0x41u && Valid(d, 1));
    // Modifier bits the builder accepts (0xa038, AnyPS5) but the reference decoder does not (it allows 0xa064):
    // tracked as an open item (P-AGC-DISPATCH-MOD).
    d = sceAgcAcbDispatchIndirect(&f.cb, args, 0x8);
    CHECK(d[3] == 0x49u && !Valid(d, 1));
    CHECK(Pm4::DispatchArgumentAddress(P(d), QueueState{}) == A(args));
    CHECK(sceAgcDcbWaitOnAddressGetSize(0) == 56 && sceAgcDcbWaitOnAddressGetSize(1) == 64);
}

namespace {
struct RegisterDefaultsView {
    ShaderRegister** tables[4];
    std::uint32_t registerCounts[4];
    std::uint32_t* types;
    std::uint32_t count;
};
}  // namespace

TEST(agc_packets_register_defaults2) {
    for (std::uint32_t version = 0; version < 14; ++version) {
        const auto* defaults = static_cast<const RegisterDefaultsView*>(sceAgcGetRegisterDefaults2(version));
        const auto* internal = static_cast<const RegisterDefaultsView*>(sceAgcGetRegisterDefaults2Internal(version));
        REQUIRE(defaults != nullptr && internal != nullptr);
        CHECK(sceAgcGetRegisterDefaults2(version) == defaults);  // stable storage, built once
        CHECK(internal->count != 0 && internal->types != nullptr && internal->tables[1] != nullptr);
    }
    // Internal v10 (AnyPS5 RegisterDefaultsData): banks of 9/15/1/6 registers, 28 type records.
    const auto* v10 = static_cast<const RegisterDefaultsView*>(sceAgcGetRegisterDefaults2Internal(10));
    CHECK(v10->registerCounts[0] == 9 && v10->registerCounts[1] == 15 && v10->registerCounts[2] == 1 && v10->registerCounts[3] == 6 && v10->count == 28);
    CHECK(v10->tables[0][0]->offset == 0x000e && v10->tables[0][0]->value == 2 && v10->tables[1][4]->offset == 0x027d);
    CHECK(v10->types[0] == 0x8fb4edb5u);
    // v13 differs from v11 only in two bank-1 values (0x81 = 1, 0x101 = 3).
    const auto* v13 = static_cast<const RegisterDefaultsView*>(sceAgcGetRegisterDefaults2Internal(13));
    CHECK(v13->tables[1][9]->offset == 0x0081 && v13->tables[1][9]->value == 1 && v13->tables[1][10]->value == 3);
    CHECK(sceAgcGetRegisterDefaults() == sceAgcGetRegisterDefaults2(0) && sceAgcGetRegisterDefaultsInternal() == sceAgcGetRegisterDefaults2Internal(0));
    CHECK(Throws([] { sceAgcGetRegisterDefaults2(14); }));
}

NID_POINTER(g_nidDcbAcquireMem, "57labkp+rSQ");
NID_POINTER(g_nidDcbDmaData, "WmAc2MEj6Io");
NID_POINTER(g_nidDcbRewind, "zfcxg-ewMK8");
NID_POINTER(g_nidWaitRegMemPatchAddress, "3KDcnM3lrcU");
NID_POINTER(g_nidGetRegisterDefaults2, "2JtWUUiYBXs");
NID_POINTER(g_nidCbBranchGetSize, "uZW-mqsxkrM");

TEST(agc_packets_exported_under_nids) {
    CHECK(g_nidDcbAcquireMem == reinterpret_cast<void*>(&sceAgcDcbAcquireMem));
    CHECK(g_nidDcbDmaData == reinterpret_cast<void*>(&sceAgcDcbDmaData));
    CHECK(g_nidWaitRegMemPatchAddress == reinterpret_cast<void*>(&sceAgcWaitRegMemPatchAddress));
    CHECK(g_nidGetRegisterDefaults2 == reinterpret_cast<void*>(&sceAgcGetRegisterDefaults2));
    Fx f;
    auto* rw = Fn<std::uint32_t* (*)(CommandBuffer*, std::uint32_t)>(g_nidDcbRewind)(&f.cb, 1);
    CHECK(rw == f.words.data() && rw[1] == Pm4::RewindValid);
    CHECK(Fn<std::uint32_t (*)()>(g_nidCbBranchGetSize)() == 56);
}

namespace {
alignas(64) std::array<std::uint32_t, 64> g_grown{};
int g_callbacks = 0;
bool GrowBuffer(CommandBuffer* buffer, std::uint32_t dwords, void* user) {
    ++g_callbacks;
    if (user != &g_grown || dwords > g_grown.size()) return false;
    buffer->bottom = buffer->cursor_up = g_grown.data();
    buffer->top = buffer->cursor_down = g_grown.data() + g_grown.size();
    return true;
}
bool Refuse(CommandBuffer*, std::uint32_t, void*) { return false; }
}  // namespace

TEST(agc_packets_out_of_space_callback_through_bridge) {
    prxtest::EnsureNativeBridge();
    alignas(16) std::array<std::uint32_t, 4> small{};
    CommandBuffer cb{small.data(), small.data() + 4, small.data(), small.data() + 4, &GrowBuffer, &g_grown, 1};
    g_callbacks = 0;
    // 7 dwords do not fit in 4 (one reserved): the guest callback is reached through rt::guest::Call.
    auto* dma = sceAgcDcbDmaData(&cb, 0, 0, 0, 0x1000, 0, 0, 0x2000, 4, 0, 0, 0);
    CHECK(g_callbacks == 1 && dma == g_grown.data() && Op(dma) == 0x50);
    cb.callback = &Refuse;
    cb.cursor_up = cb.cursor_down - 2;
    CHECK(Throws([&] { sceAgcDcbRewind(&cb, 0); }));  // AnyPS5: a refused callback is loud
    // Agc.cpp packers take the same bridge path and report failure with nullptr.
    std::array<std::uint32_t, 2> tiny{};
    CommandBuffer agc{tiny.data(), tiny.data() + 2, tiny.data(), tiny.data() + 2, &GrowBuffer, &g_grown, 0};
    g_callbacks = 0;
    auto* dispatch = AgcCbDispatch_nid_postfix(reinterpret_cast<rt::agc::CommandBuffer*>(&agc), 1, 1, 1, 0);
    CHECK(g_callbacks == 1 && dispatch == g_grown.data());
    agc.callback = &Refuse;
    agc.cursor_up = agc.cursor_down;
    CHECK(AgcCbDispatch_nid_postfix(reinterpret_cast<rt::agc::CommandBuffer*>(&agc), 1, 1, 1, 0) == nullptr);
}
