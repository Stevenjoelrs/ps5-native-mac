
## 5. Unreal Engine critical path and port order

The libraries an Unreal title touches before its first frame, in the order we port them. Each depends on
the platform layer started in `runtime/platform/` (this repo) and on the ABI bridge.

| # | Library | Why UE needs it | Main work | Effort |
|---|---|---|---|---|
| 1 | platform layer (`runtime/platform`) | everything | VM with fixed guest placement + aliasing, threads, futex, locks, clocks — **started, §6** | L |
| 2 | libkernel | memory (direct/flexible/pool), pthreads, sync, equeue, files, time, modules, exceptions | replace `#else` (=Linux) branches with `platform::`; rewrite UserContext/Signals/Exception against the guest context; TSC via `platform::ReadCycleCounter` | L |
| 3 | libc + libSceLibcInternal | CRT, malloc/mspace, stdio, C++ EH, setjmp, TLS dtor registration | Windows formatter path + GuestVaList; soft x87 `long double`; setjmp → recompiler intrinsic; C++ EH with recompiler CFI | L |
| 4 | libSceSysmodule, libSceSystemService, libSceUserService, libSceAppContent, libScePlayGo, libSceRtc, libSceRandom | boot-time queries | build glue only | S |
| 5 | libSceAgc + libSceAgcDriver | all rendering | Agc packing is portable; AgcDriver's Vulkan backend → Metal (graphics workstream). Runtime side: guest-memory import becomes zero-copy `MTLBuffer newBufferWithBytesNoCopy` over our 16 KiB-aligned guest mappings | XL |
| 6 | libSceVideoOut | flip, vblank, resolution | SDL window + `CAMetalLayer`; vblank via `CADisplayLink`/`CVDisplayLink` | L |
| 7 | libSceAudioOut (AudioOut2) + libSceAjm(.native) | Wwise output (SH), ATRAC9/Opus | SDL2 audio already runs on CoreAudio; rebuild FFmpeg/LibAtrac9 arm64 | M |
| 8 | libScePad (+Keyboard/Mouse) | input | SDL2 game controller; portable | S |
| 9 | libSceSaveData(+.native, Dialog), libSceMsgDialog, libSceCommonDialog, libSceErrorDialog | save/load, system prompts | filesystem paths under `~/Library/Application Support` | S–M |
| 10 | libSceAmpr | UE5 PS5 I/O (APR/AMM command buffers) | WaitOnAddress via `platform::FutexWait` | M |
| 11 | libSceFiber | UE task graph fibers on some titles | guest+host dual stack switch | L |
| 12 | libSceNpManager, libSceNpTrophy2, libSceNpEntitlementAccess, libSceNpUniversalDataSystem, libSceNpWebApi2, NpCppWebApi (missing), libSceVoiceQoS, libSceWebBrowserDialog, libSceNet/NetCtl/Http/Http2/Ssl | online services UE queries at boot; offline answers suffice | mostly S; NpCppWebApi needs a new module (R-2) | S–M |
| 13 | libSceAvPlayer, libSceVideodec2, libSceAudiodec | movies (UE media framework) | FFmpeg arm64 rebuild | M |

Everything marked opt/no in §4 is built as-is (S) so imports resolve; none is on SH's boot path as far as
the Kyty logs show.

## 6. Port status in this repo (runtime/)

* `platform/include/platform/*.hpp` — one interface for memory, threads, sync and time.
* `platform/linux/` — Linux implementation; exists so the unit tests run in the (aarch64 Linux) sandbox.
* `platform/macos/` — macOS arm64 implementation (Mach VM, `mach_make_memory_entry_64`, `os_unfair_lock`,
  `__ulock_wait2`/`__ulock_wake`, `mach_absolute_time`, pthreads with QoS). It compiles in the sandbox
  with `zig c++ -target aarch64-macos` (object code generated, not linked or run); it runs only on the Mac.
* `tests/` — 36 unit tests on synthetic inputs (`tools/build_and_test.sh`): clang build, g++ ASan+UBSan and
  g++ TSan runs on Linux all pass; the same tests cross-compile and link into a Mach-O arm64 binary
  (`build/macos/platform_tests`) to be run on a Mac.
* Open items were tracked outside this repository; the audit tables above are the reference.
