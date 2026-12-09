// Host input for libScePad: polls GameController (gamepads + hardware keyboard)
// and merges them into an rt::pad::State. Launcher-owned (compiled with ARC into
// shtsm-native, like CocoaDisplayHost.mm); the runtime archive only carries a
// weak pass-through PollHost so unit-test binaries still link.
//
// Env: APS5_TRACE_PAD=1 prints the merged button mask to stderr on change.
// Note: GCKeyboard only delivers events while the app window is key/focused.
#include "Pad.hpp"

#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#import <CoreHaptics/CoreHaptics.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unistd.h>

namespace {
// SCE_PAD_BUTTON_* (matches runtime/anyps5-ref/tools/pad_input.py).
enum : std::uint32_t {
    kL3 = 0x2, kR3 = 0x4, kOptions = 0x8, kUp = 0x10, kRight = 0x20, kDown = 0x40, kLeft = 0x80,
    kL2 = 0x100, kR2 = 0x200, kL1 = 0x400, kR1 = 0x800, kTriangle = 0x1000, kCircle = 0x2000,
    kCross = 0x4000, kSquare = 0x8000, kTouchPad = 0x100000,
};

struct Stick { float x = 0, y = 0; };  // x right+, y UP+ (GC convention)

std::uint8_t ToByte(float v) {
    v = std::clamp(v, -1.0f, 1.0f);
    return static_cast<std::uint8_t>(std::lround(128.0f + v * 127.0f));
}
std::uint8_t TriggerByte(float v) {
    return static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}
void MaxStick(Stick& dst, float x, float y) {
    if (x * x + y * y > dst.x * dst.x + dst.y * dst.y) { dst.x = x; dst.y = y; }
}

bool Key(GCKeyboardInput* kb, GCKeyCode code) {
    return [kb buttonForKeyCode:code].isPressed;
}
}  // namespace

