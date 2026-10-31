// Regression tests for the AF-RECOMP review (reviews/AF-RECOMP.md) of the earlier recompiler branch.
//  #1  sectionless PS5 images keep their PLT (R_X86_64_JUMP_SLOT) relocations behind
//      DT_SCE_JMPREL / DT_SCE_PLTRELSZ (0x61000029 / 0x6100002d), not DT_JMPREL / DT_PLTRELSZ.
//  #2  import and export library/module IDs are separate namespaces: an import named "#B#B"
//      takes its names from DT_SCE_IMPORT_LIB / DT_SCE_NEEDED_MODULE, an export from
//      DT_SCE_EXPORT_LIB / DT_SCE_MODULE_INFO, even when the numeric IDs coincide.
//  #3  recomp_guest_call enters the callee with SysV entry alignment ((rsp + 8) % 16 == 0) even
//      when the context's rsp is a nested (function-entry, rsp % 16 == 8) value, and restores rsp.
//  #4  a sectionless image seeds a function whose address is taken only by a RIP-relative LEA
//      (callback / thread entry); a LEA to an interior label is reported, a LEA to a trap is not seeded.
#include "Cfg.hpp"
#include "Disasm.hpp"
#include "Elf.hpp"
#include "ImageLoader.hpp"
#include "ImportResolver.hpp"

#include "recomp_rt.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

using namespace recomp;

namespace {

int failures = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                          \
        }                                                                        \
    } while (0)

void put16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void put32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }
void put64(std::vector<uint8_t>& b, size_t o, uint64_t v) { std::memcpy(b.data() + o, &v, 8); }

constexpr uint64_t kSlot = 0x200;  // GOT slot patched by the JUMP_SLOT relocation

