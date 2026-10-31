// macOS display host for libSceVideoOut (native Mac port, item P-27). Objective-C++, compiled with -fobjc-arc.
// Replaces AnyPS5's SDL window (DisplayWindow.cpp) and SDL event pump; see include/CocoaDisplayHost.hpp for the
// launcher and layer contracts and include/DisplayHost.hpp for the interface.
//
// Behaviour kept from AnyPS5's DisplayWindow: initial content size = the scanout contained in 60 % of the usable
// screen, aspect locked to the scanout, minimum 320 x 180, resizable, title "<title> | FPS: …", icon0.png as the
// application icon. Window events: close → Quit (the title shuts down through VideoOut; the window is not closed
// by AppKit), resize/backing change → Resized, key focus → FocusGained/FocusLost. Keyboard (HID usages), mouse and
// typed text are queued as HostEvents and drained by VideoOut's presenter.
//
// Threads: AppKit objects are touched only on the main thread. State the presenter and the driver read
// (layer pointer, drawable/window size, refresh rate) is published through atomics from the main thread.
//
// Native modal UI (common dialogs, IME dialog; Host::ShowAlert / ShowTextInput): an NSAlert built and presented
// on the main thread, as a sheet on the game window once it exists, application-modal before that. Buttons are
// added in request order with explicit key equivalents (Return = defaultButton, Escape = cancelButton); a
// progress alert carries an NSProgressIndicator accessory; the text panel carries an NSTextField or
// NSSecureTextField accessory. Completion runs the caller's callback on the main thread; DismissAlert /
// DismissTextInput end the sheet or the modal session with NSModalResponseAbort, reported as -1 / not accepted.
#if !defined(__APPLE__)
#error "CocoaDisplayHost.mm is macOS-only"
#endif
#if !__has_feature(objc_arc)
#error "CocoaDisplayHost.mm must be compiled with -fobjc-arc"
#endif

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

#include "prx/libSceVideoOut/include/CocoaDisplayHost.hpp"

