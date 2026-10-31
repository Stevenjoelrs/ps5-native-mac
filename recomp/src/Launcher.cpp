#include "Launcher.hpp"

#include <limits>
#include <stdexcept>

namespace recomp {

namespace {
LoadedImage mapRequired(const std::shared_ptr<ElfFile>& image, uint64_t loadBase) {
    if (!image) throw std::invalid_argument("LaunchSession requires an image");
    return LoadedImage::map(*image, loadBase);
}
}  // namespace

LaunchSession::LaunchSession(std::shared_ptr<ElfFile> image, uint64_t loadBase)
    : image_(std::move(image)), mapped_(mapRequired(image_, loadBase)), loadBase_(loadBase) {}

LaunchSession LaunchSession::load(const std::string& imagePath, uint64_t loadBase) {
    return LaunchSession(std::make_shared<ElfFile>(ElfFile::load(imagePath)), loadBase);
}

void LaunchSession::addProvider(const std::string& providerPath, uint64_t providerLoadBase) {
    providers_.push_back(Provider{std::make_shared<ElfFile>(ElfFile::load(providerPath)), providerLoadBase});
}

LinkReport LaunchSession::link() {
    ImportResolver resolver;
    for (const auto& provider : providers_)
        resolver.registerExports(*provider.elf, provider.loadBase);
    lastLink_ = mapped_.link(resolver);
    return lastLink_;
}

int LaunchSession::registerTranslation(const RecompEntry* table, uint64_t count, const char* name) const {
    return recomp_register_module(table, count, loadBase_, name ? name : "image");
}

int LaunchSession::unregisterTranslation(const RecompEntry* table, uint64_t count) const {
    return recomp_unregister_module(table, count, loadBase_);
}

void LaunchSession::initContext(RecompCtx* context, void* stack, std::size_t stackSize) const {
    if (!context) throw std::invalid_argument("LaunchSession::initContext received null context");
    if (!stack) throw std::invalid_argument("LaunchSession::initContext received null stack");
    const auto low = reinterpret_cast<std::uintptr_t>(stack);
    if (stackSize > std::numeric_limits<std::uintptr_t>::max() - low)
        throw std::invalid_argument("LaunchSession::initContext stack overflows address space");
    const auto end = low + stackSize;
    const auto high = end & ~static_cast<std::uintptr_t>(0x0f);
    if (high <= low || high - low < 16)
        throw std::invalid_argument("LaunchSession::initContext stack is too small");
    recomp_ctx_init(context);
    context->r[RT_GS_RSP] = static_cast<uint64_t>(high);
}

uint64_t LaunchSession::callEntry(RecompCtx* context, uint64_t entryRuntimeAddress,
                                  int nargs, const uint64_t* args) const {
    if (!context) throw std::invalid_argument("LaunchSession::callEntry received null context");
    if (entryRuntimeAddress == 0) entryRuntimeAddress = entryAddress();
    return recomp_guest_call(context, entryRuntimeAddress, nargs, args);
}

}  // namespace recomp
