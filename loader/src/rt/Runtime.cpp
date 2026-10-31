// libldr_rt — native module loader: guest image placement, relocation, import binding, address table,
// TLS, init/fini, dynlib table. Design: loader/DESIGN.md; contract with modules: include/ldr/module_abi.h.
#include "Runtime.hpp"

#include <sys/random.h>
#include <unistd.h>

#include <cerrno>

#include <dlfcn.h>

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <string>

#include "ldr/bridge.hpp"
#include "platform/memory.hpp"
#include "recomp_rt.h"

namespace ldr {

namespace pf = rt::platform;

Globals& G() {
    static Globals g;
    return g;
}

static thread_local std::string t_error;

int setError(int code, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    t_error = buf;
    if (G().cfg.verbose) std::fprintf(stderr, "ldr: error: %s\n", buf);
    return code;
}

void detail::fatal(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "ldr: FATAL %s\n", buf);
    std::fflush(nullptr);
    std::abort();
}

void logv(const char* fmt, ...) {
    if (!G().cfg.verbose) return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "ldr: ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
}

uint64_t pageSize() { return pf::PageSize(); }
uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
uint64_t alignDown(uint64_t v, uint64_t a) { return v & ~(a - 1); }

// ---- address table --------------------------------------------------------------------------------

static void returnToHost(void*) {
    // The return sentinel. Recompiled `ret` pops it and returns natively to the bridge; if a future
    // return-address check (RC-CF-RETCHK) dispatches a mismatching return through the table instead, this
    // empty body returns to the same native caller, which is the correct continuation (ABI_BRIDGE §5 item 4).
}

void unloadedSlot(void* c) {
    detail::fatal("call through an import slot of a module that has been unloaded (guest return address 0x%llx)",
                  (unsigned long long)detail::rd64(static_cast<rt_guest_state*>(c)->gpr[RT_GS_RSP]));
}

uint64_t allocSlot(ldr_guest_fn fn) {
    Globals& g = G();
    if (g.slotCount >= Globals::kMaxSlots) return 0;
    const uint64_t i = g.slotCount;
    g.slots[i].store(fn, std::memory_order_release);
    g.slotCount = i + 1;
    return g.windowBase + Globals::kSlotStride * i;
}

uint64_t allocDataSlot() {
    // a guest VA inside the never-mapped window, past the code slots: any access faults
    Globals& g = G();
    if (g.dataSlotCount >= Globals::kMaxDataSlots) return 0;
    return g.windowBase + Globals::kSlotStride * Globals::kMaxSlots + 64 * (g.dataSlotCount++);
}

ldr_guest_fn lookupLocked(uint64_t va, uint64_t* biasOut) {
    Globals& g = G();
    if (biasOut) *biasOut = 0;  // import slots: host thunks read no bias
    if (va - g.windowBase < Globals::kSlotStride * Globals::kMaxSlots) {
        const uint64_t off = va - g.windowBase;
        if (off % Globals::kSlotStride) return nullptr;
        const uint64_t i = off / Globals::kSlotStride;
        return i < g.slotCount ? g.slots[i].load(std::memory_order_acquire) : nullptr;
    }
    // modules sorted by runtime start
    auto it = std::upper_bound(g.ranges.begin(), g.ranges.end(), va, [](uint64_t v, const Range& r) { return v < r.lo; });
    if (it == g.ranges.begin()) return nullptr;
    --it;
    if (va >= it->hi) return nullptr;
    const Module* m = it->mod;
    const uint64_t link = va - m->bias;
    const ldr_fn_entry* f = m->desc->functions;
    const uint64_t n = m->desc->function_count;
    uint64_t lo = 0, hi = n;
    while (lo < hi) {
        const uint64_t mid = lo + (hi - lo) / 2;
        if (f[mid].guest == link) {
            if (biasOut) *biasOut = m->bias;
            if (__builtin_expect(!g.overrides.empty(), 0)) {
                auto o = std::lower_bound(g.overrides.begin(), g.overrides.end(), va,
                                          [](const Globals::Override& e, uint64_t v) { return e.va < v; });
                if (o != g.overrides.end() && o->va == va) return o->fn;
            }
            return f[mid].fn;
        }
        if (f[mid].guest < link) lo = mid + 1;
        else hi = mid;
    }
    return nullptr;
}

