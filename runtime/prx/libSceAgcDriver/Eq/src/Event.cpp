// Port of AnyPS5 libSceAgcDriver/Eq/src/Event.cpp (GPL-2.0, @5507642).
// Graphics end-of-pipe events: the title registers an event queue for a queue id (0 = graphics ring, 0x20 +
// pipe * 8 + queue = compute rings: the title's SDK wrapper at eboot 0x48efac0 builds exactly these ids) and the
// driver calls AgcDriverDeliverEopInterrupt(queue) when it executes an end-of-pipe interrupt (RELEASE_MEM /
// EVENT_WRITE_EOP with an interrupt select, AnyPS5 PacketExecution.cpp). EV_CLEAR edge semantics: data counts the
// interrupts since the last wait.
// Port changes: AnyPS5 threw std::runtime_error on a bad queue or an unregistered delete (a host exception across
// the guest boundary); the port returns the libkernel equeue's own SCE error instead (EBADF 0x80020009 for a
// queue that does not exist, ENOENT 0x80020002 for deleting an event that is not registered), the codes
// sceKernelDeleteEvent-style calls return on the console.
#include "prx/libSceAgcDriver/Eq/include/Event.hpp"

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <mutex>
#include <vector>
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"
#include "prx/libkernel/Equeue/Equeue.hpp"
#include "prx/libkernel/KernelErrors.hpp"

namespace {

constexpr int16_t EvfiltGraphicsCore = -14;

struct Registration {
    KernelEqueue eq;
    int id;
};

std::mutex g_mutex;
std::vector<Registration> g_registrations;

}

void AgcDriverDeliverEopInterrupt(std::uint32_t queue) {
    std::vector<Registration> registrations;
    {
        std::lock_guard lock(g_mutex);
        registrations = g_registrations;
    }
    for (const auto& registration : registrations) {
        if (registration.id == static_cast<int>(queue)) {
            // A queue deleted after the snapshot answers EBADF; nothing is left to notify then.
            (void)EqueueTriggerEvent_nid_postfix(registration.eq, static_cast<uintptr_t>(registration.id), EvfiltGraphicsCore, nullptr);
        }
    }
}

extern "C" {

int APS5_VABI sceAgcDriverAddEqEvent(KernelEqueue eq, int id, void* udata) {
    if (eq == 0 || !EqueuePin_nid_postfix(eq)) return SCE_KERNEL_ERROR_EBADF;
    KernelEqueueEvent event{};
    event.event.ident = static_cast<uintptr_t>(id);
    event.event.filter = EvfiltGraphicsCore;
    event.event.flags = EV_ADD | EV_CLEAR;
    event.event.udata = udata;
    event.filter.triggerFunc = [](KernelEqueueEvent* e, void*) {
        e->event.data = e->triggered ? e->event.data + 1 : 1;
        e->triggered = true;
    };
    event.filter.resetFunc = [](KernelEqueueEvent* e) {
        e->triggered = false;
        e->event.data = 0;
    };
    const int result = EqueueAddEvent_nid_postfix(eq, event);
    if (result != EQUEUE_OK) return result;
    std::lock_guard lock(g_mutex);
    if (std::none_of(g_registrations.begin(), g_registrations.end(), [&](const Registration& r) { return r.eq == eq && r.id == id; })) {
        g_registrations.push_back({eq, id});
    }
    return 0;
}

int APS5_VABI sceAgcDriverDeleteEqEvent(KernelEqueue eq, int id) {
    {
        std::lock_guard lock(g_mutex);
        std::erase_if(g_registrations, [&](const Registration& r) { return r.eq == eq && r.id == id; });
    }
    return EqueueDeleteEvent_nid_postfix(eq, static_cast<uintptr_t>(id), EvfiltGraphicsCore);
}

}

// NID exports (port): NID = nid.py of the function name.
APS5_EXPORT("w2rJhmD+dsE", sceAgcDriverAddEqEvent);
APS5_EXPORT("DL2RXaXOy88", sceAgcDriverDeleteEqEvent);
