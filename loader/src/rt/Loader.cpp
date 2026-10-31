// Module placement, relocation, import binding, init/fini, module queries and the dynlib table.
#include <dlfcn.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>

#include "Runtime.hpp"
#include "ldr/bridge.hpp"
#include "platform/memory.hpp"
#include "common/nid.hpp"

// Weak references to the runtime's GuestAllocations registry (see registerImage).
extern "C" {
void* GuestAllocationsBegin_nid_postfix() __attribute__((weak));
void GuestAllocationsEnd_nid_postfix(void* mutation) noexcept __attribute__((weak));
void GuestAllocationsRegisterImage_nid_postfix(void* mutation, const void* image, const void* pointer, std::size_t bytes, bool readable,
                                               bool writable) __attribute__((weak));
void GuestAllocationsUnregisterImage_nid_postfix(void* mutation, const void* image) __attribute__((weak));
}

namespace ldr {

namespace pf = rt::platform;

namespace {

constexpr uint32_t R_NONE = 0, R_64 = 1, R_GLOB_DAT = 6, R_JUMP_SLOT = 7, R_RELATIVE = 8, R_DTPMOD64 = 16, R_DTPOFF64 = 17, R_TPOFF64 = 18;
constexpr uint8_t STT_FUNC = 2, STT_TLS = 6, STB_WEAK = 2;
constexpr uint16_t SHN_ABS = 0xfff1;
constexpr uint32_t kNone = 0xffffffffu;

Module* findModule(int handle) {
    for (auto& m : G().modules)
        if (m->handle == handle) return m.get();
    return nullptr;
}

// The export of a loaded guest module matching (library, nid), first loaded module first. The PS5 loader binds an
// import to the library it names, so a guest export of the same NID under another library is not a match (the game's
// prx import libSceLibcInternal NIDs that its own libc.prx exports as library libc; those bind to the HLE library).
// An import without a library id (plain ELF fixtures) matches any library.
bool findGuestExport(const std::string& nid, const char* library, const Module* except, const Module** mod, const ldr_export** ex) {
    const bool anyLib = !library || !library[0];
    for (auto& m : G().modules) {
        if (m.get() == except) continue;
        const ldr_module_desc* d = m->desc;
        for (uint32_t i = 0; i < d->export_count; ++i) {
            const ldr_export& e = d->exports[i];
            if (nid != e.nid) continue;
            if (anyLib || std::strcmp(e.library, library) == 0) { *mod = m.get(); *ex = &e; return true; }
        }
    }
    return false;
}

HostExport* findHostExport(const std::string& nid, const char* library) {
    auto range = G().hostExports.equal_range(nid);
    HostExport* any = nullptr;
    int n = 0;
    for (auto it = range.first; it != range.second; ++it) {
        if (library && library[0] && std::strcmp(it->second.e->library, library) == 0) return &it->second;
        any = &it->second;
        ++n;
    }
    return n == 1 ? any : nullptr;  // ambiguous across libraries without a library match: not bound
}

struct Binding {
    uint64_t value = 0;     // VA (function / data) or, for TLS symbols, the TLS offset within the module block
    const Module* tlsMod = nullptr;
    bool ok = false;
    const char* via = nullptr;  // binding report: "guest", "host", "libc fallback"
    uint32_t kind = LDR_BIND_GUEST;
    const char* provider = "";
};

void notifyBind(const Module& m, uint32_t i, uint32_t kind, const char* provider, uint64_t value) {
    if (G().bindObserver) {
        const ldr_bind_event e{m.desc, i, kind, provider ? provider : "", value};
        G().bindObserver(&e, G().bindObserverUser);
    }
}

// Bind import i of module m (once). Called with loadLock held.
int bindImport(Module& m, uint32_t i, Binding* out) {
    const ldr_module_desc* d = m.desc;
    const ldr_import& imp = d->imports[i];
    const bool isTls = imp.sym_type == STT_TLS;
    const Module* gm = nullptr;
    const ldr_export* ge = nullptr;
    if (findGuestExport(imp.nid, imp.library, &m, &gm, &ge)) {
        if (isTls != (ge->type == STT_TLS))
            return setError(LDR_EBADMOD, "%s: import %s (%s) is %sa TLS symbol but %s exports it as %sTLS", d->file_name, imp.nid, imp.library,
                            isTls ? "" : "not ", gm->desc->file_name, ge->type == STT_TLS ? "" : "non-");
        if (isTls) { out->tlsMod = gm; out->value = ge->value; }
        else out->value = gm->bias + ge->value;
        out->ok = true;
        out->kind = LDR_BIND_GUEST;
        out->provider = gm->desc->file_name;
        logv("%s: import %s/%s -> guest %s 0x%llx", d->file_name, imp.library, imp.nid, gm->desc->file_name, (unsigned long long)out->value);
        return LDR_OK;
    }
    if (isTls) {  // only guest modules can define TLS (a host library has no guest TLS block); the caller decides
        setError(LDR_EUNRESOLVED, "%s: TLS import %s (%s) from '%s' is not exported by any loaded guest module (load its module first)",
                 d->file_name, imp.nid, imp.name ? imp.name : "name unknown", imp.library);
        return LDR_ENOENT;
    }
    if (HostExport* he = findHostExport(imp.nid, imp.library)) {
        out->provider = he->e->library;
        if (he->e->kind == LDR_EXPORT_DATA) {
            out->value = reinterpret_cast<uint64_t>(he->e->data);
            out->kind = LDR_BIND_HOST_DATA;
        } else {
            out->kind = LDR_BIND_HOST;
            std::unique_lock tl(G().tableLock);
            if (!he->slot) {
                he->slot = allocSlot(he->e->thunk);
                if (!he->slot) return setError(LDR_ENOMEM, "import slot window exhausted");
                G().slotNames[he->slot] = std::string(he->e->library) + "/" + he->e->nid + " " + (he->e->name ? he->e->name : "");
            }
            out->value = he->slot;
        }
        out->ok = true;
        if (imp.build_status == LDR_IMPORT_MISSING)
            logv("%s: import %s/%s was missing at build time but a host export is linked now", d->file_name, imp.library, imp.nid);
        return LDR_OK;
    }
    // AnyPS5's one cross-library fallback: a libSceLibcInternal NID the HLE library lacks binds to the game's libc
    // (library "libc"), WindowsEntryStubBuilder.cpp:150-162 (review L-0 #4, item L0-LIBCINTERNAL-FALLBACK)
    if (std::strcmp(imp.library, "libSceLibcInternal") == 0 && findGuestExport(imp.nid, "libc", &m, &gm, &ge) && ge->type != STT_TLS) {
        out->value = gm->bias + ge->value;
        out->ok = true;
        out->via = "libc fallback";
        out->kind = LDR_BIND_LIBC_FALLBACK;
        out->provider = gm->desc->file_name;
        logv("%s: import %s/%s -> guest %s 0x%llx (libSceLibcInternal fallback to the game libc)", d->file_name, imp.library, imp.nid,
             gm->desc->file_name, (unsigned long long)out->value);
        return LDR_OK;
    }
    if (imp.build_status == LDR_IMPORT_HOST)
        logv("%s: import %s/%s (%s) was resolved at build time but no host export is registered: binding the abort thunk", d->file_name,
             imp.library, imp.nid, imp.name ? imp.name : "?");
    return LDR_ENOENT;  // caller decides: weak -> 0, function -> missing thunk, data -> error / no-access slot
}

int relocate(Module& m) {
    const ldr_module_desc* d = m.desc;
    m.importValue.assign(d->import_count, 0);
    m.importBound.assign(d->import_count, 0);
    std::vector<const Module*> importTlsMod(d->import_count, nullptr);
    std::vector<uint8_t> importMissing(d->import_count, 0);  // LDR_MISSING_FAIL gaps: their relocations are not applied
    uint32_t missing = 0;
    auto inImage = [&](uint64_t va) { return va >= m.lo && va + 8 <= m.hi; };
    auto symValue = [&](uint32_t si, uint64_t* v, const Module** tlsMod, bool* weakZero) -> int {
        const ldr_symbol& s = d->symbols[si];
        *weakZero = false;
        *tlsMod = &m;
        if (s.shndx != 0) {
            if (s.type == STT_TLS) *v = s.value;
            else *v = s.shndx == SHN_ABS ? s.value : m.bias + s.value;
            return LDR_OK;
        }
        if (s.import_index == kNone || s.import_index >= d->import_count)
            return setError(LDR_EBADMOD, "%s: undefined symbol %u (%s) has no import entry", d->file_name, si, s.nid);
        const uint32_t ii = s.import_index;
        if (!m.importBound[ii]) {
            Binding b;
            int rc = bindImport(m, ii, &b);
            if (rc != LDR_OK && rc != LDR_ENOENT) return rc;
            const ldr_import& imp = d->imports[ii];
            if (rc == LDR_ENOENT) {
                if (imp.sym_type == STT_TLS) {
                    // no TLS block to point at: never 0 / a thunk. LDR_MISSING_FAIL reports it with every other gap
                    // (review PX-LOADER M2: it used to end the load at the first TLS gap, hiding the rest of the report)
                    if (G().missingPolicy != LDR_MISSING_FAIL) return LDR_EUNRESOLVED;  // bindImport's message
                    b.kind = LDR_BIND_MISSING;
                    importMissing[ii] = 1;
                    ++missing;
                } else if (s.bind == STB_WEAK) {
                    b.value = 0;  // SysV: an unresolved weak reference is 0
                    b.kind = LDR_BIND_WEAK_ZERO;
                } else if (G().missingPolicy == LDR_MISSING_FAIL) {
                    b.value = 0;  // reported, never stubbed; the load fails after every import was examined
                    b.kind = LDR_BIND_MISSING;
                    importMissing[ii] = 1;
                    ++missing;
                } else if (imp.sym_type == STT_FUNC || imp.sym_type == 0) {
                    b.kind = LDR_BIND_MISSING_THUNK;
                    std::unique_lock tl(G().tableLock);
                    b.value = allocSlot(imp.missing_thunk);
                    if (!b.value) return setError(LDR_ENOMEM, "import slot window exhausted");
                    G().slotNames[b.value] = std::string("MISSING ") + imp.library + "/" + imp.nid + " " + (imp.name ? imp.name : "") + " (" + d->file_name + ")";
                    m.ownedSlots.push_back(b.value);
                } else if (G().cfg.allow_missing_data) {
                    std::unique_lock tl(G().tableLock);
                    b.value = allocDataSlot();
                    G().slotNames[b.value] = std::string("MISSING DATA ") + imp.library + "/" + imp.nid + " (" + d->file_name + ")";
                } else {
                    return setError(LDR_EUNRESOLVED, "%s: data import %s (%s) from library '%s' is not provided by any guest module or host export",
                                    d->file_name, imp.nid, imp.name ? imp.name : "name unknown", imp.library);
                }
            }
            if (b.provider && (b.kind == LDR_BIND_GUEST || b.kind == LDR_BIND_LIBC_FALLBACK)) {
                Module* pm = nullptr;
                for (auto& o : G().modules)
                    if (o.get() != &m && std::strcmp(o->desc->file_name, b.provider) == 0) pm = o.get();
                if (pm && std::find(m.boundTo.begin(), m.boundTo.end(), pm) == m.boundTo.end()) m.boundTo.push_back(pm);
            }
            m.importValue[ii] = b.value;
            importTlsMod[ii] = b.tlsMod;
            m.importBound[ii] = 1;
            notifyBind(m, ii, b.kind, b.provider, b.value);
        }
        *v = m.importValue[ii];
        if (importTlsMod[ii]) *tlsMod = importTlsMod[ii];
        *weakZero = s.bind == STB_WEAK && *v == 0;
        return LDR_OK;
    };
    for (uint32_t k = 0; k < d->rela_count; ++k) {
        const ldr_rela& r = d->relas[k];
        const uint32_t type = uint32_t(r.info), si = uint32_t(r.info >> 32);
        if (type == R_NONE) continue;
        const uint64_t where = m.bias + r.offset;
        if (!inImage(where)) return setError(LDR_EBADMOD, "%s: relocation %u target 0x%llx outside the image", d->file_name, k, (unsigned long long)r.offset);
        if (si >= d->symbol_count) return setError(LDR_EBADMOD, "%s: relocation %u names symbol %u beyond the table", d->file_name, k, si);
        uint64_t val = 0;
        switch (type) {
            case R_RELATIVE:
                if (si) return setError(LDR_EBADMOD, "%s: R_X86_64_RELATIVE with a symbol", d->file_name);
                val = m.bias + uint64_t(r.addend);
                break;
            case R_64: case R_GLOB_DAT: case R_JUMP_SLOT: {
                if (si == 0) {
                    if (type != R_64) return setError(LDR_EBADMOD, "%s: GLOB_DAT/JUMP_SLOT without a symbol", d->file_name);
                    val = uint64_t(r.addend);  // S = 0: an absolute value
                    break;
                }
                uint64_t s = 0;
                const Module* tm = nullptr;
                bool weakZero = false;
                if (int rc = symValue(si, &s, &tm, &weakZero); rc != LDR_OK) return rc;
                if (d->symbols[si].type == STT_TLS) return setError(LDR_EBADMOD, "%s: %u-type relocation against TLS symbol", d->file_name, type);
                if (type != R_64 && r.addend) return setError(LDR_EBADMOD, "%s: GLOB_DAT/JUMP_SLOT with a non-zero addend", d->file_name);
                // S + A; an unresolved weak import has S = 0, so R_64 yields A (psABI, glibc, FreeBSD rtld) and
                // GLOB_DAT/JUMP_SLOT (addend 0, checked above) yield 0
                val = s + uint64_t(r.addend);
                break;
            }
            case R_DTPMOD64: case R_DTPOFF64: case R_TPOFF64: {
                uint64_t s = 0;
                const Module* tm = &m;
                if (si) {
                    bool weakZero = false;
                    if (int rc = symValue(si, &s, &tm, &weakZero); rc != LDR_OK) return rc;
                    if (const uint32_t ii = d->symbols[si].import_index; d->symbols[si].shndx == 0 && ii < d->import_count && importMissing[ii])
                        continue;  // reported missing; the load fails below
                    if (d->symbols[si].type != STT_TLS) return setError(LDR_EBADMOD, "%s: TLS relocation against a non-TLS symbol", d->file_name);
                }
                if (!tm->tlsIndex) return setError(LDR_EBADMOD, "%s: TLS relocation against module %s which has no PT_TLS", d->file_name, tm->desc->file_name);
                if (type == R_DTPMOD64) val = tm->tlsIndex;
                else if (type == R_DTPOFF64) val = s + uint64_t(r.addend);
                else {
                    if (!tm->tlsOffset)
                        return setError(LDR_EBADMOD, "%s: R_X86_64_TPOFF64 (initial-exec TLS) against %s, whose TLS block is not in the static TLS area "
                                        "(loaded after the first thread started and larger than the surplus)", d->file_name, tm->desc->file_name);
                    val = s + uint64_t(r.addend) - uint64_t(tm->tlsOffset);
                }
                break;
            }
            default:
                return setError(LDR_EBADMOD, "%s: unsupported relocation type %u at 0x%llx", d->file_name, type, (unsigned long long)r.offset);
        }
        std::memcpy(reinterpret_cast<void*>(where), &val, 8);
    }
    // imports named by no relocation are still part of the module's contract: bind (or report) them too, so the
    // binding report covers every import and LDR_MISSING_FAIL sees every gap
    for (uint32_t si = 1; si < d->symbol_count; ++si) {
        const ldr_symbol& s = d->symbols[si];
        if (s.shndx != 0 || s.import_index == kNone || s.import_index >= d->import_count || m.importBound[s.import_index]) continue;
        uint64_t v = 0;
        const Module* tm = nullptr;
        bool wz = false;
        if (int rc = symValue(si, &v, &tm, &wz); rc != LDR_OK) return rc;
    }
    // A descriptor may retain an import entry whose symbol was discarded by the linker. It still belongs to the
    // module's import contract: report it once, and in strict mode count it as a real gap instead of silently
    // ignoring it because no relocation or symbol references the entry.
    for (uint32_t ii = 0; ii < d->import_count; ++ii) {
        if (m.importBound[ii]) continue;
        const ldr_import& imp = d->imports[ii];
        Binding b;
        int rc = bindImport(m, ii, &b);
        if (rc != LDR_OK && rc != LDR_ENOENT) return rc;
        if (rc == LDR_ENOENT) {
            if (imp.sym_type == STT_TLS) {
                if (G().missingPolicy != LDR_MISSING_FAIL) return LDR_EUNRESOLVED;
                b.kind = LDR_BIND_MISSING;
                importMissing[ii] = 1;
                ++missing;
            } else if (G().missingPolicy == LDR_MISSING_FAIL) {
                b.kind = LDR_BIND_MISSING;
                importMissing[ii] = 1;
                ++missing;
            } else if (imp.sym_type == STT_FUNC || imp.sym_type == 0) {
                b.kind = LDR_BIND_MISSING_THUNK;
                std::unique_lock tl(G().tableLock);
                b.value = allocSlot(imp.missing_thunk);
                if (!b.value) return setError(LDR_ENOMEM, "import slot window exhausted");
                G().slotNames[b.value] = std::string("MISSING ") + imp.library + "/" + imp.nid + " " + (imp.name ? imp.name : "") + " (" + d->file_name + ")";
                m.ownedSlots.push_back(b.value);
            } else if (G().cfg.allow_missing_data) {
                std::unique_lock tl(G().tableLock);
                b.value = allocDataSlot();
                G().slotNames[b.value] = std::string("MISSING DATA ") + imp.library + "/" + imp.nid + " (" + d->file_name + ")";
            } else {
                return setError(LDR_EUNRESOLVED, "%s: data import %s (%s) from library '%s' is not provided by any guest module or host export",
                                d->file_name, imp.nid, imp.name ? imp.name : "name unknown", imp.library);
            }
        }
        if (b.provider && (b.kind == LDR_BIND_GUEST || b.kind == LDR_BIND_LIBC_FALLBACK)) {
            Module* pm = nullptr;
            for (auto& o : G().modules)
                if (o.get() != &m && std::strcmp(o->desc->file_name, b.provider) == 0) pm = o.get();
            if (pm && std::find(m.boundTo.begin(), m.boundTo.end(), pm) == m.boundTo.end()) m.boundTo.push_back(pm);
        }
        m.importValue[ii] = b.value;
        importTlsMod[ii] = b.tlsMod;
        m.importBound[ii] = 1;
        notifyBind(m, ii, b.kind, b.provider, b.value);
    }
    if (missing)
        return setError(LDR_EUNRESOLVED, "%s: %u import(s) are provided by no loaded guest module and no host export (see the binding report); "
                        "nothing is stubbed (LDR_MISSING_FAIL)", d->file_name, missing);
    return LDR_OK;
}

int place(Module& m) {
    const ldr_module_desc* d = m.desc;
    const uint64_t ps = pageSize();
    const uint64_t align = std::max<uint64_t>({ps, d->image_align ? d->image_align : 1, 0x4000});
    if (align & (align - 1)) return setError(LDR_EBADMOD, "%s: image alignment 0x%llx is not a power of two", d->file_name, (unsigned long long)align);
    const uint64_t linkLo = alignDown(d->image_low, align);
    const uint64_t linkHi = alignUp(d->image_high, ps);
    if (d->image_high <= d->image_low) return setError(LDR_EBADMOD, "%s: empty image", d->file_name);
    const bool fixed = d->is_executable && (d->elf_type == 2 /*ET_EXEC*/ || d->elf_type == 0xFE00 /*ET_SCE_EXEC*/);
    if (fixed) {
        uint64_t a = linkLo;
        pf::Status st = pf::Reserve(&a, linkHi - linkLo, pf::Placement::FixedNoReplace);
        if (!st)
            return setError(LDR_ENOMEM, "%s: fixed-address executable needs [0x%llx, 0x%llx), which is not free on this host (%s)", d->file_name,
                            (unsigned long long)linkLo, (unsigned long long)linkHi, pf::ErrName(st.err));
        m.bias = 0;
        m.reserved = true;
    } else {
        Globals& g = G();
        const uint64_t start = alignUp(g.arenaCursor, align);
        const uint64_t size = linkHi - linkLo;
        if (start + size + ps > g.arenaEnd) return setError(LDR_ENOMEM, "%s: guest image arena exhausted", d->file_name);
        m.bias = start - linkLo;
        g.arenaCursor = start + size + 0x4000;  // one 16 KiB unmapped guard between images
    }
    m.lo = m.bias + linkLo;
    m.hi = m.bias + linkHi;
    if (pf::Status st = pf::Commit(m.lo, m.hi - m.lo, pf::ProtReadWrite); !st)
        return setError(LDR_ENOMEM, "%s: cannot commit 0x%llx bytes at 0x%llx: %s", d->file_name, (unsigned long long)(m.hi - m.lo),
                        (unsigned long long)m.lo, pf::ErrName(st.err));
    for (uint32_t i = 0; i < d->segment_count; ++i) {
        const ldr_segment& s = d->segments[i];
        if (s.filesz > s.memsz || s.vaddr < d->image_low || s.vaddr + s.memsz > d->image_high)
            return setError(LDR_EBADMOD, "%s: segment %u outside the image", d->file_name, i);
        if (s.filesz) std::memcpy(reinterpret_cast<void*>(m.bias + s.vaddr), s.data, s.filesz);
    }
    return LDR_OK;
}

void protect(Module& m) {
    // Host page = union of the protections of the segments on it (ABI_BRIDGE §9); never executable.
    const ldr_module_desc* d = m.desc;
    const uint64_t ps = pageSize();
    for (uint64_t p = m.lo; p < m.hi; p += ps) {
        bool w = false, any = false;
        for (uint32_t i = 0; i < d->segment_count; ++i) {
            const ldr_segment& s = d->segments[i];
            const uint64_t a = m.bias + s.vaddr, b = a + s.memsz;
            if (b <= p || a >= p + ps) continue;
            any = true;
            w |= (s.flags & LDR_SEG_W) != 0;
        }
        pf::Protect(p, ps, !any ? pf::ProtNone : w ? pf::ProtReadWrite : pf::ProtRead);
    }
}

// The runtime's guest-allocation registry (runtime/prx/libc GuestAllocations) must know the image segments,
// or a title's own mprotect/munmap of its image (UE marks part of .data read-only after init) is rejected as an
// unregistered range. Weak: loader unit tests link without the runtime.

// Register [lo, hi) as runs of host pages with the protection protect() gave them (unmapped gaps skipped).
void registerImage(Module& m) {
    if (!GuestAllocationsRegisterImage_nid_postfix || !GuestAllocationsBegin_nid_postfix) return;
    const ldr_module_desc* d = m.desc;
    const uint64_t ps = pageSize();
    auto pageProt = [&](uint64_t p) {  // 0 none, 1 read, 2 read-write
        int prot = 0;
        for (uint32_t i = 0; i < d->segment_count; ++i) {
            const ldr_segment& s = d->segments[i];
            const uint64_t a = m.bias + s.vaddr, b = a + s.memsz;
            if (b <= p || a >= p + ps) continue;
            prot = std::max(prot, (s.flags & LDR_SEG_W) ? 2 : 1);
        }
        return prot;
    };
    void* mutation = GuestAllocationsBegin_nid_postfix();
    uint64_t runLo = m.lo;
    int runProt = pageProt(m.lo);
    for (uint64_t p = m.lo + ps; p <= m.hi; p += ps) {
        const int prot = p < m.hi ? pageProt(p) : -1;
        if (prot == runProt) continue;
        if (runProt > 0)
            GuestAllocationsRegisterImage_nid_postfix(mutation, reinterpret_cast<const void*>(m.lo), reinterpret_cast<const void*>(runLo), p - runLo,
                                                      true, runProt == 2);
        runLo = p;
        runProt = prot;
    }
    GuestAllocationsEnd_nid_postfix(mutation);
    m.imageRegistered = true;
}

void unregisterImage(Module& m) {
    if (!m.imageRegistered || !GuestAllocationsUnregisterImage_nid_postfix) return;
    void* mutation = GuestAllocationsBegin_nid_postfix();
    GuestAllocationsUnregisterImage_nid_postfix(mutation, reinterpret_cast<const void*>(m.lo));
    GuestAllocationsEnd_nid_postfix(mutation);
    m.imageRegistered = false;
}

void unmap(Module& m) {
    unregisterImage(m);
    if (m.reserved) pf::Release(m.lo, m.hi - m.lo);
    else pf::Decommit(m.lo, m.hi - m.lo);
}

int loadDescLocked(const ldr_module_desc* d, void* dl) {
    Globals& g = G();
    if (!g.initialised) return setError(LDR_EBUSY, "ldr_init first");
    if (!d) return setError(LDR_EINVAL, "null descriptor");
    if (d->abi_version != LDR_MODULE_ABI_VERSION)
        return setError(LDR_EBADMOD, "%s: module ABI version %u, loader expects %u (rebuild with this ps5link)", d->file_name ? d->file_name : "?",
                        d->abi_version, LDR_MODULE_ABI_VERSION);
    if (d->ctx_size > sizeof(rt_guest_state) || d->ctx_size < 0xA8)
        return setError(LDR_EBADMOD, "%s: compiled against a RecompCtx of 0x%x bytes, not a prefix of rt_guest_state (0x%zx)", d->file_name,
                        d->ctx_size, sizeof(rt_guest_state));
    auto validateParam = [&](uint64_t address, uint64_t size, const char* label) -> int {
        if (size == 0) return LDR_OK;
        if (address < d->image_low || address > d->image_high || size > d->image_high - address)
            return setError(LDR_EBADMOD, "%s: %s range [0x%llx, 0x%llx) is outside the guest image", d->file_name, label,
                            (unsigned long long)address, (unsigned long long)(address + size));
        return LDR_OK;
    };
    if (int rc = validateParam(d->proc_param, d->proc_param_size, "PT_SCE_PROCPARAM"); rc != LDR_OK) return rc;
    if (int rc = validateParam(d->module_param, d->module_param_size, "PT_SCE_MODULE_PARAM"); rc != LDR_OK) return rc;
    for (auto& m : g.modules)
        if (std::strcmp(m->desc->file_name, d->file_name) == 0)
            return setError(LDR_EBUSY, "module %s is already loaded (handle %d)", d->file_name, m->handle);
    for (uint64_t i = 1; i < d->function_count; ++i)
        if (d->functions[i - 1].guest >= d->functions[i].guest) return setError(LDR_EBADMOD, "%s: function table not strictly sorted", d->file_name);
    auto m = std::make_unique<Module>();
    m->desc = d;
    m->dl = dl;
    if (int rc = place(*m); rc != LDR_OK) return rc;
    *d->bias_slot = m->bias;
    *d->runtime_slot = &kRuntime;
    if (d->tls.present)
        if (int rc = tlsAssignModule(*m); rc != LDR_OK) { unmap(*m); return rc; }
    if (int rc = relocate(*m); rc != LDR_OK) {
        for (uint64_t s : m->ownedSlots) G().slots[(s - g.windowBase) / Globals::kSlotStride].store(nullptr);
        tlsReleaseModule(*m);
        unmap(*m);
        return rc;
    }
    protect(*m);
    registerImage(*m);
    for (Module* p : m->boundTo) ++p->dependents;
    if (m->tlsOffset && g.staticFrozen) tlsInitNewStaticBlock(*m);
    m->handle = g.nextHandle++;
    const int h = m->handle;
    logv("loaded %s (%s) handle %d at [0x%llx, 0x%llx) bias 0x%llx, %llu functions, %u imports, %u exports", d->file_name, d->name, h,
         (unsigned long long)m->lo, (unsigned long long)m->hi, (unsigned long long)m->bias, (unsigned long long)d->function_count, d->import_count,
         d->export_count);
    {
        std::unique_lock tl(g.tableLock);
        g.ranges.push_back({m->lo, m->hi, m.get()});
        std::sort(g.ranges.begin(), g.ranges.end(), [](const Range& a, const Range& b) { return a.lo < b.lo; });
        g.tableGen.fetch_add(1, std::memory_order_acq_rel);
        g.modules.push_back(std::move(m));
    }
    return h;
}

void unloadLocked(Module* m) {
    Globals& g = G();
    {
        std::unique_lock tl(g.tableLock);
        g.ranges.erase(std::remove_if(g.ranges.begin(), g.ranges.end(), [&](const Range& r) { return r.mod == m; }), g.ranges.end());
        for (uint64_t s : m->ownedSlots) g.slots[(s - g.windowBase) / Globals::kSlotStride].store(unloadedSlot);
        g.overrides.erase(std::remove_if(g.overrides.begin(), g.overrides.end(),
                                         [&](const Globals::Override& o) { return o.va >= m->lo && o.va < m->hi; }),
                          g.overrides.end());
        g.tableGen.fetch_add(1, std::memory_order_acq_rel);
    }
    for (Module* p : m->boundTo) --p->dependents;
    tlsReleaseModule(*m);
    unmap(*m);
    void* dl = m->dl;
    g.modules.erase(std::remove_if(g.modules.begin(), g.modules.end(), [&](const std::unique_ptr<Module>& p) { return p.get() == m; }), g.modules.end());
    if (dl) dlclose(dl);
}

int loadDylibLocked(const char* path) {
    void* dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!dl) return setError(LDR_ENOENT, "dlopen %s: %s", path, dlerror());
    auto* d = static_cast<const ldr_module_desc*>(dlsym(dl, LDR_DESCRIPTOR_SYMBOL));
    if (!d) {
        dlclose(dl);
        return setError(LDR_EBADMOD, "%s has no %s (not built by ps5link)", path, LDR_DESCRIPTOR_SYMBOL);
    }
    int h = loadDescLocked(d, dl);
    if (h < 0) dlclose(dl);
    return h;
}

// Guest module file names compare case-insensitively, as on the PS5 (/app0 is case-insensitive): SoS's Unity player
// sceKernelLoadStartModule("/app0/Media/Modules/Il2CppUserAssemblies.prx") names the DT_NEEDED module
// Il2cppUserAssemblies.prx that is already loaded; a case-sensitive match would map and start a second copy.
bool sameModuleFile(const std::string& a, const char* b) { return b != nullptr && strcasecmp(a.c_str(), b) == 0; }

std::string baseName(const char* p) {
    std::string s(p);
    auto k = s.find_last_of('/');
    return k == std::string::npos ? s : s.substr(k + 1);
}

int loadWithDepsLocked(const std::string& file, std::set<std::string>& visiting) {
    for (auto& m : G().modules)
        if (sameModuleFile(file, m->desc->file_name)) return m->handle;
    if (G().moduleDir.empty()) return setError(LDR_ENOENT, "no module directory set (ldr_set_module_directory)");
    if (!visiting.insert(file).second) return setError(LDR_EBADMOD, "module dependency cycle through %s", file.c_str());
    const std::string path = G().moduleDir + "/" + file + ".dylib";
    // read the descriptor first to learn the dependencies, then load them before relocating this one
    void* dl = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!dl) return setError(LDR_ENOENT, "dlopen %s: %s", path.c_str(), dlerror());
    auto* d = static_cast<const ldr_module_desc*>(dlsym(dl, LDR_DESCRIPTOR_SYMBOL));
    if (!d) { dlclose(dl); return setError(LDR_EBADMOD, "%s has no %s", path.c_str(), LDR_DESCRIPTOR_SYMBOL); }
    if (d->is_executable)
        if (int rc = tlsReserveExecutable(d); rc != LDR_OK) { dlclose(dl); return rc; }
    // libc.prx is the title's cross-library fallback provider for
    // libSceLibcInternal imports. Some shipped PRX images omit that edge from
    // DT_NEEDED, so make the fallback provider available before any other
    // direct dependency is relocated. Preserve the image's order for every
    // other dependency.
    std::vector<std::string> dependencies;
    dependencies.reserve(d->needed_count);
    for (uint32_t i = 0; i < d->needed_count; ++i) dependencies.emplace_back(d->needed[i]);
    std::stable_sort(dependencies.begin(), dependencies.end(), [](const std::string& a, const std::string& b) {
        const auto isLibc = [](const std::string& value) { return value == "libc.prx" || value == "libc"; };
        return isLibc(a) && !isLibc(b);
    });
    for (std::string dep : dependencies) {
        if (dep.find('.') == std::string::npos) dep += ".prx";
        std::string depPath = G().moduleDir + "/" + dep + ".dylib";
        if (FILE* f = std::fopen(depPath.c_str(), "rb")) {
            std::fclose(f);
            if (int rc = loadWithDepsLocked(dep, visiting); rc < 0) { dlclose(dl); return rc; }
        }  // no recompiled module of that name: the imports bind to host exports (HLE library)
    }
    int h = loadDescLocked(d, dl);
    if (h < 0) dlclose(dl);
    visiting.erase(file);
    return h;
}

