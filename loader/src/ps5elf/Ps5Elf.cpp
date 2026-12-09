#include "Ps5Elf.hpp"

#include "../common/nid.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>

namespace ldr::elf {

namespace {

[[noreturn]] void fail(const std::string& file, const std::string& msg) { throw std::runtime_error(file + ": " + msg); }

std::string hex(uint64_t v) {
    std::ostringstream o;
    o << "0x" << std::hex << v;
    return o.str();
}

// standard tags (all listed for reference; not every one is consulted)
#pragma clang diagnostic ignored "-Wunused-const-variable"
#pragma GCC diagnostic ignored "-Wpragmas"
#pragma GCC diagnostic ignored "-Wunused-variable"
constexpr int64_t DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_PLTGOT = 3, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7,
                  DT_RELASZ = 8, DT_RELAENT = 9, DT_STRSZ = 10, DT_SYMENT = 11, DT_INIT = 12, DT_FINI = 13, DT_SONAME = 14,
                  DT_RPATH = 15, DT_SYMBOLIC = 16, DT_REL = 17, DT_RELSZ = 18, DT_RELENT = 19, DT_PLTREL = 20, DT_DEBUG = 21,
                  DT_TEXTREL = 22, DT_JMPREL = 23, DT_BIND_NOW = 24, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26,
                  DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28, DT_RUNPATH = 29, DT_FLAGS = 30, DT_PREINIT_ARRAY = 32,
                  DT_PREINIT_ARRAYSZ = 33, DT_RELACOUNT = 0x6ffffff9, DT_FLAGS_1 = 0x6ffffffb, DT_GNU_HASH = 0x6ffffef5;
// Sony tags (Kyty loader/elf.h, AnyPS5 ElfConstants.hpp)
constexpr int64_t DT_SCE_FINGERPRINT = 0x61000007, DT_SCE_ORIGINAL_FILENAME = 0x61000009, DT_SCE_MODULE_INFO = 0x6100000d,
                  DT_SCE_NEEDED_MODULE = 0x6100000f, DT_SCE_MODULE_ATTR = 0x61000011, DT_SCE_EXPORT_LIB = 0x61000013,
                  DT_SCE_IMPORT_LIB = 0x61000015, DT_SCE_EXPORT_LIB_ATTR = 0x61000017, DT_SCE_IMPORT_LIB_ATTR = 0x61000019,
                  DT_SCE_HASH = 0x61000025, DT_SCE_PLTGOT = 0x61000027, DT_SCE_JMPREL = 0x61000029, DT_SCE_PLTREL = 0x6100002b,
                  DT_SCE_PLTRELSZ = 0x6100002d, DT_SCE_RELA = 0x6100002f, DT_SCE_RELASZ = 0x61000031, DT_SCE_RELAENT = 0x61000033,
                  DT_SCE_STRTAB = 0x61000035, DT_SCE_STRSZ = 0x61000037, DT_SCE_SYMTAB = 0x61000039, DT_SCE_SYMENT = 0x6100003b,
                  DT_SCE_HASHSZ = 0x6100003d, DT_SCE_SYMTABSZ = 0x6100003f, DT_SCE_ORIGINAL_FILENAME_1 = 0x61000041,
                  DT_SCE_MODULE_INFO_1 = 0x61000043, DT_SCE_NEEDED_MODULE_1 = 0x61000045, DT_SCE_EXPORT_LIB_1 = 0x61000047,
                  DT_SCE_IMPORT_LIB_1 = 0x61000049, DT_SCE_IMPORT_LIB_ATTR_1 = 0x6100004b;
// AnyPS5 also accepts these alternative encodings of INIT/FINI arrays (ElfConstants.hpp DT_OS_*)
constexpr int64_t DT_OS_INIT = 0x6000000c, DT_OS_FINI = 0x6000000d, DT_OS_INIT_ARRAY = 0x60000019, DT_OS_FINI_ARRAY = 0x6000001a,
                  DT_OS_INIT_ARRAYSZ = 0x6000001b, DT_OS_FINI_ARRAYSZ = 0x6000001c, DT_OS_PREINIT_ARRAY = 0x60000020,
                  DT_OS_PREINIT_ARRAYSZ = 0x60000021;

bool isMultiTag(int64_t t) {
    return t == DT_NEEDED || t == DT_SCE_MODULE_INFO || t == DT_SCE_MODULE_INFO_1 || t == DT_SCE_NEEDED_MODULE ||
           t == DT_SCE_NEEDED_MODULE_1 || t == DT_SCE_EXPORT_LIB || t == DT_SCE_EXPORT_LIB_1 || t == DT_SCE_IMPORT_LIB ||
           t == DT_SCE_IMPORT_LIB_1 || t == DT_SCE_EXPORT_LIB_ATTR || t == DT_SCE_IMPORT_LIB_ATTR || t == DT_SCE_IMPORT_LIB_ATTR_1 ||
           t == DT_SCE_MODULE_ATTR;
}

const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";

int digitOf(char c) {
    const char* p = std::strchr(kAlphabet, c);
    return (c && p) ? int(p - kAlphabet) : -1;
}

}  // namespace

const char* relocName(uint32_t t) {
    switch (t) {
        case R_X86_64_NONE: return "R_X86_64_NONE";
        case R_X86_64_64: return "R_X86_64_64";
        case R_X86_64_GLOB_DAT: return "R_X86_64_GLOB_DAT";
        case R_X86_64_JUMP_SLOT: return "R_X86_64_JUMP_SLOT";
        case R_X86_64_RELATIVE: return "R_X86_64_RELATIVE";
        case R_X86_64_DTPMOD64: return "R_X86_64_DTPMOD64";
        case R_X86_64_DTPOFF64: return "R_X86_64_DTPOFF64";
        case R_X86_64_TPOFF64: return "R_X86_64_TPOFF64";
        default: return "unsupported";
    }
}

std::string computeNid(const std::string& name) { return nid::compute(name); }

bool looksLikeNid(const std::string& s) {
    if (s.size() != 11) return false;
    for (char c : s)
        if (digitOf(c) < 0) return false;
    return (digitOf(s[10]) & 3) == 0;
}

std::string encodeId(uint16_t v) {
    std::string s;
    if (v < 0x40) s += kAlphabet[v];
    else if (v < 0x1000) { s += kAlphabet[(v >> 6) & 0x3F]; s += kAlphabet[v & 0x3F]; }
    else { s += kAlphabet[(v >> 12) & 0x3F]; s += kAlphabet[(v >> 6) & 0x3F]; s += kAlphabet[v & 0x3F]; }
    return s;
}

uint16_t decodeId(const std::string& s) {
    if (s.empty() || s.size() > 3) throw std::runtime_error("invalid module/library id '" + s + "'");
    uint32_t v = 0;
    for (char c : s) {
        const int d = digitOf(c);
        if (d < 0) throw std::runtime_error("invalid module/library id '" + s + "'");
        v = v * 64 + uint32_t(d);
    }
    if (v > 0xFFFF) throw std::runtime_error("module/library id '" + s + "' exceeds 16 bits");
    return uint16_t(v);
}

// ---------------------------------------------------------------------------------------------------

template <typename T>
static T rd(const std::vector<uint8_t>& d, uint64_t off, const std::string& file) {
    if (off > d.size() || sizeof(T) > d.size() - off) fail(file, "read of " + std::to_string(sizeof(T)) + " bytes at file offset " + hex(off) + " is out of bounds");
    T v;
    std::memcpy(&v, d.data() + off, sizeof v);
    return v;
}

Ps5Elf Ps5Elf::load(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), {});
    return parse(std::move(b), path);
}

