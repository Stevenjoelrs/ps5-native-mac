// ldr-import-report — list a PS5 binary's imports against what the native PRX port implements.
//
//   ldr-import-report <eboot.bin|module.prx> [--manifest prx_manifest.tsv] [--guest other.prx]...
//                     [--nid-names names.txt] [--format text|tsv|md] [--dump] [--dump-json] [--summary-only]
//   ldr-import-report --imports-json mac/imports.json --manifest prx_manifest.tsv [--module KEY]...
//                     [--nid-names names.txt] [--format text|tsv|md] [--summary-only]
//
// The second form reads the import dump of the real game (mac/imports.json, written by mac/ps5elf.py on the Mac)
// instead of an ELF, and prints the coverage of every module (or the --module keys given): each import classified
// exactly as ps5link classifies it at build time -- a game-shipped guest module of the dump first, by (library,
// NID); then the loader built-ins; then the runtime/prx export registry (tools/ldr/prx_manifest.py output);
// else MISSING (bound to a named abort thunk). Per-module and per-library tables plus totals.
//
// Read-only static analysis of the file (the project run policy allows reading the game's files); nothing is
// executed or loaded into a process. Exit status: 0 always when the file parses (the report is the
// product), 1 on a parse error. --fail-on-missing makes MISSING imports exit 3 (for CI gates).
#include "../link/Imports.hpp"
#include "../link/Manifest.hpp"
#include "../ps5elf/Ps5Elf.hpp"
#include "Json.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <map>
#include <set>
#include <tuple>
#include <memory>
#include <string>
#include <vector>

using namespace ldr;

static void usage() {
    std::cerr << "usage: ldr-import-report <elf> [--manifest FILE] [--guest MODULE.prx]... [--nid-names FILE]\n"
                 "                         [--format text|tsv|md] [--dump] [--dump-json] [--summary-only] [--fail-on-missing]\n"
                 "       ldr-import-report --imports-json mac/imports.json [--manifest FILE] [--module KEY]... [--nid-names FILE]\n"
                 "                         [--format text|tsv|md] [--summary-only] [--fail-on-missing]\n";
}

static const char* typeName(uint8_t t) {
    switch (t) { case 0: return "notype"; case 1: return "data"; case 2: return "func"; case 6: return "tls"; default: return "?"; }
}

static std::string jstr(const std::string& v) {
    std::string o = "\"";
    for (unsigned char c : v) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += char(c);
    }
    return o + "\"";
}

// The structure mac/ps5elf.py prints for the same file (keys it shares), so the two parsers can be compared
// (tests/unit/check_ps5elf_py.py). Libraries: ids/versions/names; imports per library as (nid, module, type);
// export counts per library; relocation and symbol counts.
static void dumpJson(const elf::Ps5Elf& e) {
    auto libs = [](const std::vector<elf::LibRef>& v) {
        std::string o = "[";
        for (size_t i = 0; i < v.size(); ++i)
            o += (i ? "," : "") + std::string("{\"id\":") + std::to_string(v[i].id) + ",\"ver_major\":" + std::to_string(v[i].version >> 8) +
                 ",\"ver_minor\":" + std::to_string(v[i].version & 0xff) + ",\"name\":" + jstr(v[i].name) + "}";
        return o + "]";
    };
    std::map<std::string, std::set<std::tuple<std::string, std::string, int>>> imports;
    std::map<std::string, unsigned> exports;
    for (size_t i = 1; i < e.symbols().size(); ++i) {
        const auto& s = e.symbols()[i];
        if (!s.libId) continue;
        if (!s.defined()) imports[s.library].insert({s.nid, s.module, s.type});
        else exports[s.library]++;
    }
    std::printf("{\"e_type\":\"0x%x\",\"entry\":%llu,\"self\":%s,\"ps5_layout\":%s,", e.type(), (unsigned long long)e.entry(),
                e.wasSelf() ? "true" : "false", e.ps5DynLayout() ? "true" : "false");
    std::printf("\"module_info\":%s,\"needed_modules\":%s,\"import_libraries\":%s,\"export_libraries\":%s,", libs(e.modulesSelf()).c_str(),
                libs(e.neededModules()).c_str(), libs(e.importLibs()).c_str(), libs(e.exportLibs()).c_str());
    std::printf("\"needed_so\":[");
    for (size_t i = 0; i < e.neededSonames().size(); ++i) std::printf("%s%s", i ? "," : "", jstr(e.neededSonames()[i]).c_str());
    std::printf("],\"relocations\":%zu,\"symbols\":%zu,\"imports\":{", e.relocations().size(), e.symbols().empty() ? 0 : e.symbols().size() - 1);
    bool first = true;
    for (const auto& [lib, set] : imports) {
        std::printf("%s%s:[", first ? "" : ",", jstr(lib).c_str());
        first = false;
        bool f2 = true;
        for (const auto& [nid, mod, type] : set) {
            std::printf("%s{\"nid\":%s,\"module\":%s,\"type\":%d}", f2 ? "" : ",", jstr(nid).c_str(), jstr(mod).c_str(), type);
            f2 = false;
        }
        std::printf("]");
    }
    std::printf("},\"export_counts\":{");
    first = true;
    for (const auto& [lib, n] : exports) { std::printf("%s%s:%u", first ? "" : ",", jstr(lib).c_str(), n); first = false; }
    std::printf("},\"loads\":%zu,\"dynlib_segments\":%zu,\"tls\":%s,\"proc_param\":%llu,\"module_param\":%llu}\n", e.loads().size(),
                e.dynlibSegments().size(), e.tls().present ? "true" : "false", (unsigned long long)e.procParam().size,
                (unsigned long long)e.moduleParam().size);
}

