// Guest threads and TLS (ABI_BRIDGE §6.1, §7; item R-10).
//
// FreeBSD amd64 TLS variant II, as the PS5 guest code expects:
//   [ static TLS blocks of the initial modules (+ surplus) | TCB ]
//                                                           ^ fs_base = tp (aligned to the largest TLS alignment)
//   TCB word 0 = tp (fs:[0] self pointer), word 1 = DTV pointer, words 2..31 zero (free for libkernel).
//   Static block of module m at tp - off(m), where off is assigned in load order:
//       off = prev + memsz, then raised to the smallest value with (tp - off) == p_vaddr (mod p_align)
//   which equals lld's x86-64 TP offset for the main executable (local-exec code works unchanged) and
//   FreeBSD rtld's calculate_tls_offset for the rest.
//   DTV (FreeBSD layout): dtv[0] = generation, dtv[1] = highest module index, dtv[1 + i] = block of module i.
// The static layout freezes when the first guest thread enters. Modules loaded later get a static block in
// the surplus if it fits (their initial-exec TPOFF64 relocations need one; the template is copied into
// every live thread), otherwise only a dynamic block, allocated on first __tls_get_addr.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "Runtime.hpp"
#include "ldr/bridge.hpp"
#include "platform/memory.hpp"
#include "recomp_rt.h"

