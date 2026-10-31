// libSceCommonDialog core: system initialization, exclusive use, base-param checks and the native alert
// presenter shared by the dialog libraries. See include/CommonDialog.hpp.
#include "prx/libSceCommonDialog/include/CommonDialog.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace rt::cdlg {
namespace {

std::mutex systemMutex;
bool systemInitialized = false;
const char* useOwner = nullptr;

std::atomic<std::uint64_t> nextAlertId{1};

}  // namespace

void InitBaseParam(BaseParam* param) {
    std::memset(param, 0, sizeof(*param));
    param->size = sizeof(BaseParam);
    param->magic = kMagicNumber + static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(param));
}

std::int32_t CheckBaseParam(const BaseParam* param) {
    if (param == nullptr) return kErrArgNull;
    if (param->size != sizeof(BaseParam)) return kErrParamInvalid;
    if (param->magic != kMagicNumber + static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(param))) return kErrParamInvalid;
    return 0;
}

bool SystemInitialized() {
    std::lock_guard lock(systemMutex);
    return systemInitialized;
}

std::int32_t SystemInitialize() {
    std::lock_guard lock(systemMutex);
    if (systemInitialized) return kErrAlreadySystemInitialized;
    systemInitialized = true;
    return 0;
}

bool TryAcquireUse(const char* owner) {
    std::lock_guard lock(systemMutex);
    if (useOwner != nullptr) return false;
    useOwner = owner;
    return true;
}

void ReleaseUse(const char* owner) {
    std::lock_guard lock(systemMutex);
    if (useOwner == nullptr || std::strcmp(useOwner, owner) != 0) {
        throw std::logic_error(std::string("common dialog: ") + owner + " released a use it does not hold");
    }
    useOwner = nullptr;
}

bool InUse() {
    std::lock_guard lock(systemMutex);
    return useOwner != nullptr;
}

std::string GuestText(const char* text, std::size_t limit) {
    if (text == nullptr) return {};
    std::size_t length = 0;
    while (length < limit && text[length] != '\0') ++length;
    if (length == limit) {
        // The string goes on past the limit (text[limit] is readable: at least its NUL follows). Cut on a code
        // point boundary: back up while the byte after the cut continues a sequence.
        while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80) --length;
    }
    return std::string(text, length);
}

struct Presenter::Shared {
    mutable std::mutex mutex;
    std::uint64_t generation = 0;
    std::uint64_t id = 0;
    std::shared_ptr<rt::display::Host> host;
    bool open = false;
    bool native = false;
    bool closed = false;
    int button = -1;
    int headlessButton = -1;
    int headlessPolls = 0;
};

Presenter::Presenter() : shared_(std::make_shared<Shared>()) {}

Presenter::~Presenter() { Reset(); }

void Presenter::Open(const rt::display::AlertRequest& request, int headlessButton) {
    std::uint64_t generation = 0;
    std::uint64_t id = 0;
    auto host = rt::display::GetHost();
    {
        std::lock_guard lock(shared_->mutex);
        if (shared_->open && !shared_->closed) throw std::logic_error("common dialog: Presenter::Open while an alert is shown");
        generation = ++shared_->generation;
        id = nextAlertId.fetch_add(1, std::memory_order_relaxed);
        shared_->id = id;
        shared_->host = host;
        shared_->open = true;
        shared_->native = false;
        shared_->closed = false;
        shared_->button = -1;
        shared_->headlessButton = headlessButton;
        shared_->headlessPolls = 0;
    }
    if (host == nullptr) return;
    std::weak_ptr<Shared> weak = shared_;
    // Outside the lock: a host may complete synchronously.
    const bool shown = host->ShowAlert(id, request, [weak, generation](int button) {
        const auto shared = weak.lock();
        if (shared == nullptr) return;
        std::lock_guard lock(shared->mutex);
        if (shared->generation != generation || !shared->open || shared->closed) return;
        shared->closed = true;
        shared->button = button;
    });
    std::lock_guard lock(shared_->mutex);
    if (shared_->generation == generation) shared_->native = shown;
}

bool Presenter::Update(int* button) {
    std::lock_guard lock(shared_->mutex);
    if (!shared_->open) return false;
    if (!shared_->closed && !shared_->native && shared_->headlessButton >= 0 && ++shared_->headlessPolls >= 2) {
        shared_->closed = true;
        shared_->button = shared_->headlessButton;
    }
    if (shared_->closed && button != nullptr) *button = shared_->button;
    return shared_->closed;
}

bool Presenter::Finished(int* button) const {
    std::lock_guard lock(shared_->mutex);
    if (!shared_->open || !shared_->closed) return false;
    if (button != nullptr) *button = shared_->button;
    return true;
}

void Presenter::SetProgress(double progress, const std::string* message) {
    std::shared_ptr<rt::display::Host> host;
    std::uint64_t id = 0;
    {
        std::lock_guard lock(shared_->mutex);
        if (!shared_->open || shared_->closed || !shared_->native) return;
        host = shared_->host;
        id = shared_->id;
    }
    host->UpdateAlert(id, progress, message);
}

void Presenter::Dismiss() {
    std::shared_ptr<rt::display::Host> host;
    std::uint64_t id = 0;
    {
        std::lock_guard lock(shared_->mutex);
        if (!shared_->open || shared_->closed) return;
        shared_->closed = true;
        shared_->button = -1;
        if (!shared_->native) return;
        host = shared_->host;
        id = shared_->id;
    }
    host->DismissAlert(id);
}

void Presenter::Reset() {
    Dismiss();
    std::lock_guard lock(shared_->mutex);
    shared_->open = false;
    shared_->native = false;
    shared_->host.reset();
    ++shared_->generation;
}

bool Presenter::Native() const {
    std::lock_guard lock(shared_->mutex);
    return shared_->open && shared_->native;
}

}  // namespace rt::cdlg
