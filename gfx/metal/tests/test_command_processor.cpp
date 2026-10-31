// SPDX-License-Identifier: GPL-2.0-only
// gfx command processor (item GX-CP-PM4): the packets AnyPS5's decoder rejected (runtime cac33b0 pins them) -
// ATOMIC_MEM, ATOMIC_GDS, MEM_SEMAPHORE, SET_CONFIG_REG, the ORDERED_APPEND dispatch bit - and the command-buffer
// control flow (INDIRECT_BUFFER jump/chain/predicated, COND_INDIRECT_BUFFER, COND_EXEC, REWIND) of CommandStream.
// Packets are laid out exactly as libSceAgc's builders emit them (runtime prx/libSceAgc Command/src/*.cpp).
#include "TestMain.hpp"
#include "cp_guest_memory_fake.hpp"
#include "prx/libSceAgcDriver/Execution/include/CommandStream.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

using namespace AgcDriver;

namespace {

std::uint32_t Header(std::uint32_t opcode, std::size_t dwords, bool predicated = false) {
    return 0xc0000000u | (static_cast<std::uint32_t>(dwords - 2) << 16u) | (opcode << 8u) | (predicated ? 1u : 0u);
}

std::vector<std::uint32_t> Packet(std::uint32_t opcode, std::initializer_list<std::uint32_t> body, bool predicated = false) {
    std::vector<std::uint32_t> p{Header(opcode, body.size() + 1, predicated)};
    p.insert(p.end(), body);
    return p;
}

std::uint32_t Lo(const void* p) { return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(p)); }
std::uint32_t Hi(const void* p) { return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(p) >> 32u); }

// libSceAgc WriteAtomicMem.
std::vector<std::uint32_t> AtomicMem(std::uint32_t op, std::uint32_t command, const void* address, std::uint64_t src, std::uint64_t cmp, std::uint32_t loop = 0) {
    return Packet(0x1e, {op | (command << 8u), Lo(address), Hi(address), static_cast<std::uint32_t>(src), static_cast<std::uint32_t>(src >> 32u), static_cast<std::uint32_t>(cmp), static_cast<std::uint32_t>(cmp >> 32u), loop});
}

// PM4_ME_ATOMIC_GDS.
std::vector<std::uint32_t> AtomicGds(std::uint32_t op, std::uint32_t flags, std::uint32_t base, std::uint32_t size, std::uint32_t offset0, std::uint32_t dst, std::uint64_t src0, std::uint64_t src1, std::uint32_t ordinal3 = 0) {
    return Packet(0x1d, {op | flags, ordinal3, base, size, offset0, dst, static_cast<std::uint32_t>(src0), static_cast<std::uint32_t>(src0 >> 32u), static_cast<std::uint32_t>(src1), static_cast<std::uint32_t>(src1 >> 32u)});
}

// libSceAgc WriteMemSemaphore.
std::vector<std::uint32_t> MemSemaphore(const void* address, std::uint32_t operation, std::uint32_t signalType, std::uint32_t mailbox = 0) {
    return Packet(0x39, {Lo(address), Hi(address), (operation << 29u) | (signalType << 20u) | (mailbox << 16u)});
}