namespace ldr {

namespace pf = rt::platform;

constexpr uint64_t kTcbSize = 0x100;

struct ThreadTls {
    rt_guest_state* state = nullptr;
    uint64_t block = 0, blockSize = 0, tp = 0;
    uint64_t* dtv = nullptr;
    std::vector<std::pair<uint32_t, void*>> dynamicBlocks;
    uint64_t stackLow = 0, stackHigh = 0;
    uint64_t stackMap = 0, stackMapSize = 0;  // loader-allocated stack (incl. guard), 0 if caller-supplied
};

static thread_local ThreadTls* t_thread = nullptr;
static std::vector<const Module*> g_tlsModules(1, nullptr);  // by TLS index, under tlsLock

rt_guest_state* currentState() { return t_thread ? t_thread->state : nullptr; }

static uint64_t staticOffset(uint64_t used, const ldr_tls_template& t) {
    const uint64_t a = t.align ? t.align : 1;
    uint64_t off = used + t.memsz;
    off += (0 - t.vaddr - off) & (a - 1);
    return off;
}

// The executable is TLS module 1 with the first static block (FreeBSD rtld; the static linker computed its
// local-exec offsets on that assumption). ldr_load_with_dependencies loads dependencies first, so it reserves
// the executable's slot before loading them.
static std::map<const ldr_module_desc*, std::pair<uint32_t, int64_t>> g_reserved;

int tlsReserveExecutable(const ldr_module_desc* d) {
    Globals& g = G();
    std::lock_guard lk(g.tlsLock);
    if (!d->tls.present || g_reserved.count(d)) return LDR_OK;
    if (g.nextTlsIndex != 1 || g.staticFrozen)
        return setError(LDR_EBUSY, "%s: the executable must be the first module with TLS (index 1, first static block)", d->file_name);
    const uint64_t a = d->tls.align ? d->tls.align : 1;
    const uint64_t off = staticOffset(0, d->tls);
    g.staticUsed = off;
    g.staticAlign = std::max(g.staticAlign, a);
    g_reserved[d] = {g.nextTlsIndex++, int64_t(off)};
    return LDR_OK;
}

// FreeBSD rtld gives a module loaded after startup a block in the static surplus only when it needs one
// (initial-exec TPOFF64 relocations against its own TLS); everything else gets dynamic TLS.
static bool needsStaticTls(const Module& m) {
    const ldr_module_desc* d = m.desc;
    for (uint32_t i = 0; i < d->rela_count; ++i) {
        if (uint32_t(d->relas[i].info) != 18 /*R_X86_64_TPOFF64*/) continue;
        const uint32_t si = uint32_t(d->relas[i].info >> 32);
        if (si == 0 || (si < d->symbol_count && d->symbols[si].shndx != 0)) return true;
    }
    return false;
}

int tlsAssignModule(Module& m) {
    Globals& g = G();
    const ldr_tls_template& t = m.desc->tls;
    const uint64_t a = t.align ? t.align : 1;
    if (a & (a - 1)) return setError(LDR_EBADMOD, "%s: PT_TLS alignment 0x%llx is not a power of two", m.desc->file_name, (unsigned long long)a);
    if (a > pageSize()) return setError(LDR_EBADMOD, "%s: PT_TLS alignment 0x%llx exceeds the host page", m.desc->file_name, (unsigned long long)a);
    if (m.desc->is_executable && !g_reserved.count(m.desc))
        if (int rc = tlsReserveExecutable(m.desc); rc != LDR_OK) return rc;
    std::lock_guard lk(g.tlsLock);
    if (auto it = g_reserved.find(m.desc); it != g_reserved.end()) {
        m.tlsIndex = it->second.first;
        m.tlsOffset = it->second.second;
        g_reserved.erase(it);
        if (g_tlsModules.size() <= m.tlsIndex) g_tlsModules.resize(m.tlsIndex + 1, nullptr);
        g_tlsModules[m.tlsIndex] = &m;
        logv("%s: TLS index %u, static offset 0x%llx (executable)", m.desc->file_name, m.tlsIndex, (unsigned long long)m.tlsOffset);
        return LDR_OK;
    }
    m.tlsIndex = g.nextTlsIndex++;
    if (g_tlsModules.size() <= m.tlsIndex) g_tlsModules.resize(m.tlsIndex + 1, nullptr);
    g_tlsModules[m.tlsIndex] = &m;
    const uint64_t off = staticOffset(g.staticUsed, t);
    if (!g.staticFrozen) {
        g.staticUsed = off;
        g.staticAlign = std::max(g.staticAlign, a);
        m.tlsOffset = int64_t(off);
    } else if (needsStaticTls(m) && off <= g.staticSize && a <= g.staticAlign) {
        g.staticUsed = off;
        m.tlsOffset = int64_t(off);
    } else {
        m.tlsOffset = 0;  // dynamic TLS only
    }
    ++g.tlsGeneration;
    logv("%s: TLS index %u, %s offset 0x%llx (memsz 0x%llx align 0x%llx)", m.desc->file_name, m.tlsIndex, m.tlsOffset ? "static" : "dynamic",
         (unsigned long long)m.tlsOffset, (unsigned long long)t.memsz, (unsigned long long)a);
    return LDR_OK;
}

static void growDtv(ThreadTls* t, uint32_t index) {
    const uint64_t cap = t->dtv ? t->dtv[1] : 0;
    if (index <= cap) return;
    const uint64_t ncap = std::max<uint64_t>(index, cap * 2 + 8);
    auto* nd = static_cast<uint64_t*>(std::calloc(2 + ncap, 8));
    if (!nd) detail::fatal("out of memory growing a DTV");
    if (t->dtv) std::memcpy(nd, t->dtv, (2 + cap) * 8);
    nd[1] = ncap;
    std::free(t->dtv);
    t->dtv = nd;
    reinterpret_cast<uint64_t*>(t->tp)[1] = reinterpret_cast<uint64_t>(nd);
}

void tlsReleaseModule(Module& m) {
    if (!m.tlsIndex) return;
    Globals& g = G();
    std::lock_guard lk(g.tlsLock);
    g_tlsModules[m.tlsIndex] = nullptr;
    for (ThreadTls* t : g.threads) {
        auto& v = t->dynamicBlocks;
        for (auto it = v.begin(); it != v.end();)
            if (it->first == m.tlsIndex) { std::free(it->second); it = v.erase(it); }
            else ++it;
        // entry store only (no realloc) into the owner's DTV; atomic so the owner's lock-free fast path never sees a torn value
        if (t->dtv && m.tlsIndex <= t->dtv[1]) __atomic_store_n(&t->dtv[1 + m.tlsIndex], uint64_t(0), __ATOMIC_RELEASE);
    }
    ++g.tlsGeneration;
    m.tlsIndex = 0;
}

static void copyTemplate(const Module& m, uint64_t dst) {
    const ldr_tls_template& t = m.desc->tls;
    std::memset(reinterpret_cast<void*>(dst), 0, t.memsz);
    if (t.filesz) std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(m.bias + t.vaddr), t.filesz);
}

