// ps5link — build-time linker: PS5 eboot/sprx -> arm64 Mach-O dylib + guest-image table.
//
//   ps5link <input.elf> --out-dir DIR [--manifest prx_manifest.tsv] [--guest other.prx]... [--guest-dir sce_module]...
//           [--recompc PATH] [--recomp-c EXISTING.c] [--cc "clang -target arm64-apple-macos26"] [--runtime-dir DIR]
//           [--shim DIR] [--jobs N] [--opt -O2] [--tso 1] [--report FILE] [--no-compile]
//           [--allow-missing] [--nid-names FILE] [--extra-cflag FLAG]...
//
// Steps:
//   1. read the PS5 image (src/ps5elf): segments, symbols, relocations, NID imports/exports, TLS,
//      lifecycle arrays, module/library tables; PS5 (flags-0 dynlib PT_LOAD) and PS4 (PT_SCE_DYNLIBDATA) layouts;
//      a plaintext fake-signed SELF is unwrapped in memory, an encrypted/compressed/PS5-format SELF is refused;
//   2. run recompc on it (code discovery + lift to C). recompc refuses any instruction it cannot lift,
//      so a failure here is a build failure with its diagnostics, never a partial translation;
//   3. emit the module glue: the guest image (segment bytes), the raw relocation records, symbol/import/
//      export tables, one named abort thunk per import missing at build time, the function table forward
//      declarations, and `ldr_module_descriptor`;
//   4. compile the lifted C + glue + module shim to an arm64 Mach-O dylib (or stop at --no-compile);
//   5. write the build report: imports by status, missing ones by name, placement and TLS facts.
//
// Nothing here executes guest code. The dylib's guest segment bytes are data in __DATA (never executable).
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../common/nid.hpp"
#include "../ps5elf/Ps5Elf.hpp"
#include "Imports.hpp"
#include "Manifest.hpp"
#include "Normalize.hpp"
#include "ldr/module_abi.h"

using namespace ldr;
using namespace ldr::elf;

namespace {

struct Opts {
    std::string in, outDir, manifest, recompc = "recompc", recompC, cc, runtimeDir, shimDir, report, nidNames;
    std::vector<std::string> guests, extraCflags, seeds, linkFlags;
    std::string sharedDir;  // shared (guest_state.h, included by recomp_rt.h)
    int jobs = 0;
    std::string opt = "-O2", tso = "1";
    bool compile = true, allowMissing = true, verbose = false, ehSeeds = true;
};

[[noreturn]] void die(const std::string& msg) {
    std::cerr << "ps5link: " << msg << "\n";
    std::exit(2);
}

std::string shellQuote(const std::string& s) {
    std::string o = "'";
    for (char c : s) {
        if (c == '\'') o += "'\\''";
        else o += c;
    }
    return o + "'";
}

int run(const std::string& cmd, bool verbose) {
    if (verbose) std::cerr << "ps5link: + " << cmd << "\n";
    const int rc = std::system(cmd.c_str());
    if (rc == -1) die("cannot run: " + cmd);
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : 128 + WTERMSIG(rc);
}

std::string baseName(std::string s) {
    auto k = s.find_last_of('/');
    return k == std::string::npos ? s : s.substr(k + 1);
}

std::string cIdent(const std::string& s) {
    std::string o;
    for (char c : s) o += (isalnum((unsigned char)c) || c == '_') ? c : '_';
    if (o.empty() || isdigit((unsigned char)o[0])) o = "_" + o;
    return o;
}

std::string cString(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c >= 0x20 && c < 0x7f) o += char(c);
        else { char b[8]; std::snprintf(b, sizeof b, "\\x%02x", c); o += b; }
    }
    return o + "\"";
}

