#include "Normalize.hpp"

#include <algorithm>
#include <cstring>
#include <set>

namespace ldr {

using namespace elf;

namespace {
template <class T>
void put(std::vector<uint8_t>& b, size_t off, T v) {
    if (b.size() < off + sizeof v) b.resize(off + sizeof v);
    std::memcpy(b.data() + off, &v, sizeof v);
}
template <class T>
void append(std::vector<uint8_t>& b, T v) {
    put(b, b.size(), v);
}
void align(std::vector<uint8_t>& b, size_t a) {
    while (b.size() % a) b.push_back(0);
}
}  // namespace

NormalizedImage normalizeForRecompc(const Ps5Elf& e, const std::map<std::string, std::string>& nidNames, bool ehSeeds) {
    NormalizedImage out;
    std::vector<uint8_t> b = e.bytes();
    struct Sec {
        std::string name;
        uint32_t type = 0;
        uint64_t flags = 0, addr = 0, off = 0, size = 0;
        uint32_t link = 0, info = 0;
        uint64_t align = 1, entsize = 0;
    };
    std::vector<Sec> secs(1);
    const auto loads = e.loads();
    std::vector<uint16_t> segSection(loads.size());
    for (size_t i = 0; i < loads.size(); ++i) {
        const auto& s = loads[i];
        const bool x = s.flags & PF_X, w = s.flags & PF_W;
        if (s.filesz) {
            segSection[i] = uint16_t(secs.size());
            secs.push_back({std::string(x ? ".text" : w ? ".data" : ".rodata") + ".seg" + std::to_string(i), 1 /*PROGBITS*/,
                            2u | (x ? 4u : 0u) | (w ? 1u : 0u), s.vaddr, s.offset, s.filesz, 0, 0, 16, 0});
        }
        if (s.memsz > s.filesz && !x)
            secs.push_back({".bss.seg" + std::to_string(i), 8 /*NOBITS*/, 3, s.vaddr + s.filesz, s.offset + s.filesz, s.memsz - s.filesz, 0, 0, 16, 0});
    }
    auto sectionOf = [&](uint64_t va) -> uint16_t {
        for (size_t i = 0; i < loads.size(); ++i)
            if (va >= loads[i].vaddr && va - loads[i].vaddr < loads[i].filesz && segSection[i]) return segSection[i];
        return 0;
    };
    // symbols
    std::vector<uint8_t> strtab(1, 0), symtab(24, 0);
    std::set<uint64_t> seen;
    for (const auto& s : e.symbols()) {
        if (!s.defined() || (s.type != 2 && s.type != 0) || !e.isExecAddr(s.value) || !seen.insert(s.value).second) continue;
        std::string name = s.nid;
        if (auto it = nidNames.find(s.nid); it != nidNames.end()) name = it->second;
        if (name.empty()) continue;
        const uint32_t no = uint32_t(strtab.size());
        strtab.insert(strtab.end(), name.begin(), name.end());
        strtab.push_back(0);
        append<uint32_t>(symtab, no);
        append<uint8_t>(symtab, uint8_t((1 << 4) | 2));  // GLOBAL FUNC
        append<uint8_t>(symtab, 0);
        append<uint16_t>(symtab, sectionOf(s.value));
        append<uint64_t>(symtab, s.value);
        append<uint64_t>(symtab, s.size);
        ++out.symbols;
    }
    // relocations with link-time values
    std::vector<uint8_t> rela;
    for (const auto& r : e.relocations()) {
        uint64_t v = 0;
        bool known = false;
        if (r.type == R_X86_64_RELATIVE) { v = uint64_t(r.addend); known = true; }
        else if ((r.type == R_X86_64_64 || r.type == R_X86_64_GLOB_DAT || r.type == R_X86_64_JUMP_SLOT)) {
            if (r.sym == 0) { v = uint64_t(r.addend); known = r.type == R_X86_64_64; }
            else if (e.symbols()[r.sym].defined() && e.symbols()[r.sym].type != 6) {
                v = e.symbols()[r.sym].value + uint64_t(r.type == R_X86_64_64 ? r.addend : 0);
                known = true;
            }
        }
        if (!known) continue;
        append<uint64_t>(rela, r.offset);
        append<uint64_t>(rela, R_X86_64_RELATIVE);
        append<int64_t>(rela, int64_t(v));
        ++out.relocs;
    }
    align(b, 16);
    const uint16_t symIdx = uint16_t(secs.size());
    secs.push_back({".symtab", 2, 0, 0, b.size(), symtab.size(), uint32_t(symIdx + 1), 1, 8, 24});
    b.insert(b.end(), symtab.begin(), symtab.end());
    secs.push_back({".strtab", 3, 0, 0, b.size(), strtab.size(), 0, 0, 1, 0});
    b.insert(b.end(), strtab.begin(), strtab.end());
    align(b, 8);
    secs.push_back({".rela.ldr", 4, 2 /*ALLOC: recompc only reads allocated RELA*/, 0, b.size(), rela.size(), symIdx, 0, 8, 24});
    b.insert(b.end(), rela.begin(), rela.end());
    std::vector<uint8_t> shstr(1, 0);
    std::vector<uint32_t> nameOff;
    secs.push_back({".shstrtab", 3, 0, 0, 0, 0, 0, 0, 1, 0});
    for (auto& s : secs) {
        nameOff.push_back(uint32_t(shstr.size()));
        shstr.insert(shstr.end(), s.name.begin(), s.name.end());
        shstr.push_back(0);
    }
    nameOff[0] = 0;
    secs.back().off = b.size();
    secs.back().size = shstr.size();
    b.insert(b.end(), shstr.begin(), shstr.end());
    align(b, 8);
    const uint64_t shoff = b.size();
    for (size_t i = 0; i < secs.size(); ++i) {
        const auto& s = secs[i];
        append<uint32_t>(b, i ? nameOff[i] : 0);
        append<uint32_t>(b, s.type);
        append<uint64_t>(b, s.flags);
        append<uint64_t>(b, s.addr);
        append<uint64_t>(b, s.off);
        append<uint64_t>(b, s.size);
        append<uint32_t>(b, s.link);
        append<uint32_t>(b, s.info);
        append<uint64_t>(b, s.align);
        append<uint64_t>(b, s.entsize);
    }
    put<uint16_t>(b, 16, 3);  // ET_DYN: a position-independent image (every address is emitted as bias + link)
    put<uint64_t>(b, 40, shoff);
    put<uint16_t>(b, 58, 64);
    put<uint16_t>(b, 60, uint16_t(secs.size()));
    put<uint16_t>(b, 62, uint16_t(secs.size() - 1));
    out.sections = unsigned(secs.size());
    // seeds
    auto seed = [&](uint64_t a) { if (a && e.isExecAddr(a)) out.seeds.push_back(a); };
    seed(e.init());
    seed(e.fini());
    for (const auto* arr : {&e.initArray(), &e.finiArray(), &e.preinitArray()})
        for (uint64_t i = 0; i < arr->count; ++i)
            if (auto w = e.wordAfterRelative(arr->vaddr + 8 * i)) seed(*w);
    if (ehSeeds) {
        for (uint64_t a : e.ehFrameFunctionStarts()) seed(a);
        std::vector<elf::Ps5Elf::CallSiteArgs> callArgs;
        for (const auto& [fn, pad] : e.ehLandingPads(&callArgs))
            if (e.isExecAddr(fn) && e.isExecAddr(pad)) out.landingPads.emplace_back(fn, pad);
        for (const auto& c : callArgs)
            if (c.args && e.isExecAddr(c.begin)) out.callArgs.push_back(c);
    }
    std::sort(out.seeds.begin(), out.seeds.end());
    out.seeds.erase(std::unique(out.seeds.begin(), out.seeds.end()), out.seeds.end());
    out.bytes = std::move(b);
    return out;
}

}  // namespace ldr
