# SoS Phase 1 — God of War Sons of Sparta (PPSA28997 v01.008.001, Unity IL2CPP) on the native pipeline

Bring-up notes for God of War: Sons of Sparta, written phase by phase while the title was first made to boot (sections 0-9 are the
phase-1 state, before any boot; later sections record the boot and fixes). Placeholders such as `<sos>`, `<integ>` and
`<sh-main>` stand for the author's private worktrees and `<workdir>` for a local work directory: none of them is part of this
repository, and build outputs under `build/` are generated locally. The extracted game directory is the user's own.

Phase-1 state: nothing booted; no guest code ran (only offline preflight loads).
Inputs read-only: the extracted `source/*` (13 plain ELFs) and `app0` directories of the user's own copy.

## 0. Status

| deliverable | path | state |
|---|---|---|
| recompc (fpx lifter + streamed output + MMX) | `build/recompc-fpx/recompc` | built |
| module dir (13 dylibs) | `build/sos-mod/launch/` (symlinks into `build/sos-mod/work/<file>/<file>.dylib`) | built: 13/13 linked (1.3 GB of dylibs) |
| launcher | `build/sos-launcher/shtsm-native` (+ `ps5link`, `ldr-import-report`) | built, `APS5_AUTO_PAD_FILE` present |
| runtime config | `~/ps5-run/runtime.cfg` (app0 = extracted app0; savedata/temp/download0 under `~/ps5-run/`) | written |
| seed shader manifest | `build/shaders-sos/variants.json` (0 variants, `seed.metallib` placeholder) | written |
| boot script | `scripts/sos-boot.sh` | written, not run |
| harvest script | `scripts/sos-harvest.sh` | written, not run |
| census | `build/census/*.tsv`, `build/census/summary.txt` | done |
| preflight | `build/preflight/*.log` | passes (both launchers) |
| **stubs launcher** (Phase 2 item 1, A/B) | `build/sos-launcher-stubs/shtsm-native` (`-DLDR_SOS_STUBS=ON`, `loader/tools/sos_stubs.cpp`) | built, 47 stub exports bind; `APS5_SOS_STUBS=0` disables them |

### Source changes in <sos> (uncommitted, for the maintainer to commit)
* `recomp/` = HEAD + `an internal patch (not included)` (GX-FP-NATIVE; identical to
  `build/scratch-fpx/recomp`) + the streamed-output `recomp/src/main.cpp` (the uncommitted <integ> change:
  translation streamed to `<out>.partial`, renamed on success; Il2cpp peak RSS 4.1 GB instead of ~2x C size).
* **MMX lifting (new)**: `recomp/src/{Disasm.hpp,Disasm.cpp,LiftInternal.hpp,LiftC.cpp,LiftSimd.cpp}`. MMX registers
  become `OpKind::Mmx`; `liftMmx` (LiftSimd.cpp) lowers every MMX op onto the existing 128-bit SSE helpers on a
  zero-extended qword (lane ops: low 64; unpack-high: bits 127:64 of unpack-low; pack/phadd: `dest:src` packed as
  one operand), MMX state through the existing x87-aliasing runtime (`x87_mmx_enter`, `x87_mm_read/write`), no
  runtime change. Covers mov{d,q}, movq2dq/movdq2q, movntq, all integer arithmetic/compare/logic/shift(imm+mm)/
  pack/unpack, SSSE3-on-mm, pshufw, palignr, pinsrw/pextrw, pmovmskb, cvt{t}ps2pi, cvt{t}pd2pi, cvtpi2ps/pd (MXCSR
  rounding + flags via the fpx helpers). Needed by `libresonanceaudio.prx` (int16<->float, 24 MMX insns) and the
  eboot (1,293 MMX insns: codec paths). **Verified**: `build/tools/mmxtest/` — 124 snippets x 400 random/edge
  states, recompiled arm64 vs the same x86 code under Rosetta: 123/124 bit-identical incl. MXCSR flags, in both
  the native-FP and `APS5_FP_EXACT=1` paths; the one difference is FXSAVE after an MMX op (we report TOP=0, all
  tags valid, R0 = mm0 with exponent 0xFFFF as the SDM requires; Rosetta does not alias MMX onto x87).
* **Loader**: `loader/src/rt/Loader.cpp` — module file names compare case-insensitively (`sameModuleFile`). The Unity
  player calls `sceKernelLoadStartModule("%s/Modules/Il2CppUserAssemblies.prx")` (capital C) for the module that is
  already loaded as DT_NEEDED `Il2cppUserAssemblies.prx`; the case-sensitive match would have mapped and started
  a second IL2CPP image (APFS dlopen is case-insensitive). PS5 /app0 is case-insensitive too.
* **SoS stubs** (Phase 2 item 1, opt-in): `loader/tools/sos_stubs.cpp`, `loader/CMakeLists.txt` option `LDR_SOS_STUBS`
  (default OFF: the plain launcher is unchanged), `loader/tools/shtsm_native.mm` registers them after the generated
  table under `#ifdef SHTSM_SOS_STUBS`. 47 rows (section 9). Builds clean with the loader's `-Werror`.

## 1. How Silent Hill's executables were built from scratch (the flow reused here)