namespace rt::pad {

State PollHost(const State& base) {
    static bool inited = false;
    if (!inited) {
        inited = true;
        // Allow gamepad input even when the window is not frontmost.
        GCController.shouldMonitorBackgroundEvents = YES;
    }
    State s = base;
    std::uint32_t b = 0;
    Stick l, r;
    float l2 = 0, r2 = 0;

    @autoreleasepool {
        for (GCController* c in [GCController controllers]) {
            GCExtendedGamepad* g = c.extendedGamepad;
            if (!g) continue;
            if (g.buttonA.isPressed) b |= kCross;
            if (g.buttonB.isPressed) b |= kCircle;
            if (g.buttonX.isPressed) b |= kSquare;
            if (g.buttonY.isPressed) b |= kTriangle;
            if (g.leftShoulder.isPressed) b |= kL1;
            if (g.rightShoulder.isPressed) b |= kR1;
            if (g.leftTrigger.isPressed || g.leftTrigger.value > 0.1f) b |= kL2;
            if (g.rightTrigger.isPressed || g.rightTrigger.value > 0.1f) b |= kR2;
            l2 = std::max(l2, g.leftTrigger.value);
            r2 = std::max(r2, g.rightTrigger.value);
            if (g.leftThumbstickButton.isPressed) b |= kL3;
            if (g.rightThumbstickButton.isPressed) b |= kR3;
            if (g.buttonMenu.isPressed) b |= kOptions;
            if (g.dpad.up.isPressed) b |= kUp;
            if (g.dpad.down.isPressed) b |= kDown;
            if (g.dpad.left.isPressed) b |= kLeft;
            if (g.dpad.right.isPressed) b |= kRight;
            MaxStick(l, g.leftThumbstick.xAxis.value, g.leftThumbstick.yAxis.value);
            MaxStick(r, g.rightThumbstick.xAxis.value, g.rightThumbstick.yAxis.value);
            if ([g isKindOfClass:[GCDualSenseGamepad class]] &&
                ((GCDualSenseGamepad*)g).touchpadButton.isPressed) b |= kTouchPad;
        }

        GCKeyboardInput* kb = GCKeyboard.coalescedKeyboard.keyboardInput;
        if (kb) {
            auto axis = [&](GCKeyCode neg, GCKeyCode pos) {
                return (Key(kb, pos) ? 1.0f : 0.0f) - (Key(kb, neg) ? 1.0f : 0.0f);
            };
            float lx = axis(GCKeyCodeKeyA, GCKeyCodeKeyD), ly = axis(GCKeyCodeKeyS, GCKeyCodeKeyW);
            float rx = axis(GCKeyCodeLeftArrow, GCKeyCodeRightArrow);
            float ry = axis(GCKeyCodeDownArrow, GCKeyCodeUpArrow);
            if (lx != 0 || ly != 0) { l.x = lx; l.y = ly; }
            if (rx != 0 || ry != 0) { r.x = rx; r.y = ry; }
            if (Key(kb, GCKeyCodeReturnOrEnter) || Key(kb, GCKeyCodeSpacebar)) b |= kCross;
            if (Key(kb, GCKeyCodeEscape) || Key(kb, GCKeyCodeDeleteOrBackspace)) b |= kCircle;
            if (Key(kb, GCKeyCodeKeyE)) b |= kSquare;
            if (Key(kb, GCKeyCodeKeyQ)) b |= kTriangle;
            if (Key(kb, GCKeyCodeOne)) b |= kL1;
            if (Key(kb, GCKeyCodeThree)) b |= kR1;
            if (Key(kb, GCKeyCodeKeyZ)) { b |= kL2; l2 = 1.0f; }
            if (Key(kb, GCKeyCodeKeyC)) { b |= kR2; r2 = 1.0f; }
            if (Key(kb, GCKeyCodeKeyI)) b |= kUp;
            if (Key(kb, GCKeyCodeKeyK)) b |= kDown;
            if (Key(kb, GCKeyCodeKeyJ)) b |= kLeft;
            if (Key(kb, GCKeyCodeKeyL)) b |= kRight;
            if (Key(kb, GCKeyCodeTab)) b |= kOptions;
            if (Key(kb, GCKeyCodeKeyT)) b |= kTouchPad;
            if (Key(kb, GCKeyCodeKeyF)) b |= kL3;
            if (Key(kb, GCKeyCodeKeyG)) b |= kR3;
        }
    }

    // Automated boot testing: emit a short Cross pulse every configured period so
    // warning screens, title prompts and modal confirmations advance without a
    // human holding the controller.  Disabled unless explicitly requested.
    if (const char* text = std::getenv("APS5_AUTO_CROSS_MS"); text != nullptr && *text != '\0') {
        const auto period = std::strtoll(text, nullptr, 10);
        const char* stopText = std::getenv("APS5_AUTO_CROSS_FOR_MS");
        const auto stopAfter = stopText != nullptr && *stopText != '\0' ? std::strtoll(stopText, nullptr, 10) : 0;
        const char* stopFile = std::getenv("APS5_AUTO_CROSS_STOP_FILE");
        const bool stopped = stopFile != nullptr && *stopFile != '\0' && access(stopFile, F_OK) == 0;
        static const auto started = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        if (period > 0 && !stopped && (stopAfter <= 0 || elapsed < stopAfter)) {
            const auto phase = elapsed % period;
            if (phase < std::min<std::int64_t>(100, period)) b |= kCross;
        }
    }

    // Scripted input for automated boots: while the file named by APS5_AUTO_PAD_FILE exists, its words are held.
    // Words: cross circle square triangle options up down left right (d-pad), walk (left stick forward),
    // turn (right stick right). Read at most every 100 ms.
    if (const char* padFile = std::getenv("APS5_AUTO_PAD_FILE"); padFile != nullptr && *padFile != '\0') {
        static std::uint32_t held = 0;
        static float walk = 0.0f, turn = 0.0f, strafe = 0.0f;
        static auto lastRead = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now - lastRead > std::chrono::milliseconds(100)) {
            lastRead = now;
            held = 0;
            walk = turn = strafe = 0.0f;
            if (std::FILE* f = std::fopen(padFile, "r")) {
                char word[32];
                while (std::fscanf(f, "%31s", word) == 1) {
                    const std::string w(word);
                    if (w == "cross") held |= kCross;
                    else if (w == "circle") held |= kCircle;
                    else if (w == "square") held |= kSquare;
                    else if (w == "triangle") held |= kTriangle;
                    else if (w == "options") held |= kOptions;
                    else if (w == "up") held |= kUp;
                    else if (w == "down") held |= kDown;
                    else if (w == "left") held |= kLeft;
                    else if (w == "right") held |= kRight;
                    else if (w == "walk") walk = 1.0f;
                    else if (w == "turn") turn = 1.0f;
                    else if (w == "sleft") strafe = -1.0f;   // left stick fully left (2D games walk on the stick, not the d-pad)
                    else if (w == "sright") strafe = 1.0f;
                }
                std::fclose(f);
            }
        }
        b |= held;
        if (walk != 0.0f) l.y = walk;
        if (turn != 0.0f) r.x = turn;
        if (strafe != 0.0f) l.x = strafe;
    }