Ps5Elf Ps5Elf::parse(std::vector<uint8_t> bytes, const std::string& name) {
    Ps5Elf e;
    e.path_ = name;
    e.data_ = std::move(bytes);
    e.parseHeaders();
    e.parseDynamic();
    return e;
}

// PS4-format SELF as the game ships it (mac/unself.py): header {u32 magic, u8 version, mode, endian, attr, u32 key type,
// u16 header size, u16 meta size, u64 file size, u16 entry count, u16 flags}, then `count` 32-byte segment entries
// {u64 props, u64 offset, u64 filesz, u64 memsz}, then the ELF header and program headers. props bit 11 = the entry
// carries the bytes of program header (props >> 20) & 0xfff; bit 1 = encrypted; bit 3 = compressed. Only plaintext
// is accepted: the blocks are copied to their program-header offsets. Nothing is decrypted.
void Ps5Elf::unwrapSelf() {
    const auto& d = data_;
    if (d.size() < 0x20) fail(path_, "SELF header truncated");
    const uint16_t count = rd<uint16_t>(d, 0x18, path_);
    const uint64_t eo = 0x20 + uint64_t(count) * 0x20;
    if (eo + 64 > d.size() || std::memcmp(d.data() + eo, "\x7f" "ELF", 4) != 0) fail(path_, "SELF: no ELF header after the segment entries");
    if (d[eo + 4] != 2 || d[eo + 5] != 1) fail(path_, "SELF: inner ELF is not ELF64 little-endian");
    const uint64_t phoff = rd<uint64_t>(d, eo + 32, path_);
    const uint16_t phnum = rd<uint16_t>(d, eo + 56, path_);
    if (rd<uint16_t>(d, eo + 54, path_) != 56) fail(path_, "SELF: inner e_phentsize is not 56");
    if (phoff < 64 || phoff > (uint64_t(1) << 32)) fail(path_, "SELF: inner e_phoff " + hex(phoff) + " is not plausible");
    const uint64_t hdrEnd = phoff + uint64_t(phnum) * 56;
    if (eo + hdrEnd > d.size()) fail(path_, "SELF: inner program headers truncated");
    std::vector<Segment> ph(phnum);
    uint64_t size = hdrEnd;
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t o = eo + phoff + uint64_t(i) * 56;
        ph[i].type = rd<uint32_t>(d, o, path_);
        ph[i].offset = rd<uint64_t>(d, o + 8, path_);
        ph[i].filesz = rd<uint64_t>(d, o + 32, path_);
        if (ph[i].filesz) {
            if (ph[i].offset > (uint64_t(1) << 40) || ph[i].filesz > (uint64_t(1) << 40)) fail(path_, "SELF: program header " + std::to_string(i) + " range is not plausible");
            size = std::max(size, ph[i].offset + ph[i].filesz);
        }
    }
    std::vector<uint8_t> img(size, 0);
    std::memcpy(img.data(), d.data() + eo, hdrEnd);
    std::vector<bool> filled(phnum, false);
    unsigned used = 0;
    for (uint16_t k = 0; k < count; ++k) {
        const uint64_t e = 0x20 + uint64_t(k) * 0x20;
        const uint64_t props = rd<uint64_t>(d, e, path_), off = rd<uint64_t>(d, e + 8, path_), fs = rd<uint64_t>(d, e + 16, path_);
        if (!((props >> 11) & 1)) continue;  // no blocks (signature/meta entries)
        if ((props >> 1) & 1) fail(path_, "SELF segment entry " + std::to_string(k) + " is encrypted: only plaintext (fake-signed) SELFs are accepted, nothing is decrypted");
        if ((props >> 3) & 1) fail(path_, "SELF segment entry " + std::to_string(k) + " is compressed: not supported");
        const uint32_t seg = uint32_t((props >> 20) & 0xfff);
        if (seg >= phnum) fail(path_, "SELF segment entry " + std::to_string(k) + " names program header " + std::to_string(seg) + " beyond e_phnum");
        if (fs != ph[seg].filesz) fail(path_, "SELF segment entry " + std::to_string(k) + " size " + hex(fs) + " differs from p_filesz " + hex(ph[seg].filesz));
        if (filled[seg]) fail(path_, "SELF: program header " + std::to_string(seg) + " is carried by two entries");
        if (off > d.size() || fs > d.size() - off) fail(path_, "SELF segment entry " + std::to_string(k) + " exceeds the file");
        std::memcpy(img.data() + ph[seg].offset, d.data() + off, fs);
        filled[seg] = true;
        ++used;
    }
    for (uint16_t i = 0; i < phnum; ++i)
        if (ph[i].type == PT_LOAD && ph[i].filesz && !filled[i])
            fail(path_, "SELF carries no bytes for PT_LOAD " + std::to_string(i));
    if (!used) fail(path_, "SELF carries no segment data");
    data_ = std::move(img);
    wasSelf_ = true;
}