namespace {

constexpr std::uint32_t MinimumWidth = 320;
constexpr std::uint32_t MinimumHeight = 180;
constexpr double InitialSizeFraction = 0.60;

// macOS virtual key code (Carbon kVK_*) -> USB HID usage, keyboard page 0x07. 0 = unmapped.
constexpr std::array<std::uint16_t, 128> MakeKeyTable() {
    std::array<std::uint16_t, 128> t{};
    const std::uint16_t pairs[][2] = {
        {0x00, 0x04}, {0x01, 0x16}, {0x02, 0x07}, {0x03, 0x09}, {0x04, 0x0B}, {0x05, 0x0A}, {0x06, 0x1D}, {0x07, 0x1B},
        {0x08, 0x06}, {0x09, 0x19}, {0x0A, 0x64}, {0x0B, 0x05}, {0x0C, 0x14}, {0x0D, 0x1A}, {0x0E, 0x08}, {0x0F, 0x15},
        {0x10, 0x1C}, {0x11, 0x17}, {0x12, 0x1E}, {0x13, 0x1F}, {0x14, 0x20}, {0x15, 0x21}, {0x16, 0x23}, {0x17, 0x22},
        {0x18, 0x2E}, {0x19, 0x26}, {0x1A, 0x24}, {0x1B, 0x2D}, {0x1C, 0x25}, {0x1D, 0x27}, {0x1E, 0x30}, {0x1F, 0x12},
        {0x20, 0x18}, {0x21, 0x2F}, {0x22, 0x0C}, {0x23, 0x13}, {0x24, 0x28}, {0x25, 0x0F}, {0x26, 0x0D}, {0x27, 0x34},
        {0x28, 0x0E}, {0x29, 0x33}, {0x2A, 0x31}, {0x2B, 0x36}, {0x2C, 0x38}, {0x2D, 0x11}, {0x2E, 0x10}, {0x2F, 0x37},
        {0x30, 0x2B}, {0x31, 0x2C}, {0x32, 0x35}, {0x33, 0x2A}, {0x35, 0x29}, {0x36, 0xE7}, {0x37, 0xE3}, {0x38, 0xE1},
        {0x39, 0x39}, {0x3A, 0xE2}, {0x3B, 0xE0}, {0x3C, 0xE5}, {0x3D, 0xE6}, {0x3E, 0xE4}, {0x40, 0x6C}, {0x41, 0x63},
        {0x43, 0x55}, {0x45, 0x57}, {0x47, 0x53}, {0x4B, 0x54}, {0x4C, 0x58}, {0x4E, 0x56}, {0x4F, 0x6D}, {0x50, 0x6E},
        {0x51, 0x67}, {0x52, 0x62}, {0x53, 0x59}, {0x54, 0x5A}, {0x55, 0x5B}, {0x56, 0x5C}, {0x57, 0x5D}, {0x58, 0x5E},
        {0x59, 0x5F}, {0x5A, 0x6F}, {0x5B, 0x60}, {0x5C, 0x61}, {0x60, 0x3E}, {0x61, 0x3F}, {0x62, 0x40}, {0x63, 0x3C},
        {0x64, 0x41}, {0x65, 0x42}, {0x67, 0x44}, {0x69, 0x68}, {0x6A, 0x6B}, {0x6B, 0x69}, {0x6D, 0x43}, {0x6F, 0x45},
        {0x71, 0x6A}, {0x72, 0x49}, {0x73, 0x4A}, {0x74, 0x4B}, {0x75, 0x4C}, {0x76, 0x3D}, {0x77, 0x4D}, {0x78, 0x3B},
        {0x79, 0x4E}, {0x7A, 0x3A}, {0x7B, 0x50}, {0x7C, 0x4F}, {0x7D, 0x51}, {0x7E, 0x52},
    };
    for (const auto& p : pairs) t[p[0]] = p[1];
    return t;
}
constexpr std::array<std::uint16_t, 128> KeyTable = MakeKeyTable();

std::uint16_t HidUsage(unsigned short keyCode) { return keyCode < KeyTable.size() ? KeyTable[keyCode] : 0; }

bool IsModifierUsage(std::uint16_t usage) { return usage >= 0xE0 && usage <= 0xE7; }

NSString* Utf8(const std::string& text) {
    NSString* value = [NSString stringWithUTF8String:text.c_str()];
    return value != nil ? value : @"";
}

std::string FromNs(NSString* text) {
    const char* utf8 = text != nil ? [text UTF8String] : nullptr;
    return utf8 != nullptr ? std::string(utf8) : std::string();
}

// Runs `work` on the main thread's run loop in the common modes, which include the modal-panel mode. The modal
// UI uses this rather than dispatch_async: an application-modal alert runs a nested run loop, and a block that
// was itself dispatched to the (serial) main queue would keep every later main-queue block, including the one
// that dismisses the alert, from running until the alert closes.
void OnMainAsync(dispatch_block_t work) {
    CFRunLoopRef main = CFRunLoopGetMain();
    CFRunLoopPerformBlock(main, kCFRunLoopCommonModes, work);
    CFRunLoopWakeUp(main);
}

// Runs `work` on the main thread and waits for it. Calling from the main thread runs it inline.
void OnMainSync(dispatch_block_t work) {
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
}

}  // namespace

namespace rt::display {
class CocoaDisplayHost;
}

// ---- Objective-C side ---------------------------------------------------------------------------------------

@interface RtMetalView : NSView
@property(nonatomic, assign) rt::display::CocoaDisplayHost* owner;
@end

@interface RtWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) rt::display::CocoaDisplayHost* owner;
@end

namespace rt::display {

class CocoaDisplayHost final : public Host {
public:
    CocoaDisplayHost() = default;
    ~CocoaDisplayHost() override { Destroy(); }

    void Ensure(std::uint32_t sourceWidth, std::uint32_t sourceHeight) override {
        if (sourceWidth == 0 || sourceHeight == 0) throw std::runtime_error("display host: source extent must be non-zero");
        __block bool failed = false;
        OnMainSync(^{
            if (window_ == nil) failed = !create(sourceWidth, sourceHeight);
            if (window_ != nil) [window_ setContentAspectRatio:NSMakeSize(sourceWidth, sourceHeight)];
        });
        if (failed) throw std::runtime_error("display host: could not create the window (is NSApplication running on the main thread?)");
    }