int startLocked(Module& m, size_t args, uint64_t argp, int* result) {
    if (m.started) { if (result) *result = 0; return LDR_OK; }
    const ldr_module_desc* d = m.desc;
    int r = 0;
    m.started = true;  // set first: initialisers may call back into the loader
    if (d->init) r = GuestFn<int(uint64_t, uint64_t, uint64_t)>{m.bias + d->init}(args, argp, 0);
    for (uint64_t i = 0; i < d->init_array_count; ++i) {
        const uint64_t slot = m.bias + d->init_array + 8 * i;
        const uint64_t fn = detail::rd64(slot);
        if (fn == 0 || fn == ~0ull) continue;  // empty entries (FreeBSD rtld skips 0 and -1)
        GuestFn<void(int, uint64_t, uint64_t)>{fn}(0, 0, 0);
    }
    if (result) *result = r;
    logv("started %s: module_start result %d", d->file_name, r);
    return LDR_OK;
}

int stopLocked(Module& m, size_t args, uint64_t argp, int* result) {
    const ldr_module_desc* d = m.desc;
    int r = 0;
    if (m.started) {
        for (uint64_t i = d->fini_array_count; i-- > 0;) {
            const uint64_t fn = detail::rd64(m.bias + d->fini_array + 8 * i);
            if (fn == 0 || fn == ~0ull) continue;
            GuestFn<void()>{fn}();
        }
        if (d->fini) r = GuestFn<int(uint64_t, uint64_t, uint64_t)>{m.bias + d->fini}(args, argp, 0);
        m.started = false;
    }
    if (result) *result = r;
    return LDR_OK;
}

}  // namespace


}  // namespace ldr