// Late module with a static block (initial-exec TLS in the surplus): copy its template into every live thread's
// static area. Another thread's DTV is NEVER touched here: its owner reads it lock-free in ldr_tls_get_addr, so a
// realloc from this thread was a use-after-free (review L-0 #2, item L0-TLS-DTV-RACE). The owner fills its own
// DTV entry on its first __tls_get_addr for the module (slow path: static block = tp - tlsOffset). Initial-exec
// code (TPOFF64) does not use the DTV at all. The static block itself is not visible to the owner before the
// module finished loading, so writing it from here races with nothing.
void tlsInitNewStaticBlock(const Module& m) {
    Globals& g = G();
    std::lock_guard lk(g.tlsLock);
    for (ThreadTls* t : g.threads) copyTemplate(m, t->tp - uint64_t(m.tlsOffset));
}

static int setupThreadTls(ThreadTls* t) {
    Globals& g = G();
    std::lock_guard lk(g.tlsLock);
    if (!g.staticFrozen) {
        g.staticFrozen = true;
        g.staticSize = alignUp(g.staticUsed + g.cfg.static_tls_surplus, g.staticAlign);
    }
    const uint64_t ps = pageSize();
    t->blockSize = alignUp(g.staticSize + kTcbSize, ps);
    uint64_t a = 0;
    if (pf::Status st = pf::Reserve(&a, t->blockSize, pf::Placement::Anywhere, std::max<uint64_t>(ps, g.staticAlign)); !st)
        return setError(LDR_ENOMEM, "cannot reserve a TLS block: %s", pf::ErrName(st.err));
    if (pf::Status st = pf::Commit(a, t->blockSize, pf::ProtReadWrite); !st) {
        pf::Release(a, t->blockSize);
        return setError(LDR_ENOMEM, "cannot commit a TLS block: %s", pf::ErrName(st.err));
    }
    t->block = a;
    t->tp = a + g.staticSize;
    auto* tcb = reinterpret_cast<uint64_t*>(t->tp);
    tcb[0] = t->tp;
    growDtv(t, uint32_t(g_tlsModules.size()));
    t->dtv[0] = g.tlsGeneration;
    for (uint32_t i = 1; i < g_tlsModules.size(); ++i) {
        const Module* m = g_tlsModules[i];
        if (!m || !m->tlsOffset) continue;
        const uint64_t b = t->tp - uint64_t(m->tlsOffset);
        copyTemplate(*m, b);
        t->dtv[1 + i] = b;
    }
    g.threads.push_back(t);
    return LDR_OK;
}

}  // namespace ldr

using namespace ldr;

