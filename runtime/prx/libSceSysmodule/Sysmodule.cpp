#include "prx/libc/include/General.hpp"

#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace {

constexpr int kModuleUnloaded = static_cast<int>(0x805a1001u);

std::mutex g_mutex;
std::unordered_map<std::uint16_t, std::uint32_t> g_moduleReferences;

} // namespace

extern "C" {

// Sysmodule is a process-local reference table on the native port.  Loading a
// module is deliberately side-effect free here: PRX registration is owned by
// the launcher, while this API preserves the title's load/unload/query contract.
int APS5_VABI SysmoduleLoadModule_nid_postfix(std::uint16_t module_id) {
    std::lock_guard lock(g_mutex);
    ++g_moduleReferences[module_id];
    return 0;
}

int APS5_VABI SysmoduleUnloadModule_nid_postfix(std::uint16_t module_id) {
    std::lock_guard lock(g_mutex);
    const auto it = g_moduleReferences.find(module_id);
    if (it == g_moduleReferences.end()) return kModuleUnloaded;
    if (--it->second == 0) g_moduleReferences.erase(it);
    return 0;
}

int APS5_VABI SysmoduleIsLoaded_nid_postfix(std::uint16_t module_id) {
    std::lock_guard lock(g_mutex);
    return g_moduleReferences.contains(module_id) ? 0 : kModuleUnloaded;
}

} // extern "C"

APS5_EXPORT("g8cM39EUZ6o", SysmoduleLoadModule_nid_postfix);
APS5_EXPORT("eR2bZFAAU0Q", SysmoduleUnloadModule_nid_postfix);
APS5_EXPORT("fMP5NHUOaMk", SysmoduleIsLoaded_nid_postfix);
