// Deterministic PS5 import/NID registry used by the package linker.
#pragma once

#include "Elf.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace recomp {

class ImportResolver {
public:
    // Register the guest address of one exported function.  A duplicate key
    // is accepted only when it names the same address; silently replacing a
    // binding would make PRX load order affect the title.
    void registerExport(std::string_view library, std::string_view module, std::string_view nid, uint64_t guestAddress);
    void registerExports(const ElfFile& elf, uint64_t loadBase = 0);

    std::optional<uint64_t> resolve(const Import& import) const;
    std::optional<uint64_t> resolve(std::string_view library, std::string_view module, std::string_view nid) const;
    std::vector<Import> missing(const std::vector<Import>& imports) const;
    size_t size() const { return exports_.size(); }

private:
    struct Key {
        std::string library;
        std::string module;
        std::string nid;
        bool operator<(const Key& other) const {
            if (library != other.library) return library < other.library;
            if (module != other.module) return module < other.module;
            return nid < other.nid;
        }
    };
    std::map<Key, uint64_t> exports_;
};

}  // namespace recomp