using namespace ldr;

extern "C" {

void ldr_set_bind_observer(ldr_bind_observer fn, void* user) {
    std::lock_guard lk(G().loadLock);
    G().bindObserver = fn;
    G().bindObserverUser = user;
}

void ldr_set_missing_import_policy(int policy) {
    std::lock_guard lk(G().loadLock);
    G().missingPolicy = policy == LDR_MISSING_FAIL ? LDR_MISSING_FAIL : LDR_MISSING_THUNK;
}

int ldr_reserve_executable_tls(const ldr_module_desc* exe) {
    std::lock_guard lk(G().loadLock);
    if (!exe || !exe->is_executable) return setError(LDR_EINVAL, "ldr_reserve_executable_tls: not an executable descriptor");
    return tlsReserveExecutable(exe);
}

int ldr_load_descriptor(const ldr_module_desc* desc) {
    std::lock_guard lk(G().loadLock);
    return loadDescLocked(desc, nullptr);
}

int ldr_load_dylib(const char* path) {
    std::lock_guard lk(G().loadLock);
    if (!path) return setError(LDR_EINVAL, "null path");
    return loadDylibLocked(path);
}

int ldr_set_module_directory(const char* dir) {
    std::lock_guard lk(G().loadLock);
    if (!dir) return setError(LDR_EINVAL, "null directory");
    G().moduleDir = dir;
    return LDR_OK;
}

int ldr_load_with_dependencies(const char* file) {
    std::lock_guard lk(G().loadLock);
    if (!file) return setError(LDR_EINVAL, "null module name");
    std::set<std::string> visiting;
    return loadWithDepsLocked(baseName(file), visiting);
}

int ldr_start_module(int handle, size_t args, uint64_t argp, int* start_result) {
    std::lock_guard lk(G().loadLock);
    Module* m = findModule(handle);
    if (!m) return setError(LDR_ESRCH, "no module with handle %d", handle);
    return startLocked(*m, args, argp, start_result);
}

int ldr_start_all(void) {
    std::lock_guard lk(G().loadLock);
    // load order is dependency order (ldr_load_with_dependencies loads dependencies first)
    std::vector<Module*> order;
    for (auto& m : G().modules)
        if (!m->desc->is_executable && !m->started) order.push_back(m.get());
    int first = 0;
    for (Module* m : order) {
        int r = 0;
        startLocked(*m, 0, 0, &r);
        if (r && !first) first = r;
    }
    return first;
}

int ldr_stop_module(int handle, size_t args, uint64_t argp, int* stop_result) {
    std::lock_guard lk(G().loadLock);
    Module* m = findModule(handle);
    if (!m) return setError(LDR_ESRCH, "no module with handle %d", handle);
    return stopLocked(*m, args, argp, stop_result);
}

void ldr_run_entry(int handle, int argc, const char* const* argv, uint64_t exit_handler) {
    Module* m;
    {
        std::lock_guard lk(G().loadLock);
        m = findModule(handle);
    }
    if (!m || !m->desc->entry) detail::fatal("ldr_run_entry: module %d has no entry point", handle);
    rt_guest_state* c = RequireState("ldr_run_entry");
    // EntryParams {int argc; uint32 pad; const char* argv[argc + 1]} and the strings, on the guest stack
    uint64_t sp = c->gpr[RT_GS_RSP];
    std::vector<uint64_t> ptrs;
    for (int i = 0; i < argc; ++i) {
        const size_t n = std::strlen(argv[i]) + 1;
        sp -= n;
        std::memcpy(reinterpret_cast<void*>(sp), argv[i], n);
        ptrs.push_back(sp);
    }
    sp &= ~uint64_t(15);
    sp -= 8 + 8 * (uint64_t(argc) + 1);
    sp &= ~uint64_t(15);
    const uint64_t params = sp;
    const uint32_t ac[2] = {uint32_t(argc), 0};
    std::memcpy(reinterpret_cast<void*>(params), ac, 8);
    for (int i = 0; i < argc; ++i) detail::wr64(params + 8 + 8 * uint64_t(i), ptrs[size_t(i)]);
    detail::wr64(params + 8 + 8 * uint64_t(argc), 0);
    c->gpr[RT_GS_RSP] = sp;
    GuestFn<void(uint64_t, uint64_t)>{m->bias + m->desc->entry}(params, exit_handler);
    detail::fatal("the entry point of %s returned (the PS5 entry never returns; it calls exit)", m->desc->file_name);
}

int ldr_module_info_get(int handle, ldr_module_info* out) {
    std::lock_guard lk(G().loadLock);
    Module* m = findModule(handle);
    if (!m || !out) return setError(LDR_ESRCH, "no module with handle %d", handle);
    const ldr_module_desc* d = m->desc;
    *out = ldr_module_info{m->handle, d->name, d->file_name, m->bias, m->bias + d->image_low, m->bias + d->image_high,
                           d->entry ? m->bias + d->entry : 0, d->eh_frame_hdr ? m->bias + d->eh_frame_hdr : 0, m->tlsIndex, m->tlsOffset,
                           m->started ? 1u : 0u, d};
    return LDR_OK;
}

int ldr_module_for_address(uint64_t va) {
    std::shared_lock lk(G().tableLock);
    const Module* m = moduleForLocked(va);
    return m ? m->handle : setError(LDR_ENOENT, "0x%llx is not in a loaded module", (unsigned long long)va);
}

int ldr_module_by_name(const char* name) {
    std::lock_guard lk(G().loadLock);
    if (!name) return setError(LDR_EINVAL, "null name");
    const std::string b = baseName(name);
    for (auto& m : G().modules)
        if (b == m->desc->file_name || std::strcmp(name, m->desc->name) == 0) return m->handle;
    return setError(LDR_ENOENT, "module %s is not loaded", name);
}

size_t ldr_module_list(int* handles, size_t cap) {
    std::lock_guard lk(G().loadLock);
    size_t n = 0;
    for (auto& m : G().modules) {
        if (handles && n < cap) handles[n] = m->handle;
        ++n;
    }
    return n;
}

const void* ldr_process_param(size_t* size) {
    std::lock_guard lk(G().loadLock);
    for (const auto& m : G().modules) {
        const ldr_module_desc* d = m->desc;
        if (!d->is_executable) continue;
        if (d->proc_param_size == 0) {
            if (size) *size = 0;
            setError(LDR_ENOENT, "%s has no PT_SCE_PROCPARAM segment", d->file_name);
            return nullptr;
        }
        if (size) *size = static_cast<size_t>(d->proc_param_size);
        return reinterpret_cast<const void*>(m->bias + d->proc_param);
    }
    if (size) *size = 0;
    setError(LDR_ENOENT, "the executable is not loaded (no PT_SCE_PROCPARAM available)");
    return nullptr;
}

uint64_t ldr_guest_image_segment_bytes(void) {
    std::lock_guard lk(G().loadLock);
    uint64_t total = 0;
    for (const auto& m : G().modules) {
        const auto* d = m->desc;
        if (d->image_high < d->image_low || total > UINT64_MAX - (d->image_high - d->image_low)) {
            setError(LDR_EBADMOD, "%s: guest image byte count overflow", d->file_name ? d->file_name : "?");
            return 0;
        }
        total += d->image_high - d->image_low;
    }
    return total;
}

int ldr_module_symbol(int handle, const char* name, uint64_t* va) {
    std::lock_guard lk(G().loadLock);
    if (!name || !va) return setError(LDR_EINVAL, "null argument");
    auto search = [&](const Module& m, const std::string& key) -> bool {
        const ldr_module_desc* d = m.desc;
        for (uint32_t i = 0; i < d->export_count; ++i)
            if (key == d->exports[i].nid && d->exports[i].type != 6) { *va = m.bias + d->exports[i].value; return true; }
        return false;
    };
    // AnyPS5 dlsym semantics (DynamicLoader.cpp FindSymbol): the name as given (already a NID), then its NID
    const std::string keys[2] = {name, nid::compute(name)};
    for (const auto& key : keys) {
        if (handle == 0) {
            for (auto& m : G().modules)
                if (search(*m, key)) return LDR_OK;
        } else if (Module* m = findModule(handle)) {
            if (search(*m, key)) return LDR_OK;
        } else {
            return setError(LDR_ESRCH, "no module with handle %d", handle);
        }
    }
    return setError(LDR_ENOENT, "symbol %s not exported by %s", name, handle ? "that module" : "any loaded module");
}

// APS5_LDR_LOAD_DUMP (diagnostic, off by default): on every sceKernelLoadStartModule, hex-dump the 64 bytes at the
// guest path pointer (what follows its NUL shows whether a formatted path was truncated or never completed) and
// each "<module file>:<link offset>:<bytes>" entry of the comma-separated value from that loaded module's image
// (e.g. APS5_LDR_LOAD_DUMP=eboot.bin:0x1c8645f:48 for SoS's "%s/Modules/Il2CppUserAssemblies.prx" literal).
static void dumpBytes(const char* what, const uint8_t* p, size_t n) {
    char hex[3 * 64 + 1] = {}, asc[64 + 1] = {};
    n = n > 64 ? 64 : n;
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(hex + 3 * i, 4, "%02x ", p[i]);
        asc[i] = (p[i] >= 0x20 && p[i] < 0x7f) ? static_cast<char>(p[i]) : '.';
    }
    std::fprintf(stderr, "ldr: load-dump %s @%p: %s|%s|\n", what, static_cast<const void*>(p), hex, asc);
}
static void loadDump(const char* guest_path) {
    const char* spec = std::getenv("APS5_LDR_LOAD_DUMP");
    if (!spec || !*spec) return;
    if (guest_path) dumpBytes("path", reinterpret_cast<const uint8_t*>(guest_path), 64);
    std::string all(spec);
    size_t pos = 0;
    while (pos < all.size()) {
        size_t end = all.find(',', pos);
        if (end == std::string::npos) end = all.size();
        const std::string item = all.substr(pos, end - pos);
        pos = end + 1;
        const size_t c1 = item.find(':'), c2 = item.rfind(':');
        if (c1 == std::string::npos || c2 == c1) continue;
        const std::string file = item.substr(0, c1);
        const uint64_t off = std::strtoull(item.substr(c1 + 1, c2 - c1 - 1).c_str(), nullptr, 0);
        const size_t len = std::strtoull(item.substr(c2 + 1).c_str(), nullptr, 0);
        for (auto& m : G().modules)
            if (sameModuleFile(file, m->desc->file_name) && m->bias + off + len <= m->hi)
                dumpBytes(item.c_str(), reinterpret_cast<const uint8_t*>(m->bias + off), len);
    }
}

