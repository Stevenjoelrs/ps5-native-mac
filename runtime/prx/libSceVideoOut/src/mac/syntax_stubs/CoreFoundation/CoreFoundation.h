// SANDBOX-ONLY syntax stub (see ../README.md): the CoreFoundation run-loop declarations CocoaDisplayHost.mm uses,
// with the macOS 26 SDK's types (CoreFoundation/CFRunLoop.h, CFString.h). Never on a Mac build's include path.
#pragma once
typedef struct __CFRunLoop* CFRunLoopRef;
typedef const struct __CFString* CFStringRef;
typedef CFStringRef CFRunLoopMode;
#ifdef __cplusplus
extern "C" {
#endif
extern const CFRunLoopMode kCFRunLoopCommonModes;
CFRunLoopRef CFRunLoopGetMain(void);
void CFRunLoopPerformBlock(CFRunLoopRef rl, const void* mode, void (^block)(void));
void CFRunLoopWakeUp(CFRunLoopRef rl);
#ifdef __cplusplus
}
#endif
