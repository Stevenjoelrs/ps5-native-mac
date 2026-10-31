// Display host: the native window behind libSceVideoOut (native Mac port, item P-27 / PX-VIDEOOUT).
//
// AnyPS5's VideoOut drives an SDL window (DisplayWindow.cpp), polls SDL events on its presenter thread and
// hands SDL_Vulkan surfaces to the AGC driver. The native build has neither SDL nor Vulkan. VideoOut instead
// talks to this interface; the launcher registers one implementation before guest code runs:
//  * macOS: CocoaDisplayHost (src/mac/CocoaDisplayHost.mm): an NSWindow whose content view is backed by a
//    CAMetalLayer, created and serviced on the main thread (AppKit requires it; the launcher runs the AppKit
//    run loop on the main thread and the title on other threads). Context() is the CAMetalLayer*, which
//    gfx/metal's MetalPresenter requires (item GX-PRESENT-WINDOW).
//  * unit tests: an in-memory fake (prx/tests/test_videoout.cpp).
//
// Threads: every Host method may be called from VideoOut's presenter thread (never the main thread's run loop
// is assumed); an implementation marshals AppKit work to the main thread itself. Context(), DrawableSize(),
// WindowSize() and RefreshRate() are also called from the AGC driver and must be safe from any thread.
//
// Contract with the AGC driver (gfx/metal, metal-backend): item GX-VIDEOOUT-FLIP. VideoOut fills
// AgcDriver::PresentationWindow from this host: context = Context(), extensions empty, createSurface =
// nullptr, getDrawableSize = HostDrawableSize, timing = nullptr.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace rt::display {

struct HostEvent {
    enum class Kind : std::uint8_t {
        Quit,             // the user closed the window / quit the application
        Resized,          // drawable size changed (the driver re-reads it at the next present)
        FocusLost,        // window lost key focus: input consumers release held keys/buttons
        FocusGained,
        KeyDown,          // key = USB HID usage, keyboard page 0x07 (macOS virtual key codes are mapped)
        KeyUp,
        MouseMove,        // x, y = cursor in points, origin at the content's top-left; dx, dy = motion
        MouseButtonDown,  // button: 0 left, 1 right, 2 middle, 3+ others
        MouseButtonUp,
        MouseWheel,       // dx, dy = scroll deltas in lines (positive y = away from the user)
        Text,             // text = one Unicode scalar typed (after the input method)
    };
    Kind kind = Kind::Quit;
    std::uint16_t key = 0;
    std::uint8_t button = 0;
    bool repeat = false;
    float x = 0, y = 0, dx = 0, dy = 0;
    char32_t text = 0;
};

// Native modal UI requested by the common dialogs (libSceMsgDialog, libSceSaveDataDialog, libSceErrorDialog) and
// by libSceImeDialog. All strings are UTF-8. See Host::ShowAlert / Host::ShowTextInput.
struct AlertRequest {
    enum class Style : std::uint8_t { Informational, Warning, Critical };
    Style style = Style::Informational;
    std::string title;                 // NSAlert messageText
    std::string message;               // NSAlert informativeText (may be empty)
    std::vector<std::string> buttons;  // in reading order; empty: no button, the caller closes it (DismissAlert)
    int defaultButton = 0;             // index activated by Return (-1: none)
    int cancelButton = -1;             // index activated by Escape (-1: none)
    bool progress = false;             // show a determinate progress bar (0..100) below the text
    double progressValue = 0;
};
// The button pressed (index into AlertRequest::buttons), or -1 when the alert was dismissed without one
// (DismissAlert, the window closing).
using AlertDone = std::function<void(int button)>;

struct TextInputRequest {
    std::string title;          // prompt (ImeDialog title)
    std::string placeholder;
    std::string text;           // initial text
    std::uint32_t maxLength = 0;  // in UTF-16 code units, > 0
    bool password = false;
    bool multiline = false;
};
struct TextInputResult {
    bool accepted = false;      // OK / Return (true) or Cancel / Escape / dismissed (false)
    std::string text;           // the edited text when accepted
};
using TextInputDone = std::function<void(const TextInputResult& result)>;

