#include "ImportResolver.hpp"

#include <stdexcept>

namespace recomp {

void ImportResolver::registerExport(std::string_view library, std::string_view module, std::string_view nid, uint64_t guestAddress) {
    Key key{std::string(library), std::string(module), std::string(nid)};
    const auto [it, inserted] = exports_.emplace(std::move(key), guestAddress);
    if (!inserted && it->second != guestAddress)
        throw std::runtime_error("conflicting PS5 export for " + it->first.library + ":" + it->first.module + ":" + it->first.nid);
}

void ImportResolver::registerExports(const ElfFile& elf, uint64_t loadBase) {
    for (const auto& item : elf.exports()) registerExport(item.library, item.module, item.nid, item.value + loadBase);
}

std::optional<uint64_t> ImportResolver::resolve(std::string_view library, std::string_view module, std::string_view nid) const {
    const Key key{std::string(library), std::string(module), std::string(nid)};
    if (auto it = exports_.find(key); it != exports_.end()) return it->second;
    return std::nullopt;
}

std::optional<uint64_t> ImportResolver::resolve(const Import& import) const {
    return resolve(import.library, import.module, import.nid);
}

std::vector<Import> ImportResolver::missing(const std::vector<Import>& imports) const {
    std::vector<Import> out;
    for (const auto& item : imports)
        if (!resolve(item)) out.push_back(item);
    return out;
}

}  // namespace recomp