    void Destroy() noexcept override {
        OnMainSync(^{
            if (window_ == nil) return;
            [window_ setDelegate:nil];
            [window_ orderOut:nil];
            [window_ close];
            view_.owner = nullptr;
            delegate_.owner = nullptr;
            window_ = nil;
            view_ = nil;
            delegate_ = nil;
            layer_ = nil;
            context_.store(nullptr);
            drawableWidth_.store(0);
            drawableHeight_.store(0);
            windowWidth_.store(0);
            windowHeight_.store(0);
        });
    }

    void* Context() const override { return context_.load(); }

    void DrawableSize(std::uint32_t* width, std::uint32_t* height) const override {
        *width = drawableWidth_.load();
        *height = drawableHeight_.load();
    }

    void WindowSize(std::uint32_t* width, std::uint32_t* height) const override {
        *width = windowWidth_.load();
        *height = windowHeight_.load();
    }

    int RefreshRate() const override { return refreshRate_.load(); }

    void SetTitle(const char* utf8) override {
        NSString* text = [NSString stringWithUTF8String:(utf8 != nullptr ? utf8 : "")];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (window_ != nil) [window_ setTitle:text];
        });
    }

    void SetIcon(std::span<const std::uint8_t> png) override {
        NSData* data = [NSData dataWithBytes:png.data() length:png.size()];
        dispatch_async(dispatch_get_main_queue(), ^{
            NSImage* image = [[NSImage alloc] initWithData:data];
            if (image == nil) {
                NSLog(@"[videoout] icon0.png could not be decoded; keeping the default application icon");
                return;
            }
            [NSApp setApplicationIconImage:image];
        });
    }

    bool PollEvent(HostEvent* event) override {
        std::lock_guard lock(eventsMutex_);
        if (events_.empty()) return false;
        *event = events_.front();
        events_.pop_front();
        return true;
    }

    // ---- native modal UI ----
    bool ShowAlert(std::uint64_t id, const AlertRequest& request, AlertDone done) override {
        if (NSApp == nil) return false;
        if (std::getenv("APS5_TRACE_SAVEDATA") != nullptr) {
            std::fprintf(stderr, "[native-alert] id=%llu title=%s message=%s buttons=%zu\n",
                         static_cast<unsigned long long>(id), request.title.c_str(), request.message.c_str(), request.buttons.size());
        }
        auto copy = std::make_shared<AlertRequest>(request);
        auto callback = std::make_shared<AlertDone>(std::move(done));
        OnMainAsync(^{
            NSAlert* alert = [[NSAlert alloc] init];
            [alert setMessageText:Utf8(copy->title)];
            [alert setInformativeText:Utf8(copy->message)];
            [alert setAlertStyle:copy->style == AlertRequest::Style::Critical ? NSAlertStyleCritical
                                 : copy->style == AlertRequest::Style::Warning ? NSAlertStyleWarning
                                                                              : NSAlertStyleInformational];
            const int count = static_cast<int>(copy->buttons.size());
            for (int i = 0; i < count; ++i) {
                NSButton* button = [alert addButtonWithTitle:Utf8(copy->buttons[static_cast<std::size_t>(i)])];
                [button setKeyEquivalent:i == copy->defaultButton ? @"\r" : i == copy->cancelButton ? @"\033" : @""];
            }
            if (count == 0) {
                // An alert without buttons (progress bar, "please wait") is closed by the title (sceMsgDialogClose):
                // NSAlert always shows a button, so the placeholder is hidden and has no key equivalent.
                NSButton* placeholder = [alert addButtonWithTitle:@""];
                [placeholder setKeyEquivalent:@""];
                [placeholder setHidden:YES];
            }
            if (copy->progress) {
                NSProgressIndicator* bar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(0, 0, 300, 20)];
                [bar setIndeterminate:NO];
                [bar setMinValue:0];
                [bar setMaxValue:100];
                [bar setDoubleValue:std::clamp(copy->progressValue, 0.0, 100.0)];
                [alert setAccessoryView:bar];
                progressBars_[id] = bar;
            }
            alerts_[id] = alert;
            const int buttonCount = count;
            auto finish = ^(NSModalResponse response) {
                alerts_.erase(id);
                progressBars_.erase(id);
                const NSInteger index = response - NSAlertFirstButtonReturn;
                (*callback)(index >= 0 && index < buttonCount ? static_cast<int>(index) : -1);
            };
            // Automated boot mode represents the controller's Cross pulse.  Native AppKit alerts do not
            // receive GameController events, so activate their default button after a short delay as well.
            // This is opt-in and leaves manual runs fully interactive.
            if (const char* period = std::getenv("APS5_AUTO_CROSS_MS"); period != nullptr &&
                std::strtoll(period, nullptr, 10) > 0 && !copy->progress &&
                copy->defaultButton >= 0 && copy->defaultButton < buttonCount) {
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(1000 * NSEC_PER_MSEC)),
                               dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                    OnMainAsync(^{
                        if (alerts_.find(id) != alerts_.end()) {
                            NSButton* button = [[alert buttons] objectAtIndex:static_cast<NSUInteger>(copy->defaultButton)];
                            if (button != nil) [button performClick:nil];
                        }
                    });
                });
            }
            present(id, alert, finish);
        });
        return true;
    }

    void UpdateAlert(std::uint64_t id, double progress, const std::string* message) override {
        NSString* text = message != nullptr ? Utf8(*message) : nil;
        OnMainAsync(^{
            const auto bar = progressBars_.find(id);
            if (bar != progressBars_.end()) [bar->second setDoubleValue:std::clamp(progress, 0.0, 100.0)];
            const auto alert = alerts_.find(id);
            if (text != nil && alert != alerts_.end()) [alert->second setMessageText:text];
        });
    }

    void DismissAlert(std::uint64_t id) override { dismiss(id); }

    bool ShowTextInput(std::uint64_t id, const TextInputRequest& request, TextInputDone done) override {
        if (NSApp == nil) return false;
        auto copy = std::make_shared<TextInputRequest>(request);
        auto callback = std::make_shared<TextInputDone>(std::move(done));
        OnMainAsync(^{
            NSAlert* alert = [[NSAlert alloc] init];
            [alert setMessageText:Utf8(copy->title)];
            [alert setInformativeText:@""];
            NSButton* ok = [alert addButtonWithTitle:@"OK"];
            [ok setKeyEquivalent:copy->multiline ? @"" : @"\r"];
            NSButton* cancel = [alert addButtonWithTitle:@"Cancel"];
            [cancel setKeyEquivalent:@"\033"];
            const CGFloat height = copy->multiline ? 96 : 24;
            NSTextField* field = copy->password ? [[NSSecureTextField alloc] initWithFrame:NSMakeRect(0, 0, 320, height)]
                                                : [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 320, height)];
            [field setStringValue:Utf8(copy->text)];
            [field setPlaceholderString:Utf8(copy->placeholder)];
            [field setUsesSingleLineMode:!copy->multiline];
            [alert setAccessoryView:field];
            [[alert window] setInitialFirstResponder:field];
            alerts_[id] = alert;
            const std::uint32_t limit = copy->maxLength;
            auto finish = ^(NSModalResponse response) {
                alerts_.erase(id);
                TextInputResult result;
                result.accepted = response == NSAlertFirstButtonReturn;
                if (result.accepted) {
                    NSString* value = [field stringValue];
                    // NSString length counts UTF-16 code units, the unit of the IME limit; never split a pair.
                    if (limit > 0 && [value length] > limit) {
                        NSUInteger cut = limit;
                        const unichar last = [value characterAtIndex:cut - 1];
                        if (last >= 0xD800 && last <= 0xDBFF) --cut;
                        value = [value substringToIndex:cut];
                    }
                    result.text = FromNs(value);
                }
                (*callback)(result);
            };
            present(id, alert, finish);
        });
        return true;
    }

    void DismissTextInput(std::uint64_t id) override { dismiss(id); }

    // ---- main-thread callbacks from the view / delegate ----
    void Push(const HostEvent& event) {
        std::lock_guard lock(eventsMutex_);
        events_.push_back(event);
    }

    void PushSimple(HostEvent::Kind kind) {
        HostEvent event;
        event.kind = kind;
        Push(event);
    }

    void UpdateGeometry() {
        if (window_ == nil || view_ == nil) return;
        NSScreen* screen = [window_ screen];
        const CGFloat scale = screen != nil ? [screen backingScaleFactor] : [window_ backingScaleFactor];
        layer_.contentsScale = scale;
        const NSRect bounds = [view_ bounds];
        layer_.frame = bounds;
        const bool minimised = [window_ isMiniaturized];
        const auto px = [](CGFloat v) { return v > 0 ? static_cast<std::uint32_t>(std::lround(v)) : 0u; };
        windowWidth_.store(px(bounds.size.width));
        windowHeight_.store(px(bounds.size.height));
        drawableWidth_.store(minimised ? 0 : px(bounds.size.width * scale));
        drawableHeight_.store(minimised ? 0 : px(bounds.size.height * scale));
        if (screen != nil) {
            const NSInteger fps = [screen maximumFramesPerSecond];
            refreshRate_.store(fps > 0 ? static_cast<int>(fps) : 60);
        }
    }

    void KeyEvent(NSEvent* event, bool down) {
        const std::uint16_t usage = HidUsage([event keyCode]);
        if (usage != 0) {
            HostEvent key;
            key.kind = down ? HostEvent::Kind::KeyDown : HostEvent::Kind::KeyUp;
            key.key = usage;
            key.repeat = down && [event isARepeat];
            Push(key);
        }
        if (!down) return;
        NSString* characters = [event characters];
        const NSUInteger length = [characters length];
        for (NSUInteger i = 0; i < length; ++i) {
            const unichar unit = [characters characterAtIndex:i];
            char32_t scalar = unit;
            if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < length) {
                const unichar low = [characters characterAtIndex:i + 1];
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    scalar = 0x10000 + ((static_cast<char32_t>(unit) - 0xD800) << 10) + (low - 0xDC00);
                    ++i;
                }
            }
            if (scalar < 0x20 || scalar == 0x7F || (scalar >= 0xF700 && scalar <= 0xF8FF)) continue;  // control / function keys
            HostEvent text;
            text.kind = HostEvent::Kind::Text;
            text.text = scalar;
            Push(text);
        }
    }

    void ModifierEvent(NSEvent* event) {
        const unsigned short code = [event keyCode];
        const std::uint16_t usage = HidUsage(code);
        if (!IsModifierUsage(usage) && usage != 0x39) return;
        // flagsChanged reports one modifier key; its new state is the opposite of what was recorded.
        const bool down = !modifierDown_[code];
        modifierDown_[code] = down;
        HostEvent key;
        key.kind = down ? HostEvent::Kind::KeyDown : HostEvent::Kind::KeyUp;
        key.key = usage;
        Push(key);
    }

    void ReleaseModifiers() { modifierDown_.fill(false); }

    void MouseEvent(NSEvent* event, HostEvent::Kind kind, std::uint8_t button) {
        if (view_ == nil) return;
        const NSPoint inView = [view_ convertPoint:[event locationInWindow] fromView:nil];
        HostEvent mouse;
        mouse.kind = kind;
        mouse.button = button;
        mouse.x = static_cast<float>(inView.x);
        mouse.y = static_cast<float>([view_ bounds].size.height - inView.y);  // origin top-left
        if (kind == HostEvent::Kind::MouseMove) {
            mouse.dx = static_cast<float>([event deltaX]);
            mouse.dy = static_cast<float>([event deltaY]);
        }
        Push(mouse);
    }

    void WheelEvent(NSEvent* event) {
        HostEvent wheel;
        wheel.kind = HostEvent::Kind::MouseWheel;
        const CGFloat scale = [event hasPreciseScrollingDeltas] ? 0.1 : 1.0;  // trackpad points -> lines
        wheel.dx = static_cast<float>([event scrollingDeltaX] * scale);
        wheel.dy = static_cast<float>([event scrollingDeltaY] * scale);
        Push(wheel);
    }

