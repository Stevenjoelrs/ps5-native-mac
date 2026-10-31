# IMPORT_COVERAGE — Silent Hill: The Short Message (PPSA10112) imports vs our port and AnyPS5

Generated 2026-10-14 from `mac/imports.json` (sha1 06d0d52b0c0b8b61e15d9370ca58da819055b722) with `mac/coverage.py`.
Static only: the game's files were read as data on the Mac; nothing was run or loaded.

## Method
- **Format.** `eboot.bin` and every `.prx`/`.sprx` in the game folder are **fake-signed SELFs** (PS4-style magic `4F 15 3D 1D`,
  key type 0x101): every segment entry has encrypted=0, compressed=0. `mac/unself.py` copies the plaintext blocks to their
  program-header offsets (no keys, no decryption; it refuses encrypted/compressed entries). Each `.prx` also has a plain ELF
  next to it (`*.prx.esbak`, e_type 0xFE18 ET_SCE_DYNAMIC); unwrapping `X.prx` reproduces `X.prx.esbak` byte for byte except
  e_shnum and the trailing section-header bytes the SELF does not carry (checked for all 41 prx/sprx: 34 in prx/, 6 in sce_module/, right.sprx). There is no
  `eboot.bin.esbak`, so the eboot was unwrapped to `<workdir>/elf/eboot.elf` on the Mac (148,027,208 bytes, e_type 0xFE10
  ET_SCE_EXEC_ASLR, no section headers). The `.prx.esbak` files were parsed directly.
- **Parser.** `mac/ps5elf.py` (logic of `loader/src/ps5elf/Ps5Elf.cpp`): PT_DYNAMIC, DT_SCE_*_1 module/library tags
  (PS5 uses the `_1` variants: 0x61000043/45/47/49), symbol names `nid#lib#mod`. PS5 files have **no PT_SCE_DYNLIBDATA**: the
  tables are given by standard DT_STRTAB/DT_SYMTAB/DT_RELA/DT_JMPREL virtual addresses inside a flags-0 PT_LOAD (a non-loaded
  "dynlib" segment), with DT_SCE_SYMTABSZ for the symbol count. A NID counts once per (module, library).
- **Coverage.** NIDs exported by source: every `APS5_VABI` definition (NID of the name without `_nid_postfix`), every
  `X_nid_postfix` function or data definition, and every `APS5_EXPORT("nid", fn)`. Our port counts only files built by
  `runtime/prx/tools/sources.sh` (73 files, 626 NIDs); AnyPS5 scans all of `AnyPS5/core/libs/prx` minus tests
  (3886 NIDs). "Has NotImplemented path" = the definition's body calls `NotImplemented` somewhere (partial or
  stub). "Game-shipped module" = not in either table but exported by one of the game's own `sce_module/*.prx`. A NID match is by
  NID alone (library name not checked), since NIDs are name hashes.

