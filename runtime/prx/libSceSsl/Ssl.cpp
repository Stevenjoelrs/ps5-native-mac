// libSceSsl: library contexts and the CA certificate query (the three entry points the eboot imports).
//
// References: shadPS4 src/core/libraries/network/ssl.cpp (sceSslInit(poolSize) returns a positive context id,
// sceSslTerm(ctxId), sceSslGetCaCerts(ctxId, SceSslCaCerts*) with {certs, num, pool}), vitasdk psp2/libssl.h
// (SCE_SSL_ERROR_BEFORE_INIT 0x80435001, OUT_OF_MEMORY 0x80435022, INVALID_VALUE 0x804351FE).
//
// Known divergence (item P-SSL-CACERTS): a console answers sceSslGetCaCerts with its built-in root store
// (Sony's bundle in the system software); the port has no copy of it, so the query succeeds with zero
// certificates. Offline nothing can be verified against them anyway: every TLS connection fails earlier, at
// name resolution (libSceHttp SCE_HTTP_ERROR_RESOLVER_ENODNS).
#include "prx/libc/include/General.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>

namespace {

constexpr int SCE_SSL_ERROR_BEFORE_INIT = static_cast<int>(0x80435001);
constexpr int SCE_SSL_ERROR_INVALID_VALUE = static_cast<int>(0x804351FE);

struct CaCerts {  // SceSslCaCerts
    void* certData;  // SceSslData[num]
    std::uint64_t certDataNum;
    void* pool;
};
static_assert(sizeof(CaCerts) == 24);

struct State {
    std::mutex mutex;
    std::set<int> contexts;
    int next = 0;
};

State& Ssl() {
    static State state;
    return state;
}

}  // namespace

extern "C" {

int APS5_VABI sceSslInit_nid_postfix(std::size_t poolSize) {
    if (poolSize == 0) return SCE_SSL_ERROR_INVALID_VALUE;
    auto& state = Ssl();
    std::lock_guard lock(state.mutex);
    const int id = ++state.next;
    state.contexts.insert(id);
    return id;
}

int APS5_VABI sceSslTerm_nid_postfix(int libsslCtxId) {
    auto& state = Ssl();
    std::lock_guard lock(state.mutex);
    if (state.contexts.empty()) return SCE_SSL_ERROR_BEFORE_INIT;
    return state.contexts.erase(libsslCtxId) != 0 ? 0 : SCE_SSL_ERROR_INVALID_VALUE;
}

int APS5_VABI sceSslGetCaCerts_nid_postfix(int libsslCtxId, CaCerts* caCerts) {
    auto& state = Ssl();
    std::lock_guard lock(state.mutex);
    if (state.contexts.empty()) return SCE_SSL_ERROR_BEFORE_INIT;
    if (state.contexts.find(libsslCtxId) == state.contexts.end() || caCerts == nullptr) return SCE_SSL_ERROR_INVALID_VALUE;
    const CaCerts none{nullptr, 0, nullptr};
    std::memcpy(caCerts, &none, sizeof(none));
    return 0;
}

}  // extern "C"

APS5_EXPORT("hdpVEUDFW3s", sceSslInit_nid_postfix);
APS5_EXPORT("0K1yQ6Lv-Yc", sceSslTerm_nid_postfix);
APS5_EXPORT("TDfQqO-gMbY", sceSslGetCaCerts_nid_postfix);