private:
    // Main thread. A sheet on the game window when it exists, else an application-modal session (entered from a
    // run-loop block, see OnMainAsync, so the main queue and later OnMainAsync blocks such as dismiss keep running).
    void present(std::uint64_t id, NSAlert* alert, void (^finish)(NSModalResponse)) {
        if (window_ != nil) {
            sheets_[id] = true;
            [alert beginSheetModalForWindow:window_ completionHandler:^(NSModalResponse response) {
                sheets_.erase(id);
                finish(response);
            }];
            return;
        }
        sheets_[id] = false;
        const NSModalResponse response = [alert runModal];
        sheets_.erase(id);
        finish(response);
    }

    void dismiss(std::uint64_t id) {
        OnMainAsync(^{
            const auto alert = alerts_.find(id);
            const auto mode = sheets_.find(id);
            if (alert == alerts_.end() || mode == sheets_.end()) return;
            NSWindow* panel = [alert->second window];
            if (mode->second) {
                if (window_ != nil) [window_ endSheet:panel returnCode:NSModalResponseAbort];
                return;
            }
            // Only the innermost modal session can be stopped; the common dialogs are exclusive (one open at a
            // time, libSceCommonDialog use flag), so ours is the innermost unless AppKit itself is nesting one.
            if ([NSApp modalWindow] != panel) return;
            [NSApp stopModalWithCode:NSModalResponseAbort];
            // stopModal takes effect when the modal loop next handles an event; a block run from the run loop is
            // not one, so post an application-defined event to wake -runModal (NSApplication.h, -stopModal).
            NSEvent* wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSMakePoint(0, 0)
                                          modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
            [NSApp postEvent:wake atStart:YES];
        });
    }

    bool create(std::uint32_t sourceWidth, std::uint32_t sourceHeight) {
        if (NSApp == nil) return false;
        NSScreen* screen = [NSScreen mainScreen];
        if (screen == nil) return false;
        const NSRect usable = [screen visibleFrame];
        const double boundsW = usable.size.width * InitialSizeFraction;
        const double boundsH = usable.size.height * InitialSizeFraction;
        const double fit = std::min(boundsW / sourceWidth, boundsH / sourceHeight);
        const double width = std::max<double>(MinimumWidth, std::floor(sourceWidth * fit));
        const double height = std::max<double>(MinimumHeight, std::floor(sourceHeight * fit));
        const NSRect frame = NSMakeRect(usable.origin.x + (usable.size.width - width) / 2, usable.origin.y + (usable.size.height - height) / 2, width, height);

        const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:frame styleMask:style backing:NSBackingStoreBuffered defer:NO];
        if (window == nil) return false;
        [window setReleasedWhenClosed:NO];
        [window setContentMinSize:NSMakeSize(MinimumWidth, MinimumHeight)];
        [window setAcceptsMouseMovedEvents:YES];
        [window setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary];

        RtMetalView* view = [[RtMetalView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
        view.owner = this;
        CAMetalLayer* layer = [CAMetalLayer layer];
        [view setWantsLayer:YES];
        [view setLayer:layer];  // layer-hosting view: the CAMetalLayer is the view's own layer
        [view setAutoresizingMask:NSViewWidthSizable | NSViewHeightSizable];
        [window setContentView:view];

        RtWindowDelegate* delegate = [[RtWindowDelegate alloc] init];
        delegate.owner = this;
        [window setDelegate:delegate];

        window_ = window;
        view_ = view;
        delegate_ = delegate;
        layer_ = layer;
        UpdateGeometry();
        context_.store((__bridge void*)layer);

        [window makeKeyAndOrderFront:nil];
        [window makeFirstResponder:view];
        [NSApp activateIgnoringOtherApps:YES];
        return true;
    }

    NSWindow* window_ = nil;
    RtMetalView* view_ = nil;
    RtWindowDelegate* delegate_ = nil;
    CAMetalLayer* layer_ = nil;
    std::atomic<void*> context_{nullptr};
    std::atomic<std::uint32_t> drawableWidth_{0}, drawableHeight_{0}, windowWidth_{0}, windowHeight_{0};
    std::atomic<int> refreshRate_{60};
    std::array<bool, 128> modifierDown_{};
    std::mutex eventsMutex_;
    std::deque<HostEvent> events_;
    // Main-thread only: open alerts / text panels by caller id, their progress bars, and how each is presented
    // (true = sheet on window_, false = application-modal session).
    std::unordered_map<std::uint64_t, NSAlert*> alerts_;
    std::unordered_map<std::uint64_t, NSProgressIndicator*> progressBars_;
    std::unordered_map<std::uint64_t, bool> sheets_;
};

