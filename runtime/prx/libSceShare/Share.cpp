#include "prx/libc/include/General.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace {

// Kyty returns the platform Share invalid-parameter code for malformed
// requests.  The native port intentionally keeps Share offline: permitting a
// capture feature records the request, but never opens a host capture UI or
// talks to PSN.
constexpr int kInvalidParameter = -2120876030; // 0x81960002

std::mutex g_mutex;
bool g_initialized = false;
std::uint32_t g_permittedFeatures = 0;
std::string g_contentParameter;

bool ValidFeatureFlags(std::uint32_t flags) { return flags != 0; }

} // namespace

extern "C" {

int APS5_VABI ShareInitialize_nid_postfix(std::size_t heap_size, int thread_priority,
                                          std::uint64_t affinity_mask) {
    (void)heap_size;
    (void)thread_priority;
    (void)affinity_mask;
    std::lock_guard lock(g_mutex);
    g_initialized = true;
    g_permittedFeatures = 0;
    g_contentParameter.clear();
    return 0;
}

int APS5_VABI ShareTerminate_nid_postfix() {
    std::lock_guard lock(g_mutex);
    g_initialized = false;
    g_permittedFeatures = 0;
    g_contentParameter.clear();
    return 0;
}

int APS5_VABI ShareFeaturePermit_nid_postfix(std::uint32_t feature_flags) {
    if (!ValidFeatureFlags(feature_flags)) return kInvalidParameter;
    std::lock_guard lock(g_mutex);
    g_permittedFeatures |= feature_flags;
    return 0;
}

int APS5_VABI ShareFeatureProhibit_nid_postfix(std::uint32_t feature_flags) {
    if (!ValidFeatureFlags(feature_flags)) return kInvalidParameter;
    std::lock_guard lock(g_mutex);
    g_permittedFeatures &= ~feature_flags;
    return 0;
}

int APS5_VABI ShareSetContentParam_nid_postfix(const char* content_param) {
    if (content_param == nullptr) return kInvalidParameter;
    std::lock_guard lock(g_mutex);
    g_contentParameter = content_param;
    return 0;
}

// Test-only host observation.  This deliberately has no APS5_EXPORT entry:
// guest code can only see the five title NIDs below.
std::uint32_t SharePermittedFeatures_nid_no_patch() {
    std::lock_guard lock(g_mutex);
    return g_permittedFeatures;
}

bool ShareIsInitialized_nid_no_patch() {
    std::lock_guard lock(g_mutex);
    return g_initialized;
}

} // extern "C"

APS5_EXPORT("7QZtURYnXG4", ShareSetContentParam_nid_postfix);
APS5_EXPORT("nBDD66kiFW8", ShareInitialize_nid_postfix);
APS5_EXPORT("0IL1keINExQ", ShareTerminate_nid_postfix);
APS5_EXPORT("YBiIdcDPrxs", ShareFeaturePermit_nid_postfix);
APS5_EXPORT("5wjxESwX68I", ShareFeatureProhibit_nid_postfix);
