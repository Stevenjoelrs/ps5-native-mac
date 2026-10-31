# syntax_stubs — sandbox-only framework declarations for the aarch64-macos syntax check

These headers exist **only** so `scripts/syntax_check_macos.py` can run clang's front end
(`-target aarch64-macos -fsyntax-only -Werror`) over the Metal-touching device layer on the Linux
sandbox, where no macOS SDK is installed. They are never compiled into, linked into, or shipped with
any binary. The Mac build (CMake `APPLE` branch) uses the real macOS SDK and never puts this directory
on an include path; adding it there is a bug.

## What is here and why

metal-cpp (`gfx/third_party/metal-cpp`) includes four framework headers beyond what zig's bundled
Darwin libc/objc/dispatch headers provide:

| Stub | Declares | Used by metal-cpp for |
|---|---|---|
| `CoreFoundation/CoreFoundation.h` | `CFTypeRef`, `CFIndex`, `CFRange`, bridging types | `NS::Object` bridging, `NS::Range` |
| `CoreGraphics/CGGeometry.h` | `CGFloat`, `CGPoint`, `CGSize`, `CGRect` | `CA::MetalLayer::drawableSize`, `MTL::Size` helpers |
| `CoreGraphics/CGColorSpace.h` | opaque `CGColorSpaceRef` | `CA::MetalLayer::colorspace` |
| `IOSurface/IOSurfaceRef.h` | opaque `IOSurfaceRef` | `MTL::Device::newTexture(…, IOSurfaceRef, …)` |

Each stub declares only the names metal-cpp needs, with the SDK's types and layouts (e.g. `CGFloat`
is `double` on 64-bit Apple platforms). They contain no function bodies.

## How the check stays honest

- **Negative control**: every run first compiles a file that calls a metal-cpp method that does not
  exist; the run fails unless clang rejects it, so a stub that hid metal-cpp would be caught.
- The stubs only satisfy declarations; every Metal call in our code is still checked against the real
  metal-cpp headers (the vendored copy, same version the Mac build links).
- What the stubs cannot catch (ABI of the real frameworks, availability annotations, link errors) is
  caught only by the Mac build — tracker `GFX-MAC-BUILD`.

## Changing a stub

Add a declaration only when metal-cpp, or a metal-cpp type our device code uses (e.g. `CGSize` for
`CA::MetalLayer::setDrawableSize`), needs it to parse; copy its exact type from the macOS 26 SDK header
and note that header in the stub. Never declare a framework *function* our code calls: device code
must compile against the real SDK alone, and a stubbed function would hide a missing SDK symbol.