const Module* moduleForLocked(uint64_t va) {
    Globals& g = G();
    auto it = std::upper_bound(g.ranges.begin(), g.ranges.end(), va, [](uint64_t v, const Range& r) { return v < r.lo; });
    if (it == g.ranges.begin()) return nullptr;
    --it;
    return va < it->hi ? it->mod : nullptr;
}

std::string describeVa(uint64_t va) {
    Globals& g = G();
    char buf[512];
    if (va - g.windowBase < Globals::kSlotStride * Globals::kMaxSlots + 64 * Globals::kMaxDataSlots) {
        auto it = g.slotNames.find(va);
        std::snprintf(buf, sizeof buf, "0x%llx (import slot%s%s)", (unsigned long long)va, it != g.slotNames.end() ? " " : "",
                      it != g.slotNames.end() ? it->second.c_str() : "");
        return buf;
    }
    const Module* m = moduleForLocked(va);
    if (!m) {
        std::snprintf(buf, sizeof buf, "0x%llx (not in any loaded module)", (unsigned long long)va);
        return buf;
    }
    const uint64_t link = va - m->bias;
    const ldr_fn_entry* best = nullptr;
    for (uint64_t i = 0; i < m->desc->function_count; ++i)
        if (m->desc->functions[i].guest <= link) best = &m->desc->functions[i];
        else break;
    if (best)
        std::snprintf(buf, sizeof buf, "0x%llx (%s+0x%llx, in %s+0x%llx)", (unsigned long long)va, m->desc->file_name,
                      (unsigned long long)link, best->name ? best->name : "?", (unsigned long long)(link - best->guest));
    else
        std::snprintf(buf, sizeof buf, "0x%llx (%s+0x%llx)", (unsigned long long)va, m->desc->file_name, (unsigned long long)link);
    return buf;
}

// ---- ldr_runtime services for module code ----------------------------------------------------------

static ldr_guest_fn rtLookup(uint64_t va) {
    std::shared_lock lk(G().tableLock);
    return lookupLocked(va);
}

static void rtBadTarget(void* ctx, uint64_t site, uint64_t target, const char* kind) {
    std::string s, t;
    {
        std::shared_lock lk(G().tableLock);
        s = describeVa(site);
        t = describeVa(target);
    }
    if (ctx) static_cast<rt_guest_state*>(ctx)->rip = site;
    detail::fatal("%s at guest %s to %s: target is not a recompiled function entry (no interpretation fallback, the no-run-time-translation rule)",
                  kind ? kind : "indirect branch", s.c_str(), t.c_str());
}

static void rtTrap(void* ctx, uint64_t site, const char* what) {
    std::string s;
    {
        std::shared_lock lk(G().tableLock);
        s = describeVa(site);
    }
    if (ctx) static_cast<rt_guest_state*>(ctx)->rip = site;
    detail::fatal("guest trap '%s' at %s", what ? what : "?", s.c_str());
}

static void rtDivFault(void* ctx, uint64_t site) {
    // RC-EXC-DE: delivery to the guest exception path is the recompiler/libkernel item; until then fatal.
    rtTrap(ctx, site, "#DE divide error (RC-EXC-DE: not delivered to the guest yet)");
}

static void rtSyscall(void* ctx, uint64_t site) {
    std::string s;
    {
        std::shared_lock lk(G().tableLock);
        s = describeVa(site);
    }
    detail::fatal("raw syscall %llu at %s (RC-SYSCALL: PS5 titles make none; libkernel provides every service)",
                  ctx ? (unsigned long long)static_cast<rt_guest_state*>(ctx)->gpr[RT_GS_RAX] : 0ull, s.c_str());
}

