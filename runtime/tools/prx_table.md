| Library | LOC | Exports | NotImplemented | Host dependencies | x86 assumptions | Varargs | Effort | Needed | Notes |
|---|---:|---:|---:|---|---|---|---|---|---|
| libSceAgcDriver | 61534 | 53 | 6 | Win32, Linux-only, VM, threads, locks, SDL2, Vulkan, FS, sockets, time, TLS, dlopen, zlib/png/jpeg/FreeType | SSE/AVX intrin(9) | varargs | XL | SH | Vulkan backend (1700+ lines of vk*), memfd host import, SYS_gettid; PM4 parsing/registry is portable |
| libkernel | 22992 | 617 | 58 | Win32, Linux-only, VM, futex/WaitOnAddress, threads, locks, FS, sockets, time, TLS, signals/unwind, dlopen | asm(4), SSE/AVX intrin(3), rdtsc(5), cpuid(10), fs/gs(3), x86 regs/ctx(117) | varargs | L | SH | x86 asm (UserContext, SignalSets, Exception), rdtsc, cpuid/xgetbv, ucontext REG_RIP, memfd/MAP_FIXED_NOREPLACE, eventfd, inotify, sem_init/sem_timedwait, pthread_spin, pthread_mutex_timedlock, pthread_getattr_np, sendfile, MSG_NOSIGNAL |
| libc | 17316 | 758 | 14 | Win32, Linux-only, VM, threads, locks, FS, sockets, time, TLS, signals/unwind, dlopen | asm(32), SSE/AVX intrin(2), x86 regs/ctx(94) | varargs | L | SH | setjmp/longjmp + RegisterContext asm, x87/MXCSR env (fnstenv/_mm_getcsr), Itanium C++ EH bridge (__cxa_*, _Unwind_*), userfaultfd write watch (has macOS mprotect path), mremap, malloc_usable_size, dl_iterate_phdr (has macOS GuestImages.cpp) |
| libSceAgc | 6855 | 229 | 21 | locks | - |  | S | SH | pure command-buffer packing; portable C++ |
| libSceVideoOut | 3254 | 46 | 2 | Win32, threads, locks, SDL2, Vulkan, FS, time, zlib/png/jpeg/FreeType | - | varargs | L | SH | SDL2 window + Vulkan swapchain -> CAMetalLayer present; flip/vblank timing |
| libSceAjm.native | 1762 | 35 | 18 | locks, FFmpeg | - | varargs | M | SH | FFmpeg (Opus) + LibAtrac9: rebuild for arm64 |
| libSceAudioOut | 1750 | 49 | 13 | locks, SDL2, audio, time | - | varargs | M | SH | SDL2 audio (works on CoreAudio); AudioOut2 is what Wwise uses in SH |
| libScePad | 1127 | 43 | 18 | locks, SDL2, FS, time | - |  | S | SH | SDL2 game controller; portable |
| libSceLibcInternal | 976 | 37 | 2 | Win32, FS, TLS, dlopen | x86 regs/ctx(3) | varargs | M | SH | makecontext/swapcontext for guest (x86 register file), varargs |
| libSceSysmodule | 508 | 9 | 0 | Win32, locks | - |  | S | SH | module table; load requests for game PRX (Wwise plugins) |
| libSceSystemService | 409 | 26 | 7 | Win32, FS | - |  | S | SH |  |
| libSceNpManager | 252 | 34 | 4 | locks | - |  | S | SH | Kyty saw Np* imports for SH |
| libSceNpWebApi2 | 207 | 29 | 2 | locks | - |  | S | SH | SH also imports NpCppWebApi (942 NIDs unresolved under Kyty), which AnyPS5 has no module for |
| libSceVoiceQoS | 98 | 14 | 12 | locks | - |  | S | SH | imported by SH (voice chat), stubs suffice |
| libSceWebBrowserDialog | 84 | 10 | 3 | - | - |  | S | SH | imported by SH |
| libSceAjm | 10 | 0 | 0 | - | - |  | alias | SH | imports bound to libSceAjm.native sources |
| libSceAvPlayer | 1835 | 31 | 1 | threads, locks, FFmpeg, FS, time | - |  | M | UE | FFmpeg demux/decode (UE media / movies) |
| libSceNet | 1557 | 53 | 2 | Win32, locks, sockets, time, TLS | - |  | M | UE | BSD sockets + MSG_NOSIGNAL (-> SO_NOSIGPIPE) |
| libSceSaveData | 1518 | 13 | 0 | Win32, locks, FS, time | - | varargs | M | UE | std::filesystem paths; mount/overlay semantics |
| libSceAmpr | 1071 | 156 | 8 | Win32, futex/WaitOnAddress, threads, FS | - |  | M | UE | APR/AMM command buffers: UE5 PS5 file I/O path; WaitOnAddress semantics |
| libSceSaveData.native | 984 | 30 | 2 | locks, FS, time | - | varargs | S | UE |  |
| libSceVideodec2 | 677 | 12 | 0 | locks, FFmpeg | - |  | M | UE | FFmpeg |
| libkernel_sys | 676 | 22 | 4 | Win32, FS | - | varargs | M | UE | FS-heavy helpers; path mapping |
| libSceAudiodec | 591 | 6 | 1 | locks, FFmpeg, FS | - |  | M | UE | FFmpeg |
| libSceFiber | 557 | 13 | 0 | Win32, VM, TLS | asm(4), SSE/AVX intrin(2), x86 regs/ctx(45) |  | L | UE | x86 stack-switch asm saving xmm6-15/MXCSR/x87 CW; MAP_NORESERVE stacks; must switch guest rsp AND host sp |
| libSceRtc | 547 | 34 | 0 | time | - |  | S | UE |  |
| libSceNpUniversalDataSystem | 443 | 41 | 0 | - | - |  | S | UE |  |
| libSceNpTrophy2 | 418 | 18 | 1 | - | - |  | S | UE |  |
| libScePlayGo | 240 | 18 | 0 | FS | - |  | S | UE |  |
| libSceNetCtl | 211 | 13 | 0 | Win32, locks, FS, sockets | - |  | M | UE | getifaddrs; Win32 branch |
| libSceUserService | 207 | 21 | 0 | - | - |  | S | UE |  |
| libSceNpEntitlementAccess | 194 | 21 | 0 | Win32, FS | - |  | S | UE | has __APPLE__ branch already |
| libSceAppContent | 191 | 15 | 1 | locks, FS | - |  | S | UE |  |
| libSceMsgDialog | 173 | 10 | 0 | Win32, locks, time | - |  | S | UE |  |
| libSceSaveDataDialog.native | 171 | 10 | 0 | - | - |  | S | UE |  |
| libSceErrorDialog | 95 | 6 | 0 | Win32, locks | - |  | S | UE |  |
| libSceMsgDialog.native | 90 | 10 | 0 | - | - |  | S | UE |  |
| libSceSaveDataDialog | 67 | 8 | 0 | - | - |  | S | UE |  |
| libSceRazorCpu | 66 | 11 | 0 | - | - |  | S | UE | UE profiler markers; no-op is fine |
| libSceGameLiveStreaming | 43 | 4 | 1 | - | - |  | S | UE |  |
| libSceCommonDialog | 30 | 2 | 0 | - | - |  | S | UE |  |
| libSceRandom | 22 | 1 | 0 | - | - |  | S | UE |  |
| libSceAudiodec.native | 0 | 0 | 0 | - | - |  | alias | UE |  |
| libSceAvPlayer.native | 0 | 0 | 0 | - | - |  | alias | UE |  |
| libSceFont | 5409 | 195 | 75 | Win32, locks, FS, zlib/png/jpeg/FreeType | - |  | S | opt |  |
| libSceNgs2.native | 3517 | 38 | 3 | locks, FS | - |  | S | opt |  |
| libSceHttp | 1040 | 63 | 1 | Win32, locks, time | - |  | M | opt | Win32 branch; no real transport on POSIX yet |
| libSceJson2 | 930 | 116 | 11 | locks, FS | - | varargs | S | opt |  |
| libSceFontFt | 902 | 42 | 19 | zlib/png/jpeg/FreeType | - |  | S | opt |  |
| libSceUlt | 689 | 41 | 0 | locks | - | varargs | M | opt | user-level threads on std::mutex/condvar |
| libSceJobManager | 594 | 31 | 4 | locks | - |  | S | opt |  |
| libSceSsl | 564 | 28 | 16 | locks, TLS, mbedTLS | - |  | S | opt |  |
| libSceIme | 461 | 14 | 2 | locks | - |  | S | opt |  |
| libSceHttp2 | 409 | 43 | 9 | locks | - |  | S | opt |  |
| libSceAudioPropagation | 407 | 23 | 1 | locks | - |  | S | opt |  |
| libSceKeyboard | 297 | 6 | 1 | locks | - |  | S | opt |  |
| libSceVoice | 243 | 22 | 5 | locks | - |  | S | opt |  |
| libSceAudio3d | 231 | 13 | 0 | locks, time | - |  | S | opt |  |
| libSceMouse | 210 | 5 | 1 | locks | - |  | S | opt |  |
| libSceAudioIn | 207 | 8 | 4 | locks, SDL2, audio, time | - |  | M | opt | SDL2 capture |
| libScePsml_debug | 170 | 30 | 27 | - | - |  | S | opt |  |
| libSceHmd2 | 164 | 30 | 29 | - | - |  | S | opt |  |
| libScePlayerInvitationDialog | 140 | 7 | 0 | locks | - |  | S | opt |  |
| libSceHmd | 139 | 9 | 0 | - | - |  | S | opt |  |
| libSceNpAuth | 139 | 10 | 0 | locks | - |  | S | opt |  |
| libSceShare | 131 | 17 | 0 | - | - |  | S | opt |  |
| libSceNpSessionSignaling | 102 | 17 | 4 | - | - |  | S | opt |  |
| libSceZlib | 100 | 5 | 0 | locks, zlib/png/jpeg/FreeType | - |  | S | opt |  |
| libSceImeDialog | 97 | 8 | 0 | - | - |  | S | opt |  |
| libSceContentExport | 94 | 10 | 3 | locks | - |  | S | opt |  |
| libSceNpCommerce | 87 | 11 | 1 | - | - |  | S | opt |  |
| libScePlayGoDialog | 81 | 7 | 0 | - | - |  | S | opt |  |
| libSceNetCtlApDialog | 78 | 7 | 0 | - | - |  | S | opt |  |
| libSceSigninDialog | 76 | 7 | 0 | - | - |  | S | opt |  |
| libSceLoginDialog | 70 | 7 | 0 | - | - |  | S | opt |  |
| libSceNpAuthAuthorizedAppDialog | 70 | 7 | 0 | - | - |  | S | opt |  |
| libSceVoiceChat | 68 | 8 | 0 | locks | - |  | S | opt |  |
| libSceVrSetupDialog | 66 | 6 | 0 | - | - |  | S | opt |  |
| libSceVrTracker2 | 58 | 10 | 10 | - | - |  | S | opt |  |
| libSceNpGameIntent | 49 | 4 | 0 | - | - |  | S | opt |  |
| libSceNpUtility | 40 | 5 | 0 | - | - |  | S | opt |  |
| libSceNpPartner001 | 24 | 2 | 0 | - | - |  | S | opt |  |
| libScePlayerSelectionDialog | 12 | 1 | 0 | - | - |  | S | opt |  |
| libSceUsbStorageDialog | 10 | 0 | 0 | - | - |  | dummy | opt |  |
| libSceNgs2 | 0 | 0 | 0 | - | - |  | alias | opt | SH mixes in Wwise; Ngs2 is for titles using Sony's mixer |
| libScePsml | 0 | 0 | 0 | - | - |  | alias | opt |  |
| libScePosixForWebKit | 691 | 15 | 0 | Win32, sockets, TLS | - |  | M | no |  |
| libSceUsbd | 537 | 40 | 0 | locks, time, libusb | - |  | M | no |  |
| libSceVdecsw | 389 | 23 | 0 | locks | - |  | S | no |  |
| libSceRudp | 289 | 24 | 4 | locks | - |  | S | no |  |
| libSceJpegEnc | 218 | 4 | 0 | zlib/png/jpeg/FreeType | - |  | M | no |  |
| libScePngDec | 189 | 5 | 0 | zlib/png/jpeg/FreeType | - |  | M | no |  |
| libSceCesCs | 160 | 7 | 1 | - | - |  | S | no |  |
| libSceJpegDec | 160 | 5 | 0 | zlib/png/jpeg/FreeType | - |  | M | no |  |
| libSceSystemGesture | 157 | 22 | 3 | - | - |  | S | no |  |
| libSceOpusDec | 145 | 6 | 0 | locks, FFmpeg | - |  | M | no |  |
| libSceContentSearch | 144 | 11 | 0 | - | - |  | S | no |  |
| libScePngEnc | 137 | 4 | 0 | zlib/png/jpeg/FreeType | - |  | M | no |  |
| libSceShare.native | 88 | 13 | 4 | - | - |  | S | no |  |
| libSceVideoRecordingP | 79 | 9 | 7 | locks | - |  | S | no |  |
| libSceCdlgG2P | 70 | 7 | 0 | - | - |  | S | no |  |
| libSceAcm | 69 | 9 | 1 | - | - |  | S | no |  |
| libSceGameUpdate | 69 | 7 | 1 | - | - |  | S | no |  |
| libSceCdlgPlayerReview | 67 | 7 | 0 | - | - |  | S | no |  |
| libSceProprietaryVoiceChatHelperPrx | 62 | 4 | 1 | locks | - |  | S | no |  |
| libSceBluetoothHid | 52 | 8 | 3 | - | - |  | S | no |  |
| libSceConvertKeycode | 52 | 4 | 1 | - | - |  | S | no |  |
| libSceTextToSpeech2 | 47 | 8 | 0 | - | - |  | S | no |  |
| libSceContentDelete | 38 | 4 | 2 | - | - |  | S | no |  |
| libSceMbus | 37 | 4 | 0 | - | - |  | S | no |  |
| libSceOpusCeltDec | 36 | 6 | 6 | - | - |  | S | no |  |
| libSceSharePlay | 34 | 4 | 0 | - | - |  | S | no |  |
| libSceRemoteplay | 28 | 3 | 0 | - | - |  | S | no |  |
| ulobjmgr | 26 | 2 | 0 | - | - |  | S | no |  |
| libSceDbgThreadSanitizer | 14 | 2 | 2 | - | - |  | S | no |  |
| libSceAgcVsh | 10 | 0 | 0 | - | - |  | dummy | no |  |
| libSceAjmi | 10 | 0 | 0 | - | - |  | dummy | no |  |
| libSceAudio | 10 | 0 | 0 | - | - |  | dummy | no |  |
| libSceUsbStorage | 10 | 0 | 0 | - | - |  | dummy | no |  |
| libSceXml | 10 | 0 | 0 | - | - |  | dummy | no |  |
| libkernel_web | 10 | 0 | 0 | - | - |  | dummy | no |  |
| libSceImeBackend | 2 | 0 | 0 | - | - |  | dummy | no |  |
| libSceCesCs-module | 0 | 0 | 0 | - | - |  | alias | no |  |
| libSceFont-module | 0 | 0 | 0 | - | - |  | alias | no |  |
| libSceFont.native | 0 | 0 | 0 | - | - |  | alias | no |  |
| libSceFontFt-module | 0 | 0 | 0 | - | - |  | alias | no |  |

Effort totals: S 83, M 21, L 4, XL 1, alias 9, dummy 8; 126 directories.
