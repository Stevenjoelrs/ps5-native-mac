#include "Elf.hpp"

#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
#include <stdexcept>

namespace recomp {

namespace {
template <typename T>
T rd(const std::vector<uint8_t>& d, uint64_t off) {
    if (off + sizeof(T) > d.size() || off + sizeof(T) < off)
        throw std::runtime_error("ELF: read out of bounds at file offset 0x" + std::to_string(off) + " (" + std::to_string(sizeof(T)) + " bytes)");
    T v;
    std::memcpy(&v, d.data() + off, sizeof(T));
    return v;
}
std::string cstr(const std::vector<uint8_t>& d, uint64_t off) {
    if (off >= d.size()) throw std::runtime_error("ELF: string out of bounds");
    const char* p = reinterpret_cast<const char*>(d.data() + off);
    size_t n = strnlen(p, d.size() - off);
    return std::string(p, n);
}

constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PT_DYNAMIC = 2;
constexpr uint32_t PT_SCE_DYNLIBDATA = 0x61000000;
constexpr int64_t DT_NULL = 0;
constexpr int64_t DT_RELA = 7;
constexpr int64_t DT_RELASZ = 8;
constexpr int64_t DT_RELAENT = 9;
constexpr int64_t DT_SYMTAB = 6;
constexpr int64_t DT_SYMENT = 11;
constexpr int64_t DT_STRTAB = 5;
constexpr int64_t DT_STRSZ = 10;
constexpr int64_t DT_JMPREL = 23;
constexpr int64_t DT_PLTRELSZ = 2;
constexpr int64_t DT_SCE_JMPREL = 0x61000029;
constexpr int64_t DT_SCE_PLTRELSZ = 0x6100002d;
constexpr int64_t DT_SCE_RELA = 0x6100002f;
constexpr int64_t DT_SCE_RELASZ = 0x61000031;
constexpr int64_t DT_SCE_RELAENT = 0x61000033;
constexpr int64_t DT_SCE_STRTAB = 0x61000035;
constexpr int64_t DT_SCE_STRSZ = 0x61000037;
constexpr int64_t DT_SCE_SYMTAB = 0x61000039;
constexpr int64_t DT_SCE_SYMENT = 0x6100003b;
constexpr int64_t DT_SCE_SYMTABSZ = 0x6100003f;
constexpr int64_t DT_SCE_EXPORT_LIB = 0x61000013;
constexpr int64_t DT_SCE_IMPORT_LIB = 0x61000015;
constexpr int64_t DT_SCE_EXPORT_LIB_V2 = 0x61000047;
constexpr int64_t DT_SCE_IMPORT_LIB_V2 = 0x61000049;
constexpr int64_t DT_SCE_NEEDED_MODULE = 0x6100000f;
constexpr int64_t DT_SCE_MODULE_INFO = 0x6100000d;
constexpr int64_t DT_SCE_NEEDED_MODULE_V2 = 0x61000045;
constexpr int64_t DT_SCE_MODULE_INFO_V2 = 0x61000043;

uint64_t decodeSceId(std::string_view encoded) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    if (encoded.empty() || encoded.size() > 11) return std::numeric_limits<uint64_t>::max();
    uint64_t value = 0;
    for (char c : encoded) {
        const size_t digit = alphabet.find(c);
        if (digit == std::string_view::npos) return std::numeric_limits<uint64_t>::max();
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 64) return std::numeric_limits<uint64_t>::max();
        value = value * 64 + digit;
    }
    return value;
}

uint64_t firstTag(const std::map<int64_t, std::vector<uint64_t>>& tags, int64_t tag) {
    auto it = tags.find(tag);
    return it == tags.end() || it->second.empty() ? 0 : it->second.front();
}
}  // namespace

