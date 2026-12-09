// PS5 (and PS4-format) ELF reader for the build-time linker and the import report.
//
// Input is the user's own extracted copy (the no-decryption rule). Accepted containers:
//   * a plain ELF (the game's *.prx.esbak twins, mac/unself.py output, synthetic fixtures);
//   * a fake-signed PS4-format SELF (magic 4F 15 3D 1D) whose every segment entry is plaintext
//     (encrypted = 0, compressed = 0), as PPSA10112's eboot.bin and *.prx ship: the plaintext blocks are copied
//     to their program-header offsets, exactly mac/unself.py's logic. No keys, no decryption: a SELF with an
//     encrypted or compressed segment, or an unknown container magic (e.g. 54 14 F5 EE), is refused.
// Accepted: e_machine EM_X86_64, ELF64 LE; e_type ET_SCE_EXEC (0xFE00), ET_SCE_EXEC_ASLR (0xFE10),
// ET_SCE_DYNAMIC (0xFE18), and plain ET_EXEC/ET_DYN (synthetic fixtures). Section headers are optional
// (retail files have none); everything is read from program headers and the dynamic table.
//
// Two dynamic layouts:
//   * PS5 (the game's files, item MAC-PS5ELF-DYNLIB): no PT_SCE_DYNLIBDATA. The string/symbol/hash/relocation
//     tables and PT_DYNAMIC itself sit in a PT_LOAD with p_flags == 0 placed above the image ("dynlib segment";
//     its vaddr need not be congruent to its offset). The table tags are standard DT_STRTAB/SYMTAB/RELA/JMPREL/HASH
//     virtual addresses, the symbol count is DT_SCE_SYMTABSZ. A flags-0 PT_LOAD is file data only: it is not
//     part of loads()/imageLow()/imageHigh(), the loader never maps it, and no symbol, relocation target or
//     lifecycle array may point into it.
//   * PS4 (and older PS5 SDKs): PT_SCE_DYNLIBDATA (file-only) holds the tables; DT_SCE_* table tags are offsets
//     into it.
// Module/library tables: DT_SCE_MODULE_INFO(_1), NEEDED_MODULE(_1), EXPORT_LIB(_1), IMPORT_LIB(_1);
// value = (id << 48) | (version << 32) | string offset. In the PS5 layout library ids share one space (imports
// 0..n-1, then the module's own export libraries) and module ids are 0 (self) and 1..m (needed).
// Symbol names are "<nid>#<library id>#<module id>" (ids in the NID alphabet).
// An all-zero PT_TLS (memsz 0, as the game's TLS-less modules carry) means "no TLS".
//
// Every malformed input is a std::runtime_error with the offending offset/value: never guess.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ldr::elf {

constexpr uint16_t ET_EXEC = 2, ET_DYN = 3;
constexpr uint16_t ET_SCE_EXEC = 0xFE00, ET_SCE_REPLAY_EXEC = 0xFE01, ET_SCE_RELEXEC = 0xFE04, ET_SCE_STUBLIB = 0xFE0C,
                   ET_SCE_EXEC_ASLR = 0xFE10, ET_SCE_DYNAMIC = 0xFE18;
constexpr uint32_t PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_TLS = 7, PT_GNU_EH_FRAME = 0x6474e550,
                   PT_SCE_DYNLIBDATA = 0x61000000, PT_SCE_PROCPARAM = 0x61000001, PT_SCE_MODULE_PARAM = 0x61000002,
                   PT_SCE_RELRO = 0x61000010, PT_SCE_COMMENT = 0x6fffff00, PT_SCE_LIBVERSION = 0x6fffff01;
constexpr uint32_t PF_X = 1, PF_W = 2, PF_R = 4;

// relocation types accepted by the loader (AnyPS5 ValidationPolicy + GuestImageReader set)
constexpr uint32_t R_X86_64_NONE = 0, R_X86_64_64 = 1, R_X86_64_GLOB_DAT = 6, R_X86_64_JUMP_SLOT = 7, R_X86_64_RELATIVE = 8,
                   R_X86_64_DTPMOD64 = 16, R_X86_64_DTPOFF64 = 17, R_X86_64_TPOFF64 = 18;