void validateRecompC(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0)
        die("--recomp-c must name a non-empty regular file: " + path);
    std::ifstream in(path, std::ios::binary);
    if (!in) die("cannot read --recomp-c " + path);
    std::string tail, chunk(64 * 1024, '\0');
    bool hasTable = false, hasCount = false;
    while (in.read(chunk.data(), std::streamsize(chunk.size())) || in.gcount()) {
        std::string data = tail + chunk.substr(0, static_cast<size_t>(in.gcount()));
        hasTable = hasTable || data.find("const RecompEntry recomp_table") != std::string::npos;
        hasCount = hasCount || data.find("const uint64_t recomp_table_count") != std::string::npos;
        if (hasTable && hasCount) return;
        tail = data.substr(data.size() > 64 ? data.size() - 64 : 0);
    }
    die("--recomp-c does not look like a complete recompc translation (missing generated table declarations): " + path);
}

// FNV-1a over the input file plus the recompc identity: goes into the descriptor for diagnostics.
std::string buildId(const std::vector<uint8_t>& bytes, const std::string& extra) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001b3ull; }
    };
    mix(bytes.data(), bytes.size());
    mix(reinterpret_cast<const uint8_t*>(extra.data()), extra.size());
    char b[32];
    std::snprintf(b, sizeof b, "%016llx", (unsigned long long)h);
    return b;
}

void writeBlob(const std::string& path, const uint8_t* p, size_t n) {
    std::ofstream o(path, std::ios::binary);
    o.write(reinterpret_cast<const char*>(p), std::streamsize(n));
    if (!o) die("cannot write " + path);
}

}  // namespace