ElfFile ElfFile::load(const std::string& path) {
    ElfFile f;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    f.data_.assign(std::istreambuf_iterator<char>(in), {});
    const auto& d = f.data_;
    if (d.size() < 64 || std::memcmp(d.data(), "\x7f" "ELF", 4) != 0) throw std::runtime_error("not an ELF file: " + path);
    if (d[4] != 2 || d[5] != 1) throw std::runtime_error("only ELF64 little-endian is supported");
    f.type_ = rd<uint16_t>(d, 16);
    f.machine_ = rd<uint16_t>(d, 18);
    if (f.machine_ != 62) throw std::runtime_error("e_machine is not EM_X86_64");
    f.entry_ = rd<uint64_t>(d, 24);
    const uint64_t phoff = rd<uint64_t>(d, 32), shoff = rd<uint64_t>(d, 40);
    const uint16_t phentsize = rd<uint16_t>(d, 54), phnum = rd<uint16_t>(d, 56);
    const uint16_t shentsize = rd<uint16_t>(d, 58), shnum = rd<uint16_t>(d, 60), shstrndx = rd<uint16_t>(d, 62);
    // Some decrypted PRX images retain stale section-header fields pointing
    // past EOF. PS5 consumers use PT_DYNAMIC instead; treat such a table as
    // absent while preserving ordinary sectioned ELF parsing when valid.
    const bool hasValidSectionTable = shoff && shnum && shentsize >= 64 && shoff <= d.size() && shnum <= (d.size() - shoff) / shentsize;

    for (uint16_t i = 0; i < phnum; ++i) {
        const uint64_t o = phoff + uint64_t(i) * phentsize;
        Segment s;
        s.type = rd<uint32_t>(d, o);
        s.flags = rd<uint32_t>(d, o + 4);
        s.offset = rd<uint64_t>(d, o + 8);
        s.vaddr = rd<uint64_t>(d, o + 16);
        s.filesz = rd<uint64_t>(d, o + 32);
        s.memsz = rd<uint64_t>(d, o + 40);
        s.align = rd<uint64_t>(d, o + 48);
        if (s.type == PT_LOAD && (s.offset + s.filesz > d.size() || s.filesz > s.memsz)) throw std::runtime_error("ELF: bad PT_LOAD");
        f.segments_.push_back(s);
    }

    // PS4/PS5 production images generally have no section table.  Parse the
    // dynamic table first so symbols and relocations remain available to the
    // same callers that use .dynsym/.rela in a conventional ELF.
    const Segment* dynSeg = nullptr;
    const Segment* sceDynLibData = nullptr;
    for (const auto& s : f.segments_) {
        if (s.type == PT_DYNAMIC) dynSeg = &s;
        if (s.type == PT_SCE_DYNLIBDATA) sceDynLibData = &s;
    }
    if (dynSeg) {
        if (dynSeg->offset + dynSeg->filesz > d.size() || dynSeg->filesz % 16 != 0)
            throw std::runtime_error("ELF: bad PT_DYNAMIC");
        for (uint64_t o = dynSeg->offset; o < dynSeg->offset + dynSeg->filesz; o += 16) {
            const int64_t tag = rd<int64_t>(d, o);
            const uint64_t value = rd<uint64_t>(d, o + 8);
            if (tag == DT_NULL) break;
            f.dynamicTags_[tag].push_back(value);
        }
    }

    auto vaddrToOffset = [&](uint64_t addr, uint64_t len = 1) -> std::optional<uint64_t> {
        for (const auto& s : f.segments_) {
            if (s.type != PT_LOAD) continue;
            if (addr < s.vaddr || addr - s.vaddr > s.filesz || len > s.filesz - (addr - s.vaddr)) continue;
            const uint64_t off = s.offset + (addr - s.vaddr);
            if (off <= d.size() && len <= d.size() - off) return off;
        }
        return std::nullopt;
    };
    auto dynamicTableOffset = [&](int64_t standardTag, int64_t sceTag) -> std::optional<uint64_t> {
        // An SCE table offset is relative to PT_SCE_DYNLIBDATA, so 0 is a valid offset: test the
        // tag's presence, not its value (review AF-RECOMP #9).
        const auto sceIt = f.dynamicTags_.find(sceTag);
        const bool hasSce = sceTag != DT_NULL && sceIt != f.dynamicTags_.end() && !sceIt->second.empty();
        const uint64_t sce = hasSce ? sceIt->second.front() : 0;
        if (hasSce && sceDynLibData) {
            if (sce > sceDynLibData->filesz || sceDynLibData->offset > d.size() - sce) return std::nullopt;
            return sceDynLibData->offset + sce;
        }
        const uint64_t addr = firstTag(f.dynamicTags_, standardTag);
        if (!addr) return std::nullopt;
        return vaddrToOffset(addr);
    };
    auto dynamicTableSize = [&](int64_t standardTag, int64_t sceTag) -> uint64_t {
        const uint64_t sce = firstTag(f.dynamicTags_, sceTag);
        if (sce) return sce;
        return firstTag(f.dynamicTags_, standardTag);
    };

    const auto strtabOffset = dynamicTableOffset(DT_STRTAB, DT_SCE_STRTAB);
    const uint64_t strtabSize = dynamicTableSize(DT_STRSZ, DT_SCE_STRSZ);
    auto dynamicString = [&](uint32_t nameOff) -> std::string {
        if (!strtabOffset || nameOff >= strtabSize || *strtabOffset > d.size() - nameOff)
            return {};
        const uint64_t off = *strtabOffset + nameOff;
        const uint64_t max = std::min<uint64_t>(strtabSize - nameOff, d.size() - off);
        const char* p = reinterpret_cast<const char*>(d.data() + off);
        return std::string(p, strnlen(p, max));
    };

    const auto symtabOffset = dynamicTableOffset(DT_SYMTAB, DT_SCE_SYMTAB);
    const uint64_t symtabSize = dynamicTableSize(DT_SCE_SYMTABSZ, DT_SCE_SYMTABSZ);
    const uint64_t symEntTag = dynamicTableSize(DT_SYMENT, DT_SCE_SYMENT);
    const uint64_t symEnt = symEntTag ? symEntTag : 24;
    // A sectioned ELF will be populated by the .symtab/.dynsym pass below;
    // only use the dynamic table as the primary symbol source for the
    // sectionless PS4/PS5 layout to avoid duplicate entries.
    if (!hasValidSectionTable && symtabOffset && symEnt >= 24 && symtabSize >= symEnt && *symtabOffset <= d.size() - symtabSize) {
        const uint64_t count = symtabSize / symEnt;
        for (uint64_t i = 0; i < count; ++i) {
            const uint64_t o = *symtabOffset + i * symEnt;
            Symbol sym;
            const uint32_t name = rd<uint32_t>(d, o);
            const uint8_t info = rd<uint8_t>(d, o + 4);
            sym.name = dynamicString(name);
            sym.type = info & 0xf;
            sym.bind = info >> 4;
            sym.shndx = rd<uint16_t>(d, o + 6);
            sym.value = rd<uint64_t>(d, o + 8);
            sym.size = rd<uint64_t>(d, o + 16);
            f.symbols_.push_back(std::move(sym));
        }

        // SCE dynamic symbol names encode imports as
        // `<nid>#<base64 library id>#<base64 module id>`.  The associated
        // library/module declaration tags carry the human-readable names.
        // Keep the records separate from Symbol so the linker can resolve by
        // (library, module, NID) without depending on Sony's encoded spelling.
        // Import and export IDs are separate namespaces (AnyPS5 GuestImageReader keeps
        // moduleImports and moduleExports apart): an undefined symbol's `#lib#mod` IDs name
        // DT_SCE_IMPORT_LIB / DT_SCE_NEEDED_MODULE entries, a defined symbol's name
        // DT_SCE_EXPORT_LIB / DT_SCE_MODULE_INFO entries (review AF-RECOMP #2).
        std::map<uint64_t, std::string> importLibraries, exportLibraries;
        std::map<uint64_t, std::string> importModules, exportModules;
        auto addNames = [&](int64_t tag, std::map<uint64_t, std::string>& out) {
            const auto it = f.dynamicTags_.find(tag);
            if (it == f.dynamicTags_.end()) return;
            for (uint64_t descriptor : it->second) {
                const uint64_t id = descriptor >> 48;
                const uint32_t nameOffset = static_cast<uint32_t>(descriptor);
                const std::string name = dynamicString(nameOffset);
                if (!name.empty()) out[id] = name;
            }
        };
        for (int64_t tag : {DT_SCE_IMPORT_LIB, DT_SCE_IMPORT_LIB_V2}) addNames(tag, importLibraries);
        for (int64_t tag : {DT_SCE_EXPORT_LIB, DT_SCE_EXPORT_LIB_V2}) addNames(tag, exportLibraries);
        for (int64_t tag : {DT_SCE_NEEDED_MODULE, DT_SCE_NEEDED_MODULE_V2}) addNames(tag, importModules);
        for (int64_t tag : {DT_SCE_MODULE_INFO, DT_SCE_MODULE_INFO_V2}) addNames(tag, exportModules);
        auto nameOf = [](const std::map<uint64_t, std::string>& names, uint64_t id) {
            const auto it = names.find(id);
            return it != names.end() ? it->second : ("?" + std::to_string(id));
        };
        for (size_t i = 0; i < f.symbols_.size(); ++i) {
            const auto& sym = f.symbols_[i];
            if (sym.name.empty()) continue;
            const size_t first = sym.name.find('#');
            if (first == std::string::npos) continue;
            const size_t second = sym.name.find('#', first + 1);
            if (second == std::string::npos || second == first + 1 || second + 1 >= sym.name.size()) continue;
            const uint64_t libraryId = decodeSceId(std::string_view(sym.name).substr(first + 1, second - first - 1));
            const uint64_t moduleId = decodeSceId(std::string_view(sym.name).substr(second + 1));
            if (libraryId == std::numeric_limits<uint64_t>::max() || moduleId == std::numeric_limits<uint64_t>::max()) continue;
            const bool undefined = sym.shndx == 0;
            const std::string library = nameOf(undefined ? importLibraries : exportLibraries, libraryId);
            const std::string module = nameOf(undefined ? importModules : exportModules, moduleId);
            if (undefined) {
                Import item;
                item.nid = sym.name.substr(0, first);
                item.library = library;
                item.module = module;
                item.type = sym.type;
                item.symbolIndex = i;
                f.imports_.push_back(std::move(item));
            } else {
                Export item;
                item.nid = sym.name.substr(0, first);
                item.library = library;
                item.module = module;
                item.type = sym.type;
                item.value = sym.value;
                item.symbolIndex = i;
                f.exports_.push_back(std::move(item));
            }
        }
    }

    auto applyRelocations = [&](std::optional<uint64_t> table, uint64_t bytes, uint64_t ent) {
        if (!table || ent < 24 || bytes < ent || *table > d.size() - bytes) return;
        const uint64_t count = bytes / ent;
        for (uint64_t i = 0; i < count; ++i) {
            const uint64_t o = *table + i * ent;
            const uint64_t where = rd<uint64_t>(d, o);
            const uint64_t info = rd<uint64_t>(d, o + 8);
            const int64_t addend = rd<int64_t>(d, o + 16);
            const uint32_t type = static_cast<uint32_t>(info);
            const uint32_t symIdx = static_cast<uint32_t>(info >> 32);
            if (!hasValidSectionTable) f.relocations_.push_back(Relocation{where, type, symIdx, addend});
            uint64_t value = 0;
            bool resolved = false;
            if (type == 8 /* R_X86_64_RELATIVE */) {
                value = static_cast<uint64_t>(addend);
                resolved = true;
            } else if (type == 1 /* R_X86_64_64 */) {
                if (symIdx == 0) {
                    value = static_cast<uint64_t>(addend);
                    resolved = true;
                } else if (symIdx < f.symbols_.size() && f.symbols_[symIdx].shndx != 0 && f.symbols_[symIdx].value) {
                    value = f.symbols_[symIdx].value + static_cast<uint64_t>(addend);
                    resolved = true;
                }
            }
            if (resolved) f.relocWords_[where] = value;
        }
    };
    const uint64_t relaEntTag = dynamicTableSize(DT_RELAENT, DT_SCE_RELAENT);
    const uint64_t relaEnt = relaEntTag ? relaEntTag : 24;
    applyRelocations(dynamicTableOffset(DT_RELA, DT_SCE_RELA), dynamicTableSize(DT_RELASZ, DT_SCE_RELASZ), relaEnt);
    // PS4/PS5 images keep the PLT (R_X86_64_JUMP_SLOT) table behind the SCE tags, dynlibdata-relative
    // like DT_SCE_RELA (AnyPS5 GuestImageReader copyRelocations(23, 0x61000029, 2, 0x6100002d)).
    applyRelocations(dynamicTableOffset(DT_JMPREL, DT_SCE_JMPREL), dynamicTableSize(DT_PLTRELSZ, DT_SCE_PLTRELSZ), relaEnt);

    if (hasValidSectionTable) {
        std::vector<std::pair<uint32_t, Section>> raw;
        for (uint16_t i = 0; i < shnum; ++i) {
            const uint64_t o = shoff + uint64_t(i) * shentsize;
            Section s;
            uint32_t nameOff = rd<uint32_t>(d, o);
            s.type = rd<uint32_t>(d, o + 4);
            s.flags = rd<uint64_t>(d, o + 8);
            s.addr = rd<uint64_t>(d, o + 16);
            s.offset = rd<uint64_t>(d, o + 24);
            s.size = rd<uint64_t>(d, o + 32);
            raw.push_back({nameOff, s});
        }
        if (shstrndx >= raw.size()) throw std::runtime_error("ELF: bad e_shstrndx");
        const uint64_t strOff = raw[shstrndx].second.offset;
        for (auto& [nameOff, s] : raw) {
            s.name = cstr(d, strOff + nameOff);
            f.sections_.push_back(s);
        }
        // Symbol table (.symtab preferred, else .dynsym).  Sectioned ELF is
        // allowed to add symbols not present in the dynamic table.
        for (const char* want : {".symtab", ".dynsym"}) {
            for (size_t i = 0; i < f.sections_.size(); ++i) {
                const auto& s = f.sections_[i];
                if (s.name != want) continue;
                const uint64_t linkOff = shoff + uint64_t(i) * shentsize + 40;
                const uint32_t link = rd<uint32_t>(d, linkOff);
                if (link >= f.sections_.size()) throw std::runtime_error("ELF: bad symtab link");
                const uint64_t strtab = f.sections_[link].offset;
                for (uint64_t o = s.offset; o + 24 <= s.offset + s.size; o += 24) {
                    Symbol sym;
                    sym.name = cstr(d, strtab + rd<uint32_t>(d, o));
                    const uint8_t info = rd<uint8_t>(d, o + 4);
                    sym.type = info & 0xf;
                    sym.bind = info >> 4;
                    sym.shndx = rd<uint16_t>(d, o + 6);
                    sym.value = rd<uint64_t>(d, o + 8);
                    sym.size = rd<uint64_t>(d, o + 16);
                    f.symbols_.push_back(sym);
                }
            }
            if (!f.symbols_.empty()) break;
        }
        // Conventional ELF images keep imports/exports in a sectioned
        // .dynsym just like PS5's sectionless SCE images keep them behind
        // PT_DYNAMIC. Classify the encoded NID records here as well so the
        // same package linker path works for test fixtures and host-built
        // PRX providers.
        for (size_t i = 0; i < f.symbols_.size(); ++i) {
            const auto& sym = f.symbols_[i];
            if (sym.name.empty()) continue;
            const size_t first = sym.name.find('#');
            if (first == std::string::npos) continue;
            const size_t second = sym.name.find('#', first + 1);
            if (second == std::string::npos || second == first + 1 || second + 1 >= sym.name.size()) continue;
            const uint64_t libraryId = decodeSceId(std::string_view(sym.name).substr(first + 1, second - first - 1));
            const uint64_t moduleId = decodeSceId(std::string_view(sym.name).substr(second + 1));
            if (libraryId == std::numeric_limits<uint64_t>::max() || moduleId == std::numeric_limits<uint64_t>::max()) continue;
            const std::string library = "?" + std::to_string(libraryId);
            const std::string module = "?" + std::to_string(moduleId);
            if (sym.shndx == 0) {
                f.imports_.push_back(Import{sym.name.substr(0, first), library, module, sym.type, i});
            } else {
                f.exports_.push_back(Export{sym.name.substr(0, first), library, module, sym.type, sym.value, i});
            }
        }
        // Dynamic relocations that produce pointers (function pointers, vtables).
        for (const auto& s : f.sections_) {
            if (s.type != 4 /*SHT_RELA*/ || !s.alloc()) continue;
            for (uint64_t o = s.offset; o + 24 <= s.offset + s.size; o += 24) {
                const uint64_t off = rd<uint64_t>(d, o), info = rd<uint64_t>(d, o + 8);
                const int64_t addend = rd<int64_t>(d, o + 16);
                const uint32_t type = static_cast<uint32_t>(info), symIdx = static_cast<uint32_t>(info >> 32);
                f.relocations_.push_back(Relocation{off, type, symIdx, addend});
                if (type == 8) f.relocWords_[off] = static_cast<uint64_t>(addend);  // R_X86_64_RELATIVE
                else if (type == 1 && symIdx == 0) f.relocWords_[off] = static_cast<uint64_t>(addend);
            }
        }
    }
    return f;
}

