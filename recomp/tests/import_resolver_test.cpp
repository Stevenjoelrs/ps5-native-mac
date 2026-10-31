#include "ImportResolver.hpp"

#include <cassert>
#include <stdexcept>

using namespace recomp;

int main() {
    ImportResolver resolver;
    resolver.registerExport("libkernel", "libkernel", "ABC", 0x1000);
    resolver.registerExport("libSceVideoOut", "libSceVideoOut", "XYZ", 0x2000);
    assert(resolver.size() == 2);

    Import known{"ABC", "libkernel", "libkernel", 2, 1};
    assert(resolver.resolve(known) == std::optional<uint64_t>(0x1000));
    assert(resolver.resolve("libSceVideoOut", "libSceVideoOut", "XYZ") == std::optional<uint64_t>(0x2000));

    Import absent{"MISSING", "libkernel", "libkernel", 2, 2};
    assert(!resolver.resolve(absent));
    assert(resolver.missing({known, absent}).size() == 1);

    resolver.registerExport("libkernel", "libkernel", "ABC", 0x1000);  // idempotent
    bool conflict = false;
    try {
        resolver.registerExport("libkernel", "libkernel", "ABC", 0x3000);
    } catch (const std::runtime_error&) {
        conflict = true;
    }
    assert(conflict);
    return 0;
}