    s.buttons = b;
    s.left_stick_x = ToByte(l.x);
    s.left_stick_y = ToByte(-l.y);   // PS5 y is down-positive
    s.right_stick_x = ToByte(r.x);
    s.right_stick_y = ToByte(-r.y);
    s.analog_l2 = TriggerByte(l2);
    s.analog_r2 = TriggerByte(r2);
    s.connected = true;
    s.connected_count = 1;

    static const bool trace = [] { const char* e = std::getenv("APS5_TRACE_PAD"); return e && *e == '1'; }();
    static std::uint32_t last = 0;
    if (trace && b != last) {
        std::fprintf(stderr, "[pad] buttons=0x%x L=(%u,%u) R=(%u,%u) L2=%u R2=%u\n", b, s.left_stick_x,
                     s.left_stick_y, s.right_stick_x, s.right_stick_y, s.analog_l2, s.analog_r2);
        last = b;
    }
    return s;
}

}  // namespace rt::pad

// ---- scePadSetVibration -> host controller rumble (CoreHaptics through GCController.haptics) ------------------------
// One CHHapticEngine per motor locality (left handle = large/low-frequency motor, right handle = small/high-frequency;
// GCHapticsLocalityDefault when the controller has no handle localities) driving a long continuous event whose intensity
// follows the motor byte through a dynamic parameter. Updates are rate-limited (only on change, at most every 8 ms);
// level 0 stops the player. A controller change or an engine reset/stop rebuilds the engines lazily.
// APS5_PAD_RUMBLE=0 disables it; APS5_TRACE_PAD=1 logs every level change.
namespace {
struct Motor {
    CHHapticEngine* engine = nil;
    id<CHHapticPatternPlayer> player = nil;
    bool running = false;
};
struct Rumble {
    std::recursive_mutex mutex;  // engine handlers may run on the calling thread
    GCController* controller = nil;
    Motor large, small;
    std::uint8_t lastLarge = 0, lastSmall = 0;
    std::chrono::steady_clock::time_point lastSend{};
    bool observing = false;
};
// PX-PAD-RUMBLE: process lifetime, never destroyed. CoreHaptics' stop blocks run on its own dispatch
// queue and can outlive static destruction; a destroyed Motor there crashes in objc_release.
Rumble& R() { static Rumble* r = new Rumble(); return *r; }

void StopMotor(Motor& m) {
    if (m.player) { [m.player stopAtTime:CHHapticTimeImmediate error:nil]; }
    m.running = false;
}
void ResetMotor(Motor& m) {
    StopMotor(m);
    if (m.engine) [m.engine stopWithCompletionHandler:nil];
    m.engine = nil;
    m.player = nil;
}
// Always-on, rate-limited failure reasons (rumble used to fail silently).
void RumbleDiag(const char* what, const char* detail) {
    static int n = 0;
    if (n++ < 24) std::fprintf(stderr, "[pad] rumble: %s%s%s\n", what, detail && *detail ? ": " : "", detail ?: "");
}
bool MakeMotor(Motor& m, GCController* c, GCHapticsLocality locality) {
    if (!c.haptics) { RumbleDiag("controller has no haptics interface", c.vendorName.UTF8String); return false; }
    if (![c.haptics.supportedLocalities containsObject:locality]) locality = GCHapticsLocalityDefault;
    m.engine = [c.haptics createEngineWithLocality:locality];
    if (!m.engine) { RumbleDiag("createEngineWithLocality returned nil", locality.UTF8String); return false; }
    m.engine.playsHapticsOnly = YES;
    m.engine.autoShutdownEnabled = NO;
    Motor* mp = &m;
    // The handlers run while the engine stops or is being released. Clearing mp->engine here would release it
    // again from inside its own stopAndWait (SIGSEGV in objc_release); DriveMotor/ResetMotor clear it outside.
    m.engine.resetHandler = ^{ std::lock_guard<std::recursive_mutex> lock(R().mutex); mp->player = nil; mp->running = false; };
    m.engine.stoppedHandler = ^(CHHapticEngineStoppedReason) { std::lock_guard<std::recursive_mutex> lock(R().mutex); mp->player = nil; mp->running = false; };
    NSError* err = nil;
    if (![m.engine startAndReturnError:&err]) { RumbleDiag("engine start failed", err.localizedDescription.UTF8String); m.engine = nil; return false; }
    CHHapticEventParameter* intensity = [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1.0f];
    CHHapticEventParameter* sharp = [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticSharpness
                                                                                  value:(locality == GCHapticsLocalityRightHandle ? 0.8f : 0.2f)];
    CHHapticEvent* ev = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous parameters:@[ intensity, sharp ]
                                                    relativeTime:0 duration:GCHapticDurationInfinite];
    CHHapticPattern* pattern = [[CHHapticPattern alloc] initWithEvents:@[ ev ] parameters:@[] error:&err];
    if (!pattern) { RumbleDiag("pattern failed", err.localizedDescription.UTF8String); ResetMotor(m); return false; }
    m.player = [m.engine createPlayerWithPattern:pattern error:&err];  // basic player: the DualShock 4 haptics service rejects advanced players (error 4097)
    if (!m.player) { RumbleDiag("player failed", err.localizedDescription.UTF8String); ResetMotor(m); return false; }
    return true;
}
void DriveMotor(Motor& m, GCController* c, GCHapticsLocality locality, std::uint8_t level) {
    if (level == 0) { StopMotor(m); return; }
    if (!m.engine || !m.player) {
        if (m.engine) ResetMotor(m);  // a reset/stop handler dropped the player; rebuild outside the callback
        if (!MakeMotor(m, c, locality)) return;
    }
    NSError* err = nil;
    CHHapticDynamicParameter* p = [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                                                  value:level / 255.0f relativeTime:0];
    if (!m.running) {
        if (![m.player startAtTime:CHHapticTimeImmediate error:&err]) { RumbleDiag("player start failed", err.localizedDescription.UTF8String); ResetMotor(m); return; }
        m.running = true;
    }
    [m.player sendParameters:@[ p ] atTime:CHHapticTimeImmediate error:&err];
}
}  // namespace