void Ps5Elf::parseHeaders() {
    if (data_.size() >= 4) {
        const uint32_t magic = rd<uint32_t>(data_, 0, path_);
        if (magic == 0x1d3d154fu) unwrapSelf();
        else if (magic == 0xeef51454u)
            fail(path_, "input is a PS5-format SELF container (54 14 F5 EE); only a plain ELF or a plaintext fake-signed SELF is accepted "
                        "(no keys, no decryption)");
    }
    const auto& d = data_;
    if (d.size() < 64) fail(path_, "file too small for an ELF header");
    if (std::memcmp(d.data(), "\x7f" "ELF", 4) != 0) fail(path_, "not an ELF file");
    if (d[4] != 2 || d[5] != 1 || d[6] != 1) fail(path_, "expected a little-endian ELF64 version 1 file");
    osabi_ = d[7];
    type_ = rd<uint16_t>(d, 16, path_);
    if (rd<uint16_t>(d, 18, path_) != 62) fail(path_, "e_machine is not EM_X86_64");
    switch (type_) {
        case ET_EXEC: case ET_SCE_EXEC: case ET_SCE_EXEC_ASLR: kind_ = FileKind::Executable; break;
        case ET_DYN: case ET_SCE_DYNAMIC: kind_ = FileKind::Module; break;
        default: fail(path_, "unsupported e_type " + hex(type_) + " (accepted: ET_SCE_EXEC, ET_SCE_EXEC_ASLR, ET_SCE_DYNAMIC, ET_EXEC, ET_DYN)");
    }
    entry_ = rd<uint64_t>(d, 24, path_);
    const uint64_t phoff = rd<uint64_t>(d, 32, path_);
    const uint16_t phentsize = rd<uint16_t>(d, 54, path_), phnum = rd<uint16_t>(d, 56, path_);
    if (phnum == 0) fail(path_, "no program headers");
    if (phentsize != 56) fail(path_, "e_phentsize is not 56");
    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t o = phoff + uint64_t(i) * 56;
        Segment s;
        s.type = rd<uint32_t>(d, o, path_);
        s.flags = rd<uint32_t>(d, o + 4, path_);
        s.offset = rd<uint64_t>(d, o + 8, path_);
        s.vaddr = rd<uint64_t>(d, o + 16, path_);
        s.filesz = rd<uint64_t>(d, o + 32, path_);
        s.memsz = rd<uint64_t>(d, o + 40, path_);
        s.align = rd<uint64_t>(d, o + 48, path_);
        if (s.type == PT_LOAD || s.type == PT_DYNAMIC || s.type == PT_SCE_DYNLIBDATA || s.type == PT_TLS || s.type == PT_GNU_EH_FRAME) {
            if (s.offset > d.size() || s.filesz > d.size() - s.offset) fail(path_, "segment " + std::to_string(i) + " file range exceeds the file");
        }
        if (s.type == PT_LOAD) {
            if (s.filesz > s.memsz) fail(path_, "PT_LOAD " + std::to_string(i) + " has p_filesz > p_memsz");
            if (s.memsz > ~uint64_t(0) - s.vaddr) fail(path_, "PT_LOAD " + std::to_string(i) + " wraps the address space");
            if (s.flags & ~uint32_t(7)) fail(path_, "PT_LOAD " + std::to_string(i) + " has unknown p_flags " + hex(s.flags));
        }
        segments_.push_back(s);
    }
    // PS5 layout: a flags-0 PT_LOAD holds the dynamic tables (file data, never mapped); it is not an image segment.
    for (const auto& s : segments_)
        if (s.type == PT_LOAD && s.flags == 0 && s.memsz) {
            if (s.memsz != s.filesz) fail(path_, "flags-0 (dynlib) PT_LOAD at " + hex(s.vaddr) + " has p_memsz != p_filesz");
            dynlibLoads_.push_back(s);
        }
    // PT_SCE_RELRO not covered by a PT_LOAD is a loadable RW range (AnyPS5 ElfReader).
    for (auto& r : segments_) {
        if (r.type != PT_SCE_RELRO || r.memsz == 0) continue;
        bool covered = false;
        for (const auto& l : segments_) {
            if (l.type != PT_LOAD || l.memsz == 0) continue;
            const bool overlap = r.vaddr < l.vaddr ? l.vaddr - r.vaddr < r.memsz : r.vaddr - l.vaddr < l.memsz;
            if (!overlap) continue;
        if (l.flags == 0) fail(path_, "PT_SCE_RELRO overlaps the flags-0 dynlib segment");
            if (r.vaddr < l.vaddr || r.memsz > l.memsz - (r.vaddr - l.vaddr)) fail(path_, "PT_SCE_RELRO partially overlaps a PT_LOAD");
            covered = true;
        }
        if (!covered) { r.type = PT_LOAD; r.flags = PF_R | PF_W; }
    }
    // overlapping loads (mapped or dynlib) are an error
    std::vector<Segment> ls;
    for (const auto& s : segments_)
        if (s.type == PT_LOAD && s.memsz) ls.push_back(s);
    std::sort(ls.begin(), ls.end(), [](auto& a, auto& b) { return a.vaddr < b.vaddr; });
    for (size_t i = 1; i < ls.size(); ++i)
        if (ls[i - 1].vaddr + ls[i - 1].memsz > ls[i].vaddr) fail(path_, "overlapping PT_LOAD segments at " + hex(ls[i].vaddr));
    if (loads().empty()) fail(path_, "no PT_LOAD segments with access flags");
    for (const auto& s : segments_) {
        if (s.type == PT_TLS) {
            if (tls_.present) fail(path_, "more than one PT_TLS");
            if (s.memsz == 0) {  // the game's TLS-less modules carry an all-zero PT_TLS
                if (s.filesz) fail(path_, "PT_TLS has p_filesz > p_memsz");
                continue;
            }
            if (s.filesz > s.memsz) fail(path_, "PT_TLS has p_filesz > p_memsz");
            const uint64_t a = s.align ? s.align : 1;
            if (a & (a - 1)) fail(path_, "PT_TLS alignment is not a power of two");
            tls_ = {true, s.vaddr, s.filesz, s.memsz, a, s.offset};
        }
        if (s.type == PT_GNU_EH_FRAME && s.memsz) ehFrameHdr_ = s.vaddr;
        if ((s.type == PT_SCE_PROCPARAM || s.type == PT_SCE_MODULE_PARAM) && s.memsz) {
            Param& p = s.type == PT_SCE_PROCPARAM ? procParam_ : moduleParam_;
            if (p.size) fail(path_, "more than one PT_SCE_PROCPARAM / PT_SCE_MODULE_PARAM");
            const Segment* l = loadFor(s.vaddr);
            if (!l || s.memsz > l->vaddr + l->memsz - s.vaddr) fail(path_, "process/module parameter block at " + hex(s.vaddr) + " is outside every PT_LOAD");
            p = {s.vaddr, s.memsz};
        }
        if (s.type == PT_SCE_DYNLIBDATA) {
            if (dynlib_) fail(path_, "more than one PT_SCE_DYNLIBDATA");
            dynlib_ = &s;
        }
    }
}

std::vector<Segment> Ps5Elf::loads() const {
    std::vector<Segment> v;
    for (const auto& s : segments_)
        if (s.type == PT_LOAD && s.memsz && s.flags) v.push_back(s);
    return v;
}

uint64_t Ps5Elf::imageLow() const {
    uint64_t lo = ~uint64_t(0);
    for (const auto& s : loads()) lo = std::min(lo, s.vaddr);
    return lo;
}
uint64_t Ps5Elf::imageHigh() const {
    uint64_t hi = 0;
    for (const auto& s : loads()) hi = std::max(hi, s.vaddr + s.memsz);
    return hi;
}

const Segment* Ps5Elf::loadFor(uint64_t a) const {
    for (const auto& s : segments_)
        if (s.type == PT_LOAD && s.flags && a >= s.vaddr && a - s.vaddr < s.memsz) return &s;
    return nullptr;
}

std::optional<const uint8_t*> Ps5Elf::at(uint64_t a, uint64_t len) const {
    for (const auto& s : segments_)
        if (s.type == PT_LOAD && s.flags && a >= s.vaddr && a - s.vaddr <= s.filesz && len <= s.filesz - (a - s.vaddr))
            return data_.data() + s.offset + (a - s.vaddr);
    return std::nullopt;
}

std::optional<const uint8_t*> Ps5Elf::fileAt(uint64_t a, uint64_t len) const {
    if (auto p = at(a, len)) return p;
    for (const auto& s : dynlibLoads_)
        if (a >= s.vaddr && a - s.vaddr <= s.filesz && len <= s.filesz - (a - s.vaddr)) return data_.data() + s.offset + (a - s.vaddr);
    return std::nullopt;
}

