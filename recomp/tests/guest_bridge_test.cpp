#include "recomp_guest_bridge.hpp"

#include "recomp_rt.h"
#include "rt/guest_call.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <thread>

namespace {
constexpr std::uint64_t kGuestEntry = 0x400000;
std::atomic<unsigned> g_nested_checks{0};

void GuestAdd(RecompCtx* c) {
    /* A generated function consumes the sentinel return address before returning. */
    const std::uint64_t a = c->r[RT_GS_RDI];
    const std::uint64_t b = c->r[RT_GS_RSI];
    c->r[RT_GS_RAX] = a + b;
    c->rip = 0x400123;
    c->r[RT_GS_RSP] += 8;
    if (rt::guest::CurrentState("guest") == c && c->fs_base != 0 && c->thread != nullptr)
        g_nested_checks.fetch_add(1, std::memory_order_relaxed);
}

void GuestNested(RecompCtx* c) {
    const std::uint64_t x = c->r[RT_GS_RDI];
    const std::uint64_t y = rt::guest::Call("nested", kGuestEntry, {x, 7});
    c->r[RT_GS_RAX] = y + 1;
    c->r[RT_GS_RSP] += 8;
}
}  // namespace

extern "C" const RecompEntry recomp_table[] = {
    {kGuestEntry, GuestAdd, "GuestAdd"},
    {kGuestEntry + 0x100, GuestNested, "GuestNested"},
};
extern "C" const std::uint64_t recomp_table_count = 2;

int main() {
    recomp_guest_bridge_install();

    std::uint64_t low = 1, high = 2;
    if (rt::guest::CurrentGuestStack("before", &low, &high)) return 1;
    if (rt::guest::CurrentState("before") != nullptr) return 2;

    alignas(64) std::array<std::byte, 8192> stack{};
    rt::guest::ThreadEnter("test", stack.data(), stack.size());
    if (!rt::guest::CurrentGuestStack("active", &low, &high)) return 3;
    if (low != reinterpret_cast<std::uintptr_t>(stack.data())) return 4;
    if (high <= low || (high & 15u) != 0) return 5;
    RecompCtx* state = rt::guest::CurrentState("active");
    if (!state || state->r[RT_GS_RSP] != high || state->fs_base == 0 || state->thread == nullptr) return 6;
    if (state->mxcsr != RT_GS_INIT_MXCSR || state->fcw != RT_GS_INIT_FCW) return 7;

    const std::uint64_t sum = rt::guest::Call("add", kGuestEntry, {20, 22});
    if (sum != 42 || state->r[RT_GS_RSP] != high || state->rip != 0x400123) return 8;
    const std::uint64_t nested = rt::guest::Call("nested", kGuestEntry + 0x100, {9});
    if (nested != 17 || state->r[RT_GS_RSP] != high) return 9;
    if (g_nested_checks.load(std::memory_order_relaxed) != 2) return 10;

    /* A locked op registers this context in a split-lock slot (RC-MEM-SPLITLOCK); ThreadLeave must
     * hand the slot back, or each guest thread that exits leaks one. */
    alignas(8) std::uint64_t word = 5;
    std::uint64_t expected = 5;
    if (!recomp_cas64(state, reinterpret_cast<std::uintptr_t>(&word), &expected, 6) || word != 6) return 14;
    const std::uint32_t slot = state->atomic_slot;
    if (slot == 0 || recomp_atom_slots[slot].owner != state) return 15;

    rt::guest::ThreadLeave("test");
    if (recomp_atom_slots[slot].owner != nullptr) return 16;
    if (rt::guest::CurrentGuestStack("left", &low, &high)) return 11;
    if (rt::guest::CurrentState("left") != nullptr) return 12;

    std::atomic<int> worker_ok{0};
    std::thread worker([&] {
        alignas(64) std::array<std::byte, 4096> worker_stack{};
        rt::guest::ThreadEnter("worker", worker_stack.data(), worker_stack.size());
        RecompCtx* worker_state = rt::guest::CurrentState("worker");
        const std::uint64_t worker_result = rt::guest::Call("worker-call", kGuestEntry, {3, 4});
        if (worker_state && worker_result == 7 && worker_state != state && worker_state->r[RT_GS_RSP] ==
                                                                    reinterpret_cast<std::uintptr_t>(worker_stack.data() + worker_stack.size()))
            worker_ok.store(1, std::memory_order_release);
        rt::guest::ThreadLeave("worker");
    });
    worker.join();
    if (worker_ok.load(std::memory_order_acquire) != 1) return 13;
    return 0;
}
