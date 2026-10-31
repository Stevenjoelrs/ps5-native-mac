# Game import coverage against runtime/prx (generated)

Generated 2026-10-15 00:19 IST by `ldr-import-report --imports-json mac/imports.json --manifest prx_manifest.tsv --format md` (cmake target `game_import_coverage`); manifest from `tools/ldr/prx_manifest.py` over runtime/prx at 0e2030f (683 exports). Classification = ps5link's: game-shipped guest module by (library, NID) first, loader built-ins, runtime/prx export, else MISSING. A snapshot: regenerate after prx-port changes.

### eboot.bin

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAcm | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libSceAgc | 192 | 0 | 0 | 0 | 0 | 0 | 192 |
| libSceAgcDriver | 38 | 0 | 0 | 0 | 0 | 0 | 38 |
| libSceAjm | 20 | 0 | 0 | 0 | 0 | 0 | 20 |
| libSceAmpr | 60 | 0 | 0 | 0 | 0 | 0 | 60 |
| libSceAppContent | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceAudioIn | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceAudioOut | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceAudioOut2 | 18 | 0 | 0 | 0 | 0 | 0 | 18 |
| libSceAvPlayer | 22 | 0 | 0 | 0 | 0 | 0 | 22 |
| libSceCommonDialog | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libSceCoredump | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceErrorDialog | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceGameLiveStreaming | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceGameUpdate | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceHttp | 24 | 0 | 0 | 0 | 0 | 0 | 24 |
| libSceHttp2 | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libSceIme | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceImeDialog | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libSceJson2 | 23 | 0 | 0 | 0 | 0 | 0 | 23 |
| libSceMouse | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceMsgDialog.native | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceNet | 24 | 0 | 0 | 0 | 0 | 0 | 24 |
| libSceNetCtl | 7 | 0 | 0 | 0 | 0 | 0 | 7 |
| libSceNgs2 | 15 | 0 | 0 | 0 | 0 | 0 | 15 |
| libSceNpAuth | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceNpCommerce | 7 | 0 | 0 | 0 | 0 | 0 | 7 |
| libSceNpCppWebApi | 942 | 0 | 0 | 0 | 0 | 942 | 0 |
| libSceNpEntitlementAccess | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libSceNpGameIntent | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceNpManager | 12 | 12 | 0 | 0 | 0 | 0 | 0 |
| libSceNpSessionSignaling | 8 | 0 | 0 | 0 | 0 | 0 | 8 |
| libSceNpTrophy2 | 9 | 0 | 0 | 0 | 0 | 0 | 9 |
| libSceNpUniversalDataSystem | 30 | 0 | 0 | 0 | 0 | 0 | 30 |
| libSceNpWebApi2 | 22 | 0 | 0 | 0 | 0 | 0 | 22 |
| libScePad | 13 | 0 | 0 | 0 | 0 | 0 | 13 |
| libScePlayGo | 10 | 0 | 0 | 0 | 0 | 0 | 10 |
| libScePlayerInvitationDialog | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libScePosix | 66 | 45 | 0 | 1 | 0 | 0 | 20 |
| libSceRandom | 1 | 0 | 0 | 0 | 0 | 0 | 1 |
| libSceRtc | 7 | 0 | 0 | 0 | 0 | 0 | 7 |
| libSceSaveDataDialog.native | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceSaveData_native | 11 | 0 | 0 | 0 | 0 | 0 | 11 |
| libSceShare | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceSsl | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceSysmodule | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceSystemService | 9 | 9 | 0 | 0 | 0 | 0 | 0 |
| libSceUserService | 7 | 7 | 0 | 0 | 0 | 0 | 0 |
| libSceVideoOut | 14 | 14 | 0 | 0 | 0 | 0 | 0 |
| libSceVoiceQoS | 12 | 0 | 0 | 0 | 0 | 0 | 12 |
| libSceWebBrowserDialog | 8 | 0 | 0 | 0 | 0 | 0 | 8 |
| libc | 225 | 0 | 0 | 0 | 0 | 225 | 0 |
| libkernel | 108 | 84 | 0 | 0 | 0 | 0 | 24 |

### prx/akaudioinput.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 4 | 0 | 0 | 0 | 0 | 4 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akcompressor.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 6 | 0 | 0 | 0 | 0 | 6 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akconvolutionreverb.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAcm | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libc | 8 | 0 | 0 | 0 | 0 | 8 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akdelay.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 6 | 0 | 0 | 0 | 0 | 6 | 0 |

### prx/akexpander.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 6 | 0 | 0 | 0 | 0 | 6 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akflanger.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 10 | 0 | 0 | 0 | 0 | 10 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akgain.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 4 | 0 | 0 | 0 | 0 | 4 | 0 |