template <typename F>
bool Throws(F&& f) {
    try {
        f();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

std::span<const std::uint32_t> S(const std::vector<std::uint32_t>& v) { return v; }

}

TEST(cp_atomic_mem_tc_ops) {
    // TC_OP (PAL gfx9_plus_merged_enum.h): low five bits = operation, bit 5 = 64-bit, bit 6 = no return.
    CHECK_EQ(Pm4::ApplyTcAtomic(0x4f, 5, 3, 0), 8u);                       // ADD_32
    CHECK_EQ(Pm4::ApplyTcAtomic(0x4f, 0xffffffffu, 2, 0), 1u);             // 32-bit wrap
    CHECK_EQ(Pm4::ApplyTcAtomic(0x6f, 0xffffffffull, 2, 0), 0x100000001ull);  // ADD_64
    CHECK_EQ(Pm4::ApplyTcAtomic(0x50, 5, 7, 0), 0xfffffffeu);              // SUB_32
    CHECK_EQ(Pm4::ApplyTcAtomic(0x47, 5, 9, 0), 9u);                       // SWAP_32
    CHECK_EQ(Pm4::ApplyTcAtomic(0x48, 5, 9, 5), 9u);                       // CMPSWAP_32: equal -> source
    CHECK_EQ(Pm4::ApplyTcAtomic(0x48, 6, 9, 5), 6u);                       // not equal -> unchanged
    CHECK_EQ(Pm4::ApplyTcAtomic(0x51, 0xfffffffeu, 1, 0), 0xfffffffeu);    // SMIN_32 (-2 < 1)
    CHECK_EQ(Pm4::ApplyTcAtomic(0x52, 0xfffffffeu, 1, 0), 1u);             // UMIN_32
    CHECK_EQ(Pm4::ApplyTcAtomic(0x53, 0xfffffffeu, 1, 0), 1u);             // SMAX_32
    CHECK_EQ(Pm4::ApplyTcAtomic(0x54, 0xfffffffeu, 1, 0), 0xfffffffeu);    // UMAX_32
    CHECK_EQ(Pm4::ApplyTcAtomic(0x73, 0x8000000000000000ull, 1, 0), 1ull);  // SMAX_64
    CHECK_EQ(Pm4::ApplyTcAtomic(0x55, 0xf0, 0x3c, 0), 0x30u);              // AND
    CHECK_EQ(Pm4::ApplyTcAtomic(0x56, 0xf0, 0x0f, 0), 0xffu);              // OR
    CHECK_EQ(Pm4::ApplyTcAtomic(0x57, 0xff, 0x0f, 0), 0xf0u);              // XOR
    CHECK_EQ(Pm4::ApplyTcAtomic(0x58, 3, 3, 0), 0u);                       // INC wraps at src
    CHECK_EQ(Pm4::ApplyTcAtomic(0x58, 2, 3, 0), 3u);
    CHECK_EQ(Pm4::ApplyTcAtomic(0x59, 0, 7, 0), 7u);                       // DEC from 0 -> src
    CHECK_EQ(Pm4::ApplyTcAtomic(0x59, 9, 7, 0), 7u);                       // DEC above src -> src
    CHECK_EQ(Pm4::ApplyTcAtomic(0x59, 5, 7, 0), 4u);
    CHECK_EQ(Pm4::ApplyTcAtomic(0x0f, 5, 3, 0), 8u);                       // ADD_RTN_32: same value stored
    // Float and cache/read/write codes are refused, not guessed.
    CHECK(Throws([] { Pm4::ApplyTcAtomic(0x41, 0, 0, 0); }));             // FCMPSWAP_32
    CHECK(Throws([] { Pm4::ApplyTcAtomic(0x00, 0, 0, 0); }));             // READ
    CHECK(Throws([] { Pm4::ApplyTcAtomic(0x60, 0, 0, 0); }));             // WBINVL2
}

TEST(cp_atomic_mem_execute) {
    QueueState q;
    alignas(8) static std::uint64_t counter = 10;
    // The builder's packet (runtime test: sceAgcDcbAtomicMem(0x6f, 0, 0, &counter, 5, 3, 16)): ADD_64.
    const auto add = AtomicMem(0x6f, 0, &counter, 5, 3, 16);
    CHECK(Pm4::UnsupportedReason(add[0]).empty());
    Pm4::Validate(S(add), 0);
    Pm4::Validate(S(add), 1);  // compute queues too
    const auto marked = CpFake::markedWrites.load();
    Pm4::Execute(S(add), q);
    CHECK_EQ(counter, 15ull);
    CHECK_EQ(CpFake::markedWrites.load(), marked + 1);  // reported to the write tracker
    CHECK(!q.atomicReturnValid);                        // no-return code
    CHECK(Pm4::AccessesMemory(add[0]));
    const auto stores = Pm4::DecodeStores(S(add));
    CHECK(stores.size() == 1 && stores[0].address == reinterpret_cast<std::uint64_t>(&counter) && stores[0].bytes == 8 && stores[0].value == Pm4::PacketStore::Value::RunTime);
    // ADD_RTN_64 (the compute builder's 0x2f, cache policy 2): the pre-op value goes to the atomic return data.
    auto rtn = AtomicMem(0x2f, 0, &counter, 1, 0);
    rtn[1] |= 2u << 25u;
    Pm4::Validate(S(rtn), 1);
    Pm4::Execute(S(rtn), q);
    CHECK(counter == 16 && q.atomicReturnValid && q.atomicReturn[0] == 15);
    // 32-bit compare-swap with LOOP_UNTIL_COMPARE_SATISFIED: stores at once when the compare holds.
    alignas(4) static std::uint32_t lock = 0;
    const auto acquire = AtomicMem(0x08, 1, &lock, 1, 0, 0x40);
    Pm4::Validate(S(acquire), 0);
    Pm4::Execute(S(acquire), q);
    CHECK(lock == 1 && q.atomicReturn[0] == 0);
    // The loop spins until another agent releases the lock (as the CP retries).
    std::thread release([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        __atomic_store_n(&lock, 0u, __ATOMIC_SEQ_CST);
    });
    Pm4::Execute(S(acquire), q);
    release.join();
    CHECK_EQ(lock, 1u);
    // Refusals: float op, misaligned 64-bit, loop on a non-compare-swap, reserved / engine bits, null address.
    CHECK(Throws([&] { Pm4::Validate(S(AtomicMem(0x41, 0, &lock, 0, 0)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicMem(0x6f, 0, reinterpret_cast<std::uint8_t*>(&counter) + 4, 0, 0)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicMem(0x4f, 1, &lock, 0, 0)), 0); }));
    auto engine = AtomicMem(0x4f, 0, &lock, 0, 0);
    engine[1] |= 1u << 30u;
    CHECK(Throws([&] { Pm4::Validate(S(engine), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicMem(0x4f, 0, nullptr, 0, 0)), 0); }));
}