bool Ps5Elf::isExecAddr(uint64_t a) const {
    const Segment* s = loadFor(a);
    return s && (s->flags & PF_X) && a - s->vaddr < s->filesz;
}

std::string Ps5Elf::str(uint64_t off) const {
    if (off >= strSize_) fail(path_, "string table offset " + hex(off) + " out of bounds (size " + hex(strSize_) + ")");
    const char* p = reinterpret_cast<const char*>(data_.data() + strOff_ + off);
    return std::string(p, strnlen(p, strSize_ - off));
}

uint64_t Ps5Elf::tableOffset(int64_t stdTag, int64_t sceTag, uint64_t size, const char* what) const {
    const bool hasStd = tags_.count(stdTag), hasSce = tags_.count(sceTag);
    if (hasStd && hasSce) fail(path_, std::string("both standard and SCE dynamic tags give the ") + what);
    if (hasSce) {
        if (!dynlib_) fail(path_, std::string(what) + " is given by an SCE tag but there is no PT_SCE_DYNLIBDATA");
        const uint64_t v = tags_.at(sceTag);
        if (v > dynlib_->filesz || size > dynlib_->filesz - v) fail(path_, std::string(what) + " exceeds PT_SCE_DYNLIBDATA");
        return dynlib_->offset + v;
    }
    const uint64_t va = tags_.at(stdTag);
    auto p = fileAt(va, size);
    if (!p) fail(path_, std::string(what) + " at " + hex(va) + " is not file-backed by a PT_LOAD (mapped or flags-0 dynlib)");
    return uint64_t(*p - data_.data());
}