## Modules
| Module | e_type | Imported NIDs | Libraries | Exported NIDs | Relocations |
|---|---|---|---|---|---|
| eboot.bin | 0xfe10 | 2057 | 53 | 1 | 778191 |
| prx/akaudioinput.prx | 0xfe18 | 6 | 2 | 1 | 32 |
| prx/akcompressor.prx | 0xfe18 | 8 | 2 | 1 | 29 |
| prx/akconvolutionreverb.prx | 0xfe18 | 14 | 3 | 1 | 63 |
| prx/akdelay.prx | 0xfe18 | 6 | 1 | 1 | 28 |
| prx/akexpander.prx | 0xfe18 | 8 | 2 | 1 | 29 |
| prx/akflanger.prx | 0xfe18 | 12 | 2 | 1 | 34 |
| prx/akgain.prx | 0xfe18 | 4 | 1 | 1 | 26 |
| prx/akguitardistortion.prx | 0xfe18 | 12 | 2 | 1 | 34 |
| prx/akharmonizer.prx | 0xfe18 | 14 | 2 | 1 | 36 |
| prx/akimpacter.prx | 0xfe18 | 21 | 2 | 1 | 53 |
| prx/akmatrixreverb.prx | 0xfe18 | 11 | 2 | 1 | 33 |
| prx/akmotion.prx | 0xfe18 | 16 | 5 | 1 | 83 |
| prx/akparametriceq.prx | 0xfe18 | 11 | 2 | 1 | 33 |
| prx/akpeaklimiter.prx | 0xfe18 | 8 | 2 | 1 | 30 |
| prx/akpitchshifter.prx | 0xfe18 | 11 | 2 | 1 | 33 |
| prx/akrecorder.prx | 0xfe18 | 10 | 2 | 1 | 32 |
| prx/akreflect.prx | 0xfe18 | 18 | 2 | 1 | 39 |
| prx/akroomverb.prx | 0xfe18 | 14 | 2 | 1 | 129 |
| prx/aksilencegenerator.prx | 0xfe18 | 6 | 2 | 1 | 32 |
| prx/aksinetone.prx | 0xfe18 | 4 | 1 | 1 | 30 |
| prx/aksoundseedair.prx | 0xfe18 | 17 | 2 | 1 | 66 |
| prx/aksoundseedgrain.prx | 0xfe18 | 14 | 2 | 1 | 42 |
| prx/aksoundseedimpact.prx | 0xfe18 | 10 | 1 | 1 | 32 |
| prx/akstereodelay.prx | 0xfe18 | 13 | 2 | 1 | 35 |
| prx/aksynthone.prx | 0xfe18 | 9 | 1 | 1 | 39 |
| prx/aktimestretch.prx | 0xfe18 | 10 | 2 | 1 | 32 |
| prx/aktonegen.prx | 0xfe18 | 6 | 1 | 1 | 32 |
| prx/aktremolo.prx | 0xfe18 | 11 | 2 | 1 | 33 |
| prx/akvorbishwaccelerator.prx | 0xfe18 | 6 | 3 | 2 | 16 |
| prx/auro.prx | 0xfe18 | 25 | 2 | 1 | 38725 |
| prx/izotope.prx | 0xfe18 | 32 | 2 | 1 | 355 |
| prx/masteringsuite.prx | 0xfe18 | 16 | 3 | 1 | 68 |
| prx/mcdsp.prx | 0xfe18 | 13 | 2 | 1 | 75 |
| prx/sceaudio3d.prx | 0xfe18 | 16 | 3 | 1 | 91 |
| sce_module/libSceFace.prx | 0xfe18 | 20 | 2 | 29 | 354 |
| sce_module/libSceFaceTracker.prx | 0xfe18 | 27 | 4 | 21 | 30 |
| sce_module/libSceJobManager.prx | 0xfe18 | 144 | 6 | 11 | 170 |
| sce_module/libSceNpCppWebApi.prx | 0xfe18 | 95 | 6 | 41638 | 872 |
| sce_module/libScePfs.prx | 0xfe18 | 15 | 2 | 9 | 77 |
| sce_module/libc.prx | 0xfe18 | 103 | 3 | 2572 | 1828 |
| sce_sys/about/right.sprx | 0xfe18 | 4 | 1 | 3 | 5 |

eboot.bin: module `shpc-PS5-Shipping` (Unreal Engine 4 shipping build), DT_NEEDED 52 `.prx` names, 55 import libraries,
2,057 imported NIDs, 778,191 relocations, 1 export (module_start-style library `shpc-PS5-Shipping`). Segments: X 0x0 size
91,575,500 (execute-only), R 0x5758000 28,357,187, RW 0x7264000 9,077,568 (+GNU_RELRO, TLS memsz 0x18), RW 0x7b10000 memsz
3,426,664, dynlib (flags 0) 0x7e54970 18,781,416.

