// libSceImeDialog: the system text-entry dialog, presented as a native Cocoa text panel (an NSAlert with an
// NSTextField / NSSecureTextField accessory) through the display host (Host::ShowTextInput), with a deterministic
// headless path when the host has no native UI (unit tests, a headless launch): RUNNING for the first
// GetStatus after Init, then FINISHED/OK with the initial text left in the buffer (what pressing Return in an
// untouched panel does).
//
// References: Kyty src/libs/imeDialog.{h,cpp} + imeCommon.h (PS5 layouts Param 0x60 / ExtendedParam 0x88 /
// Result 0x10 / PositionAndForm 0x1C, the validation order and its 0x80BC00xx / 0x80BC01xx codes, the panel
// sizes, the state machine NONE(0) -> RUNNING(1) -> FINISHED(2) and EndStatus OK/USER_CANCELED/ABORTED), shadPS4
// src/core/libraries/ime/ime_dialog.cpp (same contract on PS4). The guest text filter (Param::filter) runs on
// the accepted text through rt::guest::Call, as Kyty's RunTextFilter does on the console's commit.
//
// Threads: the host reports the panel's result on its own (main) thread; the result is only stored there. The
// guest's text buffer is written on the title's thread, inside GetStatus / GetResult / Term, never from the host.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "prx/libc/include/General.hpp"
#include "prx/libSceImeDialog/include/ImeDialogTypes.hpp"
#include "prx/libSceImeDialog/include/ImeText.hpp"
#include "prx/libSceVideoOut/include/DisplayHost.hpp"
#include "rt/guest_call.hpp"