int ldr_dynlib_load_start(const char* guest_path, size_t args, uint64_t argp, int* start_result) {
    std::lock_guard lk(G().loadLock);
    loadDump(guest_path);
    if (!guest_path || !*guest_path) return setError(LDR_EINVAL, "empty module path");
    const std::string file = baseName(guest_path);
    for (auto& m : G().modules)
        if (sameModuleFile(file, m->desc->file_name)) {
            ++m->refs;
            if (start_result) *start_result = 0;
            return m->handle;
        }
    std::set<std::string> visiting;
    const int h = loadWithDepsLocked(file, visiting);
    if (h < 0) return h;
    // dependencies loaded on the way are started first (load order), then the module itself
    for (auto& m : G().modules)
        if (!m->desc->is_executable && !m->started && m->handle != h) startLocked(*m, 0, 0, nullptr);
    Module* m = findModule(h);
    startLocked(*m, args, argp, start_result);
    return h;
}

int ldr_dynlib_dlsym(int handle, const char* symbol, uint64_t* va) { return ldr_module_symbol(handle, symbol, va); }

int ldr_dynlib_stop_unload(int handle, size_t args, uint64_t argp, int* stop_result) {
    std::lock_guard lk(G().loadLock);
    Module* m = findModule(handle);
    if (!m) return setError(LDR_ESRCH, "no module with handle %d", handle);
    if (m->desc->is_executable) return setError(LDR_EBUSY, "the executable cannot be unloaded");
    // another loaded module's GOT / data points into this image: stopping and unmapping it would leave those imports
    // dangling (review PX-LOADER M3); refused, the module stays loaded and started
    if (m->refs <= 1 && m->dependents > 0)
        return setError(LDR_EBUSY, "%s is still imported by %d loaded module(s); not unloaded", m->desc->file_name, m->dependents);
    if (--m->refs > 0) { if (stop_result) *stop_result = 0; return LDR_OK; }
    stopLocked(*m, args, argp, stop_result);
    unloadLocked(m);
    return LDR_OK;
}

}  // extern "C"
