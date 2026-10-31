/*
 * AOT recompiler -> runtime/prx bridge.
 *
 * The host thread remains the scheduling thread.  Guest state and guest TLS are thread-local, while
 * the guest stack is supplied by the loader (the same ownership model as rt::guest::Bridge).  Calls
 * are deliberately routed through recomp_guest_call(), which performs the generated-table lookup
 * and the guest sentinel return check.
 *
 * Guest TLS (review AF-RECOMP #6) follows FreeBSD/PS5 amd64 TLS variant II, in its own allocation
 * that is never adjacent to the guest register state:
 *
 *     [ module N static block ] ... [ module 1 static block ] [ TCB ]
 *                                                             ^ fs_base (thread pointer)
 *
 *   - fs:[0] holds the TCB self-pointer, fs:[8] the DTV; the rest of the TCB is zeroed for libkernel.
 *   - module i's static block sits at fs_base - tp_offset(i), tp_offset(i) = roundup(tp_offset(i-1) +
 *     memsz(i), align(i)) (FreeBSD rtld calculate_tls_offset, variant II), initialised from its .tdata
 *     image and zero-filled to memsz (.tbss).
 *   - DTV: dtv[0] = generation, dtv[1] = module count, dtv[1 + i] = module i's block.
 * Templates are registered by the loader before the first guest thread enters; the layout is then
 * frozen (a later registration fails loudly), so every thread sees the same offsets the loader used
 * for TPOFF relocations.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "recomp_guest_bridge.hpp"

#include "recomp_rt.h"
#include "rt/guest_call.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <vector>
#include <pthread.h>

namespace recomp::guest_bridge {
namespace {

constexpr std::size_t kMinimumGuestStackBytes = 128;
constexpr std::size_t kTcbBytes = 0x100;      /* self, dtv, then words free for libkernel */
constexpr std::size_t kMinTlsAlign = 64;
constexpr std::size_t kMaxTlsAlign = 1u << 16;

struct TlsTemplate {
    const std::byte* init = nullptr;
    std::size_t init_size = 0;
    std::size_t mem_size = 0;
    std::size_t align = 1;
    std::uint64_t tp_offset = 0;
};

struct TlsLayout {
    std::mutex mutex;
    std::vector<TlsTemplate> modules;
    std::uint64_t static_size = 0;  /* bytes below the TCB, a multiple of max_align */
    std::size_t max_align = kMinTlsAlign;
    bool frozen = false;
};

TlsLayout& Layout() {
    static TlsLayout layout;
    return layout;
}

std::uint64_t RoundUp(std::uint64_t v, std::uint64_t a) { return (v + a - 1) & ~(a - 1); }

struct alignas(64) ThreadState {
    RecompCtx state{};
    std::byte* tls_block = nullptr;   /* separate allocation: static TLS blocks + TCB */
    std::uint64_t* dtv = nullptr;
    std::uint64_t low = 0;
    std::uint64_t high = 0;
    unsigned call_depth = 0;
    bool active = false;
};

thread_local ThreadState g_thread;

std::uint64_t HostStackTop() {
#if defined(__APPLE__)
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pthread_get_stackaddr_np(pthread_self())));
#elif defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return 0;
    void* base = nullptr;
    std::size_t size = 0;
    const int result = pthread_attr_getstack(&attr, &base, &size);
    (void)pthread_attr_destroy(&attr);
    if (result != 0 || base == nullptr) return 0;
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(base) + size);
#else
    return 0;
#endif
}

[[noreturn]] void Fatal(const char* what) {
    std::fprintf(stderr, "[recomp] guest bridge: %s\n", what ? what : "fatal error");
    std::fflush(nullptr);
    std::abort();
}

/* Builds this thread's variant-II block and returns the thread pointer (fs_base). */
std::uint64_t CreateTls(ThreadState& t) {
    TlsLayout& layout = Layout();
    std::lock_guard<std::mutex> lock(layout.mutex);
    layout.frozen = true;
    const std::uint64_t static_size = RoundUp(layout.static_size, layout.max_align);
    const std::uint64_t total = RoundUp(static_size + kTcbBytes, layout.max_align);
    auto* block = static_cast<std::byte*>(::operator new(total, std::align_val_t(layout.max_align), std::nothrow));
    if (block == nullptr) Fatal("cannot allocate the guest TLS block");
    std::memset(block, 0, total);
    std::byte* const tp = block + static_size;
    const std::size_t n = layout.modules.size();
    auto* dtv = static_cast<std::uint64_t*>(std::calloc(2 + n, sizeof(std::uint64_t)));
    if (dtv == nullptr) {
        ::operator delete(block, std::align_val_t(layout.max_align));
        Fatal("cannot allocate the guest DTV");
    }
    dtv[0] = 1;
    dtv[1] = n;
    for (std::size_t i = 0; i < n; ++i) {
        const TlsTemplate& m = layout.modules[i];
        std::byte* const mod = tp - m.tp_offset;
        if (m.init_size) std::memcpy(mod, m.init, m.init_size);  /* .tbss stays zero */
        dtv[2 + i] = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(mod));
    }
    const std::uint64_t tpv = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(tp));
    std::memcpy(tp, &tpv, 8);                                   /* fs:[0] = TCB self-pointer */
    const std::uint64_t dtvv = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dtv));
    std::memcpy(tp + 8, &dtvv, 8);                              /* fs:[8] = DTV */
    t.tls_block = block;
    t.dtv = dtv;
    return tpv;
}

void DestroyTls(ThreadState& t) {
    if (t.tls_block) ::operator delete(t.tls_block, std::align_val_t(Layout().max_align));
    std::free(t.dtv);
    t.tls_block = nullptr;
    t.dtv = nullptr;
}