TEST(cp_atomic_gds) {
    QueueState q;
    auto* gds = reinterpret_cast<std::uint32_t*>(Pm4::GdsAddress());
    // DS_ADD_U32 at GDS byte 0x100 + 0x20 + 8 inside the window [0x100, 0x100 + 0x40).
    gds[(0x100 + 0x20 + 8) / 4] = 7;
    const auto add = AtomicGds(0, 0, 0x100, 0x40, 8, 0x20, 5, 0);
    CHECK(Pm4::UnsupportedReason(add[0]).empty());
    Pm4::Validate(S(add), 1);
    Pm4::Execute(S(add), q);
    CHECK_EQ(gds[(0x100 + 0x20 + 8) / 4], 12u);
    CHECK(!q.atomicReturnValid);
    // DS_CMPST_RTN_B32 with ATOM_READ: DATA0 = compare, DATA1 = source.
    const auto cmpst = AtomicGds(48, 1u << 18u, 0x100, 0x40, 8, 0x20, 12, 99);
    Pm4::Validate(S(cmpst), 0);
    Pm4::Execute(S(cmpst), q);
    CHECK(gds[(0x100 + 0x20 + 8) / 4] == 99 && q.atomicReturnValid && q.atomicReturn[0] == 12);
    // DS_ADD_U64 on an 8-byte aligned GDS address; OFFSET1 is the high byte of the 16-bit offset.
    auto* gds64 = reinterpret_cast<std::uint64_t*>(Pm4::GdsAddress() + 0x1000 + 0x100);
    *gds64 = 0xffffffffull;
    const auto add64 = AtomicGds(64, 0, 0x1000, 0x200, 1u << 16u, 0, 1, 0);
    Pm4::Validate(S(add64), 0);
    Pm4::Execute(S(add64), q);
    CHECK_EQ(*gds64, 0x100000000ull);
    // DS_MSKOR_B32, DS_RSUB_U32, DS_INC/DEC, DS_WRITE.
    CHECK_EQ(Pm4::ApplyDsAtomic(12, 0xff, 0x0f, 0x100), 0x1f0u);
    CHECK_EQ(Pm4::ApplyDsAtomic(2, 3, 10, 0), 7u);
    CHECK_EQ(Pm4::ApplyDsAtomic(3, 4, 4, 0), 0u);
    CHECK_EQ(Pm4::ApplyDsAtomic(4, 0, 4, 0), 4u);
    CHECK_EQ(Pm4::ApplyDsAtomic(13, 1, 77, 0), 77u);
    // Refusals: outside the window (the hardware drops it), window beyond the GDS, auto-increment, DS_WRITE2,
    // float ops, two-value reads, and the AnyPS5 builder's guessed field layout (window size 0).
    CHECK(Throws([&] { Pm4::Validate(S(AtomicGds(0, 0, 0x100, 0x20, 0, 0x20, 1, 0)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicGds(0, 0, 0xfff0, 0x20, 0, 0, 1, 0)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicGds(0, 0, 0x100, 0x40, 0, 0, 1, 0, 4)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicGds(14, 0, 0x100, 0x40, 0, 0, 1, 0)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicGds(18, 0, 0x100, 0x40, 0, 0, 1, 0)), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(AtomicGds(32, (1u << 18u) | (1u << 19u), 0x100, 0x40, 0, 0, 1, 0)), 0); }));
    const auto anyps5 = Packet(0x1d, {0x20, (1u << 8u) | 2u, 4, 0, 0x00ff00ffu & 0, 9, 0, 0, 0, 0});
    CHECK(Throws([&] { Pm4::Validate(S(anyps5), 1); }));
}

