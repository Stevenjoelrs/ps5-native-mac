// Regression test for review AF-RECOMP #6: the guest bridge's TLS is FreeBSD/PS5 amd64 TLS variant II.
//   - fs:[0] is the TCB self-pointer, fs:[8] the DTV (dtv[1] = module count, dtv[1 + i] = block i);
//   - static blocks sit at negative offsets from fs_base, initialised from .tdata, zero-filled to memsz;
//   - the TLS allocation never overlaps the guest register state, so writes at fs:[-n] cannot corrupt it;
//   - each guest thread has its own block; registering after the first thread entered fails loudly.
#include "recomp_guest_bridge.hpp"

#include "recomp_rt.h"
#include "rt/guest_call.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {
int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

constexpr std::uint64_t kGuestEntry = 0x400000;
void GuestRet(RecompCtx* c) { c->r[RT_GS_RSP] += 8; }

const char kTdataA[8] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'};
const char kTdataB[4] = {'w', 'x', 'y', 'z'};

std::uint64_t ld(std::uint64_t a) {
    std::uint64_t v;
    std::memcpy(&v, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(a)), 8);
    return v;
}
const unsigned char* at(std::uint64_t a) { return reinterpret_cast<const unsigned char*>(static_cast<std::uintptr_t>(a)); }

bool allZero(std::uint64_t a, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i)
        if (at(a)[i]) return false;
    return true;
}

// Checks one thread's block; returns its thread pointer.
std::uint64_t CheckThreadTls(const char* who) {
    RecompCtx* s = rt::guest::CurrentState(who);
    CHECK(s != nullptr);
    if (!s) return 0;
    const std::uint64_t tp = s->fs_base;
    CHECK(tp != 0 && (tp & 63) == 0);
    CHECK(ld(tp) == tp);                                       // fs:[0] = self
    const std::uint64_t dtv = ld(tp + 8);
    CHECK(dtv != 0);
    if (dtv) {
        CHECK(ld(dtv) == 1);                                   // generation
        CHECK(ld(dtv + 8) == 2);                               // two modules
        CHECK(ld(dtv + 16) == tp - 32);                        // module 1 block
        CHECK(ld(dtv + 24) == tp - 40);                        // module 2 block
    }
    CHECK(std::memcmp(at(tp - 32), kTdataA, 8) == 0);          // .tdata copied
    CHECK(allZero(tp - 24, 16));                               // .tbss zero to memsz
    CHECK(std::memcmp(at(tp - 40), kTdataB, 4) == 0);
    CHECK(allZero(tp - 36, 4));
    CHECK(allZero(tp + 16, 0x100 - 16));                       // spare TCB words zero

    // The TLS allocation must not overlap the register state.
    const std::uint64_t st = reinterpret_cast<std::uintptr_t>(s), se = st + sizeof *s;
    CHECK(tp + 0x100 <= st || tp - 40 >= se);
    // Guest stores at negative fs offsets and into the TCB leave the register state untouched.
    std::vector<unsigned char> before(sizeof *s);
    std::memcpy(before.data(), s, sizeof *s);
    std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(tp - 40)), 0xff, 40);
    std::memset(reinterpret_cast<void*>(static_cast<std::uintptr_t>(tp + 16)), 0xee, 0x100 - 16);
    CHECK(std::memcmp(before.data(), s, sizeof *s) == 0);
    CHECK(ld(tp) == tp);
    // Calls through the bridge still work with this fs_base.
    CHECK(rt::guest::Call(who, kGuestEntry, {}) == s->r[RT_GS_RAX]);
    CHECK(s->fs_base == tp);
    return tp;
}
}  // namespace

extern "C" const RecompEntry recomp_table[] = {{kGuestEntry, GuestRet, "GuestRet"}};
extern "C" const std::uint64_t recomp_table_count = 1;

int main() {
    recomp_guest_bridge_install();
    unsigned idx = 0;
    std::uint64_t off = 0;
    // Invalid templates are refused.
    CHECK(recomp_guest_bridge_register_static_tls(kTdataA, 8, 24, 3, &idx, &off) == -1);   // align not 2^n
    CHECK(recomp_guest_bridge_register_static_tls(kTdataA, 32, 24, 16, &idx, &off) == -1); // filesz > memsz
    CHECK(recomp_guest_bridge_register_static_tls(nullptr, 8, 24, 16, &idx, &off) == -1);
    // Variant II offsets: roundup(0 + 24, 16) = 32, roundup(32 + 8, 8) = 40.
    CHECK(recomp_guest_bridge_register_static_tls(kTdataA, 8, 24, 16, &idx, &off) == 0);
    CHECK(idx == 1 && off == 32);
    recomp::guest_bridge::StaticTlsImage b{kTdataB, 4, 8, 8};
    CHECK(recomp::guest_bridge::RegisterStaticTls(b, &idx, &off) == 0);
    CHECK(idx == 2 && off == 40);

    alignas(64) static std::array<std::byte, 8192> stack{};
    rt::guest::ThreadEnter("main", stack.data(), stack.size());
    const std::uint64_t tp_main = CheckThreadTls("main");
    // Layout is frozen once a guest thread exists.
    CHECK(recomp_guest_bridge_register_static_tls(kTdataB, 4, 8, 8, &idx, &off) == -1);

    std::uint64_t tp_worker = 0;
    std::thread worker([&] {
        alignas(64) static std::array<std::byte, 8192> wstack{};
        rt::guest::ThreadEnter("worker", wstack.data(), wstack.size());
        tp_worker = CheckThreadTls("worker");  // fresh .tdata, not main's 0xff stores
        rt::guest::ThreadLeave("worker");
    });
    worker.join();
    CHECK(tp_worker != 0 && tp_worker != tp_main);
    rt::guest::ThreadLeave("main");
    CHECK(rt::guest::CurrentState("left") == nullptr);

    // Re-entering builds a fresh block from the templates.
    rt::guest::ThreadEnter("again", stack.data(), stack.size());
    CheckThreadTls("again");
    rt::guest::ThreadLeave("again");

    if (failures) { std::fprintf(stderr, "af_review_bridge_tls_test: %d failure(s)\n", failures); return 1; }
    std::puts("af_review_bridge_tls_test: OK");
    return 0;
}