static void rtMissingImport(void* ctx, const ldr_module_desc* m, uint32_t i) {
    const ldr_import& imp = m->imports[i];
    uint64_t ra = 0;
    if (ctx) ra = detail::rd64(static_cast<rt_guest_state*>(ctx)->gpr[RT_GS_RSP]);
    std::string where;
    {
        std::shared_lock lk(G().tableLock);
        where = describeVa(ra);
    }
    detail::fatal("call to unresolved import %s (%s) from library '%s' module '%s', imported by %s, guest return address %s "
                  "(listed in the module's build report; no implementation is linked)",
                  imp.nid, imp.name && imp.name[0] ? imp.name : "name unknown", imp.library, imp.module, m->file_name, where.c_str());
}

static uint64_t rtGuestCall(void* ctx, uint64_t fn, int nargs, const uint64_t* args) {
    (void)ctx;
    return guestCallInts(fn, nargs, args);
}

uint64_t guestCallInts(uint64_t fn, int n, const uint64_t* a) {
    using F0 = GuestFn<uint64_t()>;
    using F1 = GuestFn<uint64_t(uint64_t)>;
    using F2 = GuestFn<uint64_t(uint64_t, uint64_t)>;
    using F3 = GuestFn<uint64_t(uint64_t, uint64_t, uint64_t)>;
    using F4 = GuestFn<uint64_t(uint64_t, uint64_t, uint64_t, uint64_t)>;
    using F5 = GuestFn<uint64_t(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>;
    using F6 = GuestFn<uint64_t(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>;
    switch (n) {
        case 0: return F0{fn}();
        case 1: return F1{fn}(a[0]);
        case 2: return F2{fn}(a[0], a[1]);
        case 3: return F3{fn}(a[0], a[1], a[2]);
        case 4: return F4{fn}(a[0], a[1], a[2], a[3]);
        case 5: return F5{fn}(a[0], a[1], a[2], a[3], a[4]);
        case 6: return F6{fn}(a[0], a[1], a[2], a[3], a[4], a[5]);
        default: detail::fatal("integer guest call with %d arguments (at most 6 supported by this entry point)", n);
    }
}

const ldr_runtime kRuntime = {LDR_MODULE_ABI_VERSION, 0, rtLookup, rtBadTarget, rtTrap, rtDivFault, rtSyscall, rtMissingImport, rtGuestCall};

// ---- bridge helpers declared in bridge.hpp ------------------------------------------------------------

rt_guest_state* RequireState(const char* what) {
    rt_guest_state* s = currentState();
    if (!s) detail::fatal("%s on a host thread that is not a guest thread (ABI_BRIDGE §5 item 1: marshal the callback to a guest thread)", what);
    return s;
}

ldr_guest_fn RequireTarget(uint64_t va, const char* what, uint64_t* bias) {
    ldr_guest_fn f;
    {
        std::shared_lock lk(G().tableLock);
        f = lookupLocked(va, bias);
    }
    if (!f) {
        std::shared_lock lk(G().tableLock);
        detail::fatal("%s: guest address %s is not a recompiled function entry", what, describeVa(va).c_str());
    }
    return f;
}

uint64_t ReturnSentinel() { return G().sentinel; }

// ---- init -----------------------------------------------------------------------------------------------

static uint64_t tlsGetAddrHost(uint64_t ti) { return ldr_tls_get_addr(ti); }

// ---- libkernel dynlib exports: sceKernelLoadStartModule / sceKernelDlsym / sceKernelStopUnloadModule ----------
// They belong to the loader's dynlib table (ldr_dynlib_*): a module the title loads at run time (the Wwise plugins
// under /app0/prx, boot b30) was recompiled ahead of time like every other image and is found by file name in the
// module directory; its dependencies are loaded and started first, then module_start(args, argp) runs and its
// result goes to *res. PS5 results: a module handle (> 0) or a SCE_KERNEL_ERROR_* code.
static int sceKernelError(int ldrError) {
    switch (ldrError) {
        case LDR_ENOENT: return static_cast<int>(0x80020002u);   // ENOENT
        case LDR_ESRCH: return static_cast<int>(0x80020003u);    // ESRCH
        case LDR_EBADMOD: return static_cast<int>(0x80020008u);  // ENOEXEC
        case LDR_ENOMEM: return static_cast<int>(0x8002000cu);   // ENOMEM
        case LDR_EBUSY: return static_cast<int>(0x80020010u);    // EBUSY
        default: return static_cast<int>(0x80020016u);           // EINVAL
    }
}
static constexpr int kSceKernelErrorEfault = static_cast<int>(0x8002000eu);

static std::atomic<ldr_dynlib_observer> g_dynlibObserver{nullptr};

static int loadStartModuleHost(const char* path, uint64_t args, uint64_t argp, uint32_t flags, uint64_t opt, int* res) {
    (void)flags;
    (void)opt;
    if (path == nullptr) return kSceKernelErrorEfault;
    int started = 0;
    const int h = ldr_dynlib_load_start(path, static_cast<size_t>(args), argp, &started);
    if (h < 0) {
        std::fprintf(stderr, "ldr: sceKernelLoadStartModule(%s) failed: %s\n", path, ldr_last_error());
        return sceKernelError(h);
    }
    std::fprintf(stderr, "ldr: sceKernelLoadStartModule(%s) -> handle %d, module_start %d\n", path, h, started);
    if (res != nullptr) *res = started;
    if (ldr_dynlib_observer obs = g_dynlibObserver.load()) obs(h, path);
    return h;
}

static int dlsymHost(int handle, const char* symbol, uint64_t* addr) {
    if (symbol == nullptr || addr == nullptr) return kSceKernelErrorEfault;
    uint64_t va = 0;
    const int rc = ldr_dynlib_dlsym(handle, symbol, &va);
    if (rc < 0) return sceKernelError(rc);
    *addr = va;
    return 0;
}

static int stopUnloadModuleHost(int handle, uint64_t args, uint64_t argp, uint32_t flags, uint64_t opt, int* res) {
    (void)flags;
    (void)opt;
    int stopped = 0;
    const int rc = ldr_dynlib_stop_unload(handle, static_cast<size_t>(args), argp, &stopped);
    if (rc < 0) return sceKernelError(rc);
    if (res != nullptr) *res = stopped;
    return 0;
}

// recomp_rt's registry miss path (recomp/runtime/recomp_rt.h recomp_lookup_hook): the loader's table is the
// authority for every loaded image and import slot (DESIGN.md §2, one recomp runtime per process).
//
// Profile (s6B sample-t180, menu): recomp_resolve was 2489 thread-ms in a 6.2 s sample (AK::EventManager 1063,
// RenderThread 350, RHIThread 269, game thread 262); nearly all of it was this function: a process-global
// std::shared_mutex (libc++'s takes an internal mutex: __psynch_mutexwait/mutexdrop were 1335 samples) plus two
// binary searches per indirect call. Guest threads are idle at 0.7 fps, so it does not move the menu fps, but it
// is the dominant guest-CPU cost once the frame rate rises. Fix: a per-thread direct-mapped cache of positive
// lookups, validated against Globals::tableGen (bumped by every module load/unload), no lock on a hit.
namespace {
struct ResolveEntry {
    uint64_t va;
    uint64_t gen;
    ldr_guest_fn fn;
    uint64_t bias;
};
constexpr uint64_t kResolveCacheEntries = 4096;  // power of two
thread_local ResolveEntry t_resolveCache[kResolveCacheEntries];
const bool g_noResolveCache = std::getenv("APS5_NO_RESOLVE_CACHE") != nullptr;
}  // namespace

static RecompFn recompHook(uint64_t va, uint64_t* bias) {
    Globals& g = G();
    ResolveEntry& slot = t_resolveCache[((va >> 4) ^ (va >> 15)) & (kResolveCacheEntries - 1)];
    if (!g_noResolveCache && slot.va == va && slot.gen == g.tableGen.load(std::memory_order_acquire) && slot.fn) {
        if (bias) *bias = slot.bias;
        return reinterpret_cast<RecompFn>(slot.fn);
    }
    std::shared_lock lk(g.tableLock);
    uint64_t found = 0;
    ldr_guest_fn f = lookupLocked(va, &found);
    if (bias) *bias = found;
    // Only positive results are cached, stamped with the generation read under the lock (writers bump it
    // under the unique lock), so an entry can never outlive the table state it was read from.
    if (f && !g_noResolveCache) slot = ResolveEntry{va, g.tableGen.load(std::memory_order_acquire), f, found};
    return reinterpret_cast<RecompFn>(f);
}

// __stack_chk_guard (libkernel data, NID f7uOxY9mM1U): the canary every -fstack-protector function of the game and
// its prx loads through its GOT (`mov r, [rip+__stack_chk_guard@GOTPCREL]; mov r, [r]`). FreeBSD defines it as
// long[8]; only word 0 is the canary. The loader owns it (no prx library defines it: mac/IMPORT_COVERAGE.md finding 1),
// fills it from the OS entropy source once in ldr_init, and never changes it afterwards: the guest reads it
// concurrently and a changed canary would fail every live frame's check. Word 0 is never 0.
alignas(64) static uint64_t g_stackChkGuard[8];

int initLocked(const ldr_config* cfg) {
    Globals& g = G();
    if (g.initialised) return setError(LDR_EBUSY, "ldr_init called twice");
    if (cfg) g.cfg = *cfg;
    if (!g.cfg.image_arena_base) {
#if defined(__APPLE__)
        // macOS 26 reserves the lower 512 GiB around the dyld/GPU layout, so
        // the original ABI_BRIDGE base fails VM_FLAGS_FIXED on the M5. The
        // next 1 TiB-aligned window is available and remains below the guest
        // user-address ceiling.
        g.cfg.image_arena_base = 0x0100'0000'0000ull;
#else
        g.cfg.image_arena_base = 0x0080'0000'0000ull;
#endif
    }
    if (!g.cfg.image_arena_size) g.cfg.image_arena_size = 64ull << 30;
    if (!g.cfg.thunk_window_base) g.cfg.thunk_window_base = g.cfg.image_arena_base - (1ull << 30);
    if (!g.cfg.static_tls_surplus) g.cfg.static_tls_surplus = 0x4000;
    const uint64_t ps = pageSize();
    if ((g.cfg.image_arena_base | g.cfg.image_arena_size | g.cfg.thunk_window_base) & (ps - 1))
        return setError(LDR_EINVAL, "arena/window addresses must be multiples of the host page size 0x%llx", (unsigned long long)ps);
    if (getentropy(g_stackChkGuard, sizeof g_stackChkGuard) != 0)
        return setError(LDR_EINVAL, "getentropy for __stack_chk_guard failed: errno %d", errno);
    if (g_stackChkGuard[0] == 0) g_stackChkGuard[0] = 0x00ff0a0d'5e1f2a3bull;  // 2^-64 case: a zero canary would be no canary
    uint64_t a = g.cfg.image_arena_base;
    pf::Status st = pf::Reserve(&a, g.cfg.image_arena_size, pf::Placement::FixedNoReplace);
    if (!st) return setError(LDR_ENOMEM, "cannot reserve the guest image arena [0x%llx, +0x%llx): %s (os %d) (item R-9: macOS layout)",
                             (unsigned long long)g.cfg.image_arena_base, (unsigned long long)g.cfg.image_arena_size, pf::ErrName(st.err), st.os_code);
    uint64_t w = g.cfg.thunk_window_base;
    const uint64_t wsize = alignUp(Globals::kSlotStride * Globals::kMaxSlots + 64 * Globals::kMaxDataSlots, ps);
    st = pf::Reserve(&w, wsize, pf::Placement::FixedNoReplace);
    if (!st) {
        pf::Release(a, g.cfg.image_arena_size);
        return setError(LDR_ENOMEM, "cannot reserve the import slot window at 0x%llx: %s", (unsigned long long)g.cfg.thunk_window_base, pf::ErrName(st.err));
    }
    g.windowBase = w;
    g.arenaCursor = a;
    g.arenaEnd = a + g.cfg.image_arena_size;
    g.sentinel = allocSlot(returnToHost);
    g.slotNames[g.sentinel] = "<return sentinel>";
    g.initialised = true;
    recomp_lookup_hook = recompHook;
    // the loader's own exports: TLS lookup belongs to the loader (ABI_BRIDGE §7, R-10), and the stack-protector canary
    static const ldr_host_export builtins[] = {
        {"vNe1w4diLCs", "libkernel", "__tls_get_addr", LDR_EXPORT_FUNC, 0, &HostThunk<&tlsGetAddrHost>, nullptr},
        {"f7uOxY9mM1U", "libkernel", "__stack_chk_guard", LDR_EXPORT_DATA, 0, nullptr, g_stackChkGuard},
        {"wzvqT4UqKX8", "libkernel", "sceKernelLoadStartModule", LDR_EXPORT_FUNC, 0, &HostThunk<&loadStartModuleHost>, nullptr},
        {"LwG8g3niqwA", "libkernel", "sceKernelDlsym", LDR_EXPORT_FUNC, 0, &HostThunk<&dlsymHost>, nullptr},
        {"QKd0qM58Qes", "libkernel", "sceKernelStopUnloadModule", LDR_EXPORT_FUNC, 0, &HostThunk<&stopUnloadModuleHost>, nullptr},
    };
    return registerExportsLocked(builtins, sizeof builtins / sizeof builtins[0]);
}

int registerExportsLocked(const ldr_host_export* t, size_t n) {
    Globals& g = G();
    for (size_t i = 0; i < n; ++i) {
        const ldr_host_export& e = t[i];
        if (!e.nid || std::strlen(e.nid) != 11 || !e.library) return setError(LDR_EINVAL, "host export %zu: bad NID or library", i);
        if (e.kind == LDR_EXPORT_FUNC ? !e.thunk : (e.kind != LDR_EXPORT_DATA || !e.data))
            return setError(LDR_EINVAL, "host export %s/%s: missing target", e.library, e.nid);
        auto range = g.hostExports.equal_range(e.nid);
        bool dup = false;
        for (auto it = range.first; it != range.second; ++it) {
            if (std::strcmp(it->second.e->library, e.library) != 0) continue;
            if (it->second.e->thunk == e.thunk && it->second.e->data == e.data && it->second.e->kind == e.kind) { dup = true; break; }
            return setError(LDR_EINVAL, "host export %s/%s (%s) registered twice with different targets", e.library, e.nid, e.name ? e.name : "?");
        }
        if (!dup) g.hostExports.emplace(e.nid, HostExport{&e, 0});
    }
    return LDR_OK;
}

}  // namespace ldr

using namespace ldr;

extern "C" {

const char* ldr_last_error(void) { return t_error.c_str(); }

int ldr_init(const ldr_config* config) {
    std::lock_guard lk(G().loadLock);
    std::unique_lock tl(G().tableLock);
    return initLocked(config);
}

int ldr_register_host_exports(const ldr_host_export* table, size_t count) {
    std::lock_guard lk(G().loadLock);
    if (!G().initialised) return setError(LDR_EBUSY, "ldr_init first");
    std::unique_lock tl(G().tableLock);
    return registerExportsLocked(table, count);
}

int ldr_replace_host_exports(const ldr_host_export* table, size_t count) {
    std::lock_guard lk(G().loadLock);
    if (!G().initialised) return setError(LDR_EBUSY, "ldr_init first");
    std::unique_lock tl(G().tableLock);
    Globals& g = G();
    for (size_t i = 0; i < count; ++i) {
        const ldr_host_export& e = table[i];
        if (!e.nid || !e.library) return setError(LDR_EINVAL, "host export %zu: bad NID or library", i);
        auto range = g.hostExports.equal_range(e.nid);
        for (auto it = range.first; it != range.second;)
            it = std::strcmp(it->second.e->library, e.library) == 0 ? g.hostExports.erase(it) : std::next(it);
    }
    return registerExportsLocked(table, count);
}

// recomp_rt.c: the overridden entries recomp_resolve checks before the module tables (intra-module indirect calls).
extern "C" __attribute__((weak)) void recomp_set_override_vas(const uint64_t* vas, uint32_t n);
static void publishOverridesLocked(const Globals& g) {
    if (!recomp_set_override_vas) return;
    std::vector<uint64_t> vas;
    vas.reserve(g.overrides.size());
    for (const auto& o : g.overrides) vas.push_back(o.va);
    recomp_set_override_vas(vas.data(), static_cast<uint32_t>(vas.size()));
}

int ldr_override_install(uint64_t va, ldr_guest_fn replacement, ldr_guest_fn* original) {
    Globals& g = G();
    if (!replacement) return setError(LDR_EINVAL, "ldr_override_install(0x%llx): null replacement", (unsigned long long)va);
    std::unique_lock tl(g.tableLock);
    // the original is the module's own entry: look it up with overrides masked (a second install wraps nothing new)
    for (const auto& o : g.overrides)
        if (o.va == va) return setError(LDR_EBUSY, "ldr_override_install(0x%llx): already overridden", (unsigned long long)va);
    ldr_guest_fn orig = lookupLocked(va);
    if (!orig || va - g.windowBase < Globals::kSlotStride * Globals::kMaxSlots + 64 * Globals::kMaxDataSlots)
        return setError(LDR_ENOENT, "ldr_override_install: %s is not a recompiled function entry", describeVa(va).c_str());
    auto it = std::lower_bound(g.overrides.begin(), g.overrides.end(), va, [](const Globals::Override& e, uint64_t v) { return e.va < v; });
    g.overrides.insert(it, Globals::Override{va, replacement, orig});
    g.tableGen.fetch_add(1, std::memory_order_acq_rel);  // drop every thread's cached resolution of va
    publishOverridesLocked(g);
    if (original) *original = orig;
    return LDR_OK;
}

int ldr_override_remove(uint64_t va) {
    Globals& g = G();
    std::unique_lock tl(g.tableLock);
    auto it = std::find_if(g.overrides.begin(), g.overrides.end(), [&](const Globals::Override& e) { return e.va == va; });
    if (it == g.overrides.end()) return setError(LDR_ENOENT, "ldr_override_remove(0x%llx): no override", (unsigned long long)va);
    g.overrides.erase(it);
    g.tableGen.fetch_add(1, std::memory_order_acq_rel);
    publishOverridesLocked(g);
    return LDR_OK;
}

ldr_guest_fn ldr_lookup(uint64_t va) {
    std::shared_lock lk(G().tableLock);
    return lookupLocked(va);
}

ldr_guest_fn ldr_lookup_bias(uint64_t va, uint64_t* bias) {
    std::shared_lock lk(G().tableLock);
    return lookupLocked(va, bias);
}

const ldr_runtime* ldr_get_runtime(void) { return &kRuntime; }

uint64_t ldr_stack_chk_guard(void) { return g_stackChkGuard[0]; }

}  // extern "C"

extern "C" void ldr_set_dynlib_observer(ldr_dynlib_observer fn) { ldr::g_dynlibObserver.store(fn); }
