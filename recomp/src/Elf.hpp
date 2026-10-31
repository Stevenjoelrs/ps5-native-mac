// ELF64 (x86-64) reader for the AOT recompiler.
// In addition to ordinary sectioned ELF, this understands the sectionless
// ET_SCE_* images emitted for PS4/PS5 titles.  Those images put their symbol
// and relocation metadata behind PT_DYNAMIC and SCE dynamic tags.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace recomp {

struct Section {
    std::string name;
    uint32_t type = 0;
    uint64_t flags = 0;
    uint64_t addr = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    bool exec() const { return flags & 0x4; }   // SHF_EXECINSTR
    bool alloc() const { return flags & 0x2; }  // SHF_ALLOC
};

struct Segment {
    uint32_t type = 0, flags = 0;
    uint64_t offset = 0, vaddr = 0, filesz = 0, memsz = 0, align = 0;
};

struct Symbol {
    std::string name;
    uint64_t value = 0, size = 0;
    uint8_t type = 0;  // STT_*
    uint8_t bind = 0;
    uint16_t shndx = 0;
};

struct Import {
    std::string nid;
    std::string library;
    std::string module;
    uint8_t type = 0;
    uint64_t symbolIndex = 0;
};

struct Export {
    std::string nid;
    std::string library;
    std::string module;
    uint8_t type = 0;
    uint64_t value = 0;
    uint64_t symbolIndex = 0;
};

struct Relocation {
    uint64_t offset = 0;
    uint32_t type = 0;
    uint32_t symbolIndex = 0;
    int64_t addend = 0;
};

class ElfFile {
public:
    static ElfFile load(const std::string& path);  // throws std::runtime_error

    const std::vector<uint8_t>& bytes() const { return data_; }
    uint16_t type() const { return type_; }
    uint16_t machine() const { return machine_; }
    uint64_t entry() const { return entry_; }
    const std::vector<Section>& sections() const { return sections_; }
    const std::vector<Segment>& segments() const { return segments_; }
    const std::vector<Symbol>& symbols() const { return symbols_; }
    const std::vector<Import>& imports() const { return imports_; }
    const std::vector<Export>& exports() const { return exports_; }
    const std::vector<Relocation>& relocations() const { return relocations_; }

    // Raw dynamic tags, retained for the loader/linker layer.  A tag may
    // occur more than once (for example the SCE import/export tables).
    const std::map<int64_t, std::vector<uint64_t>>& dynamicTags() const { return dynamicTags_; }

    // Bytes mapped at [addr, addr+len) from PT_LOAD file contents; nullopt if not file-backed.
    std::optional<const uint8_t*> at(uint64_t addr, uint64_t len) const;
    bool isExecAddr(uint64_t addr) const;
    const Section* sectionFor(uint64_t addr) const;
    const Section* section(const std::string& name) const;
    const Symbol* symbolAt(uint64_t addr) const;  // STT_FUNC/NOTYPE symbol with this exact value
    // 8-byte word at addr as the loader would leave it at link base (applies
    // R_X86_64_RELATIVE / R_X86_64_64 from SHT_RELA sections).
    std::optional<uint64_t> readPtr(uint64_t addr) const;
    const std::map<uint64_t, uint64_t>& relocatedWords() const { return relocWords_; }

private:
    std::vector<uint8_t> data_;
    uint16_t type_ = 0, machine_ = 0;
    uint64_t entry_ = 0;
    std::vector<Section> sections_;
    std::vector<Segment> segments_;
    std::vector<Symbol> symbols_;
    std::vector<Import> imports_;
    std::vector<Export> exports_;
    std::vector<Relocation> relocations_;
    std::map<uint64_t, uint64_t> relocWords_;
    std::map<int64_t, std::vector<uint64_t>> dynamicTags_;
};

}  // namespace recomp
