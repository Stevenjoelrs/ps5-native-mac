#include "Imports.hpp"

namespace ldr {

static const char* const kLibcInternal = "libSceLibcInternal";

const char* loaderBuiltinName(const std::string& nid) {
    if (nid == "vNe1w4diLCs") return "__tls_get_addr";
    if (nid == "f7uOxY9mM1U") return "__stack_chk_guard";
    return nullptr;
}

const char* statusName(ImportStatus s) {
    switch (s) {
        case ImportStatus::Host: return "host";
        case ImportStatus::HostPartial: return "host-partial";
        case ImportStatus::HostAbort: return "host-abort";
        case ImportStatus::HostNeedsR4: return "host-needs-R4";
        case ImportStatus::Guest: return "guest";
        case ImportStatus::Missing: return "MISSING";
    }
    return "?";
}

void GuestExportIndex::add(const elf::Ps5Elf& m) {
    for (const auto& s : m.symbols())
        if (s.defined() && (s.bind == 1 || s.bind == 2) && !s.nid.empty()) byNid.emplace(s.nid, std::make_pair(s.library, m.moduleName()));
}

void classifyImport(ImportRecord& r, const Manifest* manifest, const GuestExportIndex* guests,
                    const std::map<std::string, std::string>* nidNames) {
    if (nidNames)
        if (auto it = nidNames->find(r.nid); it != nidNames->end()) r.name = it->second;
    // guest modules first: a module shipped with the game (sce_module/*.prx) overrides an HLE export of the same
    // library, as the PS5 loader binds an import to the module exporting the library it names. The match is by
    // (library, NID): a guest export of the same NID under another library is not this import (the game's prx
    // import libSceLibcInternal NIDs that its libc.prx exports as library libc; those bind to the system library).
    bool done = false;
    if (guests) {
        auto [a, b] = guests->byNid.equal_range(r.nid);
        const std::pair<std::string, std::string>* pick = nullptr;
        int n = 0;
        std::string other;
        for (auto it = a; it != b; ++it) {
            if (!r.library.empty() && it->second.first != r.library) {
                if (other.empty()) other = it->second.second + " (library " + it->second.first + ")";
                continue;
            }
            ++n;
            if (!pick) pick = &it->second;
        }
        if (pick) {
            r.status = ImportStatus::Guest;
            r.provider = pick->second;
            if (n > 1) r.note = "exported by " + std::to_string(n) + " guest modules; the first loaded binds";
            done = true;
        } else if (!other.empty()) {
            r.note = "guest " + other + " exports this NID, not bound: library differs";
        }
    }
    // exports the loader itself provides (src/rt/Runtime.cpp builtins): TLS resolver (ABI_BRIDGE §7) and the
    // stack-protector canary (libkernel data; no prx library defines it)
    if (!done) {
        if (const char* bn = loaderBuiltinName(r.nid)) {
            r.status = ImportStatus::Host;
            r.provider = "ldr (loader built-in)";
            if (r.name.empty()) r.name = bn;
            const bool data = r.nid == "f7uOxY9mM1U";
            if (r.symType != 0 && (r.symType == 2) == data)
                r.note = std::string("kind mismatch: import is ") + (r.symType == 2 ? "func" : "data") + ", built-in is " + (data ? "data" : "func");
            done = true;
        }
    }
    if (!done && manifest) {
        std::string amb;
        if (const ManifestEntry* e = manifest->resolve(r.nid, r.library, &amb)) {
            r.provider = e->library;
            if (r.name.empty()) r.name = e->name;
            if (e->status == "abort") r.status = ImportStatus::HostAbort;
            else if (!e->bridgeable()) { r.status = ImportStatus::HostNeedsR4; r.note += (r.note.empty() ? "" : "; ") + e->bridge; }
            else if (e->status == "partial") r.status = ImportStatus::HostPartial;
            else r.status = ImportStatus::Host;
            if (r.symType == 6) { r.status = ImportStatus::Missing; r.note = "TLS symbol cannot be provided by a host library"; }
            else if ((r.symType == 2) != (e->kind == "func") && r.symType != 0)
                r.note += (r.note.empty() ? "" : "; ") + std::string("kind mismatch: import is ") + (r.symType == 2 ? "func" : "data") + ", export is " + e->kind;
            done = true;
        } else if (!amb.empty()) {
            r.note += (r.note.empty() ? "" : "; ") + amb;
        }
    }
    // AnyPS5 (relinker WindowsEntryStubBuilder.cpp:150-162): a libSceLibcInternal NID the HLE library does not
    // provide is served by the game's own libc.prx (library "libc"). The primary rule stays (library, NID); this is
    // the one documented cross-library fallback, taken only after the HLE miss (review L-0 #4).
    if (!done && guests && r.library == kLibcInternal) {
        auto [a, b] = guests->byNid.equal_range(r.nid);
        for (auto it = a; it != b; ++it)
            if (it->second.first == "libc") {
                r.status = ImportStatus::Guest;
                r.provider = it->second.second;
                r.note = "libSceLibcInternal fallback to the game's libc (AnyPS5); HLE lacks it";
                done = true;
                break;
            }
    }
    if (!done) r.status = ImportStatus::Missing;
}

std::vector<ImportRecord> classifyImports(const elf::Ps5Elf& elf, const Manifest* manifest, const GuestExportIndex* guests,
                                          const std::map<std::string, std::string>* nidNames) {
    std::vector<ImportRecord> out;
    std::map<uint32_t, unsigned> refs;
    for (const auto& r : elf.relocations())
        if (r.sym) refs[r.sym]++;
    const auto& syms = elf.symbols();
    for (uint32_t i = 1; i < syms.size(); ++i) {
        const auto& s = syms[i];
        if (s.defined() || s.raw.empty()) continue;
        ImportRecord r;
        r.symIndex = i;
        r.nid = s.nid;
        r.library = s.library;
        r.module = s.module;
        r.symType = s.type;
        r.weak = s.bind == 2;
        r.relocRefs = refs.count(i) ? refs[i] : 0;
        classifyImport(r, manifest, guests, nidNames);
        out.push_back(std::move(r));
    }
    return out;
}

}  // namespace ldr