std::shared_ptr<Host> CreateCocoaHost() {
    return std::make_shared<CocoaDisplayHost>();
}

}  // namespace rt::display

using rt::display::HostEvent;

@implementation RtMetalView
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)isOpaque { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)keyDown:(NSEvent*)event { if (self.owner != nullptr) self.owner->KeyEvent(event, true); }
- (void)keyUp:(NSEvent*)event { if (self.owner != nullptr) self.owner->KeyEvent(event, false); }
- (void)flagsChanged:(NSEvent*)event { if (self.owner != nullptr) self.owner->ModifierEvent(event); }
- (void)mouseMoved:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseMove, 0); }
- (void)mouseDragged:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseMove, 0); }
- (void)rightMouseDragged:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseMove, 1); }
- (void)otherMouseDragged:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseMove, 2); }
- (void)mouseDown:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseButtonDown, 0); }
- (void)mouseUp:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseButtonUp, 0); }
- (void)rightMouseDown:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseButtonDown, 1); }
- (void)rightMouseUp:(NSEvent*)event { if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseButtonUp, 1); }
- (void)otherMouseDown:(NSEvent*)event {
    if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseButtonDown, static_cast<std::uint8_t>(std::min<NSInteger>([event buttonNumber], 255)));
}
- (void)otherMouseUp:(NSEvent*)event {
    if (self.owner != nullptr) self.owner->MouseEvent(event, HostEvent::Kind::MouseButtonUp, static_cast<std::uint8_t>(std::min<NSInteger>([event buttonNumber], 255)));
}
- (void)scrollWheel:(NSEvent*)event { if (self.owner != nullptr) self.owner->WheelEvent(event); }
- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    if (self.owner != nullptr) {
        self.owner->UpdateGeometry();
        self.owner->PushSimple(HostEvent::Kind::Resized);
    }
}
- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    if (self.owner != nullptr) {
        self.owner->UpdateGeometry();
        self.owner->PushSimple(HostEvent::Kind::Resized);
    }
}
@end