TEST(cp_mem_semaphore) {
    QueueState q;
    alignas(8) static std::uint64_t sem = 0;
    const auto signal = MemSemaphore(&sem, 6, 0);
    const auto signalOne = MemSemaphore(&sem, 6, 1);
    const auto wait = MemSemaphore(&sem, 7, 0);
    CHECK(Pm4::UnsupportedReason(wait[0]).empty());
    Pm4::Validate(S(signal), 1);
    Pm4::Validate(S(wait), 0);
    CHECK(!Pm4::TryMemSemaphoreWait(S(wait)));  // zero: the wait does not pass
    Pm4::Execute(S(signal), q);
    Pm4::Execute(S(signal), q);
    CHECK_EQ(sem, 2ull);
    Pm4::Execute(S(wait), q);  // non-zero: decrements and returns
    CHECK_EQ(sem, 1ull);
    Pm4::Execute(S(signalOne), q);  // SIGNAL_TYPE write: 1, not +1
    Pm4::Execute(S(signalOne), q);
    CHECK_EQ(sem, 1ull);
    Pm4::Execute(S(wait), q);
    CHECK_EQ(sem, 0ull);
    // A wait blocks until another queue signals.
    std::thread other([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        QueueState q2;
        Pm4::Execute(S(signal), q2);
    });
    Pm4::Execute(S(wait), q);
    other.join();
    CHECK_EQ(sem, 0ull);
    CHECK(Pm4::AccessesMemory(wait[0]));
    CHECK(Pm4::DecodeStores(S(signal)).size() == 1);
    // Refusals: mailbox waits, invalid select, misaligned address, signal type on a wait.
    CHECK(Throws([&] { Pm4::Validate(S(MemSemaphore(&sem, 7, 0, 1)), 1); }));
    CHECK(Throws([&] { Pm4::Validate(S(MemSemaphore(&sem, 5, 0)), 1); }));
    CHECK(Throws([&] { Pm4::Validate(S(MemSemaphore(reinterpret_cast<std::uint8_t*>(&sem) + 4, 6, 0)), 1); }));
    CHECK(Throws([&] { Pm4::Validate(S(MemSemaphore(&sem, 7, 1)), 1); }));
}

