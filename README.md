# PS5 native macOS port framework

An experimental framework for running PlayStation 5 games natively on Apple Silicon. PS5 executables are x86-64, and
this project does not emulate them: an ahead-of-time static recompiler lifts the game's x86-64 code to C, which clang
compiles to arm64 dylibs. A loader links the PS5 ELF/PRX modules, a host runtime implements the SCE system libraries,
and a Metal backend translates the console's GPU command streams. Shaders are converted ahead of time (a variant the
precompiled set lacks can be compiled once in the background, see below). There is no Rosetta, no CPU JIT, no CPU
emulator and no MoltenVK or Vulkan at run time.

> [!CAUTION]
> This repository contains **no game code, assets, firmware, keys or proprietary libraries**. You must own the game
> and extract your own copy from your own console or a legally purchased package. Do not use distributed or pirated
> copies; no support is given for piracy. This is a research and interoperability project. It is not affiliated with or
> endorsed by Sony Interactive Entertainment or any game publisher. All trademarks belong to their owners.

> [!NOTE]
> Tested on one machine only: Apple M5, 16 GB, macOS 26. Apple Silicon and macOS 26 are required; other configurations
> are untested. The recompiled modules of a large title take several GB of disk (3.7 GB for Sons of Sparta).

![God of War: Sons of Sparta running natively](assets/cyclops.gif)

*Boss fight, native build on Apple M5, 1080p; frame rate in the capture's title bar.*

## Status

| Title | Engine | Status |
|---|---|---|
| God of War: Sons of Sparta (PPSA28997) | Unity IL2CPP, 2D | Runs end to end. Menus about 60 fps, boss fight about 46 fps at 1080p internal render. Audio and DualShock 4 rumble work. |
| Silent Hill: The Short Message (PPSA10112) | Unreal Engine 4.27 | Boots and renders in game at single-digit to low double-digit fps. Work in progress. |

## How it works

Each game module (the executable and its PRX libraries) is parsed, its code is discovered statically, and `recompc`
lifts every function to C. The C is compiled with clang into an arm64 dylib that keeps the guest's memory layout, so
guest pointers are host pointers. Calls into the system libraries cross a generated bridge into native implementations
of libc, the kernel, VideoOut, Pad, AudioOut, SaveData and others. GPU work arrives as AGC/PM4 command buffers; the
Metal backend decodes them, manages textures and render targets, and issues draws. Guest shaders (GCN/RDNA ISA) are
translated offline to SPIR-V, then to Metal Shading Language, then to `.metallib`, and looked up by variant key at
run time. Vulkan appears only as the intermediate shader IR. See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

![Pipeline](assets/architecture.svg)

1. `recompc` (recomp/): x86-64 to C, with SSE/AVX/MMX/x87 lowering and C++ exception landing pads.
2. `ps5link` and the loader (loader/): relocations, imports by NID, TLS, module dependency order.
3. Host runtime (runtime/): SCE libraries, guest memory, threads, and the guest/native bridge.
4. Metal backend (gfx/metal): PM4 command processor, resources, draws, presentation.
5. `anyps5-shaderc` (gfx/shaderc): GCN/RDNA shader to SPIR-V to MSL to `.metallib`, offline.

## Requirements

