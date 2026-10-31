// Minimal native ACM compatibility for Silent Hill.
//
// AnyPS5's ACM path is a command-buffer/audio co-processor interface.  The
// native port has no ACP device yet, so batches complete synchronously and do
// not produce audio.  The ABI-facing entries still validate output pointers
// and return real handles; callers can therefore initialize and drain their
// audio queues without hitting an abort-only import.
#include "SceTypes.hpp"
#include "prx/libc/include/General.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace {
constexpr int kAcmErrorInvalidParameter = static_cast<int>(0x80E30002);
std::atomic<std::uint32_t> g_nextId{1};
}

extern "C" {

int APS5_VABI sceAcmBatchStartBuffers(AcmContextId context, std::uint32_t batch_info_count,
                                      const AcmBatchInfo* const* batch_info, AcmBatchError* batch_error,
                                      AcmBatchId* batch) {
    (void)context;
    (void)batch_info_count;
    (void)batch_info;
    (void)batch_error;
    if (batch == nullptr) return kAcmErrorInvalidParameter;
    *batch = g_nextId.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

int APS5_VABI sceAcmBatchWait(AcmContextId context, AcmBatchId batch, std::uint32_t timeout) {
    (void)context;
    (void)batch;
    (void)timeout;
    return 0;
}

int APS5_VABI sceAcmContextCreate(AcmContextId* context) {
    if (context == nullptr) return kAcmErrorInvalidParameter;
    *context = g_nextId.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

int APS5_VABI sceAcmContextDestroy(AcmContextId context) {
    (void)context;
    return 0;
}

// These command builders are intentionally no-ops until a native ACP backend
// exists.  Returning success is the AnyPS5 offline behaviour; no guest buffer
// is touched and no false audio completion data is reported.
int APS5_VABI sceAcm_ConvReverb_SharedInput(void) { return 0; }
int APS5_VABI sceAcm_FFT(void) { return 0; }

}
