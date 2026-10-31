# syntax_stubs — sandbox-only AppKit/Foundation/QuartzCore declarations for CocoaDisplayHost.mm

Same approach as `gfx/metal/syntax_stubs` (see its README): these headers exist only so
`prx/tools/syntax_check_mm.sh` can run clang's front end (`zig c++ -x objective-c++ -target aarch64-macos
-fobjc-arc -fsyntax-only -Werror`) over `../CocoaDisplayHost.mm` on the Linux sandbox, where no macOS SDK exists.
They are never compiled into, linked into or shipped with anything, and are never on a Mac build's include path.

What they declare: only the classes, properties, selectors, enum values and types the host uses, each copied
from the macOS 26 SDK header named at the top of each stub (`NSMakeRect`/`NSMakeSize` are `static inline` in
the SDK too). Objective-C differs from metal-cpp here: a selector the stub declares is trusted, so a misspelt
or wrongly-typed selector in a stub would hide a real error. What is checked honestly: C++/Objective-C++
syntax, ARC rules, block captures, our use of the declared API's types, and the rest of the runtime headers.

Negative control: every run also compiles a file that sends a selector no stub declares (`-[NSWindow
rtNoSuchSelector]`) with `-Werror`, and fails unless clang rejects it, so a stub that swallowed every message
(e.g. an `id`-typed receiver) is caught.

Not checked here (Mac build, item P-27 / R-3): real SDK selectors and availability, linking against AppKit and
QuartzCore, and run-time behaviour (main-thread marshalling, CAMetalLayer presentation).