int main(int argc, char** argv) {
    Opts o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&] { if (i + 1 >= argc) die("missing value for " + a); return std::string(argv[++i]); };
        if (a == "--out-dir") o.outDir = next();
        else if (a == "--manifest") o.manifest = next();
        else if (a == "--guest") o.guests.push_back(next());
        else if (a == "--guest-dir") {  // every *.prx / *.sprx of a directory (the game's sce_module/), sorted
            const std::string dir = next();
            std::vector<std::string> found;
            if (DIR* dp = ::opendir(dir.c_str())) {
                while (dirent* de = ::readdir(dp)) {
                    const std::string n = de->d_name;
                    auto ends = [&](const char* x) { const size_t k = std::strlen(x); return n.size() > k && n.compare(n.size() - k, k, x) == 0; };
                    if (ends(".prx") || ends(".sprx")) found.push_back(dir + "/" + n);
                }
                ::closedir(dp);
            } else {
                die("cannot read --guest-dir " + dir);
            }
            std::sort(found.begin(), found.end());
            o.guests.insert(o.guests.end(), found.begin(), found.end());
        }
        else if (a == "--recompc") o.recompc = next();
        else if (a == "--recomp-c") o.recompC = next();
        else if (a == "--cc") o.cc = next();
        else if (a == "--runtime-dir") o.runtimeDir = next();
        else if (a == "--shim") o.shimDir = next();
        else if (a == "--report") o.report = next();
        else if (a == "--nid-names") o.nidNames = next();
        else if (a == "--extra-cflag") o.extraCflags.push_back(next());
        else if (a == "--shared-dir") o.sharedDir = next();
        else if (a == "--link-flag") o.linkFlags.push_back(next());
        else if (a == "--seed") o.seeds.push_back(next());
        else if (a == "--opt") o.opt = next();
        else if (a == "--tso") o.tso = next();
        else if (a == "--jobs") o.jobs = std::atoi(next().c_str());
        else if (a == "--no-compile") o.compile = false;
        else if (a == "--no-eh-seeds") o.ehSeeds = false;
        else if (a == "--fail-on-missing") o.allowMissing = false;
        else if (a == "-v" || a == "--verbose") o.verbose = true;
        else if (a == "-h" || a == "--help") {
            std::cout << "usage: ps5link <input.elf> --out-dir DIR [--manifest FILE] [--guest MODULE]... [--guest-dir DIR]...\n"
                         "                [--recompc PATH] [--recomp-c EXISTING.c] [--cc CMD] [--runtime-dir DIR] [--shared-dir DIR] [--shim DIR] [--link-flag F]...\n"
                         "                [--opt -O2] [--tso 0|1] [--report FILE] [--no-compile] [--fail-on-missing]\n";
            return 0;
        } else if (a.size() && a[0] == '-') die("unknown option " + a);
        else if (o.in.empty()) o.in = a;
        else die("more than one input file");
    }
    if (o.in.empty() || o.outDir.empty()) die("need <input.elf> and --out-dir (see --help)");
    if (o.cc.empty()) o.cc = "clang";

    try {
        const Ps5Elf elf = Ps5Elf::load(o.in);
        const std::string file = baseName(o.in);
        const std::string stem = cIdent(file);
        ::mkdir(o.outDir.c_str(), 0775);
        const std::string cFile = o.outDir + "/" + file + ".recomp.c";
        const std::string glueFile = o.outDir + "/" + file + ".glue.c";
        const std::string listing = o.outDir + "/" + file + ".listing.txt";
        const std::string dylib = o.outDir + "/" + file + ".dylib";
        const std::string seedsFile = o.outDir + "/" + file + ".seeds.txt";

        std::map<std::string, std::string> names;
        if (!o.nidNames.empty()) names = loadNidNames(o.nidNames);

        // ---- 2. recompc on the SysV view of the image (src/link/Normalize.hpp) ---------------------
        const NormalizedImage norm = normalizeForRecompc(elf, names, o.ehSeeds);
        const std::string normFile = o.outDir + "/" + file + ".sysv.elf";
        writeBlob(normFile, norm.bytes.data(), norm.bytes.size());
        {
            std::ofstream sf(seedsFile);
            if (!sf) die("cannot write " + seedsFile);
            for (uint64_t a : norm.seeds)
                sf << "0x" << std::hex << a << std::dec << "\n";
            for (const auto& s : o.seeds) sf << s << "\n";
        }
        // C++ landing pads (FDE start, pad): recompc explores each pad as part of its function and makes it an
        // interior entry, so an exception resume (recomp_unwind_land) can dispatch to it.
        const std::string padsFile = o.outDir + "/" + file + ".lpads.txt";
        {
            std::ofstream pf(padsFile);
            if (!pf) die("cannot write " + padsFile);
            for (const auto& [fn, pad] : norm.landingPads) pf << "0x" << std::hex << fn << " 0x" << pad << std::dec << "\n";
        }
        // Protected calls that pass stack arguments: the unwinder pops DW_CFA_GNU_args_size bytes before entering
        // the landing pad, so recompc's post-call non-local-transfer check must add them to the target rsp.
        const std::string csargsFile = o.outDir + "/" + file + ".csargs.txt";
        {
            std::ofstream cf(csargsFile);
            if (!cf) die("cannot write " + csargsFile);
            for (const auto& c : norm.callArgs)
                cf << "0x" << std::hex << c.begin << " 0x" << c.end << " 0x" << c.args << std::dec << "\n";
        }
        std::string recompSource = cFile;
        if (!o.recompC.empty()) {
            validateRecompC(o.recompC);
            recompSource = o.recompC;
            std::cerr << "ps5link: using precompiled translation " << o.recompC << "\n";
        } else {
            const std::string cmd = shellQuote(o.recompc) + " " + shellQuote(normFile) + " -o " + shellQuote(cFile) + " --listing " + shellQuote(listing) +
                " --seeds-file " + shellQuote(seedsFile) + " --landing-pads " + shellQuote(padsFile) + " --call-args " + shellQuote(csargsFile) +
                " 2> " + shellQuote(cFile + ".log");
            const int rc = run(cmd, o.verbose);
            std::ifstream log(cFile + ".log");
            std::cerr << log.rdbuf();
            if (rc != 0) die("recompc failed with status " + std::to_string(rc) + " on " + o.in + " (no partial translation is emitted; see " + cFile + ".log)");
        }

        // ---- 3. classify imports and emit the glue ----------------------------------------------
        std::unique_ptr<Manifest> man;
        if (!o.manifest.empty()) man = std::make_unique<Manifest>(Manifest::load(o.manifest));
        std::vector<Ps5Elf> guestMods;
        GuestExportIndex gx;
        for (const auto& g : o.guests) {
            struct stat a{}, b{};
            if (::stat(g.c_str(), &a) == 0 && ::stat(o.in.c_str(), &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino) continue;  // itself
            guestMods.push_back(Ps5Elf::load(g));
        }
        for (const auto& g : guestMods) gx.add(g);
        auto imports = classifyImports(elf, man.get(), guestMods.empty() ? nullptr : &gx, o.nidNames.empty() ? nullptr : &names);
        std::map<uint32_t, uint32_t> symToImport;  // symbol index -> import index
        for (uint32_t i = 0; i < imports.size(); ++i) symToImport[imports[i].symIndex] = i;
        unsigned missing = 0;
        for (const auto& r : imports)
            if (r.status == ImportStatus::Missing || r.status == ImportStatus::HostNeedsR4) ++missing;

        const std::string bid = buildId(elf.bytes(), o.recompc + o.recompC + o.opt + o.tso);
        std::ostringstream g;
        g << "/* generated by ps5link from " << file << " (build id " << bid << ") — do not edit */\n"
          << "#include \"ldr/module_abi.h\"\n#include \"recomp_rt.h\"\n#include <stdint.h>\n\n"
          << "#if defined(__APPLE__)\n"
          << "#define LDR_GUEST_SECTION \".section __DATA_CONST,__ldrguest\\n\"  /* read-only after dyld, never executable */\n"
          << "#define LDR_ASM_SYM(n) \"_\" n\n#define LDR_ASM_HIDE(n) \".private_extern _\" n \"\\n\"\n"
          << "#else\n"
          << "#define LDR_GUEST_SECTION \".section .data.ldrguest,\\\"aw\\\"\\n\"  /* data segment, never executable */\n"
          << "#define LDR_ASM_SYM(n) n\n#define LDR_ASM_HIDE(n) \".hidden \" n \"\\n\"\n"
          << "#endif\n\n"
          << "extern const ldr_runtime* ldr_module_runtime;\n"
          << "extern ldr_module_desc ldr_module_descriptor;\n"
          << "extern void ldr_missing_import_abort(void* ctx, const ldr_module_desc* m, uint32_t i);\n"
          << "extern const RecompEntry recomp_table[];\nextern const uint64_t recomp_table_count;\nextern uint64_t ldr_module_bias;\n\n";

        // guest segment bytes: one array per PT_LOAD, as data
        const auto loads = elf.loads();
        std::vector<std::string> segBlobs;
        for (size_t i = 0; i < loads.size(); ++i) {
            const auto& s = loads[i];
            const std::string blob = o.outDir + "/" + file + ".seg" + std::to_string(i) + ".bin";
            if (s.filesz) {
                auto p = elf.at(s.vaddr, s.filesz);
                if (!p) die("segment " + std::to_string(i) + " is not file-backed");
                writeBlob(blob, *p, s.filesz);
            }
            segBlobs.push_back(blob);
            if (s.filesz) {
                const std::string sym = "ldr_seg" + std::to_string(i) + "_" + stem;
                g << "__asm__(LDR_GUEST_SECTION \".p2align 4\\n.globl \" LDR_ASM_SYM(\"" << sym << "\") \"\\n\" LDR_ASM_HIDE(\"" << sym
                  << "\") LDR_ASM_SYM(\"" << sym << "\") \":\\n.incbin \" " << cString("\"" + blob + "\"") << " \"\\n.previous\\n\");\n"
                  << "extern const uint8_t " << sym << "[];\n";
            }
        }
        g << "\nstatic const ldr_segment kSegs[] = {\n";
        for (size_t i = 0; i < loads.size(); ++i) {
            const auto& s = loads[i];
            g << "  { " << s.vaddr << "ull, " << s.memsz << "ull, " << s.filesz << "ull, " << s.flags << "u, 0, "
              << (s.filesz ? ("ldr_seg" + std::to_string(i) + "_" + stem) : "0") << " },\n";
        }
        g << "};\n\n";

        // relocations, verbatim (the loader applies them after placement)
        const auto& relas = elf.relocations();
        g << "static const ldr_rela kRelas[] = {\n";
        for (const auto& r : relas)
            g << "  { " << r.offset << "ull, " << ((uint64_t(r.sym) << 32) | r.type) << "ull, " << r.addend << "ll },\n";
        g << "};\n\n";

        // imports + their abort thunks
        for (size_t i = 0; i < imports.size(); ++i) {
            const auto& r = imports[i];
            if (r.status != ImportStatus::Missing && r.status != ImportStatus::HostNeedsR4) continue;
            g << "/* MISSING at build time: " << r.library << "/" << r.nid << (r.name.empty() ? "" : " " + r.name)
              << (r.note.empty() ? "" : "  [" + r.note + "]") << " */\n"
              << "static void ldr_missing_" << i << "_" << stem << "(void* c) { ldr_missing_import_abort(c, &ldr_module_descriptor, "
              << i << "u); }\n";
        }
        if (!imports.empty()) {
            g << "\nstatic const ldr_import kImports[] = {\n";
            for (size_t i = 0; i < imports.size(); ++i) {
                const auto& r = imports[i];
                const bool miss = r.status == ImportStatus::Missing || r.status == ImportStatus::HostNeedsR4;
                const char* st = miss ? "LDR_IMPORT_MISSING"
                                      : r.status == ImportStatus::Guest ? "LDR_IMPORT_GUEST"
                                                                        : (man ? "LDR_IMPORT_HOST" : "LDR_IMPORT_UNCHECKED");
                g << "  { " << cString(r.nid) << ", " << cString(r.library) << ", " << cString(r.module) << ", "
                  << (r.name.empty() ? "0" : cString(r.name)) << ", " << unsigned(r.symType) << "u, " << st << ", "
                  << (miss ? ("ldr_missing_" + std::to_string(i) + "_" + stem) : "0") << " },\n";
            }
            g << "};\n";
        }

        // symbols (index-compatible with the relocation symbol indices) and exports
        const auto& syms = elf.symbols();
        std::vector<uint32_t> symToExport(syms.size(), 0xffffffffu);
        std::ostringstream ex;
        uint32_t nex = 0;
        for (uint32_t i = 1; i < syms.size(); ++i) {
            const auto& s = syms[i];
            if (!s.defined() || (s.bind != 1 && s.bind != 2) || s.nid.empty()) continue;
            symToExport[i] = nex++;
            ex << "  { " << cString(s.nid) << ", " << cString(s.library.empty() ? elf.moduleName() : s.library) << ", " << s.value << "ull, "
               << s.size << "ull, " << unsigned(s.type) << ", " << unsigned(s.bind) << ", 0 },\n";
        }
        g << "\nstatic const ldr_symbol kSyms[] = {\n";
        for (uint32_t i = 0; i < syms.size(); ++i) {
            const auto& s = syms[i];
            auto it = symToImport.find(i);
            g << "  { " << cString(s.nid) << ", " << s.value << "ull, " << s.size << "ull, " << unsigned(s.type) << ", " << unsigned(s.bind) << ", "
              << s.shndx << "u, " << (it == symToImport.end() ? "0xffffffffu" : std::to_string(it->second) + "u") << ", "
              << (symToExport[i] == 0xffffffffu ? "0xffffffffu" : std::to_string(symToExport[i]) + "u") << " },\n";
        }
        g << "};\n\n";
        if (nex) g << "static const ldr_export kExports[] = {\n" << ex.str() << "};\n\n";
        std::vector<std::string> needed;
        for (const auto& m : elf.neededModules()) needed.push_back(m.name + ".prx");
        for (const auto& n : elf.neededSonames())
            if (std::find(needed.begin(), needed.end(), n) == needed.end()) needed.push_back(n);
        if (!needed.empty()) {
            g << "static const char* const kNeeded[] = {";
            for (const auto& n : needed) g << cString(n) << ", ";
            g << "};\n\n";
        }

        const auto& t = elf.tls();
        uint64_t imgAlign = 0x4000;
        for (const auto& s : loads) imgAlign = std::max(imgAlign, s.align);
        g << "__attribute__((visibility(\"default\"))) ldr_module_desc ldr_module_descriptor = {\n"
          << "  LDR_MODULE_ABI_VERSION, (uint32_t)sizeof(RecompCtx),\n"
          << "  " << cString(elf.moduleName()) << ", " << cString(file) << ",\n"
          << "  " << (elf.kind() == FileKind::Executable ? 1 : 0) << "u, " << elf.type() << "u,\n"
          << "  " << elf.entry() << "ull, " << elf.init() << "ull, " << elf.fini() << "ull,\n"
          << "  " << elf.initArray().vaddr << "ull, " << elf.initArray().count << "ull,\n"
          << "  " << elf.finiArray().vaddr << "ull, " << elf.finiArray().count << "ull,\n"
          << "  " << elf.preinitArray().vaddr << "ull, " << elf.preinitArray().count << "ull,\n"
          << "  " << elf.imageLow() << "ull, " << elf.imageHigh() << "ull, " << imgAlign << "ull,\n"
          << "  " << (elf.ehFrameHdr() ? *elf.ehFrameHdr() : 0) << "ull,\n"
          << "  kSegs, " << loads.size() << "u,\n"
          << "  " << relas.size() << "u, " << (relas.empty() ? "0" : "kRelas") << ",\n"
          << "  kSyms, " << syms.size() << "u,\n"
          << "  " << imports.size() << "u, " << (imports.empty() ? "0" : "kImports") << ",\n"
          << "  " << (nex ? "kExports" : "0") << ", " << nex << "u,\n"
          << "  " << needed.size() << "u, " << (needed.empty() ? "0" : "kNeeded") << ",\n"
          << "  { " << (t.present ? 1 : 0) << "ull, " << t.vaddr << "ull, " << t.filesz << "ull, " << t.memsz << "ull, " << (t.align ? t.align : 1)
          << "ull },\n"
          << "  (const ldr_fn_entry*)recomp_table, 0,\n"
          << "  &ldr_module_bias, &ldr_module_runtime,\n"
          << "  " << cString(bid) << ",\n"
          << "  " << elf.procParam().vaddr << "ull, " << elf.procParam().size << "ull,\n"
          << "  " << elf.moduleParam().vaddr << "ull, " << elf.moduleParam().size << "ull,\n};\n"
          << "/* recomp_table_count lives in the lifted TU (not a constant expression here): a constructor fills\n"
          << "   it in at dlopen, before the loader reads the descriptor. */\n"
          << "__attribute__((constructor)) static void ldr_fill_count_" << stem << "(void) {\n"
          << "  ldr_module_descriptor.function_count = recomp_table_count;\n}\n";
        const std::string glue = g.str();
        {
            std::ofstream gf(glueFile);
            gf << glue;
            if (!gf) die("cannot write " + glueFile);
        }

        // ---- 5. report --------------------------------------------------------------------------
        std::ostringstream rep;
        rep << "# ps5link build report\n"
            << "input: " << o.in << "\nmodule: " << elf.moduleName() << "\nbuild-id: " << bid << "\n"
            << "type: 0x" << std::hex << elf.type() << std::dec << (elf.kind() == FileKind::Executable ? " (executable)" : " (module)") << "\n"
            << "image: [0x" << std::hex << elf.imageLow() << ", 0x" << elf.imageHigh() << ") align 0x" << imgAlign << std::dec << ", " << loads.size()
            << " PT_LOADs\n"
            << "relocations: " << relas.size() << "\nsymbols: " << syms.size() << "  exports: " << nex << "  imports: " << imports.size() << "\n";
        if (t.present)
            rep << "tls: vaddr 0x" << std::hex << t.vaddr << " filesz 0x" << t.filesz << " memsz 0x" << t.memsz << " align 0x" << t.align << std::dec << "\n";
        rep << "init: 0x" << std::hex << elf.init() << " fini: 0x" << elf.fini() << std::dec << " init_array " << elf.initArray().count
            << " fini_array " << elf.finiArray().count << " preinit_array " << elf.preinitArray().count << "\n";
        std::map<ImportStatus, unsigned> tally;
        for (const auto& r : imports) tally[r.status]++;
        rep << "\n## imports by status\n";
        for (auto s : {ImportStatus::Host, ImportStatus::HostPartial, ImportStatus::HostNeedsR4, ImportStatus::HostAbort, ImportStatus::Guest,
                       ImportStatus::Missing})
            rep << "  " << statusName(s) << ": " << tally[s] << "\n";
        rep << "\n## imports bound to a named abort thunk (missing at build time)\n";
        for (const auto& r : imports) {
            if (r.status != ImportStatus::Missing && r.status != ImportStatus::HostNeedsR4) continue;
            rep << "  " << r.library << "/" << r.nid << "  " << (r.name.empty() ? "(name unknown)" : r.name) << "  refs=" << r.relocRefs
                << (r.note.empty() ? "" : "  [" + r.note + "]") << "\n";
        }
        if (!missing) rep << "  (none)\n";
        rep << "\n## every import\n";
        for (const auto& r : imports)
            rep << "  " << statusName(r.status) << "\t" << r.library << "\t" << r.nid << "\t" << (r.name.empty() ? "?" : r.name) << "\t" << r.provider
                << (r.note.empty() ? "" : "\t" + r.note) << "\n";
        const std::string reportPath = o.report.empty() ? (o.outDir + "/" + file + ".report.txt") : o.report;
        {
            std::ofstream rf(reportPath);
            rf << rep.str();
        }
        std::cerr << "ps5link: " << file << ": " << imports.size() << " imports (" << tally[ImportStatus::Host] << " host, "
                  << tally[ImportStatus::Guest] << " guest, " << missing << " missing -> abort thunks), " << relas.size() << " relocations, report "
                  << reportPath << "\n";
        if (missing && !o.allowMissing) die("missing imports and --fail-on-missing was given");

        // ---- 4. compile -------------------------------------------------------------------------
        if (!o.compile) return 0;
        if (o.runtimeDir.empty()) die("--runtime-dir (the recompc runtime headers: recomp_rt.h, recomp_simd.c) is required to compile");
        if (o.shimDir.empty()) die("--shim (loader/src/rt, holding module_shim.c) is required to compile");
        if (o.sharedDir.empty()) o.sharedDir = o.runtimeDir + "/../../shared";  // recomp/runtime -> shared
        const std::string inc = " -I" + shellQuote(o.runtimeDir) + " -I" + shellQuote(o.sharedDir) + " -I" + shellQuote(o.shimDir + "/../../include");
        std::string flags = " " + o.opt + " -fPIC -fvisibility=hidden -DRECOMP_TSO=" + o.tso + " -std=c11 -Wno-unused-command-line-argument";
        for (const auto& f : o.extraCflags) flags += " " + f;
        std::string objs;
        auto compileOne = [&](const std::string& src, const std::string& obj) {
            const std::string c = o.cc + flags + inc + " -c " + shellQuote(src) + " -o " + shellQuote(obj);
            if (run(c, o.verbose) != 0) die("compiling " + src + " failed");
            objs += " " + shellQuote(obj);
        };
        compileOne(recompSource, cFile + ".o");
        compileOne(glueFile, glueFile + ".o");
        compileOne(o.shimDir + "/module_shim.c", o.outDir + "/" + file + ".shim.o");
        // no recomp runtime in the module: recomp_* bind to the host process's single runtime (DESIGN.md §2)
        std::string link = o.cc + " -shared -o " + shellQuote(dylib) + objs;
        for (const auto& f : o.linkFlags) link += " " + f;
        if (run(link, o.verbose) != 0) die("linking " + dylib + " failed");
        std::cerr << "ps5link: wrote " << dylib << "\n";
        return 0;
    } catch (const std::exception& ex) {
        die(ex.what());
    }
}