## Findings
1. **Nothing the eboot imports is unknown.** Of 2,057 eboot NIDs: 159 are in our built port, 919 only in AnyPS5, 946 are
   exported by the game's own `sce_module` prx, 30 hit an AnyPS5 NotImplemented path, 2 hit one of ours, **1 is missing
   everywhere** (`__stack_chk_guard`, libkernel data; AnyPS5 provides it as a raw symbol in
   `libc/src/specifics/gcc/StackGuard.cpp`, which our source scan does not count and our port does not build yet).
2. **R-2 (NpCppWebApi) is not a missing HLE library.** All 942 `libSceNpCppWebApi` imports are exported by the game's own
   `sce_module/libSceNpCppWebApi.prx` (41,638 exports, plain fSELF ELF). It can be recompiled like the eboot instead of being
   reimplemented; its own imports (95 NIDs over 6 libraries) are covered below.
3. Game-shipped modules that must be recompiled with the eboot (or replaced by HLE): `libc.prx` (2,572 exports),
   `libSceNpCppWebApi.prx`, `libSceJobManager.prx`, `libScePfs.prx`, `libSceFace.prx`, `libSceFaceTracker.prx`, plus the 34
   audio plugins in `prx/` (Wwise effects, auro, izotope, mcdsp, sceaudio3d) and `sce_sys/about/right.sprx`.
4. **R-16:** no module imports any `sceKernelJit*` NID (avvJ3J0H0EY, MR221Mwo0Pc, YKT49TOLQWs) or `shm_open`/`shm_unlink`
   (P-15). The JIT aborts can stay as they are.
5. The 36 `__stack_chk_guard` misses in prx/ are one NID repeated by every audio plugin.

## Per library
### eboot.bin (shpc-PS5-Shipping)

