// SANDBOX-ONLY syntax stub (see ../README.md): the AppKit declarations CocoaDisplayHost.mm uses, with the
// macOS 26 SDK's types, selectors and enum values (AppKit/NSApplication.h, NSResponder.h, NSView.h, NSWindow.h,
// NSScreen.h, NSEvent.h, NSImage.h, NSAlert.h, NSButton.h, NSControl.h, NSTextField.h, NSSecureTextField.h,
// NSProgressIndicator.h). Never on a Mac build's include path.
#pragma once
#include <Foundation/Foundation.h>

@class CALayer;
@class NSWindow;

typedef NS_OPTIONS(NSUInteger, NSWindowStyleMask) {
    NSWindowStyleMaskBorderless = 0,
    NSWindowStyleMaskTitled = 1 << 0,
    NSWindowStyleMaskClosable = 1 << 1,
    NSWindowStyleMaskMiniaturizable = 1 << 2,
    NSWindowStyleMaskResizable = 1 << 3,
};
typedef NS_ENUM(NSUInteger, NSBackingStoreType) { NSBackingStoreRetained = 0, NSBackingStoreNonretained = 1, NSBackingStoreBuffered = 2 };
typedef NS_OPTIONS(NSUInteger, NSWindowCollectionBehavior) { NSWindowCollectionBehaviorFullScreenPrimary = 1 << 7 };
typedef NS_OPTIONS(NSUInteger, NSAutoresizingMaskOptions) { NSViewWidthSizable = 2, NSViewHeightSizable = 16 };

@interface NSImage : NSObject
- (nullable instancetype)initWithData:(nonnull NSData*)data;
@end

@interface NSResponder : NSObject
@end

typedef NS_ENUM(NSUInteger, NSEventType) { NSEventTypeApplicationDefined = 15 };
typedef NS_OPTIONS(NSUInteger, NSEventModifierFlags) { NSEventModifierFlagShift = 1 << 17 };

@interface NSEvent : NSObject
@property(readonly) unsigned short keyCode;
@property(readonly, getter=isARepeat) BOOL ARepeat;
@property(nullable, readonly, copy) NSString* characters;
@property(readonly) NSPoint locationInWindow;
@property(readonly) CGFloat deltaX;
@property(readonly) CGFloat deltaY;
@property(readonly) NSInteger buttonNumber;
@property(readonly) BOOL hasPreciseScrollingDeltas;
@property(readonly) CGFloat scrollingDeltaX;
@property(readonly) CGFloat scrollingDeltaY;
+ (nullable NSEvent*)otherEventWithType:(NSEventType)type location:(NSPoint)location modifierFlags:(NSEventModifierFlags)flags timestamp:(NSTimeInterval)time windowNumber:(NSInteger)wNum context:(nullable id)unusedPassNil subtype:(short)subtype data1:(NSInteger)d1 data2:(NSInteger)d2;
@end

@interface NSScreen : NSObject
@property(class, readonly, nullable, strong) NSScreen* mainScreen;
@property(readonly) NSRect visibleFrame;
@property(readonly) CGFloat backingScaleFactor;
@property(readonly) NSInteger maximumFramesPerSecond;
@end

@interface NSView : NSResponder
- (nonnull instancetype)initWithFrame:(NSRect)frameRect;
@property NSRect bounds;
@property BOOL wantsLayer;
@property(nullable, strong) CALayer* layer;
@property NSAutoresizingMaskOptions autoresizingMask;
@property(readonly) BOOL acceptsFirstResponder;
@property(readonly, getter=isOpaque) BOOL opaque;
@property(readonly) BOOL wantsUpdateLayer;
- (NSPoint)convertPoint:(NSPoint)point fromView:(nullable NSView*)view;
- (void)setFrameSize:(NSSize)newSize;
- (void)viewDidChangeBackingProperties;
- (void)keyDown:(nonnull NSEvent*)event;
- (void)keyUp:(nonnull NSEvent*)event;
- (void)flagsChanged:(nonnull NSEvent*)event;
@end

