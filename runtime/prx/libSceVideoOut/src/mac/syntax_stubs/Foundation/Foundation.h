// SANDBOX-ONLY syntax stub (see ../README.md): the Foundation declarations CocoaDisplayHost.mm uses, with the
// macOS 26 SDK's types and selectors (Foundation/NSString.h, NSData.h, NSThread.h, NSGeometry.h, NSObjCRuntime.h,
// NSNotification.h, NSDate.h). Never on a Mac build's include path.
#pragma once
#include <objc/NSObject.h>
#include <objc/NSObjCRuntime.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreFoundation/CoreFoundation.h>

// NS_ENUM / NS_OPTIONS as the SDK (NSObjCRuntime.h) defines them for C++: options are the integer type.
#ifndef NS_ENUM
#define NS_ENUM(_type, _name) enum _name : _type _name; enum _name : _type
#define NS_OPTIONS(_type, _name) _type _name; enum : _type
#endif

typedef unsigned short unichar;
typedef CGPoint NSPoint;
typedef CGSize NSSize;
typedef CGRect NSRect;
// NSGeometry.h defines these as static inline functions in the SDK as well.
static inline NSRect NSMakeRect(CGFloat x, CGFloat y, CGFloat w, CGFloat h) { NSRect r; r.origin.x = x; r.origin.y = y; r.size.width = w; r.size.height = h; return r; }
static inline NSSize NSMakeSize(CGFloat w, CGFloat h) { NSSize s; s.width = w; s.height = h; return s; }
static inline NSPoint NSMakePoint(CGFloat x, CGFloat y) { NSPoint p; p.x = x; p.y = y; return p; }
typedef double NSTimeInterval;  // NSDate.h

@interface NSString : NSObject
+ (nullable instancetype)stringWithUTF8String:(const char* _Nonnull)nullTerminatedCString;
@property(readonly) NSUInteger length;
- (unichar)characterAtIndex:(NSUInteger)index;
@property(nullable, readonly) const char* UTF8String;
- (nonnull NSString*)substringToIndex:(NSUInteger)to;
@end

@interface NSData : NSObject
+ (nonnull instancetype)dataWithBytes:(nullable const void*)bytes length:(NSUInteger)length;
@end

@interface NSThread : NSObject
@property(class, readonly) BOOL isMainThread;
@end

@interface NSNotification : NSObject
@end

#ifdef __cplusplus
extern "C" {
#endif
void NSLog(NSString* _Nonnull format, ...);
#ifdef __cplusplus
}
#endif
