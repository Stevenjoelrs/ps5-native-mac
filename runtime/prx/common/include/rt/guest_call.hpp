// Native -> guest calls from the ported system libraries (ABI_BRIDGE.md §5, §6.1).
//
// The libraries never call a guest function pointer directly: guest code is recompiled x86-64, reached
// through the build-time GuestAddressTable with a guest context switch. That machinery belongs to the
// bridge workstream (open items R-5, R-10); the libraries only use this narrow interface, and the bridge
// registers its implementation at startup with rt::guest::SetBridge().
//
// Until a bridge is registered every entry point aborts with the caller's context (the fail-loudly rule: no
// silent stubs). Unit tests register a "native" bridge that treats the guest address as a host function
// pointer, which is valid only in tests where the "guest" code is native test code.
//
// Guest register state: there is ONE definition, `rt_guest_state` in shared/guest_state.h
// (review R-7), shared with the recompiler, the bridge (bridge/include/rt/guest_context.h aliases it) and
// difftest. The libraries never declare their own register image; they reach the calling thread's state
// through Bridge::current_state / rt::guest::CurrentState and use the shared helpers (rt_gs_get_rflags,
// rt_gs_init, …) on it. Build with -I<native>/shared.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>

#include "guest_state.h"

namespace rt::guest {

using State = rt_guest_state;
static_assert(sizeof(State) == 0x380 && alignof(State) == 64, "shared/guest_state.h layout (R-7)");

struct Bridge {
    // Call guest function `fn` with integer/pointer arguments (SysV INTEGER class, at most 6),
    // returning guest rax. Runs on the calling host thread, which must be a guest thread.
    std::uint64_t (*call)(std::uint64_t fn, const std::uint64_t* args, unsigned count) = nullptr;
    // Make the calling host thread a guest thread: create its rt_guest_state (rt_gs_init) with rsp at the top of
    // [stack, stack + size) (guest memory) and its guest TLS block. Called once per thread before call.
    void (*thread_enter)(void* stack, std::size_t size) = nullptr;
    // Tear down what thread_enter created (guest TLS destructors already ran). May be called after a host
    // longjmp out of nested guest calls (scePthreadExit), so it must not assume the call depth is zero.
    void (*thread_leave)() = nullptr;
    // Guest stack [low, high) of the calling thread: the one given to thread_enter, or the one the loader
    // created for the initial guest thread. false if the calling host thread is not a guest thread.
    bool (*current_guest_stack)(std::uint64_t* low, std::uint64_t* high) = nullptr;
    // The calling thread's guest register state (shared/guest_state.h), or nullptr if the calling host
    // thread is not a guest thread. While a guest->host thunk runs, it holds the guest registers at the
    // crossing (rip = guest return address of the import call, rsp = guest stack pointer).
    State* (*current_state)() = nullptr;
};

// Registers the bridge (once, before any guest thread starts). Passing a bridge with a null member
// aborts: a partial bridge would turn into a crash later at an unrelated place.
void SetBridge(const Bridge& bridge);
bool HaveBridge();

// Aborts with "<what>: guest call bridge not linked" when no bridge is registered.
std::uint64_t Call(const char* what, std::uint64_t fn, std::initializer_list<std::uint64_t> args);
void ThreadEnter(const char* what, void* stack, std::size_t size);
void ThreadLeave(const char* what);
bool CurrentGuestStack(const char* what, std::uint64_t* low, std::uint64_t* high);
// The calling thread's guest state, nullptr if it is not a guest thread (aborts without a bridge).
State* CurrentState(const char* what);
// Guest PC of the current guest->host crossing (State::rip): the guest return address of the import call
// being serviced, used where AnyPS5 used __builtin_return_address(0) (item P-8). 0 off guest threads.
std::uint64_t CurrentGuestPc(const char* what);

template <class T>
inline std::uint64_t Arg(T* p) { return reinterpret_cast<std::uintptr_t>(p); }
template <class T>
inline std::uint64_t Fn(T* p) { return reinterpret_cast<std::uintptr_t>(reinterpret_cast<void*>(p)); }

}  // namespace rt::guest