### prx/akguitardistortion.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 10 | 0 | 0 | 0 | 0 | 10 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akharmonizer.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 12 | 0 | 0 | 0 | 0 | 12 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akimpacter.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 13 | 0 | 0 | 0 | 0 | 13 | 0 |
| libkernel | 8 | 8 | 0 | 0 | 0 | 0 | 0 |

### prx/akmatrixreverb.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 9 | 0 | 0 | 0 | 0 | 9 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akmotion.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAudioOut2 | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libScePad | 1 | 0 | 0 | 0 | 0 | 0 | 1 |
| libSceUserService | 1 | 1 | 0 | 0 | 0 | 0 | 0 |
| libc | 6 | 0 | 0 | 0 | 0 | 6 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akparametriceq.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 9 | 0 | 0 | 0 | 0 | 9 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akpeaklimiter.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 6 | 0 | 0 | 0 | 0 | 6 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akpitchshifter.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 9 | 0 | 0 | 0 | 0 | 9 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akrecorder.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 8 | 0 | 0 | 0 | 0 | 8 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akreflect.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 16 | 0 | 0 | 0 | 0 | 16 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akroomverb.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 12 | 0 | 0 | 0 | 0 | 12 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/aksilencegenerator.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 4 | 0 | 0 | 0 | 0 | 4 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/aksinetone.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 4 | 0 | 0 | 0 | 0 | 4 | 0 |

### prx/aksoundseedair.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 15 | 0 | 0 | 0 | 0 | 15 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/aksoundseedgrain.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 12 | 0 | 0 | 0 | 0 | 12 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/aksoundseedimpact.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 10 | 0 | 0 | 0 | 0 | 10 | 0 |

### prx/akstereodelay.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 11 | 0 | 0 | 0 | 0 | 11 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/aksynthone.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 9 | 0 | 0 | 0 | 0 | 9 | 0 |

### prx/aktimestretch.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 8 | 0 | 0 | 0 | 0 | 8 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/aktonegen.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 6 | 0 | 0 | 0 | 0 | 6 | 0 |

### prx/aktremolo.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 9 | 0 | 0 | 0 | 0 | 9 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/akvorbishwaccelerator.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAjmWVorbis | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libc | 2 | 0 | 0 | 0 | 0 | 2 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/auro.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 23 | 0 | 0 | 0 | 0 | 23 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/izotope.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 30 | 0 | 0 | 0 | 0 | 30 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/masteringsuite.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAudioOut2 | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libc | 10 | 0 | 0 | 0 | 0 | 10 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/mcdsp.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libc | 11 | 0 | 0 | 0 | 0 | 11 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### prx/sceaudio3d.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAudioOut2 | 7 | 0 | 0 | 0 | 0 | 0 | 7 |
| libc | 7 | 0 | 0 | 0 | 0 | 7 | 0 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### sce_module/libSceFace.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceLibcInternal | 18 | 0 | 0 | 0 | 0 | 0 | 18 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### sce_module/libSceFaceTracker.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceFace | 17 | 0 | 0 | 0 | 0 | 17 | 0 |
| libSceLibcInternal | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libScePosix | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### sce_module/libSceJobManager.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAgc | 68 | 0 | 0 | 0 | 0 | 0 | 68 |
| libSceAgcDriver | 19 | 0 | 0 | 0 | 0 | 0 | 19 |
| libSceLibcInternal | 11 | 0 | 0 | 0 | 0 | 0 | 11 |
| libSceRazorCpu | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libkernel | 41 | 41 | 0 | 0 | 0 | 0 | 0 |
| ulobjmgr | 2 | 0 | 0 | 0 | 0 | 0 | 2 |

### sce_module/libSceNpCppWebApi.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceHttp | 1 | 0 | 0 | 0 | 0 | 0 | 1 |
| libSceJson2 | 37 | 0 | 0 | 0 | 0 | 0 | 37 |
| libSceLibcInternal | 23 | 8 | 0 | 0 | 0 | 0 | 15 |
| libSceNpWebApi2 | 8 | 0 | 0 | 0 | 0 | 0 | 8 |
| libSceRtc | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libkernel | 24 | 24 | 0 | 0 | 0 | 0 | 0 |

### sce_module/libScePfs.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceLibcInternal | 13 | 0 | 0 | 0 | 0 | 0 | 13 |
| libkernel | 2 | 2 | 0 | 0 | 0 | 0 | 0 |

### sce_module/libc.prx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceLibcInternalExt | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceSysmodule | 1 | 0 | 0 | 0 | 0 | 0 | 1 |
| libkernel | 99 | 80 | 0 | 1 | 0 | 0 | 18 |

### sce_sys/about/right.sprx

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libkernel | 4 | 4 | 0 | 0 | 0 | 0 | 0 |