| Library | Imported | Port (real) | Port (has NotImplemented path) | AnyPS5 only (real) | AnyPS5 only (has NotImplemented path) | Game-shipped module | Missing everywhere |
|---|---|---|---|---|---|---|---|
| libSceAcm | 6 | 0 | 0 | 6 | 0 | 0 | 0 |
| libSceAgc | 192 | 0 | 0 | 183 | 9 | 0 | 0 |
| libSceAgcDriver | 38 | 0 | 0 | 35 | 3 | 0 | 0 |
| libSceAjm | 20 | 0 | 0 | 20 | 0 | 0 | 0 |
| libSceAmpr | 60 | 0 | 0 | 60 | 0 | 0 | 0 |
| libSceAppContent | 4 | 0 | 0 | 4 | 0 | 0 | 0 |
| libSceAudioIn | 3 | 0 | 0 | 3 | 0 | 0 | 0 |
| libSceAudioOut | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceAudioOut2 | 18 | 0 | 0 | 16 | 2 | 0 | 0 |
| libSceAvPlayer | 22 | 0 | 0 | 22 | 0 | 0 | 0 |
| libSceCommonDialog | 2 | 0 | 0 | 2 | 0 | 0 | 0 |
| libSceCoredump | 3 | 0 | 0 | 2 | 1 | 0 | 0 |
| libSceErrorDialog | 4 | 0 | 0 | 4 | 0 | 0 | 0 |
| libSceGameLiveStreaming | 4 | 0 | 0 | 3 | 1 | 0 | 0 |
| libSceGameUpdate | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceHttp | 24 | 0 | 0 | 24 | 0 | 0 | 0 |
| libSceHttp2 | 2 | 0 | 0 | 2 | 0 | 0 | 0 |
| libSceIme | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceImeDialog | 6 | 0 | 0 | 6 | 0 | 0 | 0 |
| libSceJson2 | 23 | 0 | 0 | 23 | 0 | 0 | 0 |
| libSceMouse | 4 | 0 | 0 | 4 | 0 | 0 | 0 |
| libSceMsgDialog.native | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceNet | 24 | 0 | 0 | 24 | 0 | 0 | 0 |
| libSceNetCtl | 7 | 0 | 0 | 7 | 0 | 0 | 0 |
| libSceNgs2 | 15 | 0 | 0 | 15 | 0 | 0 | 0 |
| libSceNpAuth | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceNpCommerce | 7 | 0 | 0 | 7 | 0 | 0 | 0 |
| libSceNpCppWebApi | 942 | 0 | 0 | 0 | 0 | 942 | 0 |
| libSceNpEntitlementAccess | 6 | 0 | 0 | 6 | 0 | 0 | 0 |
| libSceNpGameIntent | 4 | 0 | 0 | 4 | 0 | 0 | 0 |
| libSceNpManager | 12 | 11 | 1 | 0 | 0 | 0 | 0 |
| libSceNpSessionSignaling | 8 | 0 | 0 | 8 | 0 | 0 | 0 |
| libSceNpTrophy2 | 9 | 0 | 0 | 9 | 0 | 0 | 0 |
| libSceNpUniversalDataSystem | 30 | 0 | 0 | 30 | 0 | 0 | 0 |
| libSceNpWebApi2 | 22 | 0 | 0 | 22 | 0 | 0 | 0 |
| libScePad | 13 | 0 | 0 | 13 | 0 | 0 | 0 |
| libScePlayGo | 10 | 0 | 0 | 10 | 0 | 0 | 0 |
| libScePlayerInvitationDialog | 4 | 0 | 0 | 4 | 0 | 0 | 0 |
| libScePosix | 66 | 46 | 0 | 20 | 0 | 0 | 0 |
| libSceRandom | 1 | 0 | 0 | 1 | 0 | 0 | 0 |
| libSceRtc | 7 | 0 | 0 | 7 | 0 | 0 | 0 |
| libSceSaveDataDialog.native | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceSaveData_native | 11 | 0 | 0 | 11 | 0 | 0 | 0 |
| libSceShare | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| libSceSsl | 3 | 0 | 0 | 3 | 0 | 0 | 0 |
| libSceSysmodule | 3 | 0 | 0 | 3 | 0 | 0 | 0 |
| libSceSystemService | 9 | 9 | 0 | 0 | 0 | 0 | 0 |
| libSceUserService | 7 | 7 | 0 | 0 | 0 | 0 | 0 |
| libSceVideoOut | 14 | 0 | 0 | 14 | 0 | 0 | 0 |
| libSceVoiceQoS | 12 | 0 | 0 | 2 | 10 | 0 | 0 |
| libSceWebBrowserDialog | 8 | 0 | 0 | 6 | 2 | 0 | 0 |
| libc | 225 | 6 | 0 | 214 | 1 | 4 | 0 |
| libkernel | 108 | 80 | 1 | 25 | 1 | 0 | 1 |
| **total** | **2057** | **159** | **2** | **919** | **30** | **946** | **1** |

### Game-shipped sce_module/*.prx (libc, NpCppWebApi, JobManager, Pfs, Face, FaceTracker)

| Library | Imported | Port (real) | Port (has NotImplemented path) | AnyPS5 only (real) | AnyPS5 only (has NotImplemented path) | Game-shipped module | Missing everywhere |
|---|---|---|---|---|---|---|---|
| libSceAgc | 68 | 0 | 0 | 65 | 3 | 0 | 0 |
| libSceAgcDriver | 19 | 0 | 0 | 16 | 3 | 0 | 0 |
| libSceFace | 17 | 0 | 0 | 0 | 0 | 17 | 0 |
| libSceHttp | 1 | 0 | 0 | 1 | 0 | 0 | 0 |
| libSceJson2 | 37 | 0 | 0 | 37 | 0 | 0 | 0 |
| libSceLibcInternal | 71 | 6 | 0 | 65 | 0 | 0 | 0 |
| libSceLibcInternalExt | 3 | 0 | 0 | 3 | 0 | 0 | 0 |
| libSceNpWebApi2 | 8 | 0 | 0 | 8 | 0 | 0 | 0 |
| libScePosix | 2 | 0 | 0 | 2 | 0 | 0 | 0 |
| libSceRazorCpu | 3 | 0 | 0 | 3 | 0 | 0 | 0 |
| libSceRtc | 2 | 0 | 0 | 2 | 0 | 0 | 0 |
| libSceSysmodule | 1 | 0 | 0 | 1 | 0 | 0 | 0 |
| libkernel | 170 | 136 | 2 | 24 | 2 | 0 | 6 |
| ulobjmgr | 2 | 0 | 0 | 2 | 0 | 0 | 0 |
| **total** | **404** | **142** | **2** | **229** | **8** | **17** | **6** |