static void dump(const elf::Ps5Elf& e) {
    std::printf("file %s\n  e_type 0x%x (%s) osabi %u entry 0x%llx\n", e.path().c_str(), e.type(),
                e.kind() == elf::FileKind::Executable ? "executable" : "module", e.osabi(), (unsigned long long)e.entry());
    for (const auto& s : e.segments())
        std::printf("  phdr type 0x%08x flags %c%c%c off 0x%llx vaddr 0x%llx filesz 0x%llx memsz 0x%llx align 0x%llx\n", s.type,
                    s.flags & 4 ? 'R' : '-', s.flags & 2 ? 'W' : '-', s.flags & 1 ? 'X' : '-', (unsigned long long)s.offset,
                    (unsigned long long)s.vaddr, (unsigned long long)s.filesz, (unsigned long long)s.memsz, (unsigned long long)s.align);
    for (const auto& m : e.modulesSelf()) std::printf("  module-info id %u ver 0x%x %s\n", m.id, m.version, m.name.c_str());
    for (const auto& m : e.exportLibs()) std::printf("  export-lib id %u ver 0x%x %s\n", m.id, m.version, m.name.c_str());
    for (const auto& m : e.neededModules()) std::printf("  needed-module id %u ver 0x%x %s\n", m.id, m.version, m.name.c_str());
    for (const auto& m : e.importLibs()) std::printf("  import-lib id %u ver 0x%x %s\n", m.id, m.version, m.name.c_str());
    for (const auto& n : e.neededSonames()) std::printf("  needed %s\n", n.c_str());
    if (e.tls().present)
        std::printf("  tls vaddr 0x%llx filesz 0x%llx memsz 0x%llx align 0x%llx\n", (unsigned long long)e.tls().vaddr,
                    (unsigned long long)e.tls().filesz, (unsigned long long)e.tls().memsz, (unsigned long long)e.tls().align);
    std::printf("  init 0x%llx fini 0x%llx init_array %llu@0x%llx fini_array %llu@0x%llx preinit_array %llu pltgot 0x%llx\n",
                (unsigned long long)e.init(), (unsigned long long)e.fini(), (unsigned long long)e.initArray().count,
                (unsigned long long)e.initArray().vaddr, (unsigned long long)e.finiArray().count, (unsigned long long)e.finiArray().vaddr,
                (unsigned long long)e.preinitArray().count, (unsigned long long)e.pltgot());
    std::map<uint32_t, unsigned> rc;
    for (const auto& r : e.relocations()) rc[r.type]++;
    for (auto [t, n] : rc) std::printf("  relocs %-20s %u\n", elf::relocName(t), n);
    unsigned def = 0, und = 0;
    for (const auto& s : e.symbols()) (s.defined() ? def : und)++;
    std::printf("  symbols %zu (defined %u, undefined %u)\n", e.symbols().size(), def, und ? und - 1 : 0);
    std::printf("  eh_frame_hdr functions %zu\n", e.ehFrameFunctionStarts().size());
}

