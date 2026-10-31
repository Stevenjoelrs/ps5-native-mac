#include "native_bridge.hpp"

#include <atomic>
#include <mutex>
#include <thread>

#include "platform/thread.hpp"
#include "rt/guest_call.hpp"

namespace prxtest {
namespace {
std::atomic<std::uint64_t> g_enters{0}, g_leaves{0};
thread_local std::uint64_t t_low = 0, t_high = 0;
// Test guest state: one per guest thread (created by Enter), plus one for the main thread, which plays the
// loader-created initial guest thread.
thread_local rt_guest_state* t_state = nullptr;
rt_guest_state g_main_state;
std::thread::id g_main_id;

std::uint64_t Call(std::uint64_t fn, const std::uint64_t* a, unsigned n) {
    std::uint64_t v[6] = {};
    for (unsigned i = 0; i < n; ++i) v[i] = a[i];
    using F = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
    return reinterpret_cast<F>(fn)(v[0], v[1], v[2], v[3], v[4], v[5]);
}
void Enter(void* stack, std::size_t size) {
    t_low = reinterpret_cast<std::uintptr_t>(stack);
    t_high = t_low + size;
    t_state = new rt_guest_state;
    rt_gs_init(t_state);
    t_state->gpr[RT_GS_RSP] = t_high;
    g_enters.fetch_add(1);
}
void Leave() {
    t_low = t_high = 0;
    delete t_state;
    t_state = nullptr;
    g_leaves.fetch_add(1);
}
bool Stack(std::uint64_t* low, std::uint64_t* high) {
    if (t_high) {
        *low = t_low;
        *high = t_high;
        return true;
    }
    // The test's main thread plays the loader-created initial guest thread: its "guest stack" is its stack.
    rt::platform::StackRange r;
    if (!rt::platform::CurrentThreadStack(&r)) return false;
    *low = r.low;
    *high = r.high;
    return true;
}
rt_guest_state* State() {
    if (t_state) return t_state;
    if (std::this_thread::get_id() == g_main_id) return &g_main_state;
    return nullptr;
}
}  // namespace

void EnsureNativeBridge() {
    static std::once_flag once;
    std::call_once(once, [] {
        g_main_id = std::this_thread::get_id();
        rt_gs_init(&g_main_state);
        rt::guest::SetBridge({Call, Enter, Leave, Stack, State});
    });
}
std::uint64_t ThreadEnters() { return g_enters.load(); }
std::uint64_t ThreadLeaves() { return g_leaves.load(); }
}  // namespace prxtest