const char* relocName(uint32_t type);

enum class FileKind { Executable, Module };

struct Segment {
    uint32_t type = 0, flags = 0;
    uint64_t offset = 0, vaddr = 0, filesz = 0, memsz = 0, align = 0;
};

struct Rela {
    uint64_t offset = 0;
    uint32_t type = 0, sym = 0;
    int64_t addend = 0;
    bool plt = false;  // came from DT_JMPREL
};

struct LibRef {   // one DT_SCE_*_LIB / *_MODULE entry
    uint16_t id = 0;
    uint16_t version = 0;   // (major << 8) | minor for modules
    std::string name;
    bool operator==(const LibRef&) const = default;
};

struct Symbol {
    std::string raw;          // name as stored ("nid#L#M" or plain)
    std::string nid;          // raw up to the first '#'
    std::optional<uint16_t> libId, modId;
    std::string library;      // resolved library name ("" when the name has no ids)
    std::string module;       // resolved module name
    uint8_t type = 0, bind = 0, other = 0;  // STT_*, STB_*, st_other
    uint16_t shndx = 0;
    uint64_t value = 0, size = 0;
    bool defined() const { return shndx != 0; }
};

struct TlsInfo {
    bool present = false;
    uint64_t vaddr = 0, filesz = 0, memsz = 0, align = 1, offset = 0;
};

class Ps5Elf {
public:
    static Ps5Elf load(const std::string& path);          // throws std::runtime_error
    static Ps5Elf parse(std::vector<uint8_t> bytes, const std::string& name);

    const std::string& path() const { return path_; }
    const std::vector<uint8_t>& bytes() const { return data_; }
    uint16_t type() const { return type_; }
    FileKind kind() const { return kind_; }
    bool isSce() const { return type_ >= 0xFE00; }
    uint8_t osabi() const { return osabi_; }
    uint64_t entry() const { return entry_; }
    const std::vector<Segment>& segments() const { return segments_; }
    std::vector<Segment> loads() const;
    const std::vector<Symbol>& symbols() const { return symbols_; }
    const std::vector<Rela>& relocations() const { return relas_; }
    const std::vector<uint8_t>& relaBytes() const { return relaRaw_; }      // DT_RELA then DT_JMPREL, raw Elf64_Rela
    const TlsInfo& tls() const { return tls_; }
    uint64_t init() const { return init_; }
    uint64_t fini() const { return fini_; }
    uint64_t pltgot() const { return pltgot_; }
    struct Array { uint64_t vaddr = 0, count = 0; };
    const Array& initArray() const { return initArray_; }
    const Array& finiArray() const { return finiArray_; }
    const Array& preinitArray() const { return preinitArray_; }
    std::optional<uint64_t> ehFrameHdr() const { return ehFrameHdr_; }
    // PT_SCE_PROCPARAM (executable) / PT_SCE_MODULE_PARAM (module): link address and size, 0 if absent
    struct Param { uint64_t vaddr = 0, size = 0; };
    const Param& procParam() const { return procParam_; }
    const Param& moduleParam() const { return moduleParam_; }
    // flags-0 PT_LOADs of the PS5 layout (file-only dynamic-linking data, never mapped)
    const std::vector<Segment>& dynlibSegments() const { return dynlibLoads_; }
    bool wasSelf() const { return wasSelf_; }       // input was a plaintext fake-signed SELF, unwrapped in memory
    bool ps5DynLayout() const { return dynlib_ == nullptr; }  // tables by vaddr (PS5) vs PT_SCE_DYNLIBDATA (PS4)
    const std::vector<LibRef>& modulesSelf() const { return modInfo_; }    // DT_SCE_MODULE_INFO
    const std::vector<LibRef>& neededModules() const { return neededMods_; }
    const std::vector<LibRef>& exportLibs() const { return exportLibs_; }
    const std::vector<LibRef>& importLibs() const { return importLibs_; }
    const std::vector<std::string>& neededSonames() const { return neededSo_; }  // DT_NEEDED
    std::string soname() const { return soname_; }
    std::string originalFilename() const { return origName_; }
    std::string moduleName() const;    // DT_SCE_MODULE_INFO name, else file stem