TEST(cp_set_config_reg_and_dispatch_modifiers) {
    QueueState q;
    // sceAgcDcbSetCfRegisterRangeDirect(0x30, {7, 8}).
    const auto reg = Packet(0x68, {0x30, 7, 8});
    CHECK(Pm4::UnsupportedReason(reg[0]).empty());
    Pm4::Validate(S(reg), 0);
    Pm4::Execute(S(reg), q);
    CHECK(q.config.at(0x30) == 7 && q.config.at(0x31) == 8);
    CHECK(!q.userConfig.contains(0x30) && !q.context.contains(0x30));
    CHECK(Throws([&] { Pm4::Validate(S(reg), 1); }));  // graphics ring only
    // DISPATCH_DIRECT / DISPATCH_INDIRECT with ORDERED_APPEND_ENBL (bit 3), as the builders allow.
    Pm4::Validate(S(Packet(0x15, {4, 1, 1, 0x1u | 0x8u})), 1);
    Pm4::Validate(S(Packet(0x16, {0x40, 0x1u | 0x8u})), 1);
    Pm4::Validate(S(Packet(0x15, {4, 1, 1, 0x1u | 0x8u | 0x20u | 0x40u})), 1);
    // ORDERED_APPEND_MODE (bit 4) stays refused.
    CHECK(Throws([] { Pm4::Validate(S(Packet(0x15, {4, 1, 1, 0x1u | 0x10u})), 1); }));
    CHECK(Throws([] { Pm4::Validate(S(Packet(0x16, {0x40, 0x1u | 0x10u})), 1); }));
}

namespace {

// Marker packet: SET_SH_REG 0x10 = id. Running a stream collects the ids in execution order.
std::vector<std::uint32_t> Mark(std::uint32_t id) { return Packet(0x76, {0x10, id}); }

struct Buffer {
    std::vector<std::uint32_t> words;
    Buffer& Add(const std::vector<std::uint32_t>& p) {
        words.insert(words.end(), p.begin(), p.end());
        return *this;
    }
    const std::uint32_t* data() const { return words.data(); }
    std::uint32_t size() const { return static_cast<std::uint32_t>(words.size()); }
};

std::vector<std::uint32_t> Jump(const Buffer& b, bool chain, bool predicated = false) {
    return Packet(0x3f, {Lo(b.data()), Hi(b.data()), 0x0f200000u | (chain ? 1u << 20u : 0u) | b.size()}, predicated);
}

// sceAgcCbBranch layout.
std::vector<std::uint32_t> Branch(std::uint32_t mode, std::uint32_t function, const std::uint64_t* compare, std::uint64_t mask, std::uint64_t reference, const Buffer* first, const Buffer* second) {
    return Packet(0x3f, {mode | (function << 8u), Lo(compare), Hi(compare), static_cast<std::uint32_t>(mask), static_cast<std::uint32_t>(mask >> 32u), static_cast<std::uint32_t>(reference), static_cast<std::uint32_t>(reference >> 32u),
                         first ? Lo(first->data()) : 0u, first ? Hi(first->data()) : 0u, first ? first->size() : 0u, second ? Lo(second->data()) : 0u, second ? Hi(second->data()) : 0u, second ? second->size() : 0u});
}

std::vector<std::uint32_t> Run(const Buffer& b, QueueState& q, Pm4::CommandStream* out = nullptr) {
    Pm4::CommandStream stream;
    Pm4::FlattenCommands(stream, b.data(), b.size());
    Pm4::StreamWalker walker(stream);
    std::vector<std::uint32_t> ids;
    while (const auto at = walker.Next(q)) {
        const auto packet = std::span(stream.commands).subspan(*at, Pm4::PacketWords(stream.commands[*at]));
        Pm4::Validate(packet, 0);
        Pm4::Execute(packet, q);
        if (((packet[0] >> 8u) & 0xffu) == 0x76u && packet[1] == 0x10u) ids.push_back(packet[2]);
        walker.Advance();
    }
    if (out != nullptr) *out = stream;
    return ids;
}

}

