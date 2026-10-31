// See include/PresentContract.hpp: GX-VIDEOOUT-FLIP point (4) (gpuReady once, before return, never on throw).
#include "prx/libSceAgcDriver/Execution/include/PresentContract.hpp"

#include <stdexcept>
#include <string>

namespace AgcDriver {

namespace {

struct ReadyShim {
    unsigned calls = 0;
};

void RecordReady(void* shim) { ++static_cast<ReadyShim*>(shim)->calls; }

template <class Present>
void PresentOnce(const char* entry, void (*gpuReady)(void*), void* context, Present present) {
    if (gpuReady == nullptr) throw std::invalid_argument(std::string("[GX-VIDEOOUT-FLIP] ") + entry + ": null gpuReady");
    ReadyShim shim;
    present(&RecordReady, &shim);  // a throw propagates before the caller's gpuReady ever runs
    if (shim.calls != 1) {
        throw std::logic_error(std::string("[GX-VIDEOOUT-FLIP] ") + entry + ": driver signalled GPU completion " + std::to_string(shim.calls) + " times (contract (4): exactly once)");
    }
    gpuReady(context);
}

}  // namespace

void PresentBufferOnce(const PresentationWindow& window, const DisplayBuffer& buffer, void (*gpuReady)(void*), void* context) {
    PresentOnce("AgcDriverPresentBuffer", gpuReady, context, [&](void (*ready)(void*), void* shim) {
        AgcDriverPresentBuffer_nid_postfix(window, buffer, ready, shim);
    });
}

void PresentClearOnce(const PresentationWindow& window, bool opaque, void (*gpuReady)(void*), void* context) {
    PresentOnce("AgcDriverPresentClear", gpuReady, context, [&](void (*ready)(void*), void* shim) {
        AgcDriverPresentClear_nid_postfix(window, opaque, ready, shim);
    });
}

}  // namespace AgcDriver