- Apple Silicon Mac, macOS 26, Xcode with the Metal toolchain (`xcodebuild -downloadComponent MetalToolchain`).
- CMake 3.20+, Ninja, Python 3, zlib. Capstone is fetched by the recomp build.
- For `gfx/metal`: a checkout of [AnyPS5](https://github.com/boykopovar/AnyPS5) (passed as `-DANYPS5_ROOT`), plus
  SPIRV-Headers/SPIRV-Tools (installed, or `-DANYPS5_SHADERC_FETCH_SPIRV_TOOLS=ON`).
- The recomp test suites build an x86-64 guest with `zig cc` (`recomp/tools/zigcc`); without QEMU they use the stored
  golden outputs.
- A game dump you extracted yourself (see below).

## Building

Each component has its own CMake project. The commands below are the flow the CMake files and
[loader/docs/LAUNCHER.md](loader/docs/LAUNCHER.md) describe; paths are examples.

```sh
cmake -S recomp -B recomp/build -G Ninja && cmake --build recomp/build          # recompc
(cd runtime && python3 prx/tools/gen_ninja.py && ninja -f build/prx/build.ninja macoslib)  # libruntime_prx.a
cmake -S gfx/shaderc -B gfx/build/shaderc -G Ninja && cmake --build gfx/build/shaderc      # anyps5-shaderc
cmake -S gfx/metal -B gfx/build/metal -G Ninja -DANYPS5_ROOT=/path/to/AnyPS5 \
      -DANYPS5_SPIRV_HEADERS_INCLUDE=/path/to/spirv-headers/include && cmake --build gfx/build/metal
cmake -S loader -B loader/build/native -G Ninja -DLDR_RECOMPC=$PWD/recomp/build/recompc \
      -DLDR_RECOMP_RUNTIME=$PWD/recomp/runtime -DLDR_PRX_ARCHIVE=$PWD/runtime/build/prx/macos/libruntime_prx.a \
      '-DLDR_GFX_ARCHIVES=<libanyps5_metal_driver.a>;<libanyps5_metal.a>;<libanyps5_metal_core.a>'
ninja -C loader/build/native shtsm-native ps5link ldr-import-report             # add -DLDR_SOS_STUBS=ON for Sons of Sparta
```

Then recompile your game's modules with `loader/tools/ldr/link_game.py <app dir> --out-dir DIR --ps5link PATH
--import-report PATH -- --manifest prx_manifest.tsv --recompc PATH --runtime-dir recomp/runtime ...` (flags after `--` go
to `ps5link`; `ninja prx_manifest` in the loader build produces the manifest). Very large images (Unity's IL2CPP module
is several GB of C) are compiled in shards; that flow and the shader harvest are written up in
[docs/notes/sons-of-sparta-bringup.md](docs/notes/sons-of-sparta-bringup.md). The shard scheduler scripts are not part
of this repository.

## Running a game

Provide your own extracted game directory. One option for extracting a package you own is
[pkg-to-anyps5](https://github.com/awake-devel/pkg-to-anyps5) by awake-devel (GPL-3.0); this project does not include it.
Nothing here decrypts content; the loader refuses encrypted input.

`scripts/sos-boot.sh <label> <seconds>` is the watchdogged harness used for Sons of Sparta. It writes a
`runtime.cfg` (`app0 = <your app0>`), starts the launcher, scripts a few Cross presses, screenshots periodically, and
stops the game on a GPU hang, a flip stall or the time limit. It expects build outputs under `build/` (override with
`BIN=`, `MOD=`, `SHADERS=`; set `APP0=` to your dump) and writes logs to `~/ps5-run/bench/`. Shader variants missing
from the ahead-of-time manifest are dumped and, by default, compiled in the background (`APS5_LIVE_SHADERS=1`,
`APS5_LIVE_SHADERC=<anyps5-shaderc>`; about 0.25 s each, the draw is skipped until then, so a new area does not stay
black); `scripts/sos-harvest.sh` converts the dumps and extends the manifest permanently.

## Repository layout

| Path | Contents |
|---|---|
| `recomp/` | `recompc`, the x86-64 to C lifter, and its runtime (`recomp_rt`, SIMD, x87) |
| `loader/` | PS5 ELF/PRX parser, `ps5link`, module loader, launcher (`shtsm-native`) |
| `runtime/` | Platform layer, guest/native bridge, SCE libraries (`prx/`) |
| `gfx/metal/` | Metal backend (PM4 command processor, device layer, kernels) |
| `gfx/shaderc/` | Offline shader pipeline to MSL and `.metallib` |
| `difftest/` | Differential instruction corpus (8,097 cases) and TSO litmus tests |
| `shared/` | `guest_state.h`, the guest CPU state shared by all components |
| `scripts/`, `tools/` | Boot and harvest harnesses, small helpers |
| `docs/` | Architecture, plan, notes, reports |

## Documentation

[Architecture](docs/ARCHITECTURE.md) | [Design plan](docs/PLAN_NATIVE_MAC.md) | [Metal design](gfx/METAL_DESIGN.md) |
[ABI bridge](runtime/ABI_BRIDGE.md) | [PRX audit](runtime/PRX_AUDIT.md) | [FP64 lowering](docs/F64_LOWERING.md) |
[Difftest](difftest/README.md) | [Sons of Sparta bring-up](docs/notes/sons-of-sparta-bringup.md)

## Contributing

Read [AGENTS.md](AGENTS.md) for the layout, build and test commands, conventions and safety rules. Never commit game
files or anything derived from a game.

## Credits and license

The runtime and parts of the graphics code are based on [AnyPS5](https://github.com/boykopovar/AnyPS5) (GPL-2.0).
This repository is licensed under GPL-2.0 ([LICENSE](LICENSE)); third-party components and their licenses are listed in
[NOTICE](NOTICE). Maintainer: GitHub user `error9098x`.