TEST(cp_indirect_buffer_jump_chain_predicated) {
    QueueState q;
    Buffer target;
    target.Add(Mark(2)).Add(Mark(3));
    // A jump returns: the rest of the caller runs after the target.
    Buffer caller;
    caller.Add(Mark(1)).Add(Jump(target, false)).Add(Mark(4));
    CHECK(Pm4::UnsupportedReason(Jump(target, false)[0]).empty());
    CHECK((Run(caller, q) == std::vector<std::uint32_t>{1, 2, 3, 4}));
    // A chain replaces the rest of the caller.
    Buffer chained;
    chained.Add(Mark(1)).Add(Jump(target, true)).Add(Mark(4));
    CHECK((Run(chained, q) == std::vector<std::uint32_t>{1, 2, 3}));
    // Chain inside a jumped-to buffer: ends that buffer, the outer caller continues.
    Buffer inner;
    inner.Add(Mark(5)).Add(Jump(target, true)).Add(Mark(6));
    Buffer outer;
    outer.Add(Jump(inner, false)).Add(Mark(7));
    CHECK((Run(outer, q) == std::vector<std::uint32_t>{5, 2, 3, 7}));
    // Predicated INDIRECT_BUFFER: skipped whole when predication fails, runs when it passes.
    alignas(16) static std::uint64_t predicate = 0;
    Buffer predicated;
    predicated.Add(Packet(0x20, {(3u << 16u) | 0x100u, Lo(&predicate), Hi(&predicate)})).Add(Jump(target, false, true)).Add(Mark(9));
    CHECK((Run(predicated, q) == std::vector<std::uint32_t>{9}));
    predicate = 1;
    CHECK((Run(predicated, q) == std::vector<std::uint32_t>{2, 3, 9}));
    // Predicated chains and PRE_RESUME are refused; a jump loop exhausts the copy budget.
    Buffer bad;
    bad.Add(Jump(target, true, true));
    CHECK(Throws([&] { Run(bad, q); }));
    Buffer loop;
    loop.words = {0, 0, 0, 0};
    const auto self = Jump(loop, false);
    std::copy(self.begin(), self.end(), loop.words.begin());
    CHECK(Throws([&] { Run(loop, q); }));  // nesting limit, long before the stack
    Buffer chainLoop;
    chainLoop.words = {0, 0, 0, 0};
    const auto selfChain = Jump(chainLoop, true);
    std::copy(selfChain.begin(), selfChain.end(), chainLoop.words.begin());
    CHECK(Throws([&] { Run(chainLoop, q); }));  // chains do not nest: the copy budget ends the loop
    // A long chain of buffers is fine (each chain continues at the same level).
    std::vector<Buffer> links(100);
    links.back().Add(Mark(77));
    for (std::size_t i = links.size() - 1; i-- > 0;) links[i].Add(Jump(links[i + 1], true));
    CHECK((Run(links[0], q) == std::vector<std::uint32_t>{77}));
    // An unflattened INDIRECT_BUFFER reaching Execute is loud.
    CHECK(Throws([&] { Pm4::Execute(S(Jump(target, false)), q); }));
}

