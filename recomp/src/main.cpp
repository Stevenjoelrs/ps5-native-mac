// recompc — x86-64 ELF → C (→ arm64 via clang) AOT recompiler driver.
#include "Cfg.hpp"
#include "Disasm.hpp"
#include "Elf.hpp"
#include "ImageLoader.hpp"
#include "LiftC.hpp"

#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <fstream>
#include <map>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace recomp;

static void usage() {
    std::cerr << "usage: recompc <input.elf> -o <out.c> [--seed 0xADDR]... [--seeds-file FILE]... [--landing-pads FILE] [--call-args FILE] [--listing <file>] [--allow-unsupported]\n"
                 "       recompc <input.elf> --inspect\n"
                 "       recompc <input.elf> --link-inspect [--export-image image.esbak]... [--missing-output file]\n"
                 "  --prefix IDENTIFIER prefixes generated symbols so eboot and PRX outputs can link together.\n"
                 "  Discovers all reachable x86-64 code (entry, symbols, call targets, jump tables,\n"
                 "  address-taken code) and lifts it to C. Exits 2 on any unliftable instruction.\n";
}

int main(int argc, char** argv) {
    std::string in, out, listing;
    std::string symbolPrefix;
    std::vector<uint64_t> seeds;
    std::vector<std::string> seedFiles;
    std::string padsFile;
    std::string callArgsFile;
    bool allowUnsupported = false;  // debugging aid only; never used for shipping builds
    bool inspect = false;
    bool linkInspect = false;
    std::vector<std::string> exportImages;
    std::string missingOutput;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-o" && i + 1 < argc) out = argv[++i];
        else if (a == "--seed" && i + 1 < argc) seeds.push_back(std::strtoull(argv[++i], nullptr, 0));
        else if (a == "--seeds-file" && i + 1 < argc) seedFiles.push_back(argv[++i]);
        else if (a == "--landing-pads" && i + 1 < argc) padsFile = argv[++i];
        else if (a == "--call-args" && i + 1 < argc) callArgsFile = argv[++i];
        else if (a == "--listing" && i + 1 < argc) listing = argv[++i];
        else if (a == "--prefix" && i + 1 < argc) symbolPrefix = argv[++i];
        else if (a == "--allow-unsupported") allowUnsupported = true;
        else if (a == "--inspect") inspect = true;
        else if (a == "--link-inspect") linkInspect = true;
        else if (a == "--export-image" && i + 1 < argc) exportImages.push_back(argv[++i]);
        else if (a == "--missing-output" && i + 1 < argc) missingOutput = argv[++i];
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (in.empty()) in = a;
        else { usage(); return 1; }
    }
    if (in.empty() || ((!inspect && !linkInspect) && out.empty())) { usage(); return 1; }
    for (size_t i = 0; i < symbolPrefix.size(); ++i) {
        const char c = symbolPrefix[i];
        if ((i == 0 && !(std::isalpha(static_cast<unsigned char>(c)) || c == '_')) ||
            (i != 0 && !(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))) {
            std::cerr << "recompc: --prefix must be a valid C identifier prefix\n";
            return 1;
        }
    }
    try {
        for (const auto& path : seedFiles) {
            std::ifstream f(path);
            if (!f) throw std::runtime_error("cannot read seeds file " + path);
            std::string line;
            unsigned lineNo = 0;
            while (std::getline(f, line)) {
                ++lineNo;
                const auto comment = line.find('#');
                if (comment != std::string::npos) line.resize(comment);
                std::istringstream words(line);
                std::string word;
                while (words >> word) {
                    char* end = nullptr;
                    const unsigned long long value = std::strtoull(word.c_str(), &end, 0);
                    if (end == word.c_str() || *end != '\0')
                        throw std::runtime_error("invalid seed '" + word + "' in " + path + ":" + std::to_string(lineNo));
                    seeds.push_back(static_cast<uint64_t>(value));
                }
            }
        }
        ElfFile elf = ElfFile::load(in);
        if (inspect) {
            std::set<std::string> importLibraries;
            for (const auto& item : elf.imports()) importLibraries.insert(item.library);
            std::cout << "type=0x" << std::hex << elf.type() << " machine=" << std::dec << elf.machine()
                      << " entry=0x" << std::hex << elf.entry() << std::dec << " sections=" << elf.sections().size()
                      << " segments=" << elf.segments().size() << " symbols=" << elf.symbols().size()
                      << " imports=" << elf.imports().size() << " import_libraries=" << importLibraries.size()
                      << " exports=" << elf.exports().size()
                      << " relocations=" << elf.relocations().size() << " relocated_words=" << elf.relocatedWords().size()
                      << " dynamic_tags=" << elf.dynamicTags().size() << "\n";
            return 0;
        }
        if (linkInspect) {
            LoadedImage image = LoadedImage::map(elf);
            ImportResolver resolver;
            for (const auto& path : exportImages) {
                ElfFile provider = ElfFile::load(path);
                resolver.registerExports(provider);
            }
            const LinkReport report = image.link(resolver);
            if (!missingOutput.empty()) {
                std::ofstream missing(missingOutput);
                for (const auto& item : report.missing)
                    missing << item.library << '\t' << item.module << '\t' << item.nid << '\n';
            }
            std::cout << "provider_images=" << exportImages.size() << " registered_exports=" << resolver.size()
                      << " mapped_size=" << image.mappedSize() << " relocations=" << elf.relocations().size()
                      << " applied=" << report.applied << " unresolved=" << report.unresolved
                      << " missing_keys=" << report.missing.size() << "\n";
            return 0;
        }
        Disassembler dis;
        Program prog(elf, dis);
        if (!padsFile.empty()) {
            std::ifstream pf(padsFile);
            if (!pf) { std::cerr << "recompc: cannot read --landing-pads " << padsFile << "\n"; return 1; }
            std::map<uint64_t, std::vector<uint64_t>> pads;
            std::string fn, pad;
            size_t n = 0;
            while (pf >> fn >> pad) { pads[std::strtoull(fn.c_str(), nullptr, 0)].push_back(std::strtoull(pad.c_str(), nullptr, 0)); ++n; }
            std::cerr << "recompc: " << n << " landing pads in " << pads.size() << " functions\n";
            prog.setLandingPads(std::move(pads));
        }
        if (!callArgsFile.empty()) {
            std::ifstream cf(callArgsFile);
            if (!cf) { std::cerr << "recompc: cannot read --call-args " << callArgsFile << "\n"; return 1; }
            std::vector<CallSiteArgs> cs;
            std::string b, e, a;
            while (cf >> b >> e >> a) {
                CallSiteArgs c;
                c.begin = std::strtoull(b.c_str(), nullptr, 0);
                c.end = std::strtoull(e.c_str(), nullptr, 0);
                c.args = std::strtoull(a.c_str(), nullptr, 0);
                if (c.end > c.begin && c.args) cs.push_back(c);
            }
            std::cerr << "recompc: " << cs.size() << " call sites with stack arguments\n";
            prog.setCallArgs(std::move(cs));
        }
        prog.discover(seeds);
        for (const auto& w : prog.warnings()) std::cerr << "warning: 0x" << std::hex << w.addr << std::dec << ": " << w.msg << "\n";
        bool failed = false;
        for (const auto& e : prog.errors()) { std::cerr << "error: 0x" << std::hex << e.addr << std::dec << ": " << e.msg << "\n"; failed = true; }
        // Stream the translation straight to a side file (peak RSS: the 5 GB eboot would otherwise be held
        // twice, in an ostringstream and again in code.str()); renamed over `out` only on success.
        const std::string tmpOut = out + ".partial";
        std::ofstream code(tmpOut);
        if (!code) { std::cerr << "cannot write " << tmpOut << "\n"; return 1; }
        LiftOptions liftOptions;
        liftOptions.symbolPrefix = symbolPrefix;
        LiftResult r = liftProgram(prog, code, liftOptions);
        for (const auto& u : r.unsupported) { std::cerr << "error: 0x" << std::hex << u.addr << std::dec << ": " << u.msg << "\n"; failed = true; }
        if (!listing.empty()) {
            std::ofstream L(listing);
            for (const auto& [a, f] : prog.functions()) {
                L << "function " << f.name << " @0x" << std::hex << a << std::dec << " blocks=" << f.blocks.size() << " insns=" << f.insns.size()
                  << " jumptables=" << f.jumpTables.size() << " tailcalls=" << f.tailCalls.size() + f.fallTail.size() << "\n";
                for (const auto& [s, b] : f.blocks) {
                    L << "  block 0x" << std::hex << s << " succs:";
                    for (auto x : b.succs) L << " 0x" << x;
                    L << std::dec << "\n";
                    for (auto ia : b.insnAddrs) L << "    " << std::hex << ia << std::dec << "  " << f.insns.at(ia).text() << "\n";
                }
            }
        }
        std::cerr << "recompc: landing-pad entries " << prog.landingPadAliases() << "\n";
        std::cerr << "recompc: " << r.functions << " functions, " << r.instructions << " instructions, "
                  << r.unsupported.size() + prog.errors().size() << " errors\n";
        code.close();
        if (!code || (failed && !allowUnsupported)) {
            std::remove(tmpOut.c_str());
            if (!code) { std::cerr << "cannot write " << tmpOut << "\n"; return 1; }
            std::cerr << "recompc: FAILED — refusing to emit a partial translation (the no-run-time-translation rule)\n";
            return 2;
        }
        if (std::rename(tmpOut.c_str(), out.c_str()) != 0) { std::cerr << "cannot rename " << tmpOut << " to " << out << "\n"; return 1; }
    } catch (const std::exception& e) {
        std::cerr << "recompc: fatal: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