class Host {
public:
    virtual ~Host() = default;

    // Create the window on first use, sized for a sourceWidth x sourceHeight scanout (AnyPS5: 60 % of the
    // usable screen, aspect-locked to the source, at least 320 x 180 points). Later calls only update the
    // aspect lock. Throws std::runtime_error if the window cannot be created.
    virtual void Ensure(std::uint32_t sourceWidth, std::uint32_t sourceHeight) = 0;
    // Close the window and release the layer. Idempotent.
    virtual void Destroy() noexcept = 0;
    // The presentation target handed to the AGC driver (macOS: the CAMetalLayer*), nullptr before Ensure.
    virtual void* Context() const = 0;
    // Drawable size in pixels; 0 x 0 while minimised or before Ensure (AnyPS5 windowDrawableSize).
    virtual void DrawableSize(std::uint32_t* width, std::uint32_t* height) const = 0;
    // Content size in points (mouse mapping, AnyPS5 SDL_GetWindowSize); 0 x 0 before Ensure.
    virtual void WindowSize(std::uint32_t* width, std::uint32_t* height) const = 0;
    // Refresh rate of the display the window is on, in Hz (AnyPS5 SDL_GetCurrentDisplayMode); > 0.
    virtual int RefreshRate() const = 0;
    // Window title, UTF-8 (title name + frame rate, AnyPS5 DisplayWindow::UpdateTitle).
    virtual void SetTitle(const char* utf8) = 0;
    // Application icon from the title's icon0.png (AnyPS5 applyAppIcon). Called at most once, after Ensure.
    virtual void SetIcon(std::span<const std::uint8_t> png) = 0;
    // Pop the oldest pending host event; false when none is pending. Never blocks.
    virtual bool PollEvent(HostEvent* event) = 0;

    // ---- native modal UI (common dialogs, IME dialog) ----
    // Present an alert identified by `id` (unique per call, chosen by the caller) and return at once; `done` runs
    // exactly once, on any thread, when it closes. Returns false when this host has no native UI (the in-memory
    // test host, a headless launch): the caller then takes its deterministic headless path. A host with UI
    // presents a sheet on its window, or an application-modal alert before the window exists.
    virtual bool ShowAlert(std::uint64_t id, const AlertRequest& request, AlertDone done) { return false; }
    // Progress bar value (0..100) and, when non-null, a new message text, for an alert opened with `progress`.
    virtual void UpdateAlert(std::uint64_t id, double progress, const std::string* message) {}
    // Close an open alert without a button; its `done` then reports -1 (callers ignore a late report for an id
    // they already closed). Unknown ids are ignored.
    virtual void DismissAlert(std::uint64_t id) {}
    // Text entry panel (libSceImeDialog): same contract as ShowAlert; `done` reports the edited text.
    virtual bool ShowTextInput(std::uint64_t id, const TextInputRequest& request, TextInputDone done) { return false; }
    virtual void DismissTextInput(std::uint64_t id) {}
};

// Registered once by the launcher, before the first sceVideoOutOpen. VideoOut aborts loudly without one.
void SetHost(std::shared_ptr<Host> host);
std::shared_ptr<Host> GetHost();

// Adapter for AgcDriver::PresentationWindow::getDrawableSize: `context` is Host::Context() of the registered
// host (checked).
void HostDrawableSize(void* context, std::uint32_t* width, std::uint32_t* height);

// Input fan-out. VideoOut's presenter thread drains the host's events (as AnyPS5 drained SDL's there) and hands
// every event other than Quit/Resized to the registered listeners: libScePad (keyboard fallback), libSceMouse,
// libSceIme. Listeners run on the presenter thread and must not block; registration is thread-safe.
using InputListener = void (*)(const HostEvent& event, void* user);
int AddInputListener(InputListener listener, void* user);
void RemoveInputListener(int id);
void DispatchInput(const HostEvent& event);

}  // namespace rt::display