namespace {

constexpr std::int32_t kOk = 0;
constexpr std::int32_t kErrBusy = static_cast<std::int32_t>(0x80BC0001u);
constexpr std::int32_t kErrInvalidUserId = static_cast<std::int32_t>(0x80BC0010u);
constexpr std::int32_t kErrInvalidType = static_cast<std::int32_t>(0x80BC0011u);
constexpr std::int32_t kErrInvalidLanguages = static_cast<std::int32_t>(0x80BC0012u);
constexpr std::int32_t kErrInvalidEnterLabel = static_cast<std::int32_t>(0x80BC0013u);
constexpr std::int32_t kErrInvalidInputMethod = static_cast<std::int32_t>(0x80BC0014u);
constexpr std::int32_t kErrInvalidOption = static_cast<std::int32_t>(0x80BC0015u);
constexpr std::int32_t kErrInvalidMaxTextLength = static_cast<std::int32_t>(0x80BC0016u);
constexpr std::int32_t kErrInvalidTextBuffer = static_cast<std::int32_t>(0x80BC0017u);
constexpr std::int32_t kErrInvalidPosX = static_cast<std::int32_t>(0x80BC0018u);
constexpr std::int32_t kErrInvalidPosY = static_cast<std::int32_t>(0x80BC0019u);
constexpr std::int32_t kErrInvalidHAlign = static_cast<std::int32_t>(0x80BC001Au);
constexpr std::int32_t kErrInvalidVAlign = static_cast<std::int32_t>(0x80BC001Bu);
constexpr std::int32_t kErrInvalidExtended = static_cast<std::int32_t>(0x80BC001Cu);
constexpr std::int32_t kErrInvalidParam = static_cast<std::int32_t>(0x80BC0030u);
constexpr std::int32_t kErrInvalidAddress = static_cast<std::int32_t>(0x80BC0031u);
constexpr std::int32_t kErrInvalidReserved = static_cast<std::int32_t>(0x80BC0032u);
constexpr std::int32_t kErrInvalidTitle = static_cast<std::int32_t>(0x80BC0101u);
constexpr std::int32_t kErrNotRunning = static_cast<std::int32_t>(0x80BC0105u);
constexpr std::int32_t kErrNotFinished = static_cast<std::int32_t>(0x80BC0106u);
constexpr std::int32_t kErrNotInUse = static_cast<std::int32_t>(0x80BC0107u);

enum Status : std::int32_t { kStatusNone = 0, kStatusRunning = 1, kStatusFinished = 2 };
enum EndStatus : std::uint32_t { kEndOk = 0, kEndUserCanceled = 1, kEndAborted = 2 };

constexpr std::uint32_t kMaxTextLength = 2048;
constexpr std::uint32_t kMaxTitleLength = 128;
constexpr std::uint32_t kMaxPlaceholderLength = 64;

constexpr std::uint32_t kOptionMultiline = 0x00000001;
constexpr std::uint32_t kOptionPassword = 0x00000004;
constexpr std::uint32_t kOptionExtKeyboard = 0x00000010;
constexpr std::uint32_t kOptionUseOver2k = 0x00004000;
constexpr std::uint32_t kExtOptionHideKeyPanel = 0x00000400;
constexpr std::uint32_t kValidOptions = 0x00007BFF;
constexpr std::uint32_t kValidExtendedOptions = 0x00005FDE;
constexpr std::uint32_t kValidExtKeyboardMode = 0x1C000003;
constexpr std::uint64_t kValidLanguages = 0x00000001FF1FFFFFull;

enum Type : std::uint32_t { kTypeDefault = 0, kTypeBasicLatin = 1, kTypeUrl = 2, kTypeMail = 3, kTypeNumber = 4 };

using ImeDialog::ExtendedParam;
using ImeDialog::Param;
using ImeDialog::PositionAndForm;
using ImeDialog::Result;

bool AllZero(const std::int8_t* data, std::size_t size) {
    return std::all_of(data, data + size, [](std::int8_t v) { return v == 0; });
}

// Reads a NUL-terminated guest UTF-16 string of at most `limit` code units (null reads as empty).
bool ReadBounded(const char16_t* text, std::uint32_t limit, std::u16string* out) {
    out->clear();
    if (text == nullptr) return true;
    for (std::uint32_t i = 0; i <= limit; ++i) {
        if (text[i] == u'\0') return rt::ime::ValidUtf16(*out);
        if (i == limit) return false;
        out->push_back(text[i]);
    }
    return false;
}

std::int32_t ValidateExtended(const ExtendedParam* extended) {
    if (extended == nullptr) return kOk;
    if ((extended->option & ~kValidExtendedOptions) != 0 ||
        ((extended->option & 0x00004000) != 0 && (extended->option & 0x00000080) == 0) || extended->priority > 3 ||
        extended->disableDevice > 7 || (extended->extKeyboardMode & ~kValidExtKeyboardMode) != 0 ||
        !AllZero(extended->reserved, sizeof(extended->reserved))) {
        return kErrInvalidExtended;
    }
    return kOk;
}

std::int32_t ValidateHead(const Param* param, const ExtendedParam* extended) {
    if (param->type > kTypeNumber) return kErrInvalidType;
    if ((param->option & ~kValidOptions) != 0) return kErrInvalidOption;
    if ((param->supportedLanguages & ~kValidLanguages) != 0) return kErrInvalidLanguages;
    (void)extended;
    return kOk;
}

std::int32_t ValidateParam(const Param* param, const ExtendedParam* extended, std::u16string* initial, std::u16string* title,
                           std::u16string* placeholder) {
    if (param == nullptr) return kErrInvalidAddress;
    if (const std::int32_t error = ValidateHead(param, extended)) return error;
    const bool over2k = (param->option & kOptionUseOver2k) != 0;
    const float maxX = over2k ? 3840.0f : 1920.0f;
    const float maxY = over2k ? 2160.0f : 1080.0f;
    if (!std::isfinite(param->posx) || param->posx < 0.0f || param->posx >= maxX) return kErrInvalidPosX;
    if (!std::isfinite(param->posy) || param->posy < 0.0f || param->posy >= maxY) return kErrInvalidPosY;
    if (param->horizontalAlignment > 2) return kErrInvalidHAlign;
    if (param->verticalAlignment > 2) return kErrInvalidVAlign;
    const bool multiline = (param->option & kOptionMultiline) != 0;
    const bool password = (param->option & kOptionPassword) != 0;
    if ((multiline && password) || (multiline && param->type != kTypeDefault && param->type != kTypeBasicLatin) ||
        (password && param->type != kTypeBasicLatin && param->type != kTypeNumber)) {
        return kErrInvalidParam;
    }
    if (param->userId < 0 || param->userId == 0xFF) return kErrInvalidUserId;
    if (!AllZero(param->reserved, sizeof(param->reserved))) return kErrInvalidReserved;
    if (param->inputTextBuffer == nullptr) return kErrInvalidTextBuffer;
    if (const std::int32_t error = ValidateExtended(extended)) return error;
    if (param->enterLabel > 3) return kErrInvalidEnterLabel;
    if (param->inputMethod != 0) return kErrInvalidInputMethod;
    if (param->maxTextLength == 0 || param->maxTextLength > kMaxTextLength) return kErrInvalidMaxTextLength;
    if (!ReadBounded(param->inputTextBuffer, param->maxTextLength, initial)) return kErrInvalidTextBuffer;
    if (!ReadBounded(param->title, kMaxTitleLength, title)) return kErrInvalidTitle;
    if (!ReadBounded(param->placeholder, kMaxPlaceholderLength, placeholder)) return kErrInvalidParam;
    return kOk;
}

// The console's panel sizes (Kyty ComputePanelSize).
void PanelSize(const Param& param, const ExtendedParam* extended, std::uint32_t* width, std::uint32_t* height) {
    const bool multiline = (param.option & kOptionMultiline) != 0;
    const bool hideKeyboard = extended != nullptr && (param.option & kOptionExtKeyboard) != 0 && (extended->option & kExtOptionHideKeyPanel) != 0;
    if (param.type == kTypeNumber) {
        *width = 370;
        *height = hideKeyboard ? 102 : 522;
    } else if (param.type == kTypeBasicLatin) {
        *width = 793;
        *height = hideKeyboard ? (multiline ? 203 : 103) : (multiline ? 628 : 528);
    } else {
        *width = 793;
        *height = hideKeyboard ? (multiline ? 268 : 168) : (multiline ? 628 : 528);
    }
    if ((param.option & kOptionUseOver2k) != 0) {
        *width *= 2;
        *height *= 2;
    }
}

// What the host reported for the panel of one generation (stored on the host's thread).
struct HostReply {
    std::mutex mutex;
    std::uint64_t generation = 0;
    bool done = false;
    rt::display::TextInputResult result;
};

struct State {
    std::int32_t status = kStatusNone;
    std::uint32_t endStatus = kEndOk;
    std::uint64_t generation = 0;
    Param param{};
    ExtendedParam extended{};
    bool hasExtended = false;
    std::shared_ptr<rt::display::Host> host;  // non-null while a native panel is shown
    std::uint64_t hostId = 0;                 // its Host::ShowTextInput id
    bool pendingShow = false;                 // Init has handed a request to the host but has not registered it yet
    bool pendingDismiss = false;              // Abort dispatched dismissal; wait for the host's completion callback
    int headlessPolls = 0;
};

std::mutex g_mutex;
State g_state;
std::uint64_t g_nextId = 1;
std::shared_ptr<HostReply>& Reply() {
    static auto* reply = new std::shared_ptr<HostReply>(std::make_shared<HostReply>());  // outlives host callbacks
    return *reply;
}

// Runs the guest's text filter on `text` (Kyty RunTextFilter): the filter's output replaces the text when it
// returns 0 with a valid, in-capacity result; otherwise the text is kept unfiltered.
std::u16string Filter(void* filter, const std::u16string& text) {
    if (filter == nullptr) return text;
    std::vector<char16_t> out(kMaxTextLength + 1, u'\0');
    std::uint32_t outLength = kMaxTextLength;
    const std::u16string source = text;  // NUL-terminated copy the guest reads
    const auto rc = static_cast<std::int32_t>(rt::guest::Call("sceImeDialog text filter", reinterpret_cast<std::uintptr_t>(filter),
                                                              {rt::guest::Arg(out.data()), rt::guest::Arg(&outLength),
                                                               rt::guest::Arg(source.c_str()), static_cast<std::uint64_t>(source.size())}));
    if (rc != 0 || outLength > kMaxTextLength || !rt::ime::ValidUtf16(std::u16string_view(out.data(), outLength))) return text;
    return std::u16string(out.data(), outLength);
}

void WriteGuestText(const std::u16string& text) {
    const std::u16string clipped = rt::ime::TruncateUtf16(text, g_state.param.maxTextLength);
    std::memcpy(g_state.param.inputTextBuffer, clipped.data(), clipped.size() * sizeof(char16_t));
    g_state.param.inputTextBuffer[clipped.size()] = u'\0';
}

// Under g_mutex: folds a finished panel into the state (and writes the accepted text into the guest buffer).
void Poll(bool advance) {
    if (g_state.status != kStatusRunning || g_state.pendingShow) return;
    if (g_state.host == nullptr) {
        // Headless: the initial text stands, as if Return were pressed on the untouched panel.
        if (advance && ++g_state.headlessPolls >= 2) {
            g_state.endStatus = kEndOk;
            g_state.status = kStatusFinished;
        }
        return;
    }
    rt::display::TextInputResult result;
    {
        auto reply = Reply();
        std::lock_guard lock(reply->mutex);
        if (reply->generation != g_state.generation || !reply->done) return;
        result = reply->result;
    }
    g_state.host.reset();
    if (result.accepted) {
        WriteGuestText(Filter(g_state.param.filter, rt::ime::Utf8ToUtf16(result.text)));
        g_state.endStatus = kEndOk;
    } else {
        g_state.endStatus = kEndUserCanceled;  // the buffer keeps the text the title gave
    }
    g_state.status = kStatusFinished;
}

}  // namespace

