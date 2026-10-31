// Package launch staging for translated PS5 images.
//
// LaunchSession deliberately stops at the AOT boundary: it maps and links the
// original x86-64 image, registers translated eboot/PRX tables, initializes a
// guest register image/stack, and enters a translated entry through the same
// dispatch path used by indirect guest calls.  It never executes bytes from
// the original x86-64 image.
#pragma once

#include "Elf.hpp"
#include "ImageLoader.hpp"

#include "recomp_rt.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace recomp {

class LaunchSession {
public:
    // `loadBase` is the runtime bias applied to link-time guest addresses. A
    // zero bias is the normal ET_EXEC choice; a PRX/PIE caller can reserve a
    // different address and pass that bias here.
    static LaunchSession load(const std::string& imagePath, uint64_t loadBase = 0);

    LaunchSession(LaunchSession&&) noexcept = default;
    LaunchSession& operator=(LaunchSession&&) noexcept = default;
    LaunchSession(const LaunchSession&) = delete;
    LaunchSession& operator=(const LaunchSession&) = delete;

    // Provider images contribute their PS5 (library,module,NID) exports. The
    // provider itself does not need to be mapped to perform import linking;
    // `providerLoadBase` is added to each exported link-time address.
    void addProvider(const std::string& providerPath, uint64_t providerLoadBase = 0);

    // Link all image relocations against the currently registered providers.
    // Re-linking is deterministic and replaces the previous report.
    LinkReport link();

    // Register a generated translation table for this image. The table's
    // guest addresses are link-time values, so this method supplies the same
    // load bias used by the image linker.
    int registerTranslation(const RecompEntry* table, uint64_t count, const char* name = nullptr) const;
    int unregisterTranslation(const RecompEntry* table, uint64_t count) const;

    // Initialize a guest architectural context with an aligned stack top.
    // The caller owns the backing memory and must keep it alive for calls.
    void initContext(RecompCtx* context, void* stack, std::size_t stackSize) const;

    // Enter the translated image entry (or an explicit runtime guest address)
    // through recomp_guest_call. A translation table must have been registered
    // for the selected address first.
    uint64_t callEntry(RecompCtx* context, uint64_t entryRuntimeAddress = 0,
                       int nargs = 0, const uint64_t* args = nullptr) const;

    const ElfFile& image() const { return *image_; }
    const LoadedImage& mappedImage() const { return mapped_; }
    const LinkReport& lastLink() const { return lastLink_; }
    uint64_t loadBase() const { return loadBase_; }
    uint64_t entryAddress() const { return image_->entry() + loadBase_; }

private:
    struct Provider {
        std::shared_ptr<ElfFile> elf;
        uint64_t loadBase = 0;
    };

    LaunchSession(std::shared_ptr<ElfFile> image, uint64_t loadBase);

    std::shared_ptr<ElfFile> image_;
    LoadedImage mapped_;
    uint64_t loadBase_ = 0;
    std::vector<Provider> providers_;
    LinkReport lastLink_;
};

}  // namespace recomp