@protocol NSWindowDelegate <NSObject>
@optional
- (BOOL)windowShouldClose:(nonnull NSWindow*)sender;
- (void)windowDidBecomeKey:(nonnull NSNotification*)notification;
- (void)windowDidResignKey:(nonnull NSNotification*)notification;
- (void)windowDidMiniaturize:(nonnull NSNotification*)notification;
- (void)windowDidDeminiaturize:(nonnull NSNotification*)notification;
- (void)windowDidChangeScreen:(nonnull NSNotification*)notification;
@end

typedef NSInteger NSModalResponse;
static const NSModalResponse NSModalResponseAbort = -1001;
static const NSModalResponse NSAlertFirstButtonReturn = 1000;
typedef NS_ENUM(NSUInteger, NSAlertStyle) { NSAlertStyleWarning = 0, NSAlertStyleInformational = 1, NSAlertStyleCritical = 2 };

@interface NSWindow : NSResponder
- (nonnull instancetype)initWithContentRect:(NSRect)contentRect styleMask:(NSWindowStyleMask)style backing:(NSBackingStoreType)backingStoreType defer:(BOOL)flag;
@property(getter=isReleasedWhenClosed) BOOL releasedWhenClosed;
@property NSSize contentMinSize;
@property NSSize contentAspectRatio;
@property BOOL acceptsMouseMovedEvents;
@property NSWindowCollectionBehavior collectionBehavior;
@property(nullable, strong) NSView* contentView;
@property(nullable, weak) id<NSWindowDelegate> delegate;
@property(nonnull, copy) NSString* title;
@property(readonly, nullable) NSScreen* screen;
@property(readonly) CGFloat backingScaleFactor;
@property(readonly, getter=isMiniaturized) BOOL miniaturized;
- (void)orderOut:(nullable id)sender;
- (void)close;
- (void)makeKeyAndOrderFront:(nullable id)sender;
- (BOOL)makeFirstResponder:(nullable NSResponder*)responder;
@property(nullable, weak) NSView* initialFirstResponder;
- (void)endSheet:(nonnull NSWindow*)sheetWindow returnCode:(NSModalResponse)returnCode;
@end

@interface NSControl : NSView
@property(copy, nonnull) NSString* stringValue;
@property(getter=usesSingleLineMode) BOOL usesSingleLineMode;
@end

@interface NSButton : NSControl
@property(copy, nonnull) NSString* keyEquivalent;
@property(getter=isHidden) BOOL hidden;
@end

@interface NSTextField : NSControl
@property(nullable, copy) NSString* placeholderString;
@end

@interface NSSecureTextField : NSTextField
@end

@interface NSProgressIndicator : NSView
@property(getter=isIndeterminate) BOOL indeterminate;
@property double minValue;
@property double maxValue;
@property double doubleValue;
@end

@interface NSAlert : NSObject
@property(copy, nonnull) NSString* messageText;
@property(copy, nonnull) NSString* informativeText;
@property NSAlertStyle alertStyle;
@property(nullable, strong) NSView* accessoryView;
@property(readonly, strong, nonnull) NSWindow* window;
- (nonnull NSButton*)addButtonWithTitle:(nonnull NSString*)title;
- (NSModalResponse)runModal;
- (void)beginSheetModalForWindow:(nonnull NSWindow*)sheetWindow completionHandler:(void (^_Nullable)(NSModalResponse returnCode))handler;
@end

@interface NSApplication : NSResponder
@property(nullable, strong) NSImage* applicationIconImage;
- (void)activateIgnoringOtherApps:(BOOL)ignoreOtherApps;
- (void)stopModalWithCode:(NSModalResponse)returnCode;
@property(nullable, readonly, strong) NSWindow* modalWindow;
- (void)postEvent:(nonnull NSEvent*)event atStart:(BOOL)atStart;
@end

#ifdef __cplusplus
extern "C" {
#endif
extern __kindof NSApplication* _Null_unspecified NSApp;
#ifdef __cplusplus
}
#endif