    // image extent (link addresses): [min vaddr, max vaddr+memsz) of PT_LOADs
    uint64_t imageLow() const;
    uint64_t imageHigh() const;
    // bytes at a link address from PT_LOAD file contents (nullopt if not file-backed for len bytes)
    std::optional<const uint8_t*> at(uint64_t vaddr, uint64_t len) const;
    bool isExecAddr(uint64_t vaddr) const;
    // as at(), but also inside the flags-0 dynlib segments (dynamic tables only)
    std::optional<const uint8_t*> fileAt(uint64_t vaddr, uint64_t len) const;
    const Segment* loadFor(uint64_t vaddr) const;
    // 8-byte word at a link address after RELATIVE (addend) and R_X86_64_64-with-no-symbol relocations
    std::optional<uint64_t> wordAfterRelative(uint64_t vaddr) const;
    // function start addresses from PT_GNU_EH_FRAME's binary-search table (empty if absent)
    std::vector<uint64_t> ehFrameFunctionStarts() const;
    // C++ landing pads: (FDE pc_begin, landing pad) for every LSDA call-site entry with a landing pad, from the
    // .eh_frame_hdr search table -> FDE -> CIE augmentation ('z', 'L', 'P', 'R') -> LSDA call-site table.
    // Malformed records are skipped (never a build failure: this only adds recompiler entry points).
    // When callArgs is non-null it also receives each LSDA call-site range with the FDE's DW_CFA_GNU_args_size
    // (the stack-argument bytes the unwinder pops before entering a landing pad), for recompc's post-call check.
    struct CallSiteArgs {
        uint64_t begin = 0, end = 0, args = 0;
    };
    std::vector<std::pair<uint64_t, uint64_t>> ehLandingPads(std::vector<CallSiteArgs>* callArgs = nullptr) const;

private:
    void unwrapSelf();
    void parseHeaders();
    void parseDynamic();
    std::string str(uint64_t off) const;
    uint64_t tableOffset(int64_t stdTag, int64_t sceTag, uint64_t size, const char* what) const;

    std::string path_;
    std::vector<uint8_t> data_;
    uint16_t type_ = 0;
    uint8_t osabi_ = 0;
    FileKind kind_ = FileKind::Executable;
    uint64_t entry_ = 0;
    std::vector<Segment> segments_;
    std::map<int64_t, uint64_t> tags_;
    std::vector<std::pair<int64_t, uint64_t>> multiTags_;
    uint64_t strOff_ = 0, strSize_ = 0;
    const Segment* dynlib_ = nullptr;
    std::vector<Symbol> symbols_;
    std::vector<Rela> relas_;
    std::vector<uint8_t> relaRaw_;
    TlsInfo tls_;
    uint64_t init_ = 0, fini_ = 0, pltgot_ = 0;
    Array initArray_, finiArray_, preinitArray_;
    std::optional<uint64_t> ehFrameHdr_;
    std::vector<LibRef> modInfo_, neededMods_, exportLibs_, importLibs_;
    std::vector<std::string> neededSo_;
    std::string soname_, origName_;
    std::map<uint64_t, uint64_t> relWords_;
    std::vector<Segment> dynlibLoads_;
    Param procParam_, moduleParam_;
    bool wasSelf_ = false;
};

// NID helpers (same algorithm as AnyPS5 NidCompute / runtime/prx/tools/nid.py)
std::string computeNid(const std::string& name);
bool looksLikeNid(const std::string& s);
std::string encodeId(uint16_t v);
uint16_t decodeId(const std::string& s);   // throws on bad input

}  // namespace ldr::elf
