// SysV view of a PS5 image for recompc (RC-ELF-PS5 bridge).
//
// recompc's ELF reader (recomp/src/Elf.cpp) discovers code from section headers, .symtab and SHT_RELA
// sections. Retail PS5 images have no section headers and keep their symbol and relocation tables in
// PT_SCE_DYNLIBDATA, so ps5link hands recompc a copy of the file with, appended:
//   * one section per PT_LOAD: exec segments as ALLOC|EXECINSTR PROGBITS (code), others as ALLOC[|WRITE]
//     PROGBITS for the file part plus NOBITS for the rest (recompc scans data sections for code pointers);
//   * .symtab/.strtab: every defined STT_FUNC/STT_NOTYPE symbol in an executable segment (exports are
//     discovery seeds), named "<name or nid>";
//   * .rela.ldr: R_X86_64_RELATIVE records for every relocation whose link-time value is known
//     (RELATIVE, R_X86_64_64 without symbol, and 64/GLOB_DAT/JUMP_SLOT against a defined symbol), so
//     recompc's address-taken scan and jump-table reader see the pointers the loader will write.
// Program headers and segment bytes are unchanged, so every link address is the same as in the input.
// Additional seeds (entry is in the header already): DT_INIT, DT_FINI, INIT/FINI/PREINIT array targets,
// and .eh_frame_hdr FDE starts.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "../ps5elf/Ps5Elf.hpp"

namespace ldr {

struct NormalizedImage {
    std::vector<uint8_t> bytes;
    std::vector<uint64_t> seeds;
    std::vector<std::pair<uint64_t, uint64_t>> landingPads;  // (function start, landing pad), recompc --landing-pads
    std::vector<elf::Ps5Elf::CallSiteArgs> callArgs;         // LSDA call sites passing stack args, recompc --call-args
    unsigned symbols = 0, relocs = 0, sections = 0;
};

NormalizedImage normalizeForRecompc(const elf::Ps5Elf& e, const std::map<std::string, std::string>& nidNames, bool ehSeeds);

}  // namespace ldr