void Ps5Elf::parseDynamic() {
    const Segment* dyn = nullptr;
    for (const auto& s : segments_)
        if (s.type == PT_DYNAMIC) {
            if (dyn) fail(path_, "more than one PT_DYNAMIC");
            dyn = &s;
        }
    if (!dyn) fail(path_, "no PT_DYNAMIC (static executables are not PS5 images)");
    if (dyn->filesz % 16) fail(path_, "PT_DYNAMIC size is not a multiple of 16");
    bool terminated = false;
    for (uint64_t o = dyn->offset; o + 16 <= dyn->offset + dyn->filesz; o += 16) {
        const int64_t tag = rd<int64_t>(data_, o, path_);
        const uint64_t val = rd<uint64_t>(data_, o + 8, path_);
        if (tag == DT_NULL) { terminated = true; break; }
        if (isMultiTag(tag)) { multiTags_.push_back({tag, val}); continue; }
        if (!tags_.emplace(tag, val).second) fail(path_, "duplicate dynamic tag " + hex(uint64_t(tag)));
    }
    if (!terminated) fail(path_, "unterminated dynamic table");
    for (int64_t bad : {DT_REL, DT_RELSZ, DT_RELENT, DT_TEXTREL, DT_RPATH, DT_SYMBOLIC})
        if (tags_.count(bad)) fail(path_, "unsupported dynamic tag " + std::to_string(bad));
    auto has = [&](int64_t t) { return tags_.count(t) != 0; };
    auto get2 = [&](int64_t a, int64_t b) -> std::optional<uint64_t> {
        if (has(a) && has(b)) fail(path_, "both dynamic tags " + hex(uint64_t(a)) + " and " + hex(uint64_t(b)) + " present");
        if (has(a)) return tags_.at(a);
        if (has(b)) return tags_.at(b);
        return std::nullopt;
    };

    // strings
    auto strsz = get2(DT_STRSZ, DT_SCE_STRSZ);
    if (!strsz) fail(path_, "no DT_STRSZ / DT_SCE_STRSZ");
    strSize_ = *strsz;
    strOff_ = tableOffset(DT_STRTAB, DT_SCE_STRTAB, strSize_, "string table");
    if (strSize_ == 0 || data_[strOff_] != 0) fail(path_, "string table does not start with a NUL byte");

    // module / library tables
    auto lib = [&](uint64_t v) { return LibRef{uint16_t(v >> 48), uint16_t(v >> 32), str(v & 0xffffffffu)}; };
    for (auto [t, v] : multiTags_) {
        if (t == DT_NEEDED) neededSo_.push_back(str(v));
        else if (t == DT_SCE_MODULE_INFO || t == DT_SCE_MODULE_INFO_1) modInfo_.push_back(lib(v));
        else if (t == DT_SCE_NEEDED_MODULE || t == DT_SCE_NEEDED_MODULE_1) neededMods_.push_back(lib(v));
        else if (t == DT_SCE_EXPORT_LIB || t == DT_SCE_EXPORT_LIB_1) exportLibs_.push_back(lib(v));
        else if (t == DT_SCE_IMPORT_LIB || t == DT_SCE_IMPORT_LIB_1) importLibs_.push_back(lib(v));
    }
    auto checkUnique = [&](const std::vector<LibRef>& v, const char* what) {
        std::set<uint16_t> ids;
        for (const auto& l : v)
            if (!ids.insert(l.id).second) fail(path_, std::string("duplicate ") + what + " id " + std::to_string(l.id) + " (" + l.name + ")");
    };
    checkUnique(modInfo_, "module-info");
    checkUnique(neededMods_, "needed-module");
    checkUnique(exportLibs_, "export-library");
    checkUnique(importLibs_, "import-library");
    if (has(DT_SONAME)) soname_ = str(tags_.at(DT_SONAME));
    if (auto o = get2(DT_SCE_ORIGINAL_FILENAME, DT_SCE_ORIGINAL_FILENAME_1)) origName_ = str(*o);

    // symbols
    auto syment = get2(DT_SYMENT, DT_SCE_SYMENT);
    if (syment && *syment != 24) fail(path_, "symbol entry size is not 24");
    uint64_t symSize = 0;
    std::optional<uint64_t> hashSyms;
    if (has(DT_HASH)) {
        auto p = fileAt(tags_.at(DT_HASH), 8);
        if (!p) fail(path_, "DT_HASH at " + hex(tags_.at(DT_HASH)) + " is not file-backed");
        uint32_t nbucket, nchain;
        std::memcpy(&nbucket, *p, 4);
        std::memcpy(&nchain, *p + 4, 4);
        if (!fileAt(tags_.at(DT_HASH), 8 + 4 * (uint64_t(nbucket) + nchain))) fail(path_, "DT_HASH table exceeds its segment");
        if (has(DT_SCE_HASHSZ) && tags_.at(DT_SCE_HASHSZ) != 8 + 4 * (uint64_t(nbucket) + nchain))
            fail(path_, "DT_SCE_HASHSZ " + hex(tags_.at(DT_SCE_HASHSZ)) + " disagrees with the DT_HASH header");
        hashSyms = uint64_t(nchain) * 24;
    }
    if (has(DT_SCE_SYMTABSZ)) {
        symSize = tags_.at(DT_SCE_SYMTABSZ);
        if (hashSyms && *hashSyms != symSize)
            fail(path_, "DT_SCE_SYMTABSZ (" + std::to_string(symSize / 24) + " symbols) disagrees with DT_HASH nchain (" + std::to_string(*hashSyms / 24) + ")");
    } else if (hashSyms) {
        symSize = *hashSyms;
    } else if (has(DT_SCE_HASH)) {
        if (!dynlib_) fail(path_, "DT_SCE_HASH without PT_SCE_DYNLIBDATA");
        const uint64_t off = tableOffset(-1, DT_SCE_HASH, 8, "SCE hash table");
        symSize = uint64_t(rd<uint32_t>(data_, off + 4, path_)) * 24;
    } else if (has(DT_SYMTAB) || has(DT_SCE_SYMTAB)) {
        fail(path_, "no symbol count (DT_SCE_SYMTABSZ, DT_HASH or DT_SCE_HASH)");
    }
    if (symSize % 24) fail(path_, "symbol table size is not a multiple of 24");
    std::map<uint16_t, std::string> libName, modName;
    for (const auto& l : importLibs_) libName[l.id] = l.name;
    for (const auto& l : exportLibs_) {
        auto [it, ins] = libName.emplace(l.id, l.name);
        if (!ins && it->second != l.name) fail(path_, "library id " + std::to_string(l.id) + " names both '" + it->second + "' and '" + l.name + "'");
    }
    for (const auto& l : neededMods_) modName[l.id] = l.name;
    for (const auto& l : modInfo_) {
        auto [it, ins] = modName.emplace(l.id, l.name);
        if (!ins && it->second != l.name) fail(path_, "module id " + std::to_string(l.id) + " names both '" + it->second + "' and '" + l.name + "'");
    }
    if (symSize) {
        const uint64_t so = tableOffset(DT_SYMTAB, DT_SCE_SYMTAB, symSize, "symbol table");
        for (uint64_t o = so; o < so + symSize; o += 24) {
            Symbol s;
            s.raw = str(rd<uint32_t>(data_, o, path_));
            const uint8_t info = data_[o + 4];
            s.type = info & 0xf;
            s.bind = info >> 4;
            s.other = data_[o + 5];
            s.shndx = rd<uint16_t>(data_, o + 6, path_);
            s.value = rd<uint64_t>(data_, o + 8, path_);
            s.size = rd<uint64_t>(data_, o + 16, path_);
            if (o == so) {
                if (!s.raw.empty() || info || s.shndx || s.value || s.size) fail(path_, "symbol 0 is not the null symbol");
                symbols_.push_back(s);
                continue;
            }
            const auto h1 = s.raw.find('#');
            if (h1 == std::string::npos) {
                s.nid = s.raw;
            } else {
                const auto h2 = s.raw.find('#', h1 + 1);
                if (h2 == std::string::npos || s.raw.find('#', h2 + 1) != std::string::npos || h1 == 0)
                    fail(path_, "malformed PS5 symbol name '" + s.raw + "' (expected nid#library#module)");
                s.nid = s.raw.substr(0, h1);
                try {
                    s.libId = decodeId(s.raw.substr(h1 + 1, h2 - h1 - 1));
                    s.modId = decodeId(s.raw.substr(h2 + 1));
                } catch (const std::exception& ex) {
                    fail(path_, std::string(ex.what()) + " in symbol '" + s.raw + "'");
                }
                auto li = libName.find(*s.libId);
                auto mi = modName.find(*s.modId);
                if (li == libName.end()) fail(path_, "symbol '" + s.raw + "' names unknown library id " + std::to_string(*s.libId));
                if (mi == modName.end()) fail(path_, "symbol '" + s.raw + "' names unknown module id " + std::to_string(*s.modId));
                s.library = li->second;
                s.module = mi->second;
            }
            if (s.type != 0 && s.type != 1 && s.type != 2 && s.type != 6)
                fail(path_, "symbol '" + s.raw + "' has unsupported type " + std::to_string(s.type) + " (accepted: NOTYPE, OBJECT, FUNC, TLS)");
            if (s.bind > 2) fail(path_, "symbol '" + s.raw + "' has unsupported binding " + std::to_string(s.bind));
            if (s.defined() && s.type == 6) {
                if (!tls_.present || s.value > tls_.memsz) fail(path_, "TLS symbol '" + s.raw + "' outside PT_TLS");
            } else if (s.defined() && s.shndx != 0xfff1 /*SHN_ABS*/ && s.shndx < 0xff00) {
                if (s.value && !loadFor(s.value) && !(s.size == 0 && s.value == imageHigh()))
                    fail(path_, "defined symbol '" + s.raw + "' at " + std::string(hex(s.value)) + " is outside every PT_LOAD");
            }
            symbols_.push_back(s);
        }
    }

    // relocations
    auto readRelas = [&](int64_t aStd, int64_t aSce, int64_t sStd, int64_t sSce, bool plt) {
        auto sz = get2(sStd, sSce);
        if (!sz) {
            if (has(aStd) || has(aSce)) fail(path_, plt ? "DT_JMPREL without size" : "DT_RELA without size");
            return;
        }
        if (*sz == 0) return;
        if (*sz % 24) fail(path_, "relocation table size is not a multiple of 24");
        if (!has(aStd) && !has(aSce)) fail(path_, "relocation size without table");
        const uint64_t off = tableOffset(aStd, aSce, *sz, plt ? "PLT relocation table" : "relocation table");
        relaRaw_.insert(relaRaw_.end(), data_.begin() + off, data_.begin() + off + *sz);
        for (uint64_t o = off; o < off + *sz; o += 24) {
            Rela r;
            r.offset = rd<uint64_t>(data_, o, path_);
            const uint64_t info = rd<uint64_t>(data_, o + 8, path_);
            r.type = uint32_t(info);
            r.sym = uint32_t(info >> 32);
            r.addend = rd<int64_t>(data_, o + 16, path_);
            r.plt = plt;
            relas_.push_back(r);
        }
    };
    if (auto e = get2(DT_RELAENT, DT_SCE_RELAENT); e && *e != 24) fail(path_, "relocation entry size is not 24");
    readRelas(DT_RELA, DT_SCE_RELA, DT_RELASZ, DT_SCE_RELASZ, false);
    if (auto p = get2(DT_PLTREL, DT_SCE_PLTREL); p && *p != 7 /*DT_RELA*/) fail(path_, "DT_PLTREL is not DT_RELA");
    readRelas(DT_JMPREL, DT_SCE_JMPREL, DT_PLTRELSZ, DT_SCE_PLTRELSZ, true);
    std::map<uint64_t, uint64_t> targets;
    for (const auto& r : relas_) {
        if (r.type == R_X86_64_NONE) continue;
        switch (r.type) {
            case R_X86_64_64: case R_X86_64_GLOB_DAT: case R_X86_64_JUMP_SLOT: case R_X86_64_RELATIVE:
            case R_X86_64_DTPMOD64: case R_X86_64_DTPOFF64: case R_X86_64_TPOFF64: break;
            default: fail(path_, "unsupported relocation type " + std::to_string(r.type) + " at " + hex(r.offset));
        }
        if (r.plt && r.type != R_X86_64_JUMP_SLOT) fail(path_, "DT_JMPREL entry at " + hex(r.offset) + " is not R_X86_64_JUMP_SLOT");
        if (r.sym >= symbols_.size()) fail(path_, "relocation at " + hex(r.offset) + " names symbol " + std::to_string(r.sym) + " beyond the symbol table");
        const Segment* seg = loadFor(r.offset);
        if (!seg || r.offset + 8 > seg->vaddr + seg->memsz) fail(path_, "relocation target " + hex(r.offset) + " is outside every PT_LOAD");
        auto nx = targets.lower_bound(r.offset);
        if ((nx != targets.end() && nx->first < r.offset + 8) || (nx != targets.begin() && std::prev(nx)->second > r.offset))
            fail(path_, "overlapping relocations at " + hex(r.offset));
        targets.emplace(r.offset, r.offset + 8);
        if (r.type == R_X86_64_RELATIVE) {
            if (r.sym) fail(path_, "R_X86_64_RELATIVE at " + hex(r.offset) + " has a symbol");
            relWords_[r.offset] = uint64_t(r.addend);
        } else if (r.type == R_X86_64_64 || r.type == R_X86_64_GLOB_DAT || r.type == R_X86_64_JUMP_SLOT) {
            if (r.sym == 0) {
                if (r.type != R_X86_64_64) fail(path_, std::string(relocName(r.type)) + " at " + hex(r.offset) + " without a symbol");
                relWords_[r.offset] = uint64_t(r.addend);
            } else if (symbols_[r.sym].type == 6) {
                fail(path_, std::string(relocName(r.type)) + " at " + hex(r.offset) + " against TLS symbol " + symbols_[r.sym].raw);
            } else if (symbols_[r.sym].defined() && symbols_[r.sym].bind == 0) {
                relWords_[r.offset] = symbols_[r.sym].value + uint64_t(r.addend);  // local definition
            }
        } else {  // TLS relocations
            if (r.sym != 0 && symbols_[r.sym].type != 6) fail(path_, std::string(relocName(r.type)) + " at " + hex(r.offset) + " against non-TLS symbol " + symbols_[r.sym].raw);
            if (r.sym == 0 && !tls_.present) fail(path_, std::string(relocName(r.type)) + " at " + hex(r.offset) + " without PT_TLS");
        }
    }

    // lifecycle
    if (auto v = get2(DT_INIT, DT_OS_INIT)) init_ = *v;
    if (auto v = get2(DT_FINI, DT_OS_FINI)) fini_ = *v;
    if (auto v = get2(DT_PLTGOT, DT_SCE_PLTGOT)) pltgot_ = *v;
    if (init_ && !isExecAddr(init_)) fail(path_, "DT_INIT " + hex(init_) + " is not in an executable segment");
    if (fini_ && !isExecAddr(fini_)) fail(path_, "DT_FINI " + hex(fini_) + " is not in an executable segment");
    auto arr = [&](int64_t a1, int64_t a2, int64_t s1, int64_t s2, Array& out, const char* what) {
        auto a = get2(a1, a2);
        auto s = get2(s1, s2);
        if (!a && !s) return;
        if (!s || (*s && !a)) fail(path_, std::string("incomplete ") + what);
        if (*s % 8) fail(path_, std::string(what) + " size is not a multiple of 8");
        out = {a ? *a : 0, *s / 8};
        if (out.count) {
            const Segment* seg = loadFor(out.vaddr);
            if (!seg || out.vaddr + *s > seg->vaddr + seg->memsz) fail(path_, std::string(what) + " is outside every PT_LOAD");
        }
    };
    arr(DT_INIT_ARRAY, DT_OS_INIT_ARRAY, DT_INIT_ARRAYSZ, DT_OS_INIT_ARRAYSZ, initArray_, "DT_INIT_ARRAY");
    arr(DT_FINI_ARRAY, DT_OS_FINI_ARRAY, DT_FINI_ARRAYSZ, DT_OS_FINI_ARRAYSZ, finiArray_, "DT_FINI_ARRAY");
    arr(DT_PREINIT_ARRAY, DT_OS_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, DT_OS_PREINIT_ARRAYSZ, preinitArray_, "DT_PREINIT_ARRAY");
    // A few shipped PS5 PRX images (notably libc.prx) carry a preinit array even
    // though the ELF ABI reserves it for executables.  Preserve it in the module
    // descriptor; the loader runs it in the normal module-start sequence.
    if (has(DT_FLAGS) && (tags_.at(DT_FLAGS) & ~uint64_t(0x8 /*DF_BIND_NOW*/ | 0x10 /*DF_STATIC_TLS*/)))
        fail(path_, "unsupported DT_FLAGS " + hex(tags_.at(DT_FLAGS)));
}

