// libSceAcm: synchronous offline ACM batches and context lifecycle.
#include "SceTypes.hpp"
#include "minitest.hpp"

#include <cstddef>
#include <cstdint>

extern "C" {
int sceAcmContextCreate(AcmContextId*);
int sceAcmContextDestroy(AcmContextId);
int sceAcmBatchStartBuffers(AcmContextId, std::uint32_t, const AcmBatchInfo* const[], AcmBatchError*, AcmBatchId*);
int sceAcmBatchWait(AcmContextId, AcmBatchId, std::uint32_t);
int sceAcm_ConvReverb_SharedInput(void);
int sceAcm_FFT(void);
}

TEST(acm_context_and_batch_lifecycle) {
    constexpr int kInvalidParameter = static_cast<int>(0x80E30002);
    AcmContextId context = 0;
    CHECK(sceAcmContextCreate(nullptr) == kInvalidParameter);
    CHECK(sceAcmContextCreate(&context) == 0 && context != 0);

    AcmBatchId batch = 0;
    CHECK(sceAcmBatchStartBuffers(context, 0, nullptr, nullptr, nullptr) == kInvalidParameter);
    CHECK(sceAcmBatchStartBuffers(context, 0, nullptr, nullptr, &batch) == 0 && batch != 0);
    CHECK(sceAcmBatchWait(context, batch, 0) == 0);
    CHECK(sceAcm_ConvReverb_SharedInput() == 0);
    CHECK(sceAcm_FFT() == 0);
    CHECK(sceAcmContextDestroy(context) == 0);
}
