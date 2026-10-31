#include "Launcher.hpp"

#include "recomp_rt.h"

#include <array>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#error "launch_session_test requires a POSIX temporary directory"
#endif
#include <unistd.h>

namespace {

constexpr std::uint64_t kLinkBase = 0x400000;
constexpr std::uint64_t kEntry = kLinkBase + 0x100;
constexpr std::uint64_t kRelocation = kLinkBase + 0x180;

void put16(std::vector<std::uint8_t>& b, std::size_t off, std::uint16_t v) {
    std::memcpy(b.data() + off, &v, sizeof v);
}
void put32(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t v) {
    std::memcpy(b.data() + off, &v, sizeof v);
}
void put64(std::vector<std::uint8_t>& b, std::size_t off, std::uint64_t v) {
    std::memcpy(b.data() + off, &v, sizeof v);
}

void putSection(std::vector<std::uint8_t>& b, std::size_t off, std::uint32_t name,
                std::uint32_t type, std::uint64_t flags, std::uint64_t addr,
                std::uint64_t fileOffset, std::uint64_t size, std::uint32_t link,
                std::uint64_t align, std::uint64_t entsize) {
    put32(b, off + 0, name);
    put32(b, off + 4, type);
    put64(b, off + 8, flags);
    put64(b, off + 16, addr);
    put64(b, off + 24, fileOffset);
    put64(b, off + 32, size);
    put32(b, off + 40, link);
    put64(b, off + 48, align);
    put64(b, off + 56, entsize);
}

// Emit a tiny, ordinary sectioned ELF64 image. It has the same import/export
// records used by the PS5 linker (NID#library-id#module-id) and one imported
// R_X86_64_64 relocation. Keeping this fixture local makes the launch test
// independent of the several-gigabyte game package.
void writeFixture(const std::string& path, bool provider) {
    constexpr std::size_t kSize = 0x500;
    constexpr std::size_t kDynstr = 0x200;
    constexpr std::size_t kDynsym = 0x240;
    constexpr std::size_t kRela = 0x2a0;
    constexpr std::size_t kShstr = 0x2c0;
    constexpr std::size_t kShoff = 0x340;
    std::vector<std::uint8_t> b(kSize, 0);

    b[0] = 0x7f; b[1] = 'E'; b[2] = 'L'; b[3] = 'F';
    b[4] = 2; b[5] = 1; b[6] = 1; // ELF64, little endian, current version
    put16(b, 16, 2);             // ET_EXEC
    put16(b, 18, 62);            // EM_X86_64
    put32(b, 20, 1);
    put64(b, 24, kEntry);
    put64(b, 32, 64);            // e_phoff
    put64(b, 40, kShoff);        // e_shoff
    put16(b, 52, 64);
    put16(b, 54, 56);            // e_phentsize
    put16(b, 56, 1);             // e_phnum
    put16(b, 58, 64);            // e_shentsize
    put16(b, 60, 5);             // e_shnum
    put16(b, 62, 4);             // .shstrtab index

    // One executable/read-write load segment. The section metadata is inside
    // the file range solely so LoadedImage has a complete mapped fixture.
    put32(b, 64, 1);             // PT_LOAD
    put32(b, 68, 7);             // PF_R | PF_W | PF_X
    put64(b, 72, 0);             // p_offset
    put64(b, 80, kLinkBase);     // p_vaddr
    put64(b, 88, kLinkBase);
    put64(b, 96, kSize);         // p_filesz
    put64(b, 104, kSize);        // p_memsz
    put64(b, 112, 0x1000);

    const std::string dynstr("\0dead#A#B\0", 10);
    std::memcpy(b.data() + kDynstr, dynstr.data(), dynstr.size());
    const std::string shstr("\0.dynstr\0.dynsym\0.rela.dyn\0.shstrtab\0", 37);
    std::memcpy(b.data() + kShstr, shstr.data(), shstr.size());

    // dynsym[0] is the required null symbol. dynsym[1] is an import in the
    // image and the matching export in the provider.
    const std::uint32_t nameOffset = 1;
    put32(b, kDynsym + 24, nameOffset);
    b[kDynsym + 28] = 2;          // STT_FUNC
    put16(b, kDynsym + 30, provider ? 1 : 0); // shndx: defined vs undefined
    put64(b, kDynsym + 32, provider ? (kLinkBase + 0x120) : 0);
    put64(b, kDynsym + 40, 1);

    if (!provider) {
        put64(b, kRela + 0, kRelocation);
        put64(b, kRela + 8, (std::uint64_t{1} << 32) | 1); // sym=1, R_X86_64_64
        put64(b, kRela + 16, 0);
    }

    // Section 0 is all zeroes. Section names: 1=.dynstr, 9=.dynsym,
    // 17=.rela.dyn, 27=.shstrtab.
    putSection(b, kShoff + 64, 1, 3, 0, kLinkBase + kDynstr, kDynstr, dynstr.size(), 0, 1, 0);
    putSection(b, kShoff + 128, 9, 11, 2, kLinkBase + kDynsym, kDynsym, 72, 1, 8, 24);
    putSection(b, kShoff + 192, 17, 4, 2, kLinkBase + kRela, kRela, provider ? 0 : 24, 2, 8, 24);
    putSection(b, kShoff + 256, 27, 3, 0, kLinkBase + kShstr, kShstr, shstr.size(), 0, 1, 0);

    std::FILE* out = std::fopen(path.c_str(), "wb");
    if (!out) std::abort();
    if (std::fwrite(b.data(), 1, b.size(), out) != b.size()) std::abort();
    std::fclose(out);
}

void GuestEntry(RecompCtx* c) {
    c->r[RT_GS_RAX] = c->r[RT_GS_RDI] + 0x1234;
    c->rip = kEntry + 4;
    c->r[RT_GS_RSP] += 8; // consume recomp_guest_call's synthetic return address
}

const RecompEntry kTranslated[] = {{kEntry, GuestEntry, "fixture_entry"}};

}  // namespace

