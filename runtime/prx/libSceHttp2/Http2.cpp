// libSceHttp2: library contexts (the two entry points the eboot imports: sceHttp2Init / sceHttp2Term).
//
// References: shadPS4 src/core/libraries/network/http2.cpp (sceHttp2Init(netId, sslId, poolSize,
// maxConcurrentRequest) / sceHttp2Term(ctxId); shadPS4 implements both on top of libhttp, so the results are
// libhttp's), SharpProspero Interop/Net/Http2.cs (signatures).
//
// Each successful init returns a new positive context id; term releases it. The libSceHttp2 error codes are
// those of libhttp it is layered on: SCE_HTTP_ERROR_BEFORE_INIT when no context exists, SCE_HTTP_ERROR_INVALID_ID
// for an unknown context, SCE_KERNEL_ERROR_EINVAL for a zero pool size (item P-HTTP2-CODES: the dedicated
// SCE_HTTP2_ERROR_* values are not documented in any reference available to the port). Templates and requests
// (not imported) would hang off these contexts; offline they would fail like libSceHttp requests do.
#include "prx/libc/include/General.hpp"

#include <cstddef>
#include <mutex>
#include <set>

namespace {

constexpr int SCE_KERNEL_ERROR_EINVAL = static_cast<int>(0x80020016);
constexpr int SCE_HTTP_ERROR_BEFORE_INIT = static_cast<int>(0x80431001);
constexpr int SCE_HTTP_ERROR_INVALID_ID = static_cast<int>(0x80431100);
constexpr int SCE_HTTP_ERROR_INVALID_VALUE = static_cast<int>(0x804311FE);

struct State {
    std::mutex mutex;
    std::set<int> contexts;
    int next = 0;
};

State& Http2() {
    static State state;
    return state;
}

}  // namespace

extern "C" {

int APS5_VABI sceHttp2Init_nid_postfix(int libnetMemId, int libsslCtxId, std::size_t poolSize, int maxConcurrentRequest) {
    (void)libnetMemId;
    (void)libsslCtxId;
    if (poolSize == 0) return SCE_KERNEL_ERROR_EINVAL;
    if (maxConcurrentRequest <= 0) return SCE_HTTP_ERROR_INVALID_VALUE;
    auto& state = Http2();
    std::lock_guard lock(state.mutex);
    const int id = ++state.next;
    state.contexts.insert(id);
    return id;
}

int APS5_VABI sceHttp2Term_nid_postfix(int libhttp2CtxId) {
    auto& state = Http2();
    std::lock_guard lock(state.mutex);
    if (state.contexts.empty()) return SCE_HTTP_ERROR_BEFORE_INIT;
    return state.contexts.erase(libhttp2CtxId) != 0 ? 0 : SCE_HTTP_ERROR_INVALID_ID;
}

}  // extern "C"

APS5_EXPORT("3JCe3lCbQ8A", sceHttp2Init_nid_postfix);
APS5_EXPORT("YiBUtz-pGkc", sceHttp2Term_nid_postfix);