### all modules

| library | imports | host | host-partial | host-needs-R4 | host-abort | guest | MISSING |
|---|---|---|---|---|---|---|---|
| libSceAcm | 10 | 0 | 0 | 0 | 0 | 0 | 10 |
| libSceAgc | 260 | 0 | 0 | 0 | 0 | 0 | 260 |
| libSceAgcDriver | 57 | 0 | 0 | 0 | 0 | 0 | 57 |
| libSceAjm | 20 | 0 | 0 | 0 | 0 | 0 | 20 |
| libSceAjmWVorbis | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libSceAmpr | 60 | 0 | 0 | 0 | 0 | 0 | 60 |
| libSceAppContent | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceAudioIn | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceAudioOut | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceAudioOut2 | 35 | 0 | 0 | 0 | 0 | 0 | 35 |
| libSceAvPlayer | 22 | 0 | 0 | 0 | 0 | 0 | 22 |
| libSceCommonDialog | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libSceCoredump | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceErrorDialog | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceFace | 17 | 0 | 0 | 0 | 0 | 17 | 0 |
| libSceGameLiveStreaming | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceGameUpdate | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceHttp | 25 | 0 | 0 | 0 | 0 | 0 | 25 |
| libSceHttp2 | 2 | 0 | 0 | 0 | 0 | 0 | 2 |
| libSceIme | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceImeDialog | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libSceJson2 | 60 | 0 | 0 | 0 | 0 | 0 | 60 |
| libSceLibcInternal | 71 | 8 | 0 | 0 | 0 | 0 | 63 |
| libSceLibcInternalExt | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceMouse | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceMsgDialog.native | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceNet | 24 | 0 | 0 | 0 | 0 | 0 | 24 |
| libSceNetCtl | 7 | 0 | 0 | 0 | 0 | 0 | 7 |
| libSceNgs2 | 15 | 0 | 0 | 0 | 0 | 0 | 15 |
| libSceNpAuth | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceNpCommerce | 7 | 0 | 0 | 0 | 0 | 0 | 7 |
| libSceNpCppWebApi | 942 | 0 | 0 | 0 | 0 | 942 | 0 |
| libSceNpEntitlementAccess | 6 | 0 | 0 | 0 | 0 | 0 | 6 |
| libSceNpGameIntent | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceNpManager | 12 | 12 | 0 | 0 | 0 | 0 | 0 |
| libSceNpSessionSignaling | 8 | 0 | 0 | 0 | 0 | 0 | 8 |
| libSceNpTrophy2 | 9 | 0 | 0 | 0 | 0 | 0 | 9 |
| libSceNpUniversalDataSystem | 30 | 0 | 0 | 0 | 0 | 0 | 30 |
| libSceNpWebApi2 | 30 | 0 | 0 | 0 | 0 | 0 | 30 |
| libScePad | 14 | 0 | 0 | 0 | 0 | 0 | 14 |
| libScePlayGo | 10 | 0 | 0 | 0 | 0 | 0 | 10 |
| libScePlayerInvitationDialog | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libScePosix | 68 | 45 | 0 | 1 | 0 | 0 | 22 |
| libSceRandom | 1 | 0 | 0 | 0 | 0 | 0 | 1 |
| libSceRazorCpu | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceRtc | 9 | 0 | 0 | 0 | 0 | 0 | 9 |
| libSceSaveDataDialog.native | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceSaveData_native | 11 | 0 | 0 | 0 | 0 | 0 | 11 |
| libSceShare | 5 | 0 | 0 | 0 | 0 | 0 | 5 |
| libSceSsl | 3 | 0 | 0 | 0 | 0 | 0 | 3 |
| libSceSysmodule | 4 | 0 | 0 | 0 | 0 | 0 | 4 |
| libSceSystemService | 9 | 9 | 0 | 0 | 0 | 0 | 0 |
| libSceUserService | 8 | 8 | 0 | 0 | 0 | 0 | 0 |
| libSceVideoOut | 14 | 14 | 0 | 0 | 0 | 0 | 0 |
| libSceVoiceQoS | 12 | 0 | 0 | 0 | 0 | 0 | 12 |
| libSceWebBrowserDialog | 8 | 0 | 0 | 0 | 0 | 0 | 8 |
| libc | 550 | 0 | 0 | 0 | 0 | 550 | 0 |
| libkernel | 344 | 301 | 0 | 1 | 0 | 0 | 42 |
| ulobjmgr | 2 | 0 | 0 | 0 | 0 | 0 | 2 |

total: 42 modules, 2877 imports, host 397, host-partial 0, host-needs-R4 2, host-abort 0, guest 1509, MISSING 969 (814 distinct MISSING library/NID pairs)
