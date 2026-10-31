// In-memory PS5 image mapper and relocation/link stage.
#pragma once

#include "Elf.hpp"
#include "ImportResolver.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace recomp {

struct LinkReport {
    size_t applied = 0;
    size_t unresolved = 0;
    std::vector<Import> missing;
};

class LoadedImage {
public:
    static LoadedImage map(const ElfFile& elf, uint64_t loadBase = 0);

    // Applies relative/local relocations and resolves imported slots through
    // the registry. The report is deterministic and contains every missing
    // import (deduplicated by its complete key).
    LinkReport link(const ImportResolver& resolver);

    uint64_t loadBase() const { return loadBase_; }
    uint64_t linkBase() const { return linkBase_; }
    size_t mappedSize() const { return image_.size(); }
    const std::vector<uint8_t>& bytes() const { return image_; }
    std::optional<uint8_t*> hostPtr(uint64_t guestAddress, size_t length = 1);
    std::optional<const uint8_t*> hostPtr(uint64_t guestAddress, size_t length = 1) const;

private:
    const ElfFile* elf_ = nullptr;
    uint64_t linkBase_ = 0;
    uint64_t loadBase_ = 0;
    std::vector<uint8_t> image_;
};

}  // namespace recomp
