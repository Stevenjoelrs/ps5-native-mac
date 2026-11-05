# AGENTS.md

Guidance for coding agents and human contributors. Read [README.md](README.md) and
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) first.

## What this is

A framework that runs PS5 games natively on Apple Silicon: `recompc` lifts x86-64 to C, clang builds arm64 dylibs, a
loader and a host runtime implement the console's system libraries, and a Metal backend plus an offline shader pipeline
handle the GPU. No guest code is interpreted or JIT-compiled, and Vulkan is not used at run time. Shaders are compiled
ahead of time; the only run-time compilation is the opt-in fallback for shader variants missing from that set
(`APS5_LIVE_SHADERS=1`, GX-LIVE-SHADERS). The target is macOS 26 on Apple Silicon; the only tested machine is an
Apple M5.

## Layout

| Path | Contents |
|---|---|
| `recomp/` | `recompc` lifter (`src/`), runtime (`runtime/`: `recomp_rt`, `recomp_simd`, `recomp_x87`), tests (`tests/`) |
| `loader/` | PS5 ELF/PRX parser, `ps5link`, module loader (`src/rt`), launcher (`tools/shtsm_native.mm`, `tools/sos_stubs.cpp`) |
| `runtime/` | `platform/` (OS layer), `bridge/`, `prx/<Lib>/` (SCE libraries, ported from AnyPS5), `tests/` |
| `gfx/metal/` | PM4 command processor (`cp/`), Metal device (`device/`), driver glue, kernels, tests |
| `gfx/shaderc/` | SPIR-V to MSL tool; `gfx/scripts/build_metallib.sh`; `gfx/tools/` (manifest writer, agcharvest) |
| `difftest/` | Differential instruction corpus and TSO litmus tests |
| `shared/` | `guest_state.h` (guest register state shared by all components) |
| `scripts/`, `tools/` | `sos-boot.sh`, `sos-harvest.sh`, small helpers |
| `docs/`, `*/reviews/` | Design docs, bring-up notes, review reports |

## Build and test

Each component is its own CMake project; build outputs go in `build*/` directories (ignored by git).

```sh
sh shared/tests/run.sh                                                    # guest_state.h layout (C11 and C++20)
cmake -S recomp -B recomp/build -G Ninja && cmake --build recomp/build && ctest --test-dir recomp/build --output-on-failure
cmake -S runtime -B runtime/build-mac -G Ninja && ninja -C runtime/build-mac && ctest --test-dir runtime/build-mac
(cd runtime && sh prx/tools/build_and_test.sh macos)                      # PRX libraries; run build/prx/macos/prx_tests on a Mac
cmake -S gfx/shaderc -B gfx/build/shaderc -G Ninja && cmake --build gfx/build/shaderc && ctest --test-dir gfx/build/shaderc
cmake -S gfx/metal -B gfx/build/metal -G Ninja -DANYPS5_ROOT=/path/to/AnyPS5 && cmake --build gfx/build/metal && ctest --test-dir gfx/build/metal
cmake -S loader -B loader/build -G Ninja -DLDR_RECOMPC=$PWD/recomp/build/recompc && ctest --test-dir loader/build
make -C difftest check                                                    # corpus self-consistency (goldens are tracked)
```

Notes: the recomp tests cross-build an x86-64 guest with `zig cc`; without QEMU they compare against
`recomp/tests/golden`. The loader's `ps5elf_vs_py` and `import_report_json` tests need the helper parser named by
`-DMAC_DIR`, which is not in this repository. Some PRX tests and `gfx/metal` need an AnyPS5 checkout
(`runtime/anyps5-ref`, `-DANYPS5_ROOT`). `ldr-import-report` and `ps5link` are built by the loader project.

## Conventions

- Runtime behaviour switches are environment variables named `APS5_*`. Every optimization or workaround that changes
  behaviour gets a kill switch (`APS5_NO_<FEATURE>=1`, or `=0` for an opt-out of a default-on feature) so it can be
  A/B tested, and the switch is documented where it is read.
- Tag features in comments with a `GX-*` (graphics), `RC-*` (recompiler), `PX-*` (runtime) or `SH-*` (shaders) id so
  `grep` finds every site. Tags in comments are searchable ids, not links to a tracker.
- Comments explain why, tersely, not what. Cite the evidence for a hardware or ABI claim (a test, a measurement, a spec
  section).
- Fail loudly. An unimplemented import aborts with its NID; an unsupported instruction or shader feature is a build
  error. No silent fallbacks and no stubs that report success.
- Keep AnyPS5-derived files' SPDX headers and path layout; new files use `SPDX-License-Identifier: GPL-2.0-only`.
- Match the surrounding style. C++20, `-Wall -Wextra -Werror` for project code.

## Safety rules

- Never commit game files or anything derived from a game: extracted modules, recompiled C, dylibs, `.metallib`
  files, shader dumps, screenshots or captures, `imports.json`-style dumps of a title. Counts and sizes are fine.
- Unit tests must not run guest code from a game. Only synthetic guests (fixtures, snippets) are run by test targets;
  a test target says so explicitly.
- Boot a real title only through a watchdogged harness such as `scripts/sos-boot.sh` (duration limit, GPU-hang and
  flip-stall detection, logs under `~/ps5-run`). Do not start the launcher by hand in a loop.
- Check `pmset -g therm` before and after long runs; stop if the machine is throttling. A boot can use several GB of
  RAM and saturates the GPU.
- Do not add decryption, key handling or anything that circumvents content protection. Inputs are the user's own
  decrypted or plaintext-SELF files; the loader refuses encrypted containers.

## Commits

Small, focused commits with a message that says why. Do not commit generated files or build outputs (see
`.gitignore`). Run the tests of the component you touched first. Do not rewrite shared history.

## Profiling

- `sos-boot.sh` options: `SAMPLE_AT=<t> SAMPLE_S=<s>` runs macOS `sample` on the game and writes `sample.txt` into the
  run directory; `DUMP_AT=<t>` dumps render passes; `telemetry.jsonl` holds the launcher's telemetry (`APS5_TELEMETRY_FILE`).
- `APS5_GPU_PASS_TIMING=1` prints per-pass GPU time (see `gfx/metal/tests/test_gpu_pass_timing.cpp` for the related
  switches), `APS5_PROFILE_GPU=1` and `APS5_PROFILE_DRAW=1` add GPU and per-draw profiling, `APS5_TRACE_FLIP=1` logs
  every flip so frame rate can be computed from `run.log`.
- Change one thing per run and compare against a baseline run from the same build: frame rate on this hardware varies
  with thermal state.
