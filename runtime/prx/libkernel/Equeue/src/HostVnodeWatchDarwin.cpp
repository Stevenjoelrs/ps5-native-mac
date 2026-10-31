// Darwin host kqueue for EVFILT_VNODE watches — see HostVnodeWatch.hpp. Port addition for item R-13
// (inotify → EVFILT_VNODE, eventfd → EVFILT_USER).
#if defined(__APPLE__)
#include "prx/libkernel/Equeue/src/HostVnodeWatch.hpp"

#include <cerrno>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

static_assert(NOTE_DELETE == 0x1 && NOTE_WRITE == 0x2 && NOTE_EXTEND == 0x4 && NOTE_ATTRIB == 0x8 && NOTE_LINK == 0x10 &&
                  NOTE_RENAME == 0x20,
              "Darwin vnode notes must equal FreeBSD's (the guest's)");

namespace HostVnodeWatch {
namespace {
constexpr std::uintptr_t StopIdent = 1;
}

int CreateQueue() {
    const int queue = ::kqueue();
    if (queue < 0) throw std::runtime_error("EVFILT_VNODE: kqueue failed, errno=" + std::to_string(errno));
    ::fcntl(queue, F_SETFD, FD_CLOEXEC);
    struct kevent stop;
    EV_SET(&stop, StopIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(queue, &stop, 1, nullptr, 0, nullptr) != 0) {
        const int error = errno;
        ::close(queue);
        throw std::runtime_error("EVFILT_VNODE: registering the stop event failed, errno=" + std::to_string(error));
    }
    return queue;
}

void Stop(int queue) {
    struct kevent trigger;
    EV_SET(&trigger, StopIdent, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    ::kevent(queue, &trigger, 1, nullptr, 0, nullptr);
}

void Run(int queue, int target, std::uint32_t notes, void (*deliver)(void*, std::uint32_t), void* context) {
    struct kevent change;
    EV_SET(&change, static_cast<std::uintptr_t>(target), EVFILT_VNODE, EV_ADD | EV_CLEAR, notes, 0, nullptr);
    if (::kevent(queue, &change, 1, nullptr, 0, nullptr) != 0)
        throw std::runtime_error("EVFILT_VNODE: registering the host vnode watch failed, errno=" + std::to_string(errno));
    for (;;) {
        struct kevent events[8];
        const int count = ::kevent(queue, nullptr, 0, events, 8, nullptr);
        if (count < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error("EVFILT_VNODE: kevent failed, errno=" + std::to_string(errno));
        }
        bool stop = false;
        for (int index = 0; index < count; ++index) {
            if (events[index].filter == EVFILT_USER) stop = true;
            else if (events[index].filter == EVFILT_VNODE && events[index].fflags != 0) deliver(context, events[index].fflags);
        }
        if (stop) return;
    }
}

}  // namespace HostVnodeWatch
#endif