static const ImportStatus kOrder[] = {ImportStatus::Host, ImportStatus::HostPartial, ImportStatus::HostNeedsR4, ImportStatus::HostAbort,
                                      ImportStatus::Guest, ImportStatus::Missing};

// Coverage of the game's imports (mac/imports.json) against the manifest; see the header comment.
static int importsJson(const std::string& path, const Manifest* man, const std::map<std::string, std::string>* names,
                       const std::vector<std::string>& only, const std::string& format, bool summaryOnly, bool failOnMissing) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    const json::Value root = json::parse(ss.str());
    if (root.kind != json::Value::Object) throw std::runtime_error(path + ": top level is not an object");
    // every module's exports: candidates for guest-first binding (the game's own sce_module prx and plugins)
    std::map<std::string, GuestExportIndex> exportsOf;  // per exporting module key (so a module never binds to itself)
    for (const auto& [key, mod] : root.items()) {
        std::string modName = key;
        if (const json::Value* mi = mod.get("module_info"); mi && !mi->arr.empty()) modName = mi->arr[0].at("name").s();
        if (const json::Value* ex = mod.get("exports"))
            for (const auto& [lib, list] : ex->items())
                for (const auto& e : list.arr) exportsOf[key].add(e.at("nid").s(), lib, key);
        (void)modName;
    }
    for (const auto& k : only)
        if (!root.get(k)) throw std::runtime_error(path + ": no module '" + k + "'");
    const bool tsv = format == "tsv", md = format == "md";
    const char* cm = tsv ? "# " : "";
    std::map<ImportStatus, unsigned> grand;
    std::map<std::string, std::map<ImportStatus, unsigned>> grandLib;
    unsigned grandN = 0, modules = 0;
    std::set<std::string> missingUnique;
    for (const auto& [key, mod] : root.items()) {
        if (!only.empty() && std::find(only.begin(), only.end(), key) == only.end()) continue;
        ++modules;
        GuestExportIndex gx;
        for (const auto& [k2, idx] : exportsOf)
            if (k2 != key) gx.byNid.insert(idx.byNid.begin(), idx.byNid.end());
        std::vector<ImportRecord> recs;
        if (const json::Value* im = mod.get("imports"))
            for (const auto& [lib, list] : im->items())
                for (const auto& e : list.arr) {
                    ImportRecord r;
                    r.nid = e.at("nid").s();
                    r.library = lib;
                    r.module = e.at("module").s();
                    r.symType = uint8_t(e.at("type").i());
                    classifyImport(r, man, &gx, names);
                    recs.push_back(std::move(r));
                }
        std::sort(recs.begin(), recs.end(), [](const ImportRecord& a, const ImportRecord& b) { return std::tie(a.library, a.nid) < std::tie(b.library, b.nid); });
        std::map<ImportStatus, unsigned> tot;
        std::map<std::string, std::map<ImportStatus, unsigned>> perLib;
        for (const auto& r : recs) {
            tot[r.status]++;
            perLib[r.library][r.status]++;
            grand[r.status]++;
            grandLib[r.library][r.status]++;
            if (r.status == ImportStatus::Missing) missingUnique.insert(r.library + "/" + r.nid);
        }
        grandN += unsigned(recs.size());
        if (md) std::printf("\n### %s\n\n| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |\n|---|---|---|---|---|---|---|---|\n", key.c_str());
        else std::printf("%s== %s: %zu imports", cm, key.c_str(), recs.size());
        if (!md) {
            for (auto s : kOrder) std::printf(", %s %u", statusName(s), tot[s]);
            std::printf("\n");
        }
        for (const auto& [lib, m] : perLib) {
            unsigned n = 0;
            for (auto& [_, c] : m) n += c;
            if (md) {
                std::printf("| %s | %u", lib.c_str(), n);
                for (auto s : kOrder) std::printf(" | %u", m.count(s) ? m.at(s) : 0);
                std::printf(" |\n");
            } else {
                std::printf("%s  %-32s %5u", cm, lib.c_str(), n);
                for (auto s : kOrder) if (m.count(s)) std::printf("  %s %u", statusName(s), m.at(s));
                std::printf("\n");
            }
        }
        if (summaryOnly) continue;
        // detail: everything that is not plainly bridged to a host export or a guest module
        bool head = false;
        for (const auto& r : recs) {
            if (r.status == ImportStatus::Host || r.status == ImportStatus::Guest) continue;
            if (tsv) {
                if (!head) { std::printf("module\tlibrary\tnid\tname\ttype\tstatus\tprovider\tnote\n"); head = true; }
                std::printf("%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", key.c_str(), r.library.c_str(), r.nid.c_str(), r.name.c_str(), typeName(r.symType),
                            statusName(r.status), r.provider.c_str(), r.note.c_str());
            } else if (md) {
                if (!head) { std::printf("\n| library | NID | name | type | status | note |\n|---|---|---|---|---|---|\n"); head = true; }
                std::printf("| %s | `%s` | %s | %s | %s | %s |\n", r.library.c_str(), r.nid.c_str(), r.name.c_str(), typeName(r.symType),
                            statusName(r.status), r.note.c_str());
            } else {
                std::printf("    %-13s %-28s %-11s %-36s %-6s %s\n", statusName(r.status), r.library.c_str(), r.nid.c_str(),
                            r.name.empty() ? "?" : r.name.c_str(), typeName(r.symType), r.note.c_str());
            }
        }
    }
    if (md) std::printf("\n### all modules\n\n| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |\n|---|---|---|---|---|---|---|---|\n");
    for (const auto& [lib, m] : grandLib) {
        if (!md) continue;
        unsigned n = 0;
        for (auto& [_, c] : m) n += c;
        std::printf("| %s | %u", lib.c_str(), n);
        for (auto s : kOrder) std::printf(" | %u", m.count(s) ? m.at(s) : 0);
        std::printf(" |\n");
    }
    std::printf("%s%stotal: %u modules, %u imports", md ? "\n" : "", cm, modules, grandN);
    for (auto s : kOrder) std::printf(", %s %u", statusName(s), grand[s]);
    std::printf(" (%zu distinct MISSING library/NID pairs)\n", missingUnique.size());
    if (!man) std::printf("%snote: no --manifest given; only guest modules and loader built-ins can resolve\n", cm);
    return failOnMissing && grand[ImportStatus::Missing] ? 3 : 0;
}

