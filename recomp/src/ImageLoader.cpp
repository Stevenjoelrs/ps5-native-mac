#include "ImageLoader.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace recomp {

namespace {
constexpr uint32_t R_X86_64_64 = 1;
constexpr uint32_t R_X86_64_GLOB_DAT = 6;
constexpr uint32_t R_X86_64_JUMP_SLOT = 7;
constexpr uint32_t R_X86_64_RELATIVE = 8;

uint64_t alignUp(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}
}  // namespace

LoadedImage LoadedImage::map(const ElfFile& elf, uint64_t loadBase) {
    LoadedImage out;
    out.elf_ = &elf;
    out.loadBase_ = loadBase;
    uint64_t minAddress = UINT64_MAX;
    uint64_t maxAddress = 0;
    for (const auto& segment : elf.segments()) {
        if (segment.type != 1 || segment.memsz == 0) continue;
        minAddress = std::min(minAddress, segment.vaddr);
        if (segment.vaddr > UINT64_MAX - segment.memsz) throw std::runtime_error("PS5 image segment overflows address space");
        maxAddress = std::max(maxAddress, segment.vaddr + segment.memsz);
    }
    if (minAddress == UINT64_MAX || maxAddress <= minAddress) throw std::runtime_error("PS5 image has no PT_LOAD segments");
    out.linkBase_ = minAddress;
    const uint64_t mapped = alignUp(maxAddress - minAddress, 0x1000);
    if (mapped > static_cast<uint64_t>(SIZE_MAX)) throw std::runtime_error("PS5 image is too large to map");
    out.image_.assign(static_cast<size_t>(mapped), 0);
    for (const auto& segment : elf.segments()) {
        if (segment.type != 1 || segment.filesz == 0) continue;
        if (segment.vaddr < minAddress || segment.vaddr - minAddress > out.image_.size() || segment.filesz > out.image_.size() - (segment.vaddr - minAddress))
            throw std::runtime_error("PS5 PT_LOAD does not fit mapped image");
        if (segment.offset > elf.bytes().size() || segment.filesz > elf.bytes().size() - segment.offset)
            throw std::runtime_error("PS5 PT_LOAD is outside the file");
        std::memcpy(out.image_.data() + (segment.vaddr - minAddress), elf.bytes().data() + segment.offset, static_cast<size_t>(segment.filesz));
    }
    return out;
}

std::optional<uint8_t*> LoadedImage::hostPtr(uint64_t guestAddress, size_t length) {
    if (guestAddress < linkBase_ || guestAddress - linkBase_ > image_.size() || length > image_.size() - (guestAddress - linkBase_)) return std::nullopt;
    return image_.data() + (guestAddress - linkBase_);
}

std::optional<const uint8_t*> LoadedImage::hostPtr(uint64_t guestAddress, size_t length) const {
    if (guestAddress < linkBase_ || guestAddress - linkBase_ > image_.size() || length > image_.size() - (guestAddress - linkBase_)) return std::nullopt;
    return image_.data() + (guestAddress - linkBase_);
}

LinkReport LoadedImage::link(const ImportResolver& resolver) {
    if (!elf_) throw std::runtime_error("cannot link an empty PS5 image");
    LinkReport report;
    std::set<std::tuple<std::string, std::string, std::string>> missingKeys;
    std::map<uint64_t, const Import*> importsBySymbol;
    for (const auto& item : elf_->imports()) importsBySymbol[item.symbolIndex] = &item;

    for (const auto& relocation : elf_->relocations()) {
        uint64_t value = 0;
        bool resolved = false;
        bool addLoadBase = false;
        if (relocation.type == R_X86_64_RELATIVE) {
            value = static_cast<uint64_t>(relocation.addend);
            addLoadBase = true;
            resolved = true;
        } else if (relocation.type == R_X86_64_64 || relocation.type == R_X86_64_GLOB_DAT || relocation.type == R_X86_64_JUMP_SLOT) {
            if (relocation.symbolIndex < elf_->symbols().size()) {
                const auto& symbol = elf_->symbols()[relocation.symbolIndex];
                if (symbol.shndx != 0 && symbol.value != 0) {
                    value = symbol.value + static_cast<uint64_t>(relocation.addend);
                    addLoadBase = true;
                    resolved = true;
                } else if (auto it = importsBySymbol.find(relocation.symbolIndex); it != importsBySymbol.end()) {
                    if (auto address = resolver.resolve(*it->second)) {
                        value = *address + static_cast<uint64_t>(relocation.addend);
                        resolved = true;
                    } else {
                        const auto& item = *it->second;
                        auto key = std::make_tuple(item.library, item.module, item.nid);
                        if (missingKeys.insert(key).second) report.missing.push_back(item);
                        ++report.unresolved;
                    }
                }
            }
        }
        if (!resolved) continue;
        if (addLoadBase) value += loadBase_;
        auto destination = hostPtr(relocation.offset, sizeof(uint64_t));
        if (!destination) continue;
        std::memcpy(*destination, &value, sizeof(value));
        ++report.applied;
    }
    return report;
}

}  // namespace recomp
