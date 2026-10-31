# `shtsm-native`

`loader/tools/shtsm_native.mm` is the macOS title-launch contract. The title
thread performs the loader-owned work in this order:

1. `ldr_init` and registration of the generated `prx_manifest` host-export table;
2. `ProcessSetArguments_nid_no_patch` with the guest argv;
3. strict import binding and dependency-ordered `ldr_load_with_dependencies`;
4. `ldr_thread_enter`, `ldr_start_all`, and `ldr_run_entry`.

The process main thread creates `CreateCocoaHost()`, registers it with
`rt::display::SetHost`, and runs `[NSApplication run]`; AppKit and the
CAMetalLayer therefore stay on the main thread while the guest executes on the
title worker. A failing load or a returning test title terminates the AppKit
loop so errors reach the shell.

The source is always compiled as the `shtsm_native_main` object on arm64
macOS. Linking the executable is deliberately opt-in because the PRX runtime
and Metal archives are built by sibling workstreams:

```sh
cmake -S loader -B loader/build/native -G Ninja \
  -DNATIVE_ROOT="$PWD" \
  -DLDR_RECOMPC="$PWD/recomp/build/orchestrator/recompc" \
  -DLDR_PRX_ARCHIVE="$PWD/runtime/build/prx/macos/libruntime_prx.a" \
  '-DLDR_GFX_ARCHIVES=/path/to/libanyps5_metal_driver.a;/path/to/libanyps5_metal.a;/path/to/libanyps5_metal_core.a'
ninja -C loader/build/native shtsm-native
```

When the runtime workstream has already produced a manifest, pass
`-DLDR_PRX_MANIFEST=/path/to/prx_manifest.tsv`; this reuses that file instead
of starting another libclang scan.

The resulting binary requires a directory containing `eboot.bin.dylib` and
the descriptor-compatible PRX dylibs emitted by `ps5link`:

```sh
./loader/build/native/shtsm-native --module-dir /path/to/recompiled \
  --input eboot.bin -- /app0/eboot.bin
```

`--preflight` exercises registration, argv setup, and descriptor loading but
does not start initialisers or execute guest entry code. Both modes use
`LDR_MISSING_FAIL`; an unresolved import is a launch error rather than a
silent thunk.