extern "C" {

int APS5_VABI sceImeDialogGetPanelSizeExtended_nid_postfix(const void* guestParam, const void* guestExtended, std::uint32_t* width,
                                                           std::uint32_t* height) {
    const auto* param = static_cast<const Param*>(guestParam);
    const auto* extended = static_cast<const ExtendedParam*>(guestExtended);
    if (param == nullptr || width == nullptr || height == nullptr) return kErrInvalidAddress;
    if (const std::int32_t error = ValidateHead(param, extended)) return error;
    if (const std::int32_t error = ValidateExtended(extended)) return error;
    PanelSize(*param, extended, width, height);
    return kOk;
}

int APS5_VABI sceImeDialogGetPanelSize_nid_postfix(const void* guestParam, std::uint32_t* width, std::uint32_t* height) {
    return sceImeDialogGetPanelSizeExtended_nid_postfix(guestParam, nullptr, width, height);
}

int APS5_VABI sceImeDialogInit_nid_postfix(const void* guestParam, const void* guestExtended) {
    const auto* param = static_cast<const Param*>(guestParam);
    const auto* extended = static_cast<const ExtendedParam*>(guestExtended);
    std::uint64_t generation = 0;
    std::uint64_t id = 0;
    rt::display::TextInputRequest request;
    std::shared_ptr<rt::display::Host> host;
    {
        std::lock_guard lock(g_mutex);
        if (g_state.status != kStatusNone) return kErrBusy;
        std::u16string initial, title, placeholder;
        if (const std::int32_t error = ValidateParam(param, extended, &initial, &title, &placeholder)) return error;
        const std::uint64_t next = g_state.generation + 1;
        g_state = {};
        g_state.generation = generation = next;
        g_state.param = *param;
        g_state.hasExtended = extended != nullptr;
        if (extended != nullptr) g_state.extended = *extended;
        g_state.status = kStatusRunning;
        request.title = rt::ime::Utf16ToUtf8(title);
        request.placeholder = rt::ime::Utf16ToUtf8(placeholder);
        request.text = rt::ime::Utf16ToUtf8(initial);
        request.maxLength = param->maxTextLength;
        request.password = (param->option & kOptionPassword) != 0;
        request.multiline = (param->option & kOptionMultiline) != 0;
        id = g_nextId++;
        host = rt::display::GetHost();
        auto reply = Reply();
        std::lock_guard replyLock(reply->mutex);
        reply->generation = generation;
        reply->done = false;
        reply->result = {};
        g_state.pendingShow = host != nullptr;
    }
    if (host == nullptr) return kOk;
    std::weak_ptr<HostReply> weak = Reply();
    // Outside g_mutex: a host may complete synchronously. The same callback also confirms that an asynchronous
    // dismissal reached the host's modal cleanup; keep the generation busy until that confirmation arrives.
    const bool shown = host->ShowTextInput(id, request, [weak, generation](const rt::display::TextInputResult& result) {
        const auto reply = weak.lock();
        if (reply == nullptr) return;
        std::lock_guard stateLock(g_mutex);
        if (g_state.generation == generation && g_state.pendingDismiss) g_state.pendingDismiss = false;
        std::lock_guard replyLock(reply->mutex);
        if (reply->generation != generation || reply->done) return;
        reply->done = true;
        reply->result = result;
    });
    std::shared_ptr<rt::display::Host> dismissHost;
    {
        std::lock_guard lock(g_mutex);
        if (g_state.generation == generation) {
            g_state.pendingShow = false;
            if (shown && g_state.status == kStatusRunning) {
                g_state.host = host;
                g_state.hostId = id;
            } else if (shown && g_state.status == kStatusFinished && g_state.endStatus == kEndAborted) {
                // Abort won while ShowTextInput was registering the panel. Dismiss it now that the host
                // has returned; otherwise the native panel would outlive the completed guest dialog. Keep
                // the generation busy until the host's asynchronous dismissal callback confirms cleanup.
                g_state.pendingDismiss = true;
                dismissHost = host;
            }
        }
    }
    if (dismissHost != nullptr) dismissHost->DismissTextInput(id);
    return kOk;
}

int APS5_VABI sceImeDialogGetStatus_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    Poll(true);
    return g_state.status;
}