extern "C" {

void* ldr_thread_enter(void* stack, size_t size) {
    if (t_thread) return t_thread->state;
    if (!G().initialised) detail::fatal("ldr_thread_enter before ldr_init");
    auto* t = new ThreadTls();
    void* mem = nullptr;
    if (posix_memalign(&mem, 64, sizeof(rt_guest_state)) != 0) detail::fatal("out of memory for a guest state");
    t->state = static_cast<rt_guest_state*>(mem);
    rt_gs_init(t->state);
    t->state->thread = t;
    const uint64_t ps = pageSize();
    if (!stack) {
        if (!size) size = 1 << 20;
        const uint64_t sz = alignUp(size, ps);
        uint64_t a = 0;
        if (!pf::Reserve(&a, sz + ps, pf::Placement::Anywhere)) detail::fatal("cannot reserve a guest stack of 0x%zx bytes", size);
        if (!pf::Commit(a + ps, sz, pf::ProtReadWrite)) detail::fatal("cannot commit a guest stack");  // [a, a+ps) stays a guard
        t->stackMap = a;
        t->stackMapSize = sz + ps;
        t->stackLow = a + ps;
        t->stackHigh = a + ps + sz;
    } else {
        t->stackLow = reinterpret_cast<uint64_t>(stack);
        t->stackHigh = t->stackLow + size;
    }
    // The deepest frame record: FreeBSD starts every thread with a zero return address (cpu_set_upcall), so a
    // guest stack walker following the rbp chain stops at a frame whose return address is 0 and never checks
    // rbp itself (UE FPlatformStackWalk, boot b32: the walk stepped past our outermost frame, which returns to
    // the host sentinel, into rbp 0 and faulted). rbp starts at a zeroed {saved rbp, return address} pair at
    // the stack top; the frames of the thread go below it.
    const uint64_t deepest = (t->stackHigh & ~uint64_t(15)) - 16;
    std::memset(reinterpret_cast<void*>(deepest), 0, 16);
    t->state->gpr[RT_GS_RSP] = deepest;
    t->state->gpr[RT_GS_RBP] = deepest;
    int marker = 0;
    t->state->host_sp_top = reinterpret_cast<uint64_t>(&marker);
    if (setupThreadTls(t) != LDR_OK) detail::fatal("ldr_thread_enter: %s", ldr_last_error());
    t->state->fs_base = t->tp;
    t_thread = t;
    return t->state;
}

void ldr_thread_leave(void) {
    ThreadTls* t = t_thread;
    if (!t) return;
    {
        std::lock_guard lk(G().tlsLock);
        auto& v = G().threads;
        v.erase(std::remove(v.begin(), v.end(), t), v.end());
    }
    // the RC-MEM-SPLITLOCK slot of this context goes back to the process's single recomp runtime (AF-LDR-ATOM-RELEASE;
    // the same leak was fixed in the fork bridge 807094a)
    recomp_atom_release(reinterpret_cast<RecompCtx*>(t->state));
    for (auto& [i, p] : t->dynamicBlocks) std::free(p);
    std::free(t->dtv);
    pf::Release(t->block, t->blockSize);
    if (t->stackMap) pf::Release(t->stackMap, t->stackMapSize);
    std::free(t->state);
    delete t;
    t_thread = nullptr;
}

void* ldr_current_state(void) { return currentState(); }

int ldr_current_guest_stack(uint64_t* low, uint64_t* high) {
    if (!t_thread) return 0;
    if (low) *low = t_thread->stackLow;
    if (high) *high = t_thread->stackHigh;
    return 1;
}

uint64_t ldr_tls_get_addr(uint64_t ti) {
    ThreadTls* t = t_thread;
    if (!t) detail::fatal("__tls_get_addr on a host thread that is not a guest thread");
    const uint64_t index = detail::rd64(ti), offset = detail::rd64(ti + 8);
    if (index == 0 || index > 0xffffffffu) detail::fatal("__tls_get_addr: bad module index %llu", (unsigned long long)index);
    // fast path, owner only: only this thread reallocates its DTV (growDtv below, under tlsLock)
    if (t->dtv && index <= t->dtv[1])
        if (const uint64_t b = __atomic_load_n(&t->dtv[1 + index], __ATOMIC_ACQUIRE)) return b + offset;
    std::lock_guard lk(G().tlsLock);
    const Module* m = index < g_tlsModules.size() ? g_tlsModules[index] : nullptr;
    if (!m) detail::fatal("__tls_get_addr: TLS module index %llu is not loaded", (unsigned long long)index);
    growDtv(t, uint32_t(index));
    uint64_t b;
    if (m->tlsOffset) {
        b = t->tp - uint64_t(m->tlsOffset);  // static block (initialised at thread entry / late static load)
    } else {
        const ldr_tls_template& tt = m->desc->tls;
        const uint64_t al = std::max<uint64_t>(tt.align ? tt.align : 1, 16);
        void* p = nullptr;
        if (posix_memalign(&p, al, alignUp(std::max<uint64_t>(tt.memsz, 1), al)) != 0) detail::fatal("out of memory for a TLS block");
        b = reinterpret_cast<uint64_t>(p);
        copyTemplate(*m, b);
        t->dynamicBlocks.push_back({uint32_t(index), p});
    }
    t->dtv[1 + index] = b;
    t->dtv[0] = G().tlsGeneration;
    return b + offset;
}

uint64_t* ldr_tcb_word(unsigned i) {
    if (!t_thread || i >= kTcbSize / 8) return nullptr;
    return reinterpret_cast<uint64_t*>(t_thread->tp) + i;
}

}  // extern "C"