* **ps5link** (`loader/src/link/ps5link.cpp`, built by the loader CMake) is the per-module driver:
  1. parse the PS5 image; write `<f>.sysv.elf` = the image + synthetic sections/.symtab/.rela (Normalize.hpp: one
     section per PT_LOAD, exports as seeds, RELATIVE records for known pointers) and `<f>.seeds.txt` (entry,
     DT_INIT/FINI, init/fini arrays, .eh_frame_hdr FDE starts, `--seed`s);
  2. run `recompc <f>.sysv.elf -o <f>.recomp.c --listing ... --seeds-file <f>.seeds.txt` (code discovery from
     seeds + call targets + jump tables + relocated/LEA address-taken code; fail-loud: any error = no output);
     `--recomp-c EXISTING.c` skips this and uses a prebuilt translation;
  3. emit `<f>.glue.c`: segment bytes as `.incbin` data (`<f>.segN.bin`), raw relocations, symbols, imports
     (classified host / host-partial / guest / MISSING against `prx_manifest.tsv` and every `--guest` module, by
     (library, NID); missing ones get named abort thunks), exports, DT_NEEDED, TLS, `ldr_module_descriptor`;
  4. compile `recomp.c` + glue + `loader/src/rt/module_shim.c` and link `<f>.dylib` (`-Wl,-undefined,dynamic_lookup`:
     `recomp_*` bind to the launcher's single runtime); `--no-compile` stops after the glue.
  `loader/tools/ldr/link_game.py` wraps it for eboot + sce_module/ with `--guest-dir`.
* **Big images** (SH eboot: 5 GB of C) are not compiled as one TU: recompc's C is split into shards
  (`<integ>/build/eboot-entries/ebsplit.py`: `s_NNNN.c` + `s_table.c` + `protos.h`, by an address plan),
  shards compiled in parallel, linked with the glue.o/shim.o that `ps5link --recomp-c ... ` produced
  (`eboot-entries-fpx/build.sh`; the fpx regeneration streamed recompc into the split: 441 s).
  `eboot-entries/build.sh` is the incremental SH variant (reuses SH objects) — not used here.
* **PRX plugins** (Wwise, `eboot-entries-fpx/build-prx.sh`): per-module ps5link C recompiled with
  `-O2 -fPIC -fvisibility=hidden -DRECOMP_TSO=1 -std=c11 -I<fpx runtime> -I<shared> -I<loader include>`, relinked
  with their glue/shim objects.
* **Loader at run time**: `shtsm-native --module-dir DIR --input eboot.bin` dlopens `DIR/eboot.bin.dylib`, then each
  DT_NEEDED module as `DIR/<name>.prx.dylib` if present (else its imports bind to host exports = HLE library);
  `sceKernelLoadStartModule(path)` (loader built-in) loads `DIR/<basename(path)>.dylib`. So the module dir is flat.
  Imports bind guest-module-first by (library, NID), then host exports (generated from the manifest + loader
  built-ins), then the libSceLibcInternal -> game libc fallback. `--diagnostic-missing` turns unresolved imports
  into abort-on-call thunks (strict mode refuses to load).
* **runtime.cfg** (`--runtime-config`, required for a run, not for `--preflight`): `key = value`, keys app0,
  savedata, temp (required), download0; relative paths resolve against the cfg's directory; guest paths are matched
  case-insensitively on the host.

## 2. SoS module build (from scratch)

Script: `build/sos-mod/build.sh` (`small FILE...` = ps5link end to end; `gen FILE` = ps5link glue only with a stub
`--recomp-c`, then recompc streamed through a FIFO into `build/tools/sosplit.py` (size-balanced 16 MB shards, no
multi-GB `.c` on disk); `cc`/`ccfollow FILE` = shards at `nice -n 10`, each shard's C zstd-compressed once its `.o`
exists; `link FILE`; `launch`). `build/sos-mod/sched.sh` = the 8-job scheduler used for the big three (eboot +
npcpp first, then IL2CPP; per-shard locks; links each module when its shards are done). Same flags as ps5link
(`-O2 -fPIC -fvisibility=hidden -DRECOMP_TSO=1`), runtime headers = `<integ>/build/scratch-fpx/recomp/runtime`.

| module | functions | x86 insns | recompc errors | C | imports (host/guest/missing) | dylib |
|---|---:|---:|---:|---:|---|---:|
| eboot.bin (PS5Player_IL2CPP) | 38,343 | 6,909,369 | 4 (see below) | 1.8 GB -> 114 shards (137 MB zst) | 385 / 152 / 72 (+6 partial) | 332 MB |
| Il2cppUserAssemblies.prx | 287,302 | 27,588,811 | 11 (see below) | 6.4 GB -> 414 shards (333 MB zst) | 114 / 178 / 5 | 853 MB |
| libSceNpCppWebApi.prx | 43,146 | 1,296,262 | 0 | 0.33 GB -> 27 shards (12 MB) | 88 / 2 / 3 (+2 R4) | 52 MB |
| libfmod.prx | 3,709 | 344,021 | 0 | 87 MB (one TU) | 91 / 45 / 14 (+2 partial) | 17.7 MB |
| libfmodstudio.prx | 5,187 | 363,295 | 0 | 73 MB | 35 / 157 / 0 | 11.2 MB |
| libc.prx | 5,086 | 284,247 | 0 | 65 MB | 109 / 0 / 7 | 11.4 MB |
| libresonanceaudio.prx | 1,175 | 101,524 | 0 (needed MMX) | 26 MB | 2 / 90 / 0 | 5.9 MB |
| PSN.prx | 3,254 | 56,244 | 0 | 16 MB | 139 / 2,439 / 59 | 4.0 MB |
| lib_burst_generated.prx | 91 | 14,070 | 0 | 6 MB | 2 / 4 / 0 | 1.7 MB |
| CommonDialog.prx | 163 | 4,409 | 0 | 1 MB | 25 / 19 / 20 | 0.3 MB |
| SaveData.prx | 171 | 4,732 | 0 | 1 MB | 40 / 15 / 0 | 0.2 MB |
| PS5Util.prx | 25 | 407 | 0 | 0.1 MB | 5 / 3 / 1 (+1 partial) | 0.1 MB |
| VoiceInputPlugin.prx | 11 | 189 | 0 | <0.1 MB | 0 / 2 / 3 | <0.1 MB |

Times (M5, machine shared with the user): IL2CPP recompc+split 1,182 s (peak RSS 4.1 GB), eboot 95 s (2.6 GB),
npcpp 33 s; small modules 1-292 s each (single TU incl. compile). Shard compile: 555 shards (eboot 114 + IL2CPP 414 + npcpp 27), 04:38-06:13 wall (-j4, then -j8
from 04:54 with eboot/npcpp first: eboot linked 05:3x, IL2CPP 06:13); ~45 s per IL2CPP shard-core at -j4, 1.5-2.5 min per
eboot shard at -j8 (Unity's large functions); links 3-4 s (eboot) / ~10 s (IL2CPP).

Disk: `build/sos-mod` = 3.7 GB (IL2CPP 2.5 GB: dylib 853 MB, objects 953 MB, zstd C 333 MB, sysv.elf+segments
~235 MB; eboot 947 MB; npcpp 160 MB; small modules ~150 MB). The C was never on disk uncompressed in full (8.5 GB
total): shards are zstd'ed right after compiling (`zstd -dc s_NNNN.c.zst > s_NNNN.c` to rebuild one). Objects kept
for single-shard relinks; delete `work/*/sh/*.o` (1.4 GB) if space is needed. Free disk at the end: 56 GB.

**recompc errors accepted (documented deviation from the no-run-time-translation rule).** recompc emits the complete translation
before it refuses, so the shards are byte-identical to an `--allow-unsupported` run; the error sites become
`recomp_trap`/dispatch at run time:
* IL2CPP (11): `sub_f268e0` 0xf2722c and `sub_3ee6ee0` (7): unproven jump tables (loop index 0..3 with no `cmp`;
  4-entry tables packed back to back) read past their end because the next table's `lea` is only discovered through
  the table itself (the next-data-reference stop has not seen it yet) -> junk targets inside instructions; the real 4
  entries are lifted. 2 "functions" at 0x4cb120d5 / 0xffffffffc8f1b96b are junk call targets from those paths.
* eboot (4): jump table at 0x1d06f84 (jmp 0xffc1b5): guard `cmp r8d,6; ja` checks the register the index was copied
  from outside the loop; the loop back-edge enters (copy, jmp] so the dominance proof is refused — the table IS
  lifted (switch over its 7 targets + function-table default). 2 junk functions (0xffffffff915ab65b, 0xffffffffe81be79c).
* Warnings worth knowing: IL2CPP has ~37,000 `jmp reg` not recognised as jump tables (emitted as dispatch through the
  function table; a non-entry target aborts at run time). Most are IL2CPP virtual/tail calls (fine); any real
  unrecognised switch will abort when hit (SH eboot had 15,048).
* `libresonanceaudio.prx` needed MMX (above). libc.prx (a different SDK build than SH's) lifted with 0 errors and no
  extra seeds (SH's libc needed `libc-seed11`).

## 3. Launcher

`build/sos-launcher/` = CMake build of **<sos>/loader** (so the loader fix is in) with e4c-launcher-combo's cache:
`NATIVE_ROOT=<sh-main>`, `MAC_DIR=<sh-main>/evidence/tools`,
`CMAKE_EXE_LINKER_FLAGS=-Wl,-undefined,dynamic_lookup`, `LDR_RECOMP_RUNTIME=<integ>/build/scratch-fpx/recomp/runtime`,
`LDR_PRX_ARCHIVE=<integ>/build/prx-rt2/libruntime_prx.a`,
`LDR_PRX_MANIFEST=<sh-main>/loader/build/orchestrator/prx_manifest.tsv`, `LDR_GFX_ARCHIVES` = the three
`<integ>/build/e4c-gfx/*.a`, `LDR_RECOMPC=build/recompc-fpx/recompc`, Release.
`anyps5_metal_kernels.metallib` -> e4c-launcher-dyn's; `shader_cache/` its own (empty; SH's is 4.1 GB).
`strings shtsm-native | grep APS5_AUTO_PAD_FILE` -> 1 hit.

## 4. Preflight

`build/sos-launcher/shtsm-native --module-dir build/sos-mod/launch --input eboot.bin --preflight
--diagnostic-missing --verbose` -> rc 0, `preflight loaded eboot.bin (handle 4)` (libc, PS5Util, Il2cppUserAssemblies,
eboot), 317 MB RSS, 17 s cold / 0.1 s warm (`build/preflight/eboot-sos-launcher.log`). Same with the stubs launcher
(`eboot-sos-launcher-stubs.log`, "[sos-stub] 47 ... registered"). Every runtime-loaded plugin preflights on its own
(`--input <plugin>.prx`, `build/preflight/<plugin>.log`, all rc 0). Strict mode (no `--diagnostic-missing`) stops at
libc.prx's 7 missing imports (as for SH; boot.sh uses `--diagnostic-missing` too).
What blocked / was fixed on the way: (1) `libresonanceaudio.prx`: MMX -> lifter support; (2) eboot shard `s_0112` and
IL2CPP shards `s_0107`, `s_0362`, `s_0412` did not compile: the recompc error sites emit `goto L_<addr>` to labels
that do not exist (junk jump-table entries, empty junk "functions"); `build/tools/undef_labels.py SHARD.c --patch`
rewrites exactly those gotos to `recomp_trap(c, addr, "recompc error site ...")` (9 sites; list in section 2);
(3) loader case-insensitive module names. Checked: no `_f_*` symbol is undefined in any dylib (`-undefined
dynamic_lookup` would otherwise hide a missing shard), and the launcher exports all 105 runtime symbols the modules import.

## 5. Import census (all 13 ELFs vs runtime/prx manifest + guest modules + loader built-ins)

4,336 imports: guest 3,106 (other SoS modules), host 1,035, host-partial 9, host-needs-R4 2 (npcpp printf/snprintf,
as SH), MISSING 184 -> 181 unique (library, NID). Raw: `build/census/<module>.tsv`, all non-host rows with names:
`build/census/summary.txt` (names from the pinned aerolib.csv in `build/census/nid-db/`). Note: libkernel
`sceKernelLoadStartModule`/`sceKernelDlsym`/`sceKernelStopUnloadModule` show as MISSING at build time but are loader
built-ins at run time (resolved).

Per module: eboot 385 host / 152 guest / 72 missing / 6 partial; Il2cpp 114/178/5; PSN 139/2439/59; CommonDialog
25/19/20; libfmod 91/45/14 (+2 partial); libc 109/0/7; npcpp 88/2/3 (+2 R4); VoiceInputPlugin 0/2/3; PS5Util 5/3/1
(+1 partial); libfmodstudio, libresonanceaudio, SaveData, lib_burst_generated: 0 missing.

Fully implemented for SoS: libSceVideoOut (17), libSceUserService (18), libSceSaveData_native (24) +
SaveDataDialog (10), libSceAjm (32), libSceAmpr (5), libSceAppContent (10), libSceNpManager (17), libSceIme/ImeDialog,
libSceMsgDialog (20), libSceErrorDialog, libSceAcm (6), libSceHttp (4), libSceNetCtl, libSceSysmodule (13 of 14),
libScePosix (92 of 93), libSceJson2 (58 of 64), libSceNpWebApi2 (32 of 33), libkernel (365 of 368 + partial).
No libSceFiber / libSceApr imports at all.

### Missing / partial, ranked by likely boot impact (Unity PS5 player startup order)

| tier | library | missing (who) | why it matters |
|---|---|---|---|
| A boot | libSceAgc | `sceAgcGetIsTrinityMode` (BfBDZGbti7A), `dbOlWdppb4o` (= CreateInterpolantMapping variant; AnyPS5 has it: shbuild/anyps5 `libSceAgc/Shader/src/InterpolantMapping.cpp`), `-KRzWekV120` (3-dword packet builder; KytyPS5 `AgcUnknownKRzWekV120`) — eboot | Gfx device init (PS5 Pro probe) and every PS pipeline/state setup |
| A boot | libSceAgcDriver | `sceAgcDriverSetHsOffchipParam`, `sceAgcDriverSetTFRing` — eboot | tessellation rings at device init |
| A boot | libScePad | `scePadRead`, `scePadSetMotionSensorState`, `scePadSetTiltCorrectionState`, `scePadSetAngularVelocityDeadbandState`, `scePadDeviceClassGetExtendedInformation`, `scePadDeviceClassParseData`, `scePadIsRemoteController` — eboot | Unity input init + per-frame poll (`scePadRead`, not `ReadState`) |
| A boot | libSceMouse | `sceMouseInit/Open/Read/Close` — eboot | Unity input init |
| A boot | libSceRemoteplay | `sceRemoteplayInitialize`, `GetConnectionStatus` — eboot | player init |
| A boot | libSceAudioOut / AudioOut2 | `sceAudioOutGetPortState`, `sceAudioOutSetMixLevelPadSpk` missing; `sceAudioOutOpen/Output`, `sceAudioOut2PortCreate/ContextPush` partial — eboot, libfmod | FMOD/Unity audio output init |
| A boot | libSceAvPlayer | `sceAvPlayerSetLogCallback`, `sceAvPlayerSetAvailableBandwidth` — eboot | PS5VideoMedia init; boot logos/intro videos |
| A boot | C++ exceptions | libc: `sceKernelGetModuleInfoForUnwind`, `__elf_phdr_match_addr`, `sceSysmoduleGetModuleInfoForUnwind`, libSceLibcInternalExt x4 (`sceLibcInternalBacktraceForGame` + 3 unnamed) | IL2CPP imports `__cxa_throw/_Unwind_Resume/__gxx_personality_v0`: every managed exception is a C++ throw through guest libc's unwinder. Beyond the imports, landing pads are not recomp entries and a throw must unwind the *native* recursion of recompiled frames -> needs recompiler+runtime design (see risks) |
| B early | libSceWebBrowserDialog | 9 (eboot: Initialize/Open/Terminate/UpdateStatus; CommonDialog) | Unity dialog subsystem init may call Initialize |
| B early | libSceSigninDialog (5), libSceVrSetupDialog (6) — CommonDialog.prx | plugin init may initialise every dialog |
| B early | PSN.prx: libSceGameUpdate (6), libSceNpEntitlementAccess (13), libSceNpUniversalDataSystem (10), libSceNpSessionSignaling (3), libSceNpTrophy2 (5 icon/UI), libScePlayerInvitationDialog (5), libSceNpUtility (4 bandwidth test), libSceNpCommerce (2), libSceNpAuth `WaitAsync`, libSceNpWebApi2 `PushEventDeleteHandle`, libSceJson2 iterator x6, `sceNetNtohs`, `sceNetSocketAbort` | whatever the game's PSN init touches (UDS events, entitlements, update check) |
| B early | libSceAudioIn | all 12 (eboot, libfmod, VoiceInputPlugin) | FMOD record / Unity Microphone / voice plugin; stub "no device" |
| C later | libSceHttp2 (24), libSceSsl (9), libSceNet (connect/accept/listen/send/recv/getsockopt/shutdown) | eboot UnityWebRequest, FMOD profiler, Il2cpp System.Net |
| C later | libSceRtc RFC3339 x2 (npcpp), libScePosix `fstat` (Il2cpp), libkernel_unity `sceKernelRaiseException` (PS5Util crash path), libSceSystemService `ParamGetString` (partial), libSceRandom (partial), `_umtx_op` (partial, PS5Util) | |

## 6. Silent Hill-specific assumptions found

* **Loader** `loader/tools/shtsm_rhi_trace.cpp`: RHI trace/shadow/native-draw hooks at **hard-coded SH eboot
  addresses** (UE AgcRHI thunks), installed only if `APS5_RHI_TRACE/APS5_RHI_SHADOW/APS5_RHI_NATIVE` are set — must
  never be set for SoS (`sos-boot.sh` unsets them). `gfx/metal/device/RhiShadow*` is the UE-RHI-shadow side (same gate).
  Launcher binary is still named `shtsm-native`; module-name match was case-sensitive (fixed).
* **gfx**: SH workarounds gated by env: `APS5_FFT_BLOOM_BYPASS/_SHADERS` (SH shader hashes), `APS5_FORCE_EXPOSURE*`
  (UE eye adaptation); `gfx/tools/agcharvest` parses **UE4 PS5 shader archives** only; the Silent Hill shader-miss loop script (not included)
  hard-codes `~/ps5-run` + SH paths; `shaders-game1/2` manifests are SH harvests (useless for SoS: keys are FNV-1a
  of SPIR-V). `ThreadPriority.cpp` has no title logic (comment only).
* **runtime**: `libkernel/TitleExports.cpp` and `libSceAmpr` NID alias sets are "exactly what PPSA10112 imports"
  (harmless extras for SoS; SoS's 5 Ampr NIDs are all covered); SaveData/AppMetadata read the title id from
  `/app0/sce_sys/param.json` (SoS: PPSA28997, content UP9000-PPSA28997_00-SONSOFSPARTAPS50) — no hard-coded id in code.
  Np*/Ime sources only mention SH in comments.
* **boot.sh** (SH): UE `engine.ini` writes into download0 (`UE_RES/UE_LOW/UE_SP/EXTRA_INI`), `SHTSM_BOOT_AUTHORIZED`,
  `SHTSM_ARENA_BASE` (no longer read by any code), `--/app0/eboot.bin` argv; FFT-bloom env. Not carried over.
* **AUTO_CROSS / PAD_SCRIPT** pad injection is generic (works for SoS).

### Shaders for SoS
The Metal backend never compiles at run time: each GPU program is recompiled (AnyPS5 recompiler) to SPIR-V, keyed
by FNV-1a-64 over the SPIR-V words, and looked up in the AOT manifest (`APS5_METAL_SHADERS` = variants.json + its
metallibs, loaded relative to the manifest; at least one metallib is required). With `APS5_SKIP_MISSING_VARIANTS=1`
a miss skips the draw/dispatch and dumps `$TMPDIR/anyps5-missing-<key>.spv`. SH flow (`harvest-game2/run.sh`):
collect the dumps from all boots -> `anyps5-shaderc --no-syntax-check -o msl` -> `gfx/scripts/build_metallib.sh`
-> `gfx/tools/write_variant_manifest.py` -> merge as a new library. For SoS: `build/shaders-sos/variants.json`
starts with **0 variants** (placeholder `seed.metallib`, built from `seed.metal`), so the first boot draws nothing and
dumps every program it reaches; `scripts/sos-harvest.sh [round]` does the SH flow against `~/ps5-run/bench/*/tmp`
and appends `sos-<round>.metallib`; iterate boot -> harvest. Faster alternative (Phase 2): an offline Unity harvester
(the agcharvest idea: scan the Unity serialized Shader blobs in `Media/*.assets`/`level*`/`sharedassets*` for AGC
headers (`"1234"`, v0x18) and run the same recompile), so one pass covers shaders the boot has not reached.

## 7. Boot (run by the maintainer)

```
scripts/sos-boot.sh first 300
# options as boot.sh: NOAUTOCROSS=1, MANUAL=1, PRESS_AT=t, PAD_SCRIPT="t=cross t=", DUMP_AT=t, SAMPLE_AT=t, STALL_S=s
# -> ~/ps5-run/bench/first-<ts>/{run.log, meta.txt (end reason, flips, unresolved-import/FATAL lines), tmp/*.spv}
```
It runs `build/sos-launcher/shtsm-native --module-dir build/sos-mod/launch --input eboot.bin --diagnostic-missing
--verbose --runtime-config ~/ps5-run/runtime.cfg -- /app0/eboot.bin` with the seed shader manifest, skip-missing,
TMPDIR per run, telemetry, watchdog (GPU hang line; no new `[flip]` for STALL_S=120 s after t60; duration).
Expect the first stop at the first tier-A missing import (`call to unresolved import ... imported by ...` in run.log).
A/B with the tier-A stubs: `BIN=<workdir>/<sos>/build/sos-launcher-stubs/shtsm-native
.../sos-boot.sh first-stubs 300` (its `shader_cache` is a symlink to sos-launcher's: same title).
Unity settings that matter (`app0/Media/boot.config`): `gfx-enable-gfx-jobs=1`, `gfx-enable-native-gfx-jobs=1` (several
threads build AGC command buffers in parallel), video out 1920 wide, `platform-ps5-reset-temp-folder=1` (temp mount is
wiped at boot: `~/ps5-run/temp`). IL2CPP metadata is read from `/app0/Media/Metadata/global-metadata.dat`.

## 8. Risks

1. **C++ exceptions in IL2CPP** (biggest structural risk): managed exceptions are C++ throws; guest unwinding needs
   module unwind info (the missing imports above), landing pads as recomp entries (they are interior labels: not
   seeded; `recomp_resolve` aborts on non-entries) and a way to discard the native C frames of the recompiled callee
   chain when control lands in an outer frame (setjmp/longjmp-style per guest call, or a runtime "unwind to frame"
   protocol). SH never needed it (UE builds without exceptions).
2. Unrecognised indirect jmps (~37k in IL2CPP) and the 2 over-read jump tables: run-time aborts if a real switch hits.
3. Shaders: zero coverage at first; Unity has many variants; each harvest round needs a boot that reaches them.
4. Tier-A missing imports stop the boot one at a time (diagnostic thunks abort on call).
5. Memory: IL2CPP image ~100 MB + Unity heaps + 16 GB machine; recompiled code ~1.3 GB of dylibs.
6. Performance: Unity's job system threads + IL2CPP code through `recomp` TSO fences; FMOD DSP in recompiled code.
7. Case/path: guest paths are case-insensitive (runtime handles /app0; loader now too); plugin loads by basename.

## 9. Recommended Phase 2 order

1. First boot with `sos-boot.sh` (plain and stubs launcher) to get the real first failure. **Done (built, not run):**
   the launcher-side stub object `loader/tools/sos_stubs.cpp` (no runtime-archive rebuild): Agc trinity=0
   (`void(uint8_t*)`, KytyPS5 signature), `dbOlWdppb4o` = AnyPS5's split-f16 CreateInterpolantMapping on the runtime's
   exported ShaderUtils helpers + driver ABI resolution, `-KRzWekV120` = KytyPS5's SET_UCONFIG_REG_INDEX VGT_INDEX_TYPE
   packet via `Agc::Command::Allocate` (the Metal CP already decodes 0x7a/0x243); AgcDriver SetTFRing/SetHsOffchipParam
   recorded no-ops; Pad: `scePadRead` = one ScePadData from `PadReadState_nid_postfix` (returns 1),
   motion/tilt/deadband no-op, device class STANDARD (ExtendedInformation zeroed, ParseData data_valid = connected),
   not remote; Mouse init/open ok (handle 1), read 0 entries; Remoteplay init ok, status 0; AudioOut port state
   (output 1, stereo, volume 127), pad-speaker mix no-op; AvPlayer log callback/bandwidth ignored; AudioIn open ->
   PORT_FULL 0x80260107, others INVALID_HANDLE; Signin/VrSetup/WebBrowser dialogs: init/terminate ok, open finishes
   immediately (status 3) with result USER_CANCELED (1), cookies ok. Every stub logs `[sos-stub] <name> (first call)`.
   Not yet stubbed (tier B/C): PSN.prx Np*/GameUpdate/UDS/entitlements/Json2 iterators, Http2/Ssl/Net, libc unwind
   imports (deliberately: those need the exception design, item 3).
2. Iterate boot -> `sos-harvest.sh` until splash/menu draws; then build the offline Unity shader harvester.
3. Guest C++ exception support (unwind info + landing-pad entries in recompc + runtime unwind protocol) before
   gameplay: IL2CPP will throw.
4. recompc: re-read unproven tables after discovery (fix the IL2CPP over-reads), guard dominance through loop-invariant
   copies (eboot 0xffc1b5); measure which unrecognised jmps are hit at run time.
5. PSN/CommonDialog stubs (tier B) as the game reaches them; network last.

## 10. First boot (maintainer, stubs launcher) — `~/ps5-run/bench/first-stubs-20261030-061408`

Exit 134 at t4 after 2 flips. Stubs fired as intended (Mouse, Pad device class, Agc trinity, AgcDriver TF ring /
HS offchip, `-KRzWekV120`, `dbOlWdppb4o`); no unresolved-import call.
* `sceKernelLoadStartModule(/app0/Media/Modules/PS5Util.prx)` -> handle 2 (already loaded) OK, then
  `sceKernelLoadStartModule(/app0/Media)` -> ENOENT, guest prints "unable to load /app0/Media, error:0x80020002".
  Caller: eboot 0x14e1960 (Unity's IL2CPP loader): data-folder core::string (0x14c7950) ->
  `snprintf(rbp-0x150, 0x124, "%s/Modules/Il2CppUserAssemblies.prx" (0x1c8645f), dataPath)` -> load. The import
  eLdDw6l0-bU (snprintf) binds to guest libc.prx 0x650. The identical PS5Util site (0x14e5599, `"%s/Modules/PS5Util.prx"`)
  worked, the literal sits in a read-only mapped segment (cannot have been overwritten), so the recompiled libc
  printf path drops the 33-byte literal tail (20-byte tail OK). Suspects: libc memcpy 0x3bd0 33..48-byte path,
  snprintf output callback 0x730, vsnprintf 0x9e0, strcspn 0x11ca0; their lifted C reads correct, so a run-time dump
  is needed: `APS5_LDR_LOAD_DUMP=eboot.bin:0x1c8645f:48,eboot.bin:0x1cda331:32` (new loader diagnostic: hex dump of
  the 64 path bytes and listed image ranges at every sceKernelLoadStartModule).
* FATAL `indirect control transfer at guest 0xd0921b to 0x0` = consequence: 0xd0921b is `call [0x20be7f0]`, the
  eboot's `il2cpp_set_find_plugin_callback` pointer, filled at 0x14e389b by dlsym on the IL2CPP handle, NULL because
  the IL2CPP load failed. (Plugins in Media/Plugins are DllImport-loaded later through that callback.)
* First draw: fullscreen quad as a **tessellated rect-list** (vs 059b5665a18f9109 + tcs + tes + ps 6e878483e51bbd1d,
  topology 10) to a 1920x1080 fmt44 target + depth: dropped as unsupported. This Unity build uses vs+tcs+tes rect
  lists for full-screen passes: must be implemented (Phase 3), not skipped. Also 4x "DescriptorBindingBuilder::Populate
  multisampled image resources have no descriptor image shape" (MSAA texture bindings in the shader recompiler).

## 11. Root cause of the truncated IL2CPP path: GX-FP-NATIVE (FPCR.AH=1) vs clang constant materialisation

The `APS5_LDR_LOAD_DUMP` boot (`~/ps5-run/bench/diag-il2cpp-20261030-062353`) showed the path buffer as
"/app0/Media" + 5 NUL + 8 stale bytes + "/Modules/Il2CppUserAssemblies.prx" at offset 24, so "%s" was emitted
with length 24. libc's printf takes the %s length from libc strlen (0x4340), which finds the NUL in later chunks with
`vpcmpistri xmm2, xmm2, 0x38`; the runtime implements that in `recomp_pcmpstr` (recomp/runtime/recomp_simd.c).
clang -O2 compiles part of `recomp_pcmpstr` with an INT64_MAX vector built as `movi v0.2d, #-1 ; fneg.2d v1, v0`.
Under GX-FP-NATIVE the guest thread's FPCR has AH=1, and AH=1 FNEG returns NaN inputs unchanged (all-ones is a
NaN), so the constant is wrong and the index comes back 16 ("no NUL") -> strlen = 24 for a string at 8 mod 16.
* Differential test `build/tools/strtest/` (`gen.sh` transcribes SoS libc strlen / memchr / strcspn / memcpy incl.
  its jump table from `libc.prx.sysv.elf`, `mkelf2.py` builds the recompc input, `h2.c` runs 22,592 cases: 4 fill
  patterns x 16 alignments x lengths 0..96 for the string routines, memcpy for every dst x src alignment 0..15 x 64
  lengths 0..512) against the same x86 under Rosetta: **0 mismatches with APS5_FP_EXACT=1, 4,853 with GX-FP-NATIVE**
  (all strlen/vpcmpistri; memcpy all correct). `recomp_simd.c` at -O0/-O1 or FPCR untouched: correct.
* Scope (`movi #-1 ; fneg|fabs` idiom scan): SoS eboot 135 sites in lifted functions, IL2CPP 1, libfmod 1
  (`X_cvtps2ph`, an inline helper in every module), launcher 4 (recomp_pcmpstr, getrlimit, ParseFloat), Silent Hill's
  fpx eboot 9. Any clang-compiled code on a guest thread can be affected (fneg/fabs as integer bit operations under
  AH=1; FIZ/FZ flushing denormal-looking integer data).
* SoS fix now: `sos-boot.sh` exports `APS5_FP_EXACT=1` by default (exact software FP path, FPCR untouched).
  Proper fix (maintainer; affects SH): reset AH/FIZ/FZ around host code (HostThunk, recomp_* helpers) and keep FP
  semantics out of compiler-chosen instructions in lifted code (post-link scan, or native FP only via inline asm),
  or give up AH=1.

## 12. Boot log and stub batches

| boot (maintainer) | result | fix |
|---|---|---|
| first-stubs (GX-FP-NATIVE) | IL2CPP path "/app0/Media" -> NULL il2cpp API -> FATAL 0xd0921b | section 11: `APS5_FP_EXACT=1` |
| exact-1 | IL2CPP loads (handle 3, module_start 0); FATAL unresolved libScePosix fstat from IL2CPP+0x2acd91 | batch 2 below |

Stub launcher batch 2 (149 rows total, `loader/tools/sos_stubs.cpp` + generated `loader/tools/sos_stubs_tierb.inc`):
real fstat (runtime POSIX fstat), `__cxa_thread_atexit` backend (recorded, not run), unwind-info queries from the loader
module table, sceNetRecv/Send/Ntohs, RFC 3339 format/parse, PlayerInvitationDialog (cancel model); failing-but-safe
sceNet connect/accept/listen/shutdown/getsockopt, libkernel_unity sceKernelRaiseException (EINVAL, logged: a hang after it
points at GC stop-the-world signalling); 78 generated PSN/Http2/Ssl rows (Ret0 for init/terminate/delete/abort/setters,
0x8002002D for requests/queries). Still unresolved: libc `__elf_phdr_match_addr` (exit path), npcpp printf/snprintf
(variadic) + data `Need_sceLibcInternal`, PSN libSceJson2 iterator methods.
Next boot: `BIN=.../build/sos-launcher-stubs/shtsm-native .../scripts/sos-boot.sh exact-2 300`.

## 13. Guest C++ exceptions (non-local transfers), FMOD, GC signals (09:30-)

* exact-2/3: `[sos-throw] #1 ... FMODUnity.BusNotFoundException: [FMOD] Bus not found 'bus:/Master Bus/Dialogue'`.
  fmod-1 (FMOD call logger): System_Create/Studio_System_Create/Initialize all return 0, the game calls GetBus before
  any LoadBank* (-> 74 EVENT_NOTFOUND) and catches the exception: normal game behaviour, the fix is exception resume.
  The crash was libc `_Unwind_RaiseException` (0x35c70) -> phase 2 (0x35da0) -> unw_resume -> libunwind jumpto
  (0x3a51c `mov rsp,[rdi+0x38]; pop rdi; ret`): in lifted code that `ret` returned natively into phase 2 with the
  catching frame's rsp/rbp -> __stack_chk_fail.
* **Exception resume** (recompc + runtime + ps5link; tested against Rosetta in `build/tools/nltest/`: longjmp to a
  setjmp return point and to an LSDA-style landing pad give identical results):
  - recompc: a function that executes `mov rsp, [m]` makes its `ret`/unresolved indirect `jmp` a non-local transfer:
    `dispatch_pc = target, module_context_reserved (RecompCtx 0x378) = new rsp`, spill, return;
  - every call site: `if (c->module_context_reserved) { if (!= rsp + 8 [+ DW_CFA_GNU_args_size]) return; clear; goto L_unwind_land; }`
    (stack-argument call sites: the unwinder pops the FDE's `DW_CFA_GNU_args_size` bytes before the landing pad; see section 17);
  - one landing block per function: reload the guest state, `switch (dispatch_pc - rb)` over every call return
    address and every landing-pad alias of the function, else `recomp_unwind_land` (runtime: resolve as recomp_resolve);
  - ps5link: `Ps5Elf::ehLandingPads()` walks .eh_frame_hdr -> FDE -> CIE ('zPLR') -> LSDA call-site table and writes
    `<file>.lpads.txt` (function, pad); recompc `--landing-pads` explores each pad with its function and makes it an
    interior entry (IL2CPP: 111,047 pads in 11,717 functions; eboot/npcpp/plugins: none, built without exceptions);
  - runtime/loader: `recomp_guest_call` and `GuestFn` abort loudly if a transfer crosses a host boundary.
  Full regeneration into `build/sos-mod/work2` + `launch2` (`sched2.sh`, 09:38-).
* **GC signals** (stubs launcher): IL2CPP's Boehm port stops threads with PS5Util `arch_raise_user` ->
  sceKernelRaiseException(thread, 30); the handler (IL2CPP 0x11c70 via `arch_init_gc` / InstallExceptionHandler(30))
  stores regs + ucontext rsp in the thread's GC record, SignalSema(ack), WaitEventFlag(restart), SignalSema. Now
  delivered with host SIGUSR2 to the target thread, guest handler run there with a conservative ucontext (rsp 64 KiB
  + a copy of the host stack/registers below the context rsp, so recompiled frames' spills are scanned roots), the
  RecompCtx saved/restored around it. `APS5_SOS_GC_SIGNALS=0` = old EINVAL.
* Launchers now link `LDR_RECOMP_RUNTIME = <sos>/recomp/runtime` (fpx + recomp_unwind_land), new loader hooks
  `ldr_set_dynlib_observer` (diagnostic overrides on plugin load), `[sos-fmod]` and `[sos-throw]` loggers.
* Rebuild result (sched2.sh, 09:38-11:17): all 13 modules in `work2/`, `launch2/` preflight-clean.
  IL2CPP 287,309 functions / 28.16M insns (+2% from landing-pad code), 111,044 landing-pad entries, 477 shards, dylib
  1.17 GB (was 853 MB: landing blocks + post-call checks); eboot 382 MB (was 349); npcpp 64 MB. recompc IL2CPP 2,009 s.
  The 3 IL2CPP / 1 eboot error-site shards were patched by hand: sched2's `fixsites` used `rg`, which is a zsh function
  here (fixed to grep for the next run). libc jumpto / longjmp / _longjmp are flagged non-local.
  Boot: `MOD=.../build/sos-mod/launch2 BIN=.../build/sos-launcher-stubs/shtsm-native .../scripts/sos-boot.sh exc-1 300`.
* exc-1: `FATAL non-local transfer ... to guest 0x0` — recomp_call_indirect cleared dispatch_pc after every indirect
  callee (unw_resume's vtable call, import-slot calls sit in the unwind chain). Fixed in recomp_rt.c (keep dispatch_pc
  while module_context_reserved != 0); runtime-only, launchers relinked; nltest now has an indirect call in the chain.

## 14. Jump-table coverage (h1 FATAL at libfmod+0xa3a8d, 15:00-)

h1 died at `recomp: FATAL indirect control transfer at guest 0xa39c8 to 0x10008c37a8d` (libfmod+0xa3a8d).
Not a pointer-only function: 0xa3a8d is a case of a relative jump table whose base `lea r10,[rip+0x179410]`
is hoisted above a loop and whose index has no cmp/ja guard
(`and r11d,0x7fff; mov ebx,r11d; shr ebx,13; movsxd rbx,[r10+4*rbx]; add rbx,r10; jmp rbx`).
Data-pointer and rip-lea code is already seeded or aliased by recompc (relocatedWords + lea scan).

recompc changes (recomp/src/Cfg.cpp, Cfg.hpp):
* Mask bound: `and r, M` (32/64-bit, 0 <= M < 2^31), then optional `shr r, S` and register copies, before the load
  gives (M >> S) + 1 entries. The `and` is the guard for the dominance check. A narrow `and r8/r16` counts only
  through a movzx from that width (eboot 0x139d9cb: `and r10b,3; movzx r11d,r10b`), and no shr may run on the
  narrow value before the movzx.
* rbp is allowed as a hoisted table base (frame pointer omitted: libfmod 0x83fe8/0x841fc). provenHoistedBase
  still rejects `mov rbp,rsp`, pop and leave on any path.
* Speculative hoisted tables (no proven bound: eboot UTF-8 tables 0x1960018/0x19601ba, also 0xb82be3/0xb82cf4).
  First the base is proven from reaching definitions (deferred path). Entries are then read (cap 256, stop at the
  next data ref or the first non-code entry) and kept while they are instruction boundaries strictly inside the
  function (after its entry, before the next seed, not inside an explored instruction). Other values still
  dispatch through the function table. Warning: "took N speculative entries inside the function".
  Speculative reads run only after the normal retry stops making progress. A jmp first reached on a path that
  skips its guard gets its proven bound on the retry: eboot 0xb82be3/0xb82cf4 (`cmp r8d,5; ja`) are bounded
  tables, not speculative ones.
* Diagnostic: unresolved jmps with the relative-table shape are tagged `[relative-table shape: ...]`.
* liftchecks: 6 new (jt_mask_shr_hoisted, jt_mask_zext8, jt_mask_shr_before_zext, jt_hoisted_speculative,
  jt_hoisted_rbp, jt_hoisted_rbp_frame). 7 no-table checks now match `switch (tN - rb)` instead of `case 0x`,
  because the exception-resume landing switch also has `case` lines. 63/63 pass. To run them: zig from
  <sh-main>/tools/pydeps through a /tmp wrapper; the <sos> tools/zigcc expects a tools/pydeps that
  does not exist in <sos>.

Rescan (recompc on each sysv.elf, output discarded):
| module | unrecognised before -> after | relative-shaped left | notes |
|---|---|---|---|
| libfmod | 236 -> 223 | 0 | rebuilt: work3/libfmod.prx, module dir launch3 (= launch2 + this libfmod) |
| other 10 small modules | unchanged | 0 | identical function/instruction counts, no rebuild |
| eboot | 4218 -> 4187 | 1 (0xa098, junk code) | 12 `and r10b,3` tables proven, 2 UTF-8 tables speculative (4 entries each), +731 insns, same 4 errors; NOT rebuilt |
| IL2CPP | 37399 -> 37398 | 0 | 1 speculative table (0x4042a8d, 4 entries), +49 insns, same 11 errors; NOT rebuilt |
The rest are GOT/vtable/function-pointer tail calls (`jmp [rip+N]`, `mov rax,[rdi]; mov rax,[rax+N]; jmp rax`, epilogue `jmp rax`).

Batch rebuild (prepared, not run): `build/sos-mod/sched3.sh` regenerates MODS (default `eboot.bin`; add
`Il2cppUserAssemblies.prx` for its single speculative table) into work4/, then builds launch4/ = launch3/ with
those modules swapped in: `cd build/sos-mod && MODS="eboot.bin" JOBS=8 ./sched3.sh > sched3.out 2>&1`.
Note (10-31): work2's eboot/IL2CPP/npcpp `*.sysv.elf` and `seg0.bin` were removed by someone else. sched3 does not
need them (gen reruns ps5link). The eboot rescan used a regenerated copy in /tmp/sos-jt/ebgen (seeds identical).

## 15. Display/render resolution and the ghost trails (10-31)

Resolution:
* VideoOut is 1080p throughout (res-3 [sos-vo] trace: Open, GetOutputStatus HD, SetBufferAttribute2/RegisterBuffers2
  1920x1080, ConfigureOutput 1). boot.config platform-ps5-video-out-width=1920. The URP asset "UniversalRP" has
  m_RenderScale 1.0.
* The 4K comes from the game: it calls Screen.SetResolution(3840, 2160, mode 3) three times (guest return 0x10000eab779).
  Icall 0x4a5d70 jumps to ScreenManager vtable 0x1e064c8 slot 2 = eboot 0xa037c0 (RequestResolution). Unity's scene
  RTs follow the screen size.
* APS5_SOS_RENDER_SCALE (sos_stubs.cpp; sos-boot.sh SOS_SCALE) scales the request: 0.5 gives 1920x1080 and 56.9 fps
  in the menu (scale-1). Committed as 0810ff7.
* Loader overrides were invisible to intra-module indirect calls, because recomp_resolve tried the module tables first.
  recomp_set_override_vas + a 4096-bit filter fix that (recomp_rt.c, Runtime.cpp). ldr_replace_host_exports lets a
  launcher wrapper replace a runtime export.

Ghost trails / white blow-out (root cause):
* Every rect-list draw was a silent no-op. Rect lists run on the tessellation path: VS as compute, then the TCS
  (rect expansion), then a post-tessellation vertex function.
* SPIRV-Cross's vertex-for-tessellation kernel returns when gl_GlobalInvocationID >= [[grid_size]]. [[grid_size]] is
  the encoder's stage-in region, and it was never set, so it was 0. The VS wrote nothing, the TCS saw an all-zero
  rectangle (invalid), and no patch was rasterised.
* Unity clears each camera target with such a draw (vs 059b5665 / ps 6e878483). The HDR target therefore kept every
  previous frame: leaf trails, then FP16 saturation (mean ~475-1048) and the white blow-out.
* Fix: vertexCompute->setStageInRegion(0,0,0, inputVertices, instances, 1) before the dispatch.
  Patch: build/ghost-patch/sos-rect-stagein-fix.patch.
* Verified in ghost-fix-1: readback v0..v2 = (-1,-1),(1,-1),(-1,1) and ctl c3 = (1,1); camera target mean 0.40
  (max 3.8); the 256x256 single-clear pass is uniform; no trails at t030; 59.9 fps.
* Scratch tree: build/scratch-ghost (worktree + the other session's gfx edits). build/ghost-metal holds the archives;
  build/sos-launcher-ghost is the launcher with the fix, the diag switches APS5_RECT_DIAG / _TARGET / _WIDTH / _FMT and
  APS5_RECT_CLEAR_NO_DS, and the stage-buffer readback. build/ghost-base is the baseline snapshot.

## 16. Crackle under load: exact-FP mixer cost, GX-FP-NATIVE-AH0, thread QoS (12-07)

Symptom: the FMOD mix distorts when a scene is heavy, and the same host shows it in other titles (RDR2 on another
machine), so it tracks host load rather than a title-specific mixer bug.

Root cause:
* `APS5_FP_EXACT=1` (the old default) lowers every guest float op to an out-of-line `xf_*` helper. In the
  `perfil-20261207-224909` sample (t200) the FMOD mixer thread spent ~55% of its time in those helpers; its push
  gap reached 71 ms against a 45 ms ring (40 ms cushion + one 256-frame grain), so the device could pull silence.
* `scePthreadSetprio`/`scePthreadSetaffinity` only stored the guest value; the host scheduler never saw the
  title's priorities.

Fixes (each with a kill switch):
* `APS5_FP_EXACT=0 APS5_FP_AH=0` (`GX-FP-NATIVE-AH0`, now the `sos-boot.sh` default). AH=1 is the section 11 bug;
  AH=0 keeps native ARM FP and keeps clang host code correct. In `ah0live-20261207-230548` (280 s) the mixer has
  zero `xf_*` samples, waits on its semaphore most of the sample, and the maximum push gap was 52 ms with
  `underrun_ms=0.0`, `clamped_pushes=0` and no sample over full scale. Forest/combat windows ran 40-58 fps
  (heaviest 20 s window 34). `APS5_FP_EXACT=1` restores the exact software path.
* Guest priority -> macOS QoS (`QosForGuestPriority`, `Pthread/src/Thread.cpp`): <=449 UserInteractive, <=599
  UserInitiated, <=700 Default, >700 Utility; applied at `scePthreadCreate` and on self `scePthreadSetprio`.
  The FMOD mixer (prio 260) and feeder (256) now log `qos=1`; the launcher promotes the title thread too.
  macOS has no persistent cross-thread QoS setter, so setting another thread returns Err::Unsupported.
* Audio cushion 80 ms (`APS5_AUDIO_CUSHION_MS`, default 80; ring = cushion + depth*grain) plus the 0.95
  `StereoLimiter` (97-frame lookahead, 0.15 ms attack, 100 ms release). The limiter has never engaged; the
  cushion covers the 52-71 ms scheduler gaps.

Caveats:
* AH0 is native ARM FP, not bit-exact x86: NaN payload/sign, tininess-before-rounding under FTZ, and FZ flushing
  inputs differ. SoS showed no symptom in these runs; `APS5_FP_EXACT=1` is the exact fallback.
* Live shader compilation was off because `sos-boot.sh` pointed at the stale `build/shaderc-build/anyps5-shaderc`.
  It now falls back to `gfx/build/shaderc/anyps5-shaderc`; `ah0live` compiled 6 variants (65-291 ms shaderc,
  158-780 ms Metal) and reduced skipped draws from 7026 to 414.

Repro:
```
BIN=$PWD/loader/build/native/shtsm-native MOD=$PWD/build/sos-mod/launch \
APP0=$HOME/Games/God.of.War.Sons.of.Sparta-PPSA28997-USA-Game SHADERS=$PWD/build/shaders-sos/variants.json \
scripts/sos-boot.sh ah0 280 APS5_AUDIO_DEBUG=1 APS5_TRACE_THREADS=1 APS5_TRACE_FLIP=1 APS5_FP_EXACT=0 APS5_FP_AH=0
```
Look for `[fp-native] ... AH=0`, `[thread] create "FMOD mixer thread" prio=260 qos=1`, `[audio-master] ...
underrun_ms=0.0`, and `[gpu] live shaders: on`. The old exact path is the baseline `perfil-20261207-224909`.

## 17. Crash at ~24 min: DW_CFA_GNU_args_size on call sites with stack arguments (12-08)

The manual run `bench/jugar-20261208-010756` ended at t1449 (63,404 flips, exit 134) with
`ldr: FATAL guest function 0x10006454070: a non-local transfer (...) to pc 0x1000446490f rsp 0x1195c9af0`
right after throw #16 (`System.NullReferenceException`). The target is landing pad `0x42ac90f` of
`Il2cppUserAssemblies.sub_42ac590`; the LSDA call site `0x42ac818..0x42ac83e` contains one `call` at
`0x42ac835` that passes 0x20 bytes of stack arguments. The FDE's CFI sets `DW_CFA_GNU_args_size = 32` over
that range and the unwinder drops those bytes before entering the pad, so the target rsp is `rsp + 8 + 32`.
The post-call check compared only `rsp + 8`, found no matching frame, and the transfer propagated through the
whole eboot call chain to the host boundary.

Fix:
* `Ps5Elf::ehLandingPads(&callArgs)` now walks the CIE/FDE CFI instructions (including `DW_CFA_GNU_args_size`),
  intersects the args-size spans with every LSDA call-site entry that has a landing pad, and ps5link writes
  `<file>.csargs.txt`.
* recompc `--call-args`: `emitCall` emits `rsp + 8 + N` when the `call` lies in one of those ranges.
* The parser was checked against `Il2cppUserAssemblies.prx.sysv.elf`: it reports `0x42ac818..0x42ac83e args=32`,
  exactly the FATAL call site. The IL2CPP table has 105 ranges / 105 distinct `call`s (58 with 32-byte stacks).
  The shards contain 148 copies of those checks (overlapping function bodies): 147 were patched automatically and
  `s_0441.c` by hand, to avoid regenerating the 7.5 GB of C. The dylib was relinked.
* If the C is regenerated with the current ps5link/recompc it now contains the same checks, so the shard patch
  is only a build-cache optimisation.

The pads switch already contains `0x42ac90f` (`L_unwind_land` -> `L_42ac90f` -> `L_42ac91f`), so with the
correct target rsp the resume enters the managed catch instead of aborting.