TEST(cp_cond_indirect_buffer) {
    QueueState q;
    Buffer thenBuffer, elseBuffer;
    thenBuffer.Add(Mark(10)).Add(Mark(11));
    elseBuffer.Add(Mark(20));
    alignas(8) static std::uint64_t value = 0;
    // if-then-else on value == 5 (mask all): decided when the packet executes.
    Buffer b;
    b.Add(Mark(1)).Add(Branch(2, 3, &value, ~0ull, 5, &thenBuffer, &elseBuffer)).Add(Mark(2));
    CHECK(Pm4::UnsupportedReason(b.words[3]).empty());
    value = 5;
    Pm4::CommandStream stream;
    CHECK((Run(b, q, &stream) == std::vector<std::uint32_t>{1, 10, 11, 2}));
    CHECK_EQ(stream.branches.size(), 1u);
    value = 4;
    CHECK((Run(b, q) == std::vector<std::uint32_t>{1, 20, 2}));
    // The compared value written earlier in the same stream (WRITE_DATA) is what the branch sees.
    value = 0;
    Buffer late;
    late.Add(Packet(0x37, {5u << 8u, Lo(&value), Hi(&value), 5, 0})).Add(Branch(2, 3, &value, ~0ull, 5, &thenBuffer, &elseBuffer));
    CHECK((Run(late, q) == std::vector<std::uint32_t>{10, 11}));
    // if-then, not taken: nothing; masked compare (low byte) taken.
    value = 0x1234;
    Buffer ifThen;
    ifThen.Add(Branch(1, 3, &value, 0xff, 0x34, &thenBuffer, &elseBuffer)).Add(Mark(3));
    CHECK((Run(ifThen, q) == std::vector<std::uint32_t>{10, 11, 3}));
    value = 0x1235;
    CHECK((Run(ifThen, q) == std::vector<std::uint32_t>{3}));
    // FUNCTION always: the first buffer in place, no branch record (AnyPS5's copy).
    Buffer always;
    always.Add(Branch(2, 0, nullptr, 0, 0, &thenBuffer, &elseBuffer));
    CHECK((Run(always, q, &stream) == std::vector<std::uint32_t>{10, 11}));
    CHECK(stream.branches.empty());
    // Nested: the THEN buffer branches again; the outer ELSE is skipped after the inner if-then-else.
    Buffer nestedThen;
    nestedThen.Add(Mark(30)).Add(Branch(2, 4, &value, ~0ull, 0, &thenBuffer, &elseBuffer)).Add(Mark(31));
    Buffer nested;
    nested.Add(Branch(2, 5, &value, ~0ull, 1, &nestedThen, &elseBuffer)).Add(Mark(4));
    value = 1;  // outer: value >= 1 -> THEN; inner: value != 0 -> THEN
    CHECK((Run(nested, q) == std::vector<std::uint32_t>{30, 10, 11, 31, 4}));
    value = 0;  // outer: ELSE
    CHECK((Run(nested, q) == std::vector<std::uint32_t>{20, 4}));
    // COND_EXEC inside a THEN buffer skips to the THEN end, which still skips the ELSE buffer.
    alignas(4) static std::uint32_t condition = 0;
    Buffer guarded;
    guarded.Add(Packet(0x22, {Lo(&condition), Hi(&condition), 0, static_cast<std::uint32_t>(Mark(0).size())})).Add(Mark(40));
    Buffer withExec;
    withExec.Add(Branch(2, 0x6, &value, ~0ull, 0, &guarded, &elseBuffer)).Add(Mark(5));
    value = 1;
    CHECK((Run(withExec, q) == std::vector<std::uint32_t>{5}));
    condition = 1;
    CHECK((Run(withExec, q) == std::vector<std::uint32_t>{40, 5}));
    // Refusals: mode 0 (sceAgcCbBranch(mode = 0) emits it), predicated or misaligned branches, REWIND in a buffer.
    Buffer mode0;
    mode0.Add(Branch(0, 3, &value, ~0ull, 0, &thenBuffer, &elseBuffer));
    CHECK(Throws([&] { Run(mode0, q); }));
    auto predicated = Branch(2, 3, &value, ~0ull, 0, &thenBuffer, &elseBuffer);
    predicated[0] |= 1u;
    CHECK(Throws([&] { Pm4::Validate(S(predicated), 0); }));
    CHECK(Throws([&] { Pm4::Validate(S(Branch(2, 3, reinterpret_cast<const std::uint64_t*>(reinterpret_cast<const std::uint8_t*>(&value) + 4), ~0ull, 0, &thenBuffer, &elseBuffer)), 0); }));
    Buffer rewinding;
    rewinding.Add(Packet(0x59, {0}));
    Buffer withRewind;
    withRewind.Add(Branch(1, 3, &value, ~0ull, 0, &rewinding, nullptr));
    CHECK(Throws([&] { Run(withRewind, q); }));
}

TEST(cp_command_stream_rewind_and_cond_exec) {
    QueueState q;
    alignas(4) static std::uint32_t condition = 0;
    Buffer b;
    b.Add(Packet(0x22, {Lo(&condition), Hi(&condition), 0, static_cast<std::uint32_t>(Mark(0).size() * 2)})).Add(Mark(1)).Add(Mark(2)).Add(Mark(3));
    CHECK((Run(b, q) == std::vector<std::uint32_t>{3}));
    condition = 7;
    CHECK((Run(b, q) == std::vector<std::uint32_t>{1, 2, 3}));
    // REWIND ends the copy; the tail is kept for when the rewind becomes valid (AnyPS5).
    Buffer r;
    r.Add(Mark(1)).Add(Packet(0x59, {0})).Add(Mark(2));
    Pm4::CommandStream stream;
    CHECK((Run(r, q, &stream) == std::vector<std::uint32_t>{1}));
    CHECK(stream.rewindTail == r.data() + Mark(1).size() + 2 && stream.rewindWords == Mark(2).size());
    // Type-2 fillers are stepped over.
    Buffer f;
    f.words = {0x80000000u};
    f.Add(Mark(8));
    CHECK((Run(f, q) == std::vector<std::uint32_t>{8}));
}