int main(int argc, char** argv) {
    std::string in, manifestPath, namesPath, format = "text", importsPath;
    std::vector<std::string> onlyModules;
    std::vector<std::string> guests;
    bool doDump = false, doJson = false, summaryOnly = false, failOnMissing = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { if (i + 1 >= argc) { usage(); std::exit(1); } return argv[++i]; };
        if (a == "--manifest") manifestPath = next();
        else if (a == "--guest") guests.push_back(next());
        else if (a == "--nid-names") namesPath = next();
        else if (a == "--format") format = next();
        else if (a == "--dump") doDump = true;
        else if (a == "--dump-json") doJson = true;
        else if (a == "--imports-json") importsPath = next();
        else if (a == "--module") onlyModules.push_back(next());
        else if (a == "--summary-only") summaryOnly = true;
        else if (a == "--fail-on-missing") failOnMissing = true;
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (in.empty()) in = a;
        else { usage(); return 1; }
    }
    if (format != "text" && format != "tsv" && format != "md") { usage(); return 1; }
    if (!importsPath.empty()) {
        if (!in.empty() || !guests.empty() || doDump || doJson) { usage(); return 1; }
        try {
            std::unique_ptr<Manifest> man;
            if (!manifestPath.empty()) man = std::make_unique<Manifest>(Manifest::load(manifestPath));
            std::map<std::string, std::string> names;
            if (!namesPath.empty()) names = loadNidNames(namesPath);
            return importsJson(importsPath, man.get(), namesPath.empty() ? nullptr : &names, onlyModules, format, summaryOnly, failOnMissing);
        } catch (const std::exception& ex) {
            std::cerr << "ldr-import-report: " << ex.what() << "\n";
            return 1;
        }
    }
    if (in.empty()) { usage(); return 1; }
    try {
        const auto e = elf::Ps5Elf::load(in);
        if (doJson) { dumpJson(e); return 0; }
        if (doDump) dump(e);
        std::unique_ptr<Manifest> man;
        if (!manifestPath.empty()) man = std::make_unique<Manifest>(Manifest::load(manifestPath));
        GuestExportIndex gx;
        std::vector<elf::Ps5Elf> gm;
        for (const auto& g : guests) gm.push_back(elf::Ps5Elf::load(g));
        for (const auto& g : gm) gx.add(g);
        std::map<std::string, std::string> names;
        if (!namesPath.empty()) names = loadNidNames(namesPath);
        auto imports = classifyImports(e, man.get(), guests.empty() ? nullptr : &gx, namesPath.empty() ? nullptr : &names);
        std::sort(imports.begin(), imports.end(), [](const ImportRecord& a, const ImportRecord& b) {
            return std::tie(a.library, a.nid) < std::tie(b.library, b.nid);
        });
        std::map<std::string, std::map<ImportStatus, unsigned>> perLib;
        std::map<ImportStatus, unsigned> total;
        for (const auto& r : imports) { perLib[r.library][r.status]++; total[r.status]++; }
        const auto& order = kOrder;
        if (!summaryOnly) {
            if (format == "tsv") std::printf("library\tmodule\tnid\tname\ttype\trefs\tstatus\tprovider\tnote\n");
            if (format == "md") std::printf("| library | module | NID | name | type | refs | status | provider | note |\n|---|---|---|---|---|---|---|---|---|\n");
            for (const auto& r : imports) {
                if (format == "tsv")
                    std::printf("%s\t%s\t%s\t%s\t%s\t%u\t%s\t%s\t%s\n", r.library.c_str(), r.module.c_str(), r.nid.c_str(), r.name.c_str(),
                                typeName(r.symType), r.relocRefs, statusName(r.status), r.provider.c_str(), r.note.c_str());
                else if (format == "md")
                    std::printf("| %s | %s | `%s` | %s | %s | %u | %s | %s | %s |\n", r.library.c_str(), r.module.c_str(), r.nid.c_str(),
                                r.name.empty() ? "" : ("`" + r.name + "`").c_str(), typeName(r.symType), r.relocRefs, statusName(r.status),
                                r.provider.c_str(), r.note.c_str());
                else
                    std::printf("%-14s %-24s %-11s %-40s %-6s refs=%-4u %-13s %s%s\n", statusName(r.status), r.library.c_str(), r.nid.c_str(),
                                r.name.empty() ? "?" : r.name.c_str(), typeName(r.symType), r.relocRefs, r.provider.c_str(),
                                r.note.empty() ? "" : " # ", r.note.c_str());
            }
        }
        std::printf("%ssummary: %zu imports", format == "tsv" ? "# " : "", imports.size());
        for (auto s : order) std::printf(", %s %u", statusName(s), total[s]);
        std::printf("\n");
        for (const auto& [lib, m] : perLib) {
            unsigned n = 0;
            for (auto& [_, c] : m) n += c;
            std::printf("%s  %-32s %5u", format == "tsv" ? "# " : "", lib.empty() ? "(no library id)" : lib.c_str(), n);
            for (auto s : order) if (m.count(s)) std::printf("  %s %u", statusName(s), m.at(s));
            std::printf("\n");
        }
        if (!man) std::printf("%snote: no --manifest given; every import is reported MISSING\n", format == "tsv" ? "# " : "");
        if (failOnMissing && total[ImportStatus::Missing]) return 3;
    } catch (const std::exception& ex) {
        std::cerr << "ldr-import-report: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