ThreadState& RequireThread(const char* what) {
    if (!g_thread.active) {
        char message[256];
        std::snprintf(message, sizeof message, "%s: host thread has not entered the guest runtime",
                      what ? what : "operation");
        Fatal(message);
    }
    return g_thread;
}

std::uint64_t Call(std::uint64_t fn, const std::uint64_t* args, unsigned count) {
    if (count > 6) Fatal("guest call has more than six integer arguments");
    if (count != 0 && args == nullptr) Fatal("guest call has a null argument array");
    ThreadState& t = RequireThread("call");
    ++t.call_depth;
    const std::uint64_t result = recomp_guest_call(&t.state, fn, static_cast<int>(count), args);
    --t.call_depth;
    return result;
}

void ThreadEnter(void* stack, std::size_t size) {
    if (g_thread.active) Fatal("thread_enter called twice without thread_leave");
    if (stack == nullptr) Fatal("thread_enter received a null guest stack");
    if (size < kMinimumGuestStackBytes) Fatal("guest stack is too small");

    const std::uintptr_t low = reinterpret_cast<std::uintptr_t>(stack);
    if (size > std::numeric_limits<std::uintptr_t>::max() - low)
        Fatal("guest stack range overflows the host address space");
    const std::uintptr_t end = low + size;
    const std::uintptr_t high = end & ~static_cast<std::uintptr_t>(0x0f);
    if (high <= low || high - low < kMinimumGuestStackBytes)
        Fatal("guest stack has no aligned usable range");

    g_thread.low = static_cast<std::uint64_t>(low);
    g_thread.high = static_cast<std::uint64_t>(high);
    g_thread.call_depth = 0;
    recomp_ctx_init(&g_thread.state);
    g_thread.state.thread = &g_thread;
    g_thread.state.fs_base = CreateTls(g_thread);
    /* host_sp_top is the host (AAPCS64) stack limit used by bridge overflow diagnostics; it is
     * intentionally distinct from the guest stack high watermark above. */
    g_thread.state.host_sp_top = HostStackTop();
    /* recomp_guest_call pushes an eight-byte return address.  With a 16-byte high watermark the
     * generated guest entry observes the SysV x86-64 alignment (rsp + 8 is 16-byte aligned). */
    g_thread.state.r[RT_GS_RSP] = g_thread.high;
    g_thread.active = true;
}

void ThreadLeave() {
    /* A guest thread may leave after a host longjmp from nested guest calls.  Clear the ownership
     * state unconditionally; no call-depth assertion belongs here. */
    /* RC-MEM-SPLITLOCK: give back this context's locked-op slot before its state is wiped, or every
     * guest thread that leaves leaks one of the RECOMP_ATOM_SLOTS slots. */
    recomp_atom_release(&g_thread.state);
    g_thread.active = false;
    g_thread.call_depth = 0;
    g_thread.low = g_thread.high = 0;
    std::memset(&g_thread.state, 0, sizeof g_thread.state);
    DestroyTls(g_thread);
}

bool CurrentGuestStack(std::uint64_t* low, std::uint64_t* high) {
    if (low == nullptr || high == nullptr) Fatal("current_guest_stack received a null output");
    if (!g_thread.active) return false;
    *low = g_thread.low;
    *high = g_thread.high;
    return true;
}

rt::guest::State* CurrentState() { return g_thread.active ? &g_thread.state : nullptr; }

const rt::guest::Bridge kBridge = {
    &Call,
    &ThreadEnter,
    &ThreadLeave,
    &CurrentGuestStack,
    &CurrentState,
};

}  // namespace

void Install() { rt::guest::SetBridge(kBridge); }

int RegisterStaticTls(const StaticTlsImage& image, unsigned* module_index, std::uint64_t* tp_offset) {
    auto reject = [](const char* why) {
        std::fprintf(stderr, "[recomp] guest bridge: static TLS registration rejected: %s\n", why);
        return -1;
    };
    if (module_index == nullptr || tp_offset == nullptr) return reject("null output");
    if (image.align == 0 || (image.align & (image.align - 1)) != 0 || image.align > kMaxTlsAlign)
        return reject("alignment is not a power of two <= 64 KiB");
    if (image.init_size > image.mem_size) return reject("init_size > mem_size");
    if (image.init_size != 0 && image.init == nullptr) return reject("null .tdata image");
    TlsLayout& layout = Layout();
    std::lock_guard<std::mutex> lock(layout.mutex);
    if (layout.frozen) return reject("a guest thread already entered; the static TLS layout is frozen");
    if (image.mem_size > (1ull << 32) || layout.static_size > (1ull << 32)) return reject("static TLS too large");
    TlsTemplate m;
    m.init = static_cast<const std::byte*>(image.init);
    m.init_size = image.init_size;
    m.mem_size = image.mem_size;
    m.align = image.align;
    m.tp_offset = RoundUp(layout.static_size + image.mem_size, image.align);
    layout.static_size = m.tp_offset;
    if (image.align > layout.max_align) layout.max_align = image.align;
    layout.modules.push_back(m);
    *module_index = static_cast<unsigned>(layout.modules.size());
    *tp_offset = m.tp_offset;
    return 0;
}

}  // namespace recomp::guest_bridge

extern "C" void recomp_guest_bridge_install() { recomp::guest_bridge::Install(); }

extern "C" int recomp_guest_bridge_register_static_tls(const void* init, std::size_t init_size, std::size_t mem_size,
                                                       std::size_t align, unsigned* module_index, std::uint64_t* tp_offset) {
    return recomp::guest_bridge::RegisterStaticTls({init, init_size, mem_size, align}, module_index, tp_offset);
}