@implementation RtWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
    // The title shuts down through VideoOut (Quit -> LibcRequestExit), which destroys the window afterwards.
    if (self.owner != nullptr) self.owner->PushSimple(HostEvent::Kind::Quit);
    return NO;
}
- (void)windowDidBecomeKey:(NSNotification*)notification {
    if (self.owner != nullptr) self.owner->PushSimple(HostEvent::Kind::FocusGained);
}
- (void)windowDidResignKey:(NSNotification*)notification {
    if (self.owner == nullptr) return;
    self.owner->ReleaseModifiers();
    self.owner->PushSimple(HostEvent::Kind::FocusLost);
}
- (void)windowDidMiniaturize:(NSNotification*)notification {
    if (self.owner == nullptr) return;
    self.owner->UpdateGeometry();
    self.owner->PushSimple(HostEvent::Kind::Resized);
}
- (void)windowDidDeminiaturize:(NSNotification*)notification {
    if (self.owner == nullptr) return;
    self.owner->UpdateGeometry();
    self.owner->PushSimple(HostEvent::Kind::Resized);
}
- (void)windowDidChangeScreen:(NSNotification*)notification {
    if (self.owner == nullptr) return;
    self.owner->UpdateGeometry();
    self.owner->PushSimple(HostEvent::Kind::Resized);
}
@end