std::optional<const uint8_t*> ElfFile::at(uint64_t addr, uint64_t len) const {
    for (const auto& s : segments_) {
        if (s.type != 1) continue;
        if (addr >= s.vaddr && addr + len <= s.vaddr + s.filesz && addr + len >= addr) return data_.data() + s.offset + (addr - s.vaddr);
    }
    return std::nullopt;
}

bool ElfFile::isExecAddr(uint64_t addr) const {
    for (const auto& s : sections_)
        if (s.exec() && s.alloc() && addr >= s.addr && addr < s.addr + s.size) return true;
    if (sections_.empty())
        for (const auto& s : segments_)
            if (s.type == 1 && (s.flags & 1) && addr >= s.vaddr && addr < s.vaddr + s.filesz) return true;
    return false;
}

const Section* ElfFile::sectionFor(uint64_t addr) const {
    for (const auto& s : sections_)
        if (s.alloc() && addr >= s.addr && addr < s.addr + s.size) return &s;
    return nullptr;
}

const Section* ElfFile::section(const std::string& name) const {
    for (const auto& s : sections_)
        if (s.name == name) return &s;
    return nullptr;
}

std::optional<uint64_t> ElfFile::readPtr(uint64_t addr) const {
    if (auto it = relocWords_.find(addr); it != relocWords_.end()) return it->second;
    auto p = at(addr, 8);
    if (!p) return std::nullopt;
    uint64_t v;
    std::memcpy(&v, *p, 8);
    return v;
}

const Symbol* ElfFile::symbolAt(uint64_t addr) const {
    const Symbol* best = nullptr;
    for (const auto& s : symbols_) {
        if (s.value != addr || s.shndx == 0 || s.name.empty()) continue;
        if (s.type == 2) return &s;  // STT_FUNC wins
        if (s.type == 0 && !best) best = &s;
    }
    return best;
}

}  // namespace recomp