// Minimal sectionless ET_SCE_DYNEXEC-style image: PT_LOAD + PT_DYNAMIC + PT_SCE_DYNLIBDATA, the
// tables addressed by SCE tags relative to the dynlibdata segment, exactly like a PS5 eboot/prx.
std::string writeSceFixture(size_t kStr = 0x010, const std::vector<std::pair<size_t, std::vector<uint8_t>>>& code = {}) {
    constexpr size_t kSize = 0x800, kPh = 0x40, kDyn = 0x300, kDld = 0x500;
    constexpr size_t kSym = 0x080, kRela = 0x100;  // offsets inside dynlibdata; kStr may be 0 (#9)
    std::vector<uint8_t> b(kSize, 0);
    b[0] = 0x7f; b[1] = 'E'; b[2] = 'L'; b[3] = 'F'; b[4] = 2; b[5] = 1; b[6] = 1;
    put16(b, 16, 0xfe10);  // ET_SCE_DYNEXEC
    put16(b, 18, 62);
    put32(b, 20, 1);
    put64(b, 24, 0x100);
    put64(b, 32, kPh);
    put16(b, 52, 64);
    put16(b, 54, 56);
    put16(b, 56, 3);
    auto ph = [&](int i, uint32_t type, uint64_t off, uint64_t vaddr, uint64_t filesz, uint64_t memsz) {
        const size_t o = kPh + size_t(i) * 56;
        put32(b, o, type); put32(b, o + 4, 7);
        put64(b, o + 8, off); put64(b, o + 16, vaddr); put64(b, o + 24, vaddr);
        put64(b, o + 32, filesz); put64(b, o + 40, memsz); put64(b, o + 48, 0x1000);
    };
    ph(0, 1, 0, 0, 0x400, 0x400);                 // PT_LOAD (code + GOT slot)
    ph(1, 2, kDyn, 0, 0x200, 0x200);              // PT_DYNAMIC (not mapped; file only)
    ph(2, 0x61000000, kDld, 0, 0x200, 0x200);     // PT_SCE_DYNLIBDATA
    for (const auto& [at, bytes] : code) std::memcpy(b.data() + at, bytes.data(), bytes.size());

    // dynstr
    const char* names[] = {"", "libImp", "libExp", "modImp", "modExp", "IMPORTNID01#B#B", "EXPORTNID01#B#B"};
    std::vector<uint32_t> off;
    size_t p = 0;
    for (const char* n : names) { off.push_back(uint32_t(p)); std::memcpy(b.data() + kDld + kStr + p, n, std::strlen(n) + 1); p += std::strlen(n) + 1; }
    const uint64_t strsz = p;
    // dynsym: [0] null, [1] import (shndx 0), [2] export (shndx 1, value 0x100)
    auto sym = [&](int i, uint32_t name, uint8_t info, uint16_t shndx, uint64_t value) {
        const size_t o = kDld + kSym + size_t(i) * 24;
        put32(b, o, name); b[o + 4] = info; b[o + 5] = 0; put16(b, o + 6, shndx); put64(b, o + 8, value); put64(b, o + 16, 0);
    };
    sym(0, 0, 0, 0, 0);
    sym(1, off[5], 0x12, 0, 0);       // GLOBAL FUNC, undefined
    sym(2, off[6], 0x12, 1, 0x100);   // GLOBAL FUNC, defined
    // one PLT relocation: JUMP_SLOT of symbol 1 at kSlot
    put64(b, kDld + kRela, kSlot); put64(b, kDld + kRela + 8, (uint64_t(1) << 32) | 7); put64(b, kDld + kRela + 16, 0);

    size_t d = kDyn;
    auto tag = [&](int64_t t, uint64_t v) { put64(b, d, uint64_t(t)); put64(b, d + 8, v); d += 16; };
    const uint64_t id1 = uint64_t(1) << 48;  // ID 1 ("B") in bits 48..63, version in 32..47
    tag(0x61000035, kStr);                   // DT_SCE_STRTAB
    tag(0x61000037, strsz);                  // DT_SCE_STRSZ
    tag(0x61000039, kSym);                   // DT_SCE_SYMTAB
    tag(0x6100003b, 24);                     // DT_SCE_SYMENT
    tag(0x6100003f, 3 * 24);                 // DT_SCE_SYMTABSZ
    tag(0x61000015, id1 | (uint64_t(1) << 32) | off[1]);  // DT_SCE_IMPORT_LIB    id 1 "libImp"
    tag(0x61000013, id1 | (uint64_t(1) << 32) | off[2]);  // DT_SCE_EXPORT_LIB    id 1 "libExp"
    tag(0x6100000f, id1 | (uint64_t(1) << 32) | off[3]);  // DT_SCE_NEEDED_MODULE id 1 "modImp"
    tag(0x6100000d, id1 | (uint64_t(1) << 32) | off[4]);  // DT_SCE_MODULE_INFO   id 1 "modExp"
    tag(0x61000029, kRela);                  // DT_SCE_JMPREL
    tag(0x6100002d, 24);                     // DT_SCE_PLTRELSZ
    tag(0x6100002b, 7);                      // DT_SCE_PLTREL = DT_RELA
    tag(0x61000033, 24);                     // DT_SCE_RELAENT
    tag(0, 0);

    char path[] = "/tmp/af_review_sceXXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) { std::perror("mkstemp"); std::exit(2); }
    close(fd);
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
    return path;
}

// ---- #3: a "recompiled" function is any RecompFn; this one records the entry rsp and returns. ----
uint64_t g_entry_rsp = 0;
void probe_fn(RecompCtx* c) {
    g_entry_rsp = c->r[4];
    c->r[4] += 8;  // ret: pop the sentinel
    c->r[0] = 42;
}
const RecompEntry probe_table[] = {{0x1000, probe_fn, "probe"}};

}  // namespace