int main() {
    char prefix[] = "/tmp/recomp-launch-XXXXXX";
    const int fd = mkstemp(prefix);
    if (fd < 0) return 1;
    close(fd);
    const std::string imagePath = std::string(prefix) + ".image";
    const std::string providerPath = std::string(prefix) + ".provider";
    std::remove(prefix);
    writeFixture(imagePath, false);
    writeFixture(providerPath, true);

    try {
        recomp_clear_modules();
        recomp::LaunchSession session = recomp::LaunchSession::load(imagePath, 0x100000);
        session.addProvider(providerPath, 0x200000);
        const recomp::LinkReport report = session.link();
        if (report.applied != 1 || report.unresolved != 0 || !report.missing.empty()) return 2;
        const auto relocated = session.mappedImage().hostPtr(kRelocation, sizeof(std::uint64_t));
        if (!relocated) return 3;
        std::uint64_t linkedAddress = 0;
        std::memcpy(&linkedAddress, *relocated, sizeof linkedAddress);
        if (linkedAddress != 0x200000 + 0x400120) return 4;
        if (session.entryAddress() != 0x500100) return 5;
        if (session.registerTranslation(kTranslated, 1, "fixture-eboot") != 0) return 6;

        alignas(64) std::array<std::uint8_t, 4096> stack{};
        RecompCtx context;
        session.initContext(&context, stack.data(), stack.size());
        if (context.r[RT_GS_RSP] != reinterpret_cast<std::uintptr_t>(stack.data() + stack.size()) - 0x0) return 7;
        if (context.mxcsr != RT_GS_INIT_MXCSR || context.fcw != RT_GS_INIT_FCW) return 8;
        const std::uint64_t arg = 8;
        const std::uint64_t result = session.callEntry(&context, 0, 1, &arg);
        if (result != 0x123c || context.r[RT_GS_RSP] != reinterpret_cast<std::uintptr_t>(stack.data() + stack.size())) return 9;
        if (context.rip != kEntry + 4 || context.module_load_bias_valid != 0) return 10;
        if (session.unregisterTranslation(kTranslated, 1) != 0) return 11;
        if (recomp_lookup(session.entryAddress()) != nullptr) return 12;
        recomp_clear_modules();
    } catch (...) {
        std::remove(imagePath.c_str());
        std::remove(providerPath.c_str());
        return 13;
    }
    std::remove(imagePath.c_str());
    std::remove(providerPath.c_str());
    return 0;
}