namespace rt::pad {
void ApplyVibration(std::uint8_t large, std::uint8_t small) {
    static const bool off = [] { const char* e = std::getenv("APS5_PAD_RUMBLE"); return e && *e == '0'; }();
    static const bool trace = [] { const char* e = std::getenv("APS5_TRACE_PAD"); return e && *e == '1'; }();
    if (off) return;
    auto& r = R();
    std::lock_guard<std::recursive_mutex> lock(r.mutex);
    const auto now = std::chrono::steady_clock::now();
    if (large == r.lastLarge && small == r.lastSmall) return;
    if ((large != 0 || small != 0) && now - r.lastSend < std::chrono::milliseconds(8)) return;  // rate limit (stops always pass)
    r.lastSend = now;
    r.lastLarge = large;
    r.lastSmall = small;
    @autoreleasepool {
        if (!r.observing) {
            r.observing = true;
            for (NSString* name in @[ GCControllerDidConnectNotification, GCControllerDidDisconnectNotification ]) {
                [[NSNotificationCenter defaultCenter] addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification*) {
                    std::lock_guard<std::recursive_mutex> l(R().mutex);
                    ResetMotor(R().large);
                    ResetMotor(R().small);
                    R().controller = nil;
                }];
            }
        }
        if (!r.controller) {
            for (GCController* c in [GCController controllers])
                if (c.haptics) { r.controller = c; break; }
        }
        if (!r.controller) {
            static int none = 0;
            if (none++ < 3) {
                NSMutableString* list = [NSMutableString string];
                for (GCController* c in [GCController controllers])
                    [list appendFormat:@"%@(haptics=%d ext=%d) ", c.vendorName ?: @"?", c.haptics != nil, c.extendedGamepad != nil];
                RumbleDiag("no controller with haptics; GCController list", list.length ? list.UTF8String : "(empty)");
            }
            return;
        }
        { static bool said = false; if (!said) { said = true; NSString* loc = [r.controller.haptics.supportedLocalities.allObjects componentsJoinedByString:@","];
          std::fprintf(stderr, "[pad] rumble: using %s, haptics localities [%s]\n", r.controller.vendorName.UTF8String ?: "?", loc.UTF8String ?: ""); } }
        // One engine on the 'Handles' locality (both motors), driven by the stronger of the two requests: this is the
        // configuration verified to rumble a DualShock 4 (separate Left/Right handle engines were never confirmed).
        // APS5_PAD_RUMBLE_SPLIT=1 uses one engine per motor (DualSense).
        static const bool split = [] { const char* e = std::getenv("APS5_PAD_RUMBLE_SPLIT"); return e && *e == '1'; }();
        if (split) {
            DriveMotor(r.large, r.controller, GCHapticsLocalityLeftHandle, large);
            DriveMotor(r.small, r.controller, GCHapticsLocalityRightHandle, small);
        } else {
            DriveMotor(r.large, r.controller, GCHapticsLocalityHandles, std::max(large, small));
        }
        if (trace) std::fprintf(stderr, "[pad] rumble large %u small %u on %s\n", large, small, r.controller.vendorName.UTF8String ?: "?");
    }
}
}  // namespace rt::pad