int main(int argc, char** argv) {
    const std::string which = argc > 1 ? argv[1] : "all";
    auto want = [&](const char* k) { return which == "all" || which == k; };
    const std::string path = writeSceFixture();
    ElfFile elf = ElfFile::load(path);
    std::remove(path.c_str());

    // #1: the SCE PLT table is read.
    if (want("jmprel")) {
    bool sawSlot = false;
    for (const auto& r : elf.relocations())
        if (r.offset == kSlot && r.type == 7 && r.symbolIndex == 1) sawSlot = true;
    CHECK(sawSlot);
    {
        ImportResolver resolver;
        // Register under the names the parser gave the import, so this check isolates #1 from #2.
        CHECK(elf.imports().size() == 1);
        if (!elf.imports().empty())
            resolver.registerExport(elf.imports()[0].library, elf.imports()[0].module, "IMPORTNID01", 0xabcdef);
        LoadedImage img = LoadedImage::map(elf);
        const LinkReport rep = img.link(resolver);
        uint64_t got = 0;
        if (auto ptr = img.hostPtr(kSlot, 8)) std::memcpy(&got, *ptr, 8);
        CHECK(rep.applied == 1);
        CHECK(got == 0xabcdef);
    }
    }

    // #2: import and export ID namespaces are separate.
    if (want("idns")) {
    CHECK(elf.imports().size() == 1);
    CHECK(elf.exports().size() == 1);
    if (elf.imports().size() == 1) {
        CHECK(elf.imports()[0].library == "libImp");
        CHECK(elf.imports()[0].module == "modImp");
    }
    if (elf.exports().size() == 1) {
        CHECK(elf.exports()[0].library == "libExp");
        CHECK(elf.exports()[0].module == "modExp");
    }
    }

    // #3: nested guest_call keeps SysV entry alignment and restores the caller's rsp.
    if (want("align")) {
    recomp_clear_modules();
    CHECK(recomp_register_module(probe_table, 1, 0, "probe") == 0);
    alignas(16) static uint8_t stack[4096];
    RecompCtx c;
    recomp_ctx_init(&c);
    const uint64_t top = (uint64_t)(uintptr_t)(stack + sizeof stack);  // 16-aligned
    for (uint64_t start : {top, top - 8}) {  // outermost entry, and a nested (function-entry) rsp
        c.r[4] = start;
        g_entry_rsp = 0;
        const uint64_t rv = recomp_guest_call(&c, 0x1000, 0, nullptr);
        CHECK(rv == 42);
        CHECK(((g_entry_rsp + 8) & 15) == 0);
        CHECK(c.r[4] == start);
    }
    recomp_clear_modules();
    }

    // #9: an SCE table at dynlibdata offset 0 (DT_SCE_STRTAB = 0) is still read.
    if (want("tag0")) {
        const std::string p0 = writeSceFixture(0);
        ElfFile e0 = ElfFile::load(p0);
        std::remove(p0.c_str());
        CHECK(e0.imports().size() == 1);
        CHECK(e0.exports().size() == 1);
    }

    // #4: RIP-relative LEA seeds functions in a sectionless image.
    if (want("leaseed")) {
        // 0x100 lea rdi,[rip+0x79]  -> 0x180 worker (reached only through this LEA)
        // 0x107 lea rsi,[rip+0]     -> 0x10e interior label of 0x100 (reported, not split)
        // 0x10e lea rax,[rip+0x75]  -> 0x18a int3 (trap: not a seed)
        // 0x115 ret
        // 0x180 xor eax,eax ; ret
        const std::vector<std::pair<size_t, std::vector<uint8_t>>> code = {
            {0x100, {0x48, 0x8d, 0x3d, 0x79, 0, 0, 0, 0x48, 0x8d, 0x35, 0, 0, 0, 0, 0x48, 0x8d, 0x05, 0x75, 0, 0, 0, 0xc3}},
            {0x180, {0x31, 0xc0, 0xc3}},
            {0x18a, {0xcc}},
        };
        const std::string pl = writeSceFixture(0x010, code);
        ElfFile el = ElfFile::load(pl);
        std::remove(pl.c_str());
        CHECK(el.sections().empty());
        Disassembler dis;
        Program prog(el, dis);
        prog.discover();
        const auto& fns = prog.functions();
        CHECK(fns.count(0x100) == 1);
        CHECK(fns.count(0x180) == 1);  // the callback is a dispatch-table entry
        CHECK(fns.count(0x10e) == 0);  // interior label: not an overlapping function
        CHECK(fns.count(0x18a) == 0);  // trap byte: not a seed
        bool seededWarn = false, interiorWarn = false;
        for (const auto& w : prog.warnings()) {
            if (w.addr == 0x180 && w.msg.find("rip-relative lea") != std::string::npos) seededWarn = true;
            if (w.addr == 0x10e && w.msg.find("inside function") != std::string::npos) interiorWarn = true;
        }
        CHECK(seededWarn);
        CHECK(interiorWarn);
        CHECK(prog.errors().empty());
    }

    if (failures) { std::fprintf(stderr, "af_review_test: %d failure(s)\n", failures); return 1; }
    std::puts("af_review_test: OK");
    return 0;
}