std::string Ps5Elf::moduleName() const {
    if (!modInfo_.empty()) return modInfo_.front().name;
    std::string n = path_;
    if (auto s = n.find_last_of('/'); s != std::string::npos) n = n.substr(s + 1);
    return n;
}

std::optional<uint64_t> Ps5Elf::wordAfterRelative(uint64_t a) const {
    if (auto it = relWords_.find(a); it != relWords_.end()) return it->second;
    auto p = at(a, 8);
    if (!p) return std::nullopt;
    uint64_t v;
    std::memcpy(&v, *p, 8);
    return v;
}

std::vector<uint64_t> Ps5Elf::ehFrameFunctionStarts() const {
    std::vector<uint64_t> out;
    if (!ehFrameHdr_) return out;
    const uint64_t hdr = *ehFrameHdr_;
    auto p0 = at(hdr, 4);
    if (!p0) fail(path_, ".eh_frame_hdr at " + hex(hdr) + " is not file-backed");
    const uint8_t ver = (*p0)[0], ptrEnc = (*p0)[1], cntEnc = (*p0)[2], tabEnc = (*p0)[3];
    if (ver != 1) fail(path_, ".eh_frame_hdr version " + std::to_string(ver) + " is not 1");
    uint64_t pos = hdr + 4;
    // decode one value; supports absptr/udata4/sdata4/udata8/sdata8 with pcrel/datarel application
    auto decode = [&](uint8_t enc, uint64_t& at_) -> uint64_t {
        if (enc == 0xff) fail(path_, ".eh_frame_hdr: omitted value where one is required");
        const uint8_t fmt = enc & 0x0f, app = enc & 0x70;
        uint64_t v = 0, n = 0;
        auto b = this->at(at_, 8 <= imageHigh() - at_ ? 8 : imageHigh() - at_);
        if (!b) fail(path_, ".eh_frame_hdr: value at " + hex(at_) + " not file-backed");
        switch (fmt) {
            case 0x00: case 0x04: { uint64_t x; std::memcpy(&x, *b, 8); v = x; n = 8; break; }
            case 0x0c: { int64_t x; std::memcpy(&x, *b, 8); v = uint64_t(x); n = 8; break; }
            case 0x03: { uint32_t x; std::memcpy(&x, *b, 4); v = x; n = 4; break; }
            case 0x0b: { int32_t x; std::memcpy(&x, *b, 4); v = uint64_t(int64_t(x)); n = 4; break; }
            default: fail(path_, ".eh_frame_hdr: unsupported pointer format " + hex(fmt));
        }
        if (app == 0x10) v += at_;          // pcrel
        else if (app == 0x30) v += hdr;     // datarel (relative to .eh_frame_hdr start)
        else if (app != 0) fail(path_, ".eh_frame_hdr: unsupported pointer application " + hex(app));
        at_ += n;
        return v;
    };
    (void)decode(ptrEnc, pos);  // eh_frame_ptr
    if (cntEnc == 0xff || tabEnc == 0xff) return out;  // no search table
    const uint64_t count = decode(cntEnc, pos);
    if (count > (imageHigh() - pos) / 8) fail(path_, ".eh_frame_hdr: FDE count " + std::to_string(count) + " exceeds the image");
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t loc = decode(tabEnc, pos);
        (void)decode(tabEnc, pos);  // FDE address
        out.push_back(loc);
    }
    return out;
}

