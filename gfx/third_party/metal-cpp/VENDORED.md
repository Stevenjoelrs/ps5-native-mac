# metal-cpp (vendored)

- Source: https://github.com/bkaradzic/metal-cpp (mirror of Apple's metal-cpp, https://developer.apple.com/metal/cpp)
- Commit: c9727bc9468a90d7ea8fc89d5ee03b8d8992a570 (2026-06-09, "macOS 27 / iOS 27" API level)
- License: Apache-2.0 (LICENSE.txt, unchanged)
- Copied: Foundation/, Metal/, QuartzCore/, LICENSE.txt, README.md, byte-for-byte. Not copied:
  MetalFX/ (optional upscaler, not used yet) and SingleHeader/ (generated amalgamation).
- Local modifications: none. Do not edit these files; update by re-copying a newer commit.

The headers are header-only C++ wrappers over the Objective-C runtime (`objc_msgSend`). On the
Mac they need the macOS SDK (CoreFoundation, IOSurface, CoreGraphics, objc, dispatch) and link
against Metal.framework, QuartzCore.framework and Foundation.framework. In the Linux sandbox they
are only parsed (`-fsyntax-only`) against gfx/metal/syntax_stubs/ (see gfx/metal/README.md).
