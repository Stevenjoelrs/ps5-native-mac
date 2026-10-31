/* SYNTAX STUB - used only for `-fsyntax-only` in the Linux sandbox, never linked, never shipped.
 * Declares the subset of the macOS SDK's CoreFoundation that the vendored metal-cpp headers and
 * gfx/metal reference, with the SDK's types (CFTypeRef = const void*, CFTimeInterval = double,
 * CFIndex = signed long). On the Mac the real SDK header is used instead (see gfx/metal/README.md). */
#ifndef ANYPS5_SYNTAX_STUB_COREFOUNDATION_H
#define ANYPS5_SYNTAX_STUB_COREFOUNDATION_H
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef const void* CFTypeRef;
typedef double CFTimeInterval;
typedef signed long CFIndex;
typedef unsigned long CFOptionFlags;
typedef unsigned char Boolean;
typedef const struct __CFAllocator* CFAllocatorRef;
typedef const struct __CFString* CFStringRef;
typedef const struct __CFArray* CFArrayRef;
typedef struct { CFIndex location; CFIndex length; } CFRange;
typedef const void* (*CFArrayRetainCallBack)(CFAllocatorRef, const void*);
typedef void (*CFArrayReleaseCallBack)(CFAllocatorRef, const void*);
typedef struct { CFIndex version; CFArrayRetainCallBack retain; CFArrayReleaseCallBack release; const void* copyDescription; const void* equal; } CFArrayCallBacks;
extern const CFArrayCallBacks kCFTypeArrayCallBacks;
CFArrayRef CFArrayCreate(CFAllocatorRef allocator, const void** values, CFIndex numValues, const CFArrayCallBacks* callBacks);
CFTypeRef CFRetain(CFTypeRef cf);
void CFRelease(CFTypeRef cf);
CFTimeInterval CFAbsoluteTimeGetCurrent(void);
#ifdef __cplusplus
}
#endif
#endif
