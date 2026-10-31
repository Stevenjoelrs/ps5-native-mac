// PS5 ELF reader tests on the synthetic fixtures: structure, NIDs, relocations, refusal of SELF and of
// malformed inputs (every rejection must be an exception with a reason, never a crash or a silent default).
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>

#include "../../src/common/nid.hpp"
#include "../../src/ps5elf/Ps5Elf.hpp"
#include "../../src/link/Normalize.hpp"

using namespace ldr::elf;

static int g_fail = 0, g_pass = 0;
#define CHECK(c)                                                                             \
    do {                                                                                     \
        if (c) ++g_pass;                                                                     \
        else { ++g_fail; std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } \
    } while (0)

static bool throws(const std::function<void()>& f, const char* needle = nullptr) {
    try {
        f();
    } catch (const std::exception& e) {
        if (needle && !std::strstr(e.what(), needle)) {
            std::fprintf(stderr, "  (exception '%s' lacks '%s')\n", e.what(), needle);
            return false;
        }
        return true;
    }
    return false;
}

static const Symbol* findSym(const Ps5Elf& e, const std::string& name) {
    const std::string n = ldr::nid::compute(name);
    for (const auto& s : e.symbols())
        if (s.nid == n) return &s;
    return nullptr;
}

int main(int argc, char** argv) {
    if (argc != 2) { std::fprintf(stderr, "usage: test_ps5elf <fixture dir>\n"); return 2; }
    const std::string dir = argv[1];

    // NID test vectors (AnyPS5 / runtime/prx/tools/nid.py)
    CHECK(ldr::nid::compute("__tls_get_addr") == "vNe1w4diLCs");
    CHECK(computeNid("sceKernelLoadStartModule") == ldr::nid::compute("sceKernelLoadStartModule"));
    CHECK(looksLikeNid("vNe1w4diLCs") && !looksLikeNid("vNe1w4diLC") && !looksLikeNid("vNe1w4di_Cs"));

    const Ps5Elf eb = Ps5Elf::load(dir + "/eboot.bin");
    CHECK(eb.type() == 0xFE10 && eb.kind() == FileKind::Executable && eb.isSce());
    CHECK(eb.moduleName() == "eboot");
    CHECK(eb.tls().present && eb.tls().memsz == 0x10);
    CHECK(eb.loads().size() == 4);
    const Symbol* s = findSym(eb, "ldr_test_twice");
    CHECK(s && !s->defined() && s->library == "libkernel" && s->module == "libkernel");
    s = findSym(eb, "mod_tls");
    CHECK(s && s->type == 6 && s->library == "libLdrTestMod");
    s = findSym(eb, "t_host");
    CHECK(s && s->defined() && eb.isExecAddr(s->value));
    unsigned rel = 0, tpoff = 0, jslot = 0;
    for (const auto& r : eb.relocations()) {
        rel += r.type == R_X86_64_RELATIVE;
        tpoff += r.type == R_X86_64_TPOFF64;
        jslot += r.type == R_X86_64_JUMP_SLOT;
    }
    CHECK(rel >= 3 && tpoff == 1 && jslot >= 10);
    // the ops[] table entries are RELATIVE pointers into code
    const Symbol* ops = findSym(eb, "ops");
    CHECK(ops && ops->size == 24);
    if (ops)
        for (int i = 0; i < 3; ++i) {
            auto w = eb.wordAfterRelative(ops->value + 8 * i);
            CHECK(w && eb.isExecAddr(*w));
        }

    const Ps5Elf m = Ps5Elf::load(dir + "/libLdrTestMod.prx");
    CHECK(m.type() == 0xFE18 && m.kind() == FileKind::Module);
    CHECK(m.init() != 0 && m.fini() != 0 && m.initArray().count == 2 && m.finiArray().count == 2);
    CHECK(!m.exportLibs().empty() && m.exportLibs()[0].name == "libLdrTestMod");
    CHECK(!m.neededModules().empty() && m.neededModules()[0].name == "libkernel");

    // the SysV view keeps every link address and carries the seeds
    {
        auto v = ldr::normalizeForRecompc(m, {}, true);
        CHECK(v.sections > 4 && v.symbols > 0);
        CHECK(v.bytes.size() > m.bytes().size());
        CHECK(std::memcmp(v.bytes.data() + 64, m.bytes().data() + 64, 56 * 4) == 0);  // program headers unchanged
        bool hasInit = false;
        for (uint64_t a : v.seeds) hasInit |= a == m.init();
        CHECK(hasInit);
    }

    // ---- PS5 dynamic layout (item MAC-PS5ELF-DYNLIB): tables in a flags-0 PT_LOAD, no PT_SCE_DYNLIBDATA ----
    CHECK(eb.ps5DynLayout() && m.ps5DynLayout());
    CHECK(eb.dynlibSegments().size() == 1);
    const Segment dl = eb.dynlibSegments().empty() ? Segment{} : eb.dynlibSegments()[0];
    CHECK(dl.flags == 0 && dl.filesz == dl.memsz && dl.filesz > 0);
    CHECK((dl.offset & 0x3fff) != (dl.vaddr & 0x3fff));             // not congruent, like the game's
    for (const auto& l : eb.loads()) CHECK(l.flags != 0);           // never mapped
    CHECK(eb.imageHigh() <= dl.vaddr);
    CHECK(!eb.at(dl.vaddr, 8) && eb.fileAt(dl.vaddr, 8));
    CHECK(eb.procParam().size == 0x20 && m.moduleParam().size == 0x20 && eb.moduleParam().size == 0);
    CHECK(eb.loads().front().offset == 0x4000);                     // headers alone in the first 16 KiB page
    // the same executable in the PS4 layout and as a plaintext fake-signed SELF parse to the same structure
    {
        const Ps5Elf p4 = Ps5Elf::load(dir + "/eboot.ps4.bin");
        CHECK(!p4.ps5DynLayout() && p4.dynlibSegments().empty());
        CHECK(p4.symbols().size() == eb.symbols().size() && p4.relocations().size() == eb.relocations().size());
        const Symbol* q = findSym(p4, "mod_tls");
        CHECK(q && q->library == "libLdrTestMod" && !q->defined());
        const Ps5Elf fs = Ps5Elf::load(dir + "/eboot.fself");
        CHECK(fs.wasSelf() && !eb.wasSelf());
        CHECK(fs.symbols().size() == eb.symbols().size() && fs.relocations().size() == eb.relocations().size());
        CHECK(fs.relaBytes() == eb.relaBytes() && fs.loads().size() == eb.loads().size());
        bool same = true;
        for (const auto& l : eb.loads()) {
            auto a = eb.at(l.vaddr, l.filesz), b2 = fs.at(l.vaddr, l.filesz);
            same &= a && b2 && std::memcmp(*a, *b2, l.filesz) == 0;
        }
        CHECK(same);
    }
    {   // the game-shipped libc stand-in: two export libraries after the import libraries, an all-zero PT_TLS = no TLS
        const Ps5Elf c = Ps5Elf::load(dir + "/libc.prx");
        CHECK(c.moduleName() == "libc" && c.exportLibs().size() == 2);
        CHECK(c.exportLibs().size() == 2 && c.exportLibs()[0].name == "libc" && c.exportLibs()[1].name == "libc_setjmp");
        CHECK(!c.tls().present);
        bool emptyTls = false;
        for (const auto& sg : c.segments()) emptyTls |= sg.type == PT_TLS && sg.memsz == 0;
        CHECK(emptyTls);
        const Symbol* j = findSym(c, "ldr_test_jmp");
        CHECK(j && j->defined() && j->library == "libc_setjmp" && j->module == "libc");
        const Symbol* sh = findSym(c, "ldr_test_shadowed");
        CHECK(sh && sh->defined() && sh->library == "libc");
        const Symbol* in = findSym(eb, "ldr_test_internal");
        CHECK(in && !in->defined() && in->library == "libSceLibcInternal");
    }
    // dynamic-table helpers for the mutations below
    auto dynTag = [&](const std::vector<uint8_t>& b, int64_t tag) -> uint64_t {
        for (const auto& sg : eb.segments())
            if (sg.type == PT_DYNAMIC)
                for (uint64_t o = sg.offset; o + 16 <= sg.offset + sg.filesz; o += 16) {
                    int64_t t;
                    std::memcpy(&t, &b[o], 8);
                    if (t == tag) return o + 8;
                }
        return 0;
    };
    {   // DT_SCE_SYMTABSZ disagreeing with DT_HASH's nchain
        auto b = eb.bytes();
        const uint64_t o = dynTag(b, 0x6100003f);
        CHECK(o != 0);
        uint64_t v;
        std::memcpy(&v, &b[o], 8);
        v -= 24;
        std::memcpy(&b[o], &v, 8);
        CHECK(throws([&] { Ps5Elf::parse(b, "symtabsz"); }, "disagrees"));
    }
    {   // a relocation whose target lies in the never-mapped dynlib segment
        auto b = eb.bytes();
        const uint64_t o = dynTag(b, 7 /*DT_RELA*/);
        CHECK(o != 0);
        uint64_t rva;
        std::memcpy(&rva, &b[o], 8);
        const uint64_t roff = dl.offset + (rva - dl.vaddr);
        std::memcpy(&b[roff], &dl.vaddr, 8);
        CHECK(throws([&] { Ps5Elf::parse(b, "rela-in-dynlib"); }, "outside every PT_LOAD"));
    }
    {   // a table pointing past the end of the dynlib segment
        auto b = eb.bytes();
        const uint64_t o = dynTag(b, 5 /*DT_STRTAB*/);
        const uint64_t bad = dl.vaddr + dl.filesz - 2;
        std::memcpy(&b[o], &bad, 8);
        CHECK(throws([&] { Ps5Elf::parse(b, "strtab"); }, "not file-backed"));
    }
    {   // truncated inside the dynlib segment
        auto b = eb.bytes();
        b.resize(dl.offset + dl.filesz / 2);
        CHECK(throws([&] { Ps5Elf::parse(b, "truncated-dynlib"); }));
    }

    // refusals
    CHECK(throws([&] { Ps5Elf::load(dir + "/eboot.self"); }, "PS5-format SELF"));
    CHECK(throws([&] { Ps5Elf::load(dir + "/eboot.eself"); }, "encrypted"));
    {   // a compressed SELF entry
        std::ifstream in(dir + "/eboot.fself", std::ios::binary);
        std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), {});
        b[0x20] |= 8;
        CHECK(throws([&] { Ps5Elf::parse(b, "compressed"); }, "compressed"));
    }
    CHECK(throws([&] { Ps5Elf::load(dir + "/does-not-exist"); }));
    auto bytes = eb.bytes();
    CHECK(throws([&] { Ps5Elf::parse(std::vector<uint8_t>(bytes.begin(), bytes.begin() + 40), "short"); }));
    {
        auto b = bytes;
        b[18] = 0xB7;  // e_machine = aarch64
        CHECK(throws([&] { Ps5Elf::parse(b, "machine"); }, "EM_X86_64"));
    }
    {
        auto b = bytes;
        b[4] = 1;  // ELFCLASS32
        CHECK(throws([&] { Ps5Elf::parse(b, "class"); }));
    }
    {
        auto b = bytes;  // program header table beyond the file
        uint64_t off = b.size() + 100;
        std::memcpy(&b[32], &off, 8);
        CHECK(throws([&] { Ps5Elf::parse(b, "phoff"); }));
    }
    {
        const Ps5Elf p4 = Ps5Elf::load(dir + "/eboot.ps4.bin");
        auto b = p4.bytes();  // truncate inside PT_SCE_DYNLIBDATA (PS4 layout: it is the last thing in the file)
        b.resize(b.size() - 64);
        CHECK(throws([&] { Ps5Elf::parse(b, "truncated"); }));
    }

    std::printf("test_ps5elf: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
