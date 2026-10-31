// The loader's implementation of the PRX libraries' guest-call hook (runtime/prx/common/include/rt/guest_call.hpp,
// open item R-5). The launcher installs it once, before any guest thread starts:
//     rt::guest::SetBridge(ldr::PrxBridge());
// Every member maps onto the loader: call -> GuestFn with SysV INTEGER arguments, thread_enter/leave ->
// guest state + TLS + stack (ldr_thread_enter), current_guest_stack / current_state -> the calling thread's.
#include "ldr/prx_bridge.hpp"

#include "Runtime.hpp"
#include "ldr/bridge.hpp"

namespace ldr {

namespace {
std::uint64_t Call(std::uint64_t fn, const std::uint64_t* args, unsigned count) {
    if (count > 6) detail::fatal("rt::guest::Call with %u arguments (the INTEGER-register form takes at most 6)", count);
    return guestCallInts(fn, int(count), args);
}
void ThreadEnter(void* stack, std::size_t size) {
    if (!stack || !size) detail::fatal("rt::guest::ThreadEnter needs the guest stack the library allocated");
    ldr_thread_enter(stack, size);
}
void ThreadLeave() { ldr_thread_leave(); }
bool CurrentGuestStack(std::uint64_t* low, std::uint64_t* high) { return ldr_current_guest_stack(low, high) != 0; }
rt::guest::State* CurrentState() { return static_cast<rt::guest::State*>(ldr_current_state()); }
}  // namespace

rt::guest::Bridge PrxBridge() {
    rt::guest::Bridge b;
    b.call = &Call;
    b.thread_enter = &ThreadEnter;
    b.thread_leave = &ThreadLeave;
    b.current_guest_stack = &CurrentGuestStack;
    b.current_state = &CurrentState;
    return b;
}

}  // namespace ldr