// GX-CP-DRIVER-WIRE: the driver walks its Submission's parts (commands / conditionalEnds / branches kept as separate
// members) and lands pending GPU work right before the walker reads guest memory for a decision. The hook runs
// before each such read (predication while active, COND_EXEC, COND_INDIRECT_BUFFER) and never otherwise, and a
// value the hook stores is what the decision sees (the driver's landed label).
TEST(cp_stream_walker_before_read_hook) {
    QueueState q;
    Buffer thenBuffer, elseBuffer;
    thenBuffer.Add(Mark(10));
    elseBuffer.Add(Mark(20));
    alignas(16) static std::uint64_t compared = 0;
    alignas(16) static std::uint32_t condition = 0;
    alignas(16) static std::uint64_t predicate = 0;
    Buffer b;
    b.Add(Mark(1));                                                                       // no read
    b.Add(Branch(2, 3, &compared, ~0ull, 5, &thenBuffer, &elseBuffer));                 // read 1: compared == 5 ?
    b.Add(Packet(0x22, {Lo(&condition), Hi(&condition), 0, static_cast<std::uint32_t>(Mark(0).size())})).Add(Mark(30));  // read 2
    b.Add(Packet(0x20, {(3u << 16u) | 0x100u, Lo(&predicate), Hi(&predicate)}));      // SET_PREDICATION: no read here
    b.Add(Packet(0x76, {0x10, 40}, true));                                             // read 3: predicated packet
    b.Add(Mark(50));                                                                      // not predicated: no read
    Pm4::CommandStream stream;
    Pm4::FlattenCommands(stream, b.data(), b.size());
    const std::vector<std::uint32_t> commands = stream.commands;
    const auto conditionalEnds = stream.conditionalEnds;
    const auto branches = stream.branches;
    stream = Pm4::CommandStream{};  // the walker must not depend on the CommandStream object
    Pm4::StreamWalker walker(commands, conditionalEnds, branches);
    int reads = 0;
    // The "landed GPU work" makes every decision come out true: the branch takes THEN, COND_EXEC runs its range,
    // predication passes.
    walker.SetBeforeRead([&] {
        ++reads;
        compared = 5;
        condition = 1;
        predicate = 1;
    });
    std::vector<std::uint32_t> ids;
    while (const auto at = walker.Next(q)) {
        const auto packet = std::span<const std::uint32_t>(commands).subspan(*at, Pm4::PacketWords(commands[*at]));
        Pm4::Execute(packet, q);
        if (((packet[0] >> 8u) & 0xffu) == 0x76u && packet[1] == 0x10u) ids.push_back(packet[2]);
        walker.Advance();
    }
    CHECK((ids == std::vector<std::uint32_t>{1, 10, 30, 40, 50}));
    CHECK(reads == 3);
    // Without the hook the same stream decides on the stale values: ELSE, COND_EXEC skips, predication fails.
    compared = 0;
    condition = 0;
    predicate = 0;
    QueueState fresh;
    Pm4::StreamWalker plain(commands, conditionalEnds, branches);
    ids.clear();
    while (const auto at = plain.Next(fresh)) {
        const auto packet = std::span<const std::uint32_t>(commands).subspan(*at, Pm4::PacketWords(commands[*at]));
        Pm4::Execute(packet, fresh);
        if (((packet[0] >> 8u) & 0xffu) == 0x76u && packet[1] == 0x10u) ids.push_back(packet[2]);
        plain.Advance();
    }
    CHECK((ids == std::vector<std::uint32_t>{1, 20, 50}));
}