int APS5_VABI sceImeDialogAbort_nid_postfix(void) {
    std::shared_ptr<rt::display::Host> host;
    std::uint64_t id = 0;
    {
        std::lock_guard lock(g_mutex);
        if (g_state.status == kStatusNone) return kErrNotInUse;
        Poll(false);
        if (g_state.status != kStatusRunning) return kErrNotRunning;
        host = std::move(g_state.host);
        id = g_state.hostId;
        g_state.host.reset();
        g_state.pendingDismiss = host != nullptr;
        g_state.endStatus = kEndAborted;
        g_state.status = kStatusFinished;
        auto reply = Reply();
        std::lock_guard replyLock(reply->mutex);
        reply->done = true;  // a late host report for this panel is ignored
    }
    if (host != nullptr) host->DismissTextInput(id);
    return kOk;
}

int APS5_VABI sceImeDialogGetResult_nid_postfix(void* guestResult) {
    auto* result = static_cast<Result*>(guestResult);
    std::lock_guard lock(g_mutex);
    if (g_state.status == kStatusNone) return kErrNotInUse;
    if (result == nullptr) return kErrInvalidAddress;
    if (!AllZero(result->reserved, sizeof(result->reserved))) return kErrInvalidReserved;
    Poll(false);
    if (g_state.status != kStatusFinished) return kErrNotFinished;
    result->endStatus = g_state.endStatus;
    return kOk;
}

