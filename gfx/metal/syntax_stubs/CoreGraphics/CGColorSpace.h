/* SYNTAX STUB - `-fsyntax-only` in the Linux sandbox only; never linked. */
#ifndef ANYPS5_SYNTAX_STUB_CGCOLORSPACE_H
#define ANYPS5_SYNTAX_STUB_CGCOLORSPACE_H
#include <CoreFoundation/CoreFoundation.h>
typedef struct CGColorSpace* CGColorSpaceRef;
#ifdef __cplusplus
extern "C" {
#endif
extern const CFStringRef kCGColorSpaceSRGB;
extern const CFStringRef kCGColorSpaceExtendedLinearSRGB;
CGColorSpaceRef CGColorSpaceCreateWithName(CFStringRef name);
void CGColorSpaceRelease(CGColorSpaceRef space);
#ifdef __cplusplus
}
#endif
#endif
