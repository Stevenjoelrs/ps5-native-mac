// Import classification shared by ps5link (build report, import table) and ldr-import-report.
#pragma once
#include "../ps5elf/Ps5Elf.hpp"
#include "Manifest.hpp"

#include <map>
#include <string>
#include <vector>

namespace ldr {

enum class ImportStatus {
    Host,          // a PRX export, bridgeable by the loader's type-deduced thunk
    HostPartial,   // as Host, but the export reaches NotImplemented on some path
    HostAbort,     // the export exists but always aborts (e.g. guest JIT)
    HostNeedsR4,   // the export exists, its signature needs the R-4 thunk generator (struct by value, varargs...)
    Guest,         // exported by another recompiled guest module given to the tool
    Missing,       // nobody provides it: bound to a named abort thunk
};
const char* statusName(ImportStatus s);
// NIDs the loader runtime registers itself (src/rt/Runtime.cpp initLocked): name, or nullptr
const char* loaderBuiltinName(const std::string& nid);

struct ImportRecord {
    uint32_t symIndex = 0;
    std::string nid, library, module, name;  // name: known export name ("" if unknown)
    uint8_t symType = 0;                     // STT_*
    bool weak = false;
    unsigned relocRefs = 0;                  // relocations naming this symbol
    ImportStatus status = ImportStatus::Missing;
    std::string provider;                    // library (host) or module file (guest)
    std::string note;                        // ambiguity / signature notes
};

struct GuestExportIndex {
    // nid -> (library, module file) for every defined global symbol of the given guest modules
    std::multimap<std::string, std::pair<std::string, std::string>> byNid;
    void add(const elf::Ps5Elf& m);
    void add(const std::string& nid, const std::string& library, const std::string& module) { byNid.emplace(nid, std::make_pair(library, module)); }
};

// classify one import whose nid/library/module/symType are set (status, provider, name, note are filled in)
void classifyImport(ImportRecord& r, const Manifest* manifest, const GuestExportIndex* guests,
                    const std::map<std::string, std::string>* nidNames);
std::vector<ImportRecord> classifyImports(const elf::Ps5Elf& elf, const Manifest* manifest, const GuestExportIndex* guests,
                                          const std::map<std::string, std::string>* nidNames);

}  // namespace ldr
