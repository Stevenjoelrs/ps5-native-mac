// Display host registry and input fan-out (native Mac port, item P-27). See include/DisplayHost.hpp.
#include "prx/libSceVideoOut/include/DisplayHost.hpp"

#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rt::display {
namespace {

std::mutex hostMutex;
std::shared_ptr<Host> registeredHost;

struct Listener {
    int id;
    InputListener listener;
    void* user;
};
std::mutex listenerMutex;
std::vector<Listener> listeners;
int nextListenerId = 1;

}  // namespace

void SetHost(std::shared_ptr<Host> host) {
    if (host == nullptr) throw std::invalid_argument("display host: null host");
    std::lock_guard lock(hostMutex);
    registeredHost = std::move(host);
}

std::shared_ptr<Host> GetHost() {
    std::lock_guard lock(hostMutex);
    return registeredHost;
}

void HostDrawableSize(void* context, std::uint32_t* width, std::uint32_t* height) {
    const auto host = GetHost();
    if (host == nullptr || context == nullptr || host->Context() != context) {
        throw std::runtime_error("display host: drawable size asked for a context that is not the registered host's window");
    }
    host->DrawableSize(width, height);
}

int AddInputListener(InputListener listener, void* user) {
    if (listener == nullptr) throw std::invalid_argument("display host: null input listener");
    std::lock_guard lock(listenerMutex);
    const int id = nextListenerId++;
    listeners.push_back({id, listener, user});
    return id;
}

void RemoveInputListener(int id) {
    std::lock_guard lock(listenerMutex);
    std::erase_if(listeners, [id](const Listener& entry) { return entry.id == id; });
}

void DispatchInput(const HostEvent& event) {
    std::vector<Listener> current;
    {
        std::lock_guard lock(listenerMutex);
        current = listeners;
    }
    for (const auto& entry : current) entry.listener(event, entry.user);
}

}  // namespace rt::display