int APS5_VABI sceImeDialogTerm_nid_postfix(void) {
    std::lock_guard lock(g_mutex);
    if (g_state.status == kStatusNone) return kErrNotInUse;
    Poll(false);
    if (g_state.pendingShow || g_state.pendingDismiss || g_state.status != kStatusFinished) return kErrNotFinished;
    const std::uint64_t generation = g_state.generation;
    g_state = {};
    g_state.generation = generation;
    return kOk;
}

int APS5_VABI sceImeDialogGetPanelPositionAndForm_nid_postfix(void* guestForm) {
    auto* form = static_cast<PositionAndForm*>(guestForm);
    std::lock_guard lock(g_mutex);
    if (g_state.status == kStatusNone) return kErrNotInUse;
    if (form == nullptr) return kErrInvalidAddress;
    form->type = 2;  // SCE_IME_PANEL_FORM_TYPE (Kyty)
    form->posx = g_state.param.posx;
    form->posy = g_state.param.posy;
    form->horizontalAlignment = g_state.param.horizontalAlignment;
    form->verticalAlignment = g_state.param.verticalAlignment;
    PanelSize(g_state.param, g_state.hasExtended ? &g_state.extended : nullptr, &form->width, &form->height);
    return kOk;
}

}  // extern "C"

// NIDs = NID(name) (prx/tools/nid.py); the six eboot imports match the title's import list.
APS5_EXPORT("NUeBrN7hzf0", sceImeDialogInit_nid_postfix);
APS5_EXPORT("IADmD4tScBY", sceImeDialogGetStatus_nid_postfix);
APS5_EXPORT("x01jxu+vxlc", sceImeDialogGetResult_nid_postfix);
APS5_EXPORT("gyTyVn+bXMw", sceImeDialogTerm_nid_postfix);
APS5_EXPORT("oBmw4xrmfKs", sceImeDialogAbort_nid_postfix);
APS5_EXPORT("wqsJvRXwl58", sceImeDialogGetPanelSize_nid_postfix);
APS5_EXPORT("CRD+jSErEJQ", sceImeDialogGetPanelSizeExtended_nid_postfix);
APS5_EXPORT("8jqzzPioYl8", sceImeDialogGetPanelPositionAndForm_nid_postfix);
