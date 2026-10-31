// Darwin host kqueue for EVFILT_VNODE watches (port addition; used by FileEvent.cpp on macOS only).
// Kept out of Equeue.hpp's translation units: <sys/event.h> defines EVFILT_*/EV_*/NOTE_* macros that would
// silently replace the guest (FreeBSD) constants Equeue.hpp declares (Darwin's EVFILT_USER is -10, the
// PS5's is -11).
#pragma once
#include <cstdint>

namespace HostVnodeWatch {
// A private kqueue holding the watcher's stop event. Throws std::runtime_error on failure.
int CreateQueue();
// Wakes Run() on `queue` and makes it return.
void Stop(int queue);
// Watches `target` (an O_EVTONLY descriptor) for the FreeBSD NOTE_* bits in `notes` (Darwin uses the same
// values: DELETE 0x1, WRITE 0x2, EXTEND 0x4, ATTRIB 0x8, LINK 0x10, RENAME 0x20) and calls deliver(context,
// fflags) per host event until Stop(queue). Throws std::runtime_error on a kqueue failure.
void Run(int queue, int target, std::uint32_t notes, void (*deliver)(void* context, std::uint32_t fflags), void* context);
}  // namespace HostVnodeWatch