### Game prx/ (Wwise plugins, auro, izotope, mcdsp, sceaudio3d) + sce_sys/about/right.sprx

| Library | Imported | Port (real) | Port (has NotImplemented path) | AnyPS5 only (real) | AnyPS5 only (has NotImplemented path) | Game-shipped module | Missing everywhere |
|---|---|---|---|---|---|---|---|
| libSceAcm | 4 | 0 | 0 | 4 | 0 | 0 | 0 |
| libSceAjmWVorbis | 2 | 0 | 0 | 0 | 2 | 0 | 0 |
| libSceAudioOut2 | 17 | 0 | 0 | 15 | 2 | 0 | 0 |
| libScePad | 1 | 0 | 0 | 1 | 0 | 0 | 0 |
| libSceUserService | 1 | 1 | 0 | 0 | 0 | 0 | 0 |
| libc | 325 | 0 | 0 | 289 | 0 | 36 | 0 |
| libkernel | 66 | 8 | 0 | 29 | 0 | 0 | 29 |
| **total** | **416** | **9** | **0** | **338** | **4** | **36** | **29** |

## Every import that hits a NotImplemented path or is missing
| Class | Library | NID | Name | Imported by |
|---|---|---|---|---|
| AnyPS5, has NotImplemented path | libSceAgc | `0o3VDdtA6nM` | sceAgcDcbSetIndexIndirectArgs | eboot.bin |
| AnyPS5, has NotImplemented path | libSceAgc | `AAeX-U5-P3M` | sceAgcGetDefaultCxStateFlat | eboot.bin, libSceJobManager.prx |
| AnyPS5, has NotImplemented path | libSceAgc | `AFIh8SQkYlQ` | sceAgcDcbSetIndexIndirectArgsGetSize | eboot.bin |
| AnyPS5, has NotImplemented path | libSceAgc | `FneFypEDRgY` | sceAgcDcbSetWorkloadStreamInactive | eboot.bin |
| AnyPS5, has NotImplemented path | libSceAgc | `P1CugZ99Uzc` | sceAgcDcbEndOcclusionQueryGetSize | eboot.bin |
| AnyPS5, has NotImplemented path | libSceAgc | `ebixW91gpPw` | sceAgcAcbSetFlip | eboot.bin, libSceJobManager.prx |
| AnyPS5, has NotImplemented path | libSceAgc | `k0E7vkgqAuE` | sceAgcUpdateInterpolantMapping_0100 | eboot.bin, libSceJobManager.prx |
| AnyPS5, has NotImplemented path | libSceAgc | `ms1xVoZ-Vwc` | sceAgcDcbBeginOcclusionQueryGetSize | eboot.bin |
| AnyPS5, has NotImplemented path | libSceAgc | `zARR5aCmkoY` | sceAgcDcbAtomicGds_0900 | eboot.bin |
| AnyPS5, has NotImplemented path | libSceAgcDriver | `FOwvmNlFLjM` | sceAgcDriverRequestCaptureStop | eboot.bin, libSceJobManager.prx |
| AnyPS5, has NotImplemented path | libSceAgcDriver | `SAfhzJPcjuk` | sceAgcDriverRequestCaptureStart | eboot.bin, libSceJobManager.prx |
| AnyPS5, has NotImplemented path | libSceAgcDriver | `Xq5WmbwPTnQ` | sceAgcDriverTriggerCapture | eboot.bin, libSceJobManager.prx |
| AnyPS5, has NotImplemented path | libSceAjmWVorbis | `Z4HDpe1ZEa4` | sceAjmDecWVorbisCreateHeaderPacket | akvorbishwaccelerator.prx |
| AnyPS5, has NotImplemented path | libSceAjmWVorbis | `oXShHcqMcX0` | sceAjmDecWVorbisCreateSetupPacket | akvorbishwaccelerator.prx |
| AnyPS5, has NotImplemented path | libSceAudioOut2 | `XHl38ZNknbs` | sceAudioOut2MasteringInit | eboot.bin, masteringsuite.prx |
| AnyPS5, has NotImplemented path | libSceAudioOut2 | `v8iOE+j8a5o` | sceAudioOut2MasteringSetParam | eboot.bin, masteringsuite.prx |
| AnyPS5, has NotImplemented path | libSceCoredump | `Uxqkdta7wEg` | sceCoredumpSetUserDataType | eboot.bin |
| AnyPS5, has NotImplemented path | libSceGameLiveStreaming | `OIIm19xu+NM` | sceGameLiveStreamingGetProgramInfo | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `F7wS7FbfumQ` | sceVoiceQoSSetLocalEndpointAttribute | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `H4zqFaDhHW4` | sceVoiceQoSDeleteRemoteEndpoint | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `PWokFqab5q4` | sceVoiceQoSReadPacket | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `SpxLratrO1Q` | sceVoiceQoSWritePacket | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `eZu2RP0Ma3w` | sceVoiceQoSGetLocalEndpointAttribute | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `iqQQW2cBmWU` | sceVoiceQoSCreateRemoteEndpoint | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `j9Xt85krooc` | sceVoiceQoSDisconnect | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `kE0kdvcHTiY` | sceVoiceQoSDeleteLocalEndpoint | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `kLU6hhXsa2A` | sceVoiceQoSConnect | eboot.bin |
| AnyPS5, has NotImplemented path | libSceVoiceQoS | `lvNClhNHzxI` | sceVoiceQoSCreateLocalEndpoint | eboot.bin |
| AnyPS5, has NotImplemented path | libSceWebBrowserDialog | `Cya+jvTtPqg` | sceWebBrowserDialogResetCookie | eboot.bin |
| AnyPS5, has NotImplemented path | libSceWebBrowserDialog | `O7dIZQrwVFY` | sceWebBrowserDialogOpenForPredeterminedContent | eboot.bin |
| AnyPS5, has NotImplemented path | libc | `np6xXcXEnXE` | _Thrd_id_nid_postfix | eboot.bin |
| AnyPS5, has NotImplemented path | libkernel | `vNe1w4diLCs` | __tls_get_addr_nid_postfix | eboot.bin, libSceJobManager.prx, libc.prx |
| missing everywhere | libkernel | `f7uOxY9mM1U` | __stack_chk_guard (data) | akaudioinput.prx, akcompressor.prx, akconvolutionreverb.prx +33 more |
| our port, has NotImplemented path | libSceNpManager | `VgYczPGB5ss` | sceNpGetUserIdByAccountId | eboot.bin |
| our port, has NotImplemented path | libkernel | `3kg7rT0NQIs` | scePthreadExit | eboot.bin, libc.prx |
| our port, has NotImplemented path | libkernel | `kbw4UHHSYy0` | __pthread_cxa_finalize_nid_postfix | libc.prx |

Lists: per-NID rows in `mac/coverage.json` (`rows`: module, library, NID, class, implementing function); misses in
`mac/missing_nids.txt`. Names of the missing NIDs were resolved with AnyPS5 `tools/nid_names.py`'s public NID database
(zecoxao/sce_symbols aerolib.csv @2883963).