std::vector<std::pair<uint64_t, uint64_t>> Ps5Elf::ehLandingPads(std::vector<CallSiteArgs>* callArgs) const {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    if (!ehFrameHdr_) return out;
    const uint64_t hdr = *ehFrameHdr_;
    const uint64_t hi = imageHigh();
    // bounded readers: false when out of the file-backed image
    auto rd = [&](uint64_t a, void* dst, uint64_t n) -> bool {
        auto p = this->at(a, n);
        if (!p) return false;
        std::memcpy(dst, *p, n);
        return true;
    };
    auto uleb = [&](uint64_t& a, uint64_t& v) -> bool {
        v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            uint8_t b;
            if (!rd(a++, &b, 1)) return false;
            v |= uint64_t(b & 0x7f) << shift;
            if (!(b & 0x80)) return true;
        }
        return false;
    };
    auto sleb = [&](uint64_t& a, int64_t& v) -> bool {
        uint64_t r = 0;
        int shift = 0;
        uint8_t b = 0;
        do {
            if (shift >= 64 || !rd(a++, &b, 1)) return false;
            r |= uint64_t(b & 0x7f) << shift;
            shift += 7;
        } while (b & 0x80);
        if (shift < 64 && (b & 0x40)) r |= ~uint64_t(0) << shift;
        v = int64_t(r);
        return true;
    };
    // DW_EH_PE pointer: format (low 4 bits) + application (pcrel, datarel = .eh_frame_hdr); indirect values are read
    // but not dereferenced (only the personality uses it here and its value is unused)
    auto ptr = [&](uint8_t enc, uint64_t& a, uint64_t& v) -> bool {
        if (enc == 0xff) { v = 0; return true; }
        const uint64_t at0 = a;
        switch (enc & 0x0f) {
            case 0x00: case 0x04: { uint64_t x; if (!rd(a, &x, 8)) return false; v = x; a += 8; break; }
            case 0x0c: { int64_t x; if (!rd(a, &x, 8)) return false; v = uint64_t(x); a += 8; break; }
            case 0x03: { uint32_t x; if (!rd(a, &x, 4)) return false; v = x; a += 4; break; }
            case 0x0b: { int32_t x; if (!rd(a, &x, 4)) return false; v = uint64_t(int64_t(x)); a += 4; break; }
            case 0x02: { uint16_t x; if (!rd(a, &x, 2)) return false; v = x; a += 2; break; }
            case 0x0a: { int16_t x; if (!rd(a, &x, 2)) return false; v = uint64_t(int64_t(x)); a += 2; break; }
            case 0x01: if (!uleb(a, v)) return false; break;
            case 0x09: { int64_t x; if (!sleb(a, x)) return false; v = uint64_t(x); break; }
            default: return false;
        }
        switch (enc & 0x70) {
            case 0x00: break;
            case 0x10: v += at0; break;
            case 0x30: v += hdr; break;
            default: return false;
        }
        return true;
    };
    // Walk one CFI instruction stream (CIE initial instructions or an FDE body), tracking the location and
    // DW_CFA_GNU_args_size in effect. Only args-size transitions are recorded; every other opcode is skipped.
    auto cfiWalk = [&](uint64_t& ip, uint64_t end, uint64_t& cur, uint64_t& args,
                       std::vector<std::pair<uint64_t, uint64_t>>& spans) -> bool {
        while (ip < end) {
            uint8_t op;
            if (!rd(ip++, &op, 1)) return false;
            const uint8_t hi = op & 0xc0, low = op & 0x3f;
            if (hi == 0x40) { cur += low; continue; }  // advance_loc
            if (hi == 0x80) { uint64_t v; if (!uleb(ip, v)) return false; continue; }  // offset
            if (hi == 0xc0) continue;  // restore
            switch (low) {
                case 0x00: continue;  // nop
                case 0x01: { uint64_t v; if (end - ip < 8 || !rd(ip, &v, 8)) return false; ip += 8; cur = v; continue; }
                case 0x02: { uint8_t v; if (!rd(ip, &v, 1)) return false; ++ip; cur += v; continue; }
                case 0x03: { uint16_t v; if (end - ip < 2 || !rd(ip, &v, 2)) return false; ip += 2; cur += v; continue; }
                case 0x04: { uint32_t v; if (end - ip < 4 || !rd(ip, &v, 4)) return false; ip += 4; cur += v; continue; }
                case 0x05: { uint64_t r, o; if (!uleb(ip, r) || !uleb(ip, o)) return false; continue; }
                case 0x06: { uint64_t r; if (!uleb(ip, r)) return false; continue; }
                case 0x07: { uint64_t r; if (!uleb(ip, r)) return false; continue; }
                case 0x08: { uint64_t r; if (!uleb(ip, r)) return false; continue; }
                case 0x09: { uint64_t r, n; if (!uleb(ip, r) || !uleb(ip, n)) return false; continue; }
                case 0x0a: case 0x0b: continue;  // remember_state / restore_state
                case 0x0c: { uint64_t r, o; if (!uleb(ip, r) || !uleb(ip, o)) return false; continue; }
                case 0x0d: { uint64_t r; if (!uleb(ip, r)) return false; continue; }
                case 0x0e: { uint64_t o; if (!uleb(ip, o)) return false; continue; }
                case 0x0f: { uint64_t n; if (!uleb(ip, n) || n > end - ip) return false; ip += n; continue; }
                case 0x10: { uint64_t r, n; if (!uleb(ip, r) || !uleb(ip, n) || n > end - ip) return false; ip += n; continue; }
                case 0x11: { uint64_t r; int64_t o; if (!uleb(ip, r) || !sleb(ip, o)) return false; continue; }
                case 0x12: { uint64_t r; int64_t o; if (!uleb(ip, r) || !sleb(ip, o)) return false; continue; }
                case 0x13: { int64_t o; if (!sleb(ip, o)) return false; continue; }
                case 0x14: { uint64_t r, o; if (!uleb(ip, r) || !uleb(ip, o)) return false; continue; }
                case 0x15: { uint64_t r; int64_t o; if (!uleb(ip, r) || !sleb(ip, o)) return false; continue; }
                case 0x16: { uint64_t r, n; if (!uleb(ip, r) || !uleb(ip, n) || n > end - ip) return false; ip += n; continue; }
                case 0x2d: continue;  // GNU_window_save / AArch64 negate_ra_state
                case 0x2e: {  // DW_CFA_GNU_args_size
                    uint64_t v;
                    if (!uleb(ip, v)) return false;
                    args = v;
                    spans.emplace_back(cur, v);
                    continue;
                }
                case 0x2f: { uint64_t r, o; if (!uleb(ip, r) || !uleb(ip, o)) return false; continue; }
                default: return false;
            }
        }
        return true;
    };
    uint8_t h[4];
    if (!rd(hdr, h, 4) || h[0] != 1 || h[2] == 0xff || h[3] == 0xff) return out;
    uint64_t pos = hdr + 4, ehFrame = 0, count = 0;
    if (!ptr(h[1], pos, ehFrame) || !ptr(h[2], pos, count) || count > (hi - pos) / 8) return out;
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t loc = 0, fde = 0;
        if (!ptr(h[3], pos, loc) || !ptr(h[3], pos, fde)) return out;
        // FDE: length, CIE pointer (relative to its own field)
        uint32_t len32, ciePtr;
        if (!rd(fde, &len32, 4) || len32 == 0 || len32 == 0xffffffffu) continue;
        const uint64_t fdeEnd = fde + 4 + len32;
        if (!rd(fde + 4, &ciePtr, 4) || ciePtr == 0) continue;
        const uint64_t cie = fde + 4 - ciePtr;
        // CIE: length, id 0, version, augmentation string, code/data alignment, return register, aug data
        uint32_t cieLen, cieId;
        uint8_t ver;
        if (!rd(cie, &cieLen, 4) || cieLen == 0xffffffffu || !rd(cie + 4, &cieId, 4) || cieId != 0 || !rd(cie + 8, &ver, 1)) continue;
        uint64_t a = cie + 9;
        std::string aug;
        for (char ch; rd(a, &ch, 1) && ch; ++a) aug += ch;
        ++a;
        if (aug.empty() || aug[0] != 'z') continue;  // no augmentation data: no LSDA
        uint64_t tmp;
        int64_t stmp;
        if (!uleb(a, tmp) || !sleb(a, stmp)) continue;
        if (ver == 1) ++a; else if (!uleb(a, tmp)) continue;
        uint64_t augLen;
        if (!uleb(a, augLen)) continue;
        const uint64_t cieEnd = cie + 4 + cieLen;
        if (a > cieEnd || augLen > cieEnd - a) continue;
        const uint64_t augEnd = a + augLen;
        uint8_t lsdaEnc = 0xff, fdeEnc = 0x00;
        bool ok = true;
        for (size_t k = 1; k < aug.size() && ok; ++k) {
            uint8_t enc;
            switch (aug[k]) {
                case 'L': ok = rd(a++, &lsdaEnc, 1); break;
                case 'R': ok = rd(a++, &fdeEnc, 1); break;
                case 'P': ok = rd(a++, &enc, 1) && ptr(enc & 0x7f, a, tmp); break;
                case 'S': case 'B': break;
                default: ok = false;
            }
        }
        if (!ok || lsdaEnc == 0xff) continue;
        // FDE body: pc_begin, pc_range (format of R, no application), aug length, LSDA pointer
        uint64_t b = fde + 8, pcBegin, pcRange, fAugLen, lsda;
        if (!ptr(fdeEnc, b, pcBegin) || !ptr(fdeEnc & 0x0f, b, pcRange) || !uleb(b, fAugLen)) continue;
        if (pcRange > ~uint64_t(0) - pcBegin) continue;
        const uint64_t lsdaAt = b;
        if (lsdaAt > fdeEnd || fAugLen > fdeEnd - lsdaAt) continue;
        const uint64_t fdeInstStart = lsdaAt + fAugLen;
        if (!ptr(lsdaEnc, b, lsda) || lsda == 0) continue;
        // DW_CFA_GNU_args_size in effect over each call site: parse the CIE initial instructions and the FDE
        // body, then intersect the args-size spans with each protected call-site range.
        std::vector<std::pair<uint64_t, uint64_t>> argsAt;  // (pc where the value takes effect, bytes)
        if (callArgs) {
            const uint64_t pcEnd = pcBegin + pcRange;
            uint64_t ip = augEnd, cur = pcBegin, args = 0;
            argsAt.emplace_back(pcBegin, 0);
            if (!cfiWalk(ip, cieEnd, cur, args, argsAt)) continue;
            ip = fdeInstStart;
            cur = pcBegin;
            if (!cfiWalk(ip, fdeEnd, cur, args, argsAt)) continue;
            (void)pcEnd;
        }
        // LSDA header
        uint64_t l = lsda, lpStart = pcBegin, ttype;
        uint8_t lpEnc, ttEnc, csEnc;
        if (!rd(l++, &lpEnc, 1)) continue;
        if (lpEnc != 0xff && !ptr(lpEnc, l, lpStart)) continue;
        if (!rd(l++, &ttEnc, 1)) continue;
        if (ttEnc != 0xff && !uleb(l, ttype)) continue;
        uint64_t csLen;
        if (!rd(l++, &csEnc, 1) || !uleb(l, csLen) || csLen > hi - l) continue;
        const uint64_t csEnd = l + csLen;
        while (l < csEnd) {
            uint64_t start, range, lp, action;
            if (!ptr(csEnc, l, start) || !ptr(csEnc, l, range) || !ptr(csEnc, l, lp) || !uleb(l, action)) break;
            if (lp != 0) {
                const uint64_t pad = lpStart + lp;
                if (pad >= pcBegin && pad < pcBegin + pcRange) {
                    out.emplace_back(pcBegin, pad);
                    const uint64_t csBegin = lpStart + start;
                    if (callArgs && range && range <= ~uint64_t(0) - csBegin) {
                        const uint64_t csEndAddr = csBegin + range;
                        for (size_t i = 0; i < argsAt.size(); ++i) {
                            const uint64_t sb = argsAt[i].first;
                            const uint64_t se = i + 1 < argsAt.size() ? argsAt[i + 1].first : pcBegin + pcRange;
                            if (!argsAt[i].second || se <= csBegin || sb >= csEndAddr) continue;
                            callArgs->push_back({sb > csBegin ? sb : csBegin, se < csEndAddr ? se : csEndAddr, argsAt[i].second});
                        }
                    }
                }
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (callArgs) {
        std::sort(callArgs->begin(), callArgs->end(), [](const CallSiteArgs& a, const CallSiteArgs& b) {
            return a.begin != b.begin ? a.begin < b.begin : a.end < b.end;
        });
        callArgs->erase(std::unique(callArgs->begin(), callArgs->end(), [](const CallSiteArgs& a, const CallSiteArgs& b) {
            return a.begin == b.begin && a.end == b.end && a.args == b.args;
        }), callArgs->end());
    }
    return out;
}

}  // namespace ldr::elf
