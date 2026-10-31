# PRX_AUDIT — AnyPS5 system libraries vs. a native macOS arm64 runtime

Workstream: runtime. Reference: AnyPS5 `core/libs/prx` at commit `5507642361335c6270f2b7528fe565b6a89d7a08`
(2026-10-14 15:02 +0200), shallow clone in `runtime/anyps5-ref` (not committed; `.gitignore`d).
Raw data: `tools/prx_scan.py` (regex scanner, test sources excluded) → `tools/prx_scan.json`;
table renderer with the hand judgements: `tools/prx_table.py` → section 4. Re-run both after updating the clone.

Scope: 126 directories, 154,129 lines of library code (tests excluded), 3,748 distinct exported
`APS5_VABI` functions, 463 `NotImplemented` call sites.

## 1. What the libraries are today, and what changes for us

AnyPS5 does **not** emulate. The relinker turns the PS5 ELF into a host x86-64 ELF/PE whose imports bind
by NID to these libraries, and the **game's own x86-64 code calls straight into them**. Consequences that
shape every finding below:

| Property in AnyPS5 | Why it holds there | What it means on macOS arm64 |
|---|---|---|
| Exports use the SysV x86-64 ABI (`APS5_VABI` = `__attribute__((sysv_abi))` on Windows, empty on Linux because SysV is native) | game code is x86 and calls them directly | Library bodies become ordinary AAPCS64 functions. The game is recompiled AOT; every guest→host call goes through a generated thunk that reads the guest's x86 argument registers out of the guest context and calls the native function (see ABI_BRIDGE.md). `APS5_VABI` becomes empty on our build. |
| Guest function pointers handed to a library (thread entries, allocators, comparators, destructors, Ngs2/Font/Json/Http callbacks, C++ EH destructors) are called directly | same ISA | Every such call must go **host→guest** through the recompiled-function table (`guest address → native entry`) with a context switch. The scan finds 112 explicitly typed `APS5_VABI*` callback types (libc 53, libSceFont 28, libkernel 11, libSceNgs2 8, …); on Linux many callback types carry no attribute at all, so this is a **lower bound**. Port rule: every guest callback type becomes `GuestFn<Sig>` (ABI_BRIDGE.md §5), never a raw C function pointer. |
| Host `va_list` == guest `va_list` (Linux path forwards the guest `va_list` to host `vfprintf`) | SysV x86-64 on both sides | False on arm64; on Apple arm64 `va_list` is a plain `char*` and every variadic argument is on the stack. libc must use the **Windows path** (`WindowsFormatting.hpp`/`WindowsScanning.hpp`, which already decode the SysV `VaList {gp_offset, fp_offset, overflow_arg_area, reg_save_area}` from `SceTypes.hpp:323`), fed by the bridge's GuestVaList. |
| `long double` is x87 80-bit in a 16-byte slot | x86 host | Apple arm64 `long double` is `double`. `WindowsFormatting.hpp:342` `static_assert`s 64-bit mantissa and will (correctly) fail to compile. Needs a soft x87-extended type for printf/scanf/strtold/`Math.cpp`/`Strings.cpp`/`Time.cpp`/`Mutex.cpp` (6 files). |
| Guest stack = host stack; `__builtin_return_address(0)` is the guest caller | same stack | Guest `rsp` lives in guest memory/context, host `sp` is separate. `SyncOnAddress.cpp` (and other diagnostics) pass `__builtin_return_address(0)`; on our build that is the thunk. Use `GuestContext::ReturnAddress()` instead. |
| Guest TLS = host TLS: guest `fs:` accesses hit the host's `fs` base, set up by the OS loader for the relinked ELF | x86 host | No `fs` on arm64. Recompiled code addresses guest TLS through `ctx->fs_base` (ABI_BRIDGE.md §7). Library-side `thread_local` stays host TLS (fine) but must never be assumed reachable from guest code. |
| Signals/exceptions inspect x86 `ucontext` (`REG_RIP`, guest `mcontext` with `fsbase` at 0x2e0) | x86 host | Host faults arrive with arm64 `__darwin_mcontext64`; the guest view must be reconstructed from the guest context struct + a fault-PC→guest-PC map emitted by the recompiler. |
| Page size `PS5_PAGE_SIZE = 0x4000` (`DirectMemory.hpp:11`) | AnyPS5 already works in 16 KiB units | **Matches macOS arm64's 16 KiB page.** The 4 KiB-granular cases (guest `mmap` of 4 KiB-aligned ranges, `sceKernelMprotect` on 4 KiB) need the sub-page policy in ABI_BRIDGE.md §9. |

## 2. Cross-cutting host dependencies (what the port layer must provide)

Linux-only APIs found in library code (count of lines; libraries):

| Linux API | Lines | Libraries | macOS replacement (in `runtime/platform`) |
|---|---:|---|---|
| `memfd_create` | 5 | libkernel, libSceAgcDriver | named Mach memory entries (`mach_make_memory_entry_64` + `MAP_MEM_NAMED_CREATE`), 1 GiB chunks mapped with `mach_vm_map(copy=FALSE)` — `platform::SharedMemory` (done) |
| `MAP_FIXED_NOREPLACE` | 3 | libc, libkernel | `mach_vm_allocate(VM_FLAGS_FIXED)` (fails with `KERN_NO_SPACE` instead of replacing) — `platform::Reserve(..., Placement::FixedNoReplace)` |
| `mremap` | 1 | libc | `mach_vm_remap` / allocate-copy-free — `platform::Remap` (open item) |
| `MAP_NORESERVE` | 2 | libc, libSceFiber | not needed: macOS anonymous memory is lazily committed; flag dropped |
| `eventfd` | 3 | libkernel (Equeue) | `kqueue` + `EVFILT_USER` — open item for the Equeue port |
| `inotify` | 8 | libkernel (Equeue FileEvent) | `kqueue` `EVFILT_VNODE` |
| `userfaultfd` (async WP) | 3 | libc (GuestWriteWatch) | already has a macOS `mprotect`+`SIGBUS/SIGSEGV` path (`GuestWriteWatch.cpp:30,340`) using `mach_vm_region`; valid on arm64 unchanged |
| futex / `WaitOnAddress` | 9 | libkernel, libSceAmpr | `__ulock_wait2`/`__ulock_wake` (private libsystem_kernel API, used by libc++ `atomic_wait`; public twin `os_sync_wait_on_address`, macOS 14.4+) — `platform::FutexWait32/64`, `FutexWake32/64` (done) |
| `gettid`/`SYS_gettid` | 3 | libc, libkernel, libSceAgcDriver | `pthread_threadid_np` — `platform::CurrentThreadId` |
| `pthread_setaffinity_np` | 2 | libc, libkernel | no hard affinity on Apple Silicon; map PS5 core masks to QoS class (`pthread_set_qos_class_self_np`) — `platform::SetThreadAffinityHint` |
| `sem_init`/`sem_timedwait` | 2 | libkernel (Posix/Sem) | unnamed POSIX semaphores are **unsupported** on macOS (`sem_init` returns ENOSYS); implement on `platform::Futex` |
| `pthread_spin_*` | 6 | libkernel | absent on macOS; `os_unfair_lock` (non-recursive, owner-checked) |
| `pthread_mutex_timedlock` | 2 | libkernel | absent on macOS; build guest mutexes on futex word (`platform::TimedMutex`) |
| `pthread_getattr_np` | 3 | libkernel, libSceAgcDriver | `pthread_get_stackaddr_np` + `pthread_get_stacksize_np` — `platform::CurrentThreadStack` |
| `sendfile` | 1 | libkernel | macOS `sendfile(fd, s, off, &len, hdtr, 0)` (different signature) |
| `MSG_NOSIGNAL` | 2 | libSceNet, libkernel | `setsockopt(SO_NOSIGPIPE)` per socket |
| `malloc_usable_size` | 2 | libc | `malloc_size` |
| `dl_iterate_phdr` | 16 | libc, libkernel | dyld image APIs; AnyPS5 already has `libc/src/specifics/macos/GuestImages.cpp`. On our build guest images are recompiled dylibs plus a guest-image table from the recompiler, so this becomes "iterate guest image table" |
| `CLOCK_THREAD_CPUTIME_ID` | 2 | libkernel | available on macOS ≥10.12 (keep) |
| `ucontext`/`REG_RIP`/`sigaltstack` | 14 | libkernel | arm64 `__darwin_mcontext64` + guest context (ABI_BRIDGE.md §8) |

x86-specific code (must be rewritten, not ported):

| Site | What | Replacement |
|---|---|---|
| `libkernel/System/src/UserContext.cpp:74` | `getcontext`/`setcontext`-style asm over the guest's FreeBSD `ucontext` (x86 regs, `fxsave` area) | operate on the **guest context struct**; host side switches host stacks with an arm64 asm trampoline (`platform/macos/context_switch_arm64.S`, open item) |
| `libkernel/System/src/SignalSets.cpp:71`, `Exception.cpp:426` | asm entry stubs that redirect a faulting/raised thread into a guest handler with an x86 frame | build the guest signal frame in guest memory from the guest context, then call the guest handler through the bridge |
| `libkernel/System/src/HostCpu.cpp` | `cpuid`/`xgetbv` host feature check (refuses CPUs lacking PS5 features) | delete on arm64; the recompiler decides what x86 features it lowers; a guest `cpuid` instruction is answered by the recompiler with a fixed PS5 (Zen 2) table |
| `libkernel/Time/Time.cpp:616-628` | `sceKernelReadTsc` = `__rdtsc()`, `sceKernelGetTscFrequency` measured | `mach_absolute_time()` / `cntvct_el0` (24 MHz on Apple Silicon) with `mach_timebase_info`; report its real frequency (games divide by `sceKernelGetTscFrequency`) — `platform::ReadCycleCounter/CycleCounterFrequency` (done, §5 of this repo) |
| `libc/src/JumpBuffer.cpp` | guest `setjmp`/`longjmp` in x86 asm on the shared stack | becomes a **recompiler intrinsic**: save/restore guest callee-saved regs + guest rsp in the guest `jmp_buf` (96 bytes) and unwind the host stack with a host `setjmp` record keyed by guest rsp (ABI_BRIDGE.md §6) |
| `libc/src/specifics/x86_64/RegisterContext.cpp` | x86 register capture/restore for the unwinder | guest-context based; host unwinding uses libunwind on arm64 |
| `libc/src/Math.cpp:555` | `fnstenv`/`fldcw`/`_mm_getcsr` for `fegetenv` etc. | guest MXCSR/x87 CW live in the guest context (`ctx->mxcsr`, `ctx->fpcw`); map rounding mode to arm64 FPCR when the recompiler honours it |
| `libc/src/exception/*` | Itanium C++ EH bridge so guest `__cxa_throw` unwinds guest frames with the host unwinder | the hardest item: guest frames are recompiled arm64 frames. Requires the recompiler to emit arm64 CFI for each recompiled function plus a guest-LSDA translation, or guest-side unwinding over guest `.eh_frame` with a guest-PC↔native-frame map. Owned jointly with the recompiler (ABI_BRIDGE.md §8.3) |
| `libSceFiber/Export.cpp:113-140` | x86 stack switch saving rbx/rbp/r12-15/xmm6-15/MXCSR/x87 CW | switch guest rsp/callee-saved in the guest context **and** the host stack (each fiber owns a host stack slice) |
| `libSceLibcInternal/UserContext.cpp` | `makecontext`/`swapcontext` with varargs over x86 regs | same as fibers |
| `libSceAgcDriver/Execution/src/GuestMemory.cpp:2095` | SSE2 compare/store loop | NEON (`vceqq_u8`) or portable; graphics workstream |

Third-party dependencies (all build natively for macOS arm64): SDL2 (video/input/audio — video is
replaced by Metal), FFmpeg (`3rdparty/ffmpeg-core`, has NEON), LibAtrac9, libjpeg-turbo, libpng via
`Decoder/Png`, FreeType, mbedTLS, libusb, zlib, stb. Vulkan/VMA/glslang/SPIRV-Tools are **not** allowed
on our build (project rule: native Metal only); they are confined to libSceAgcDriver and libSceVideoOut.

## 3. Calling convention the libraries expose to the game

* Every export is `extern "C"`, named `<name>_nid_postfix` (renamed by `nid_patcher` to the NID computed
  from the name) or exported under an explicit NID with `APS5_EXPORT("<nid>", func)`.
* ABI: SysV x86-64. Integer/pointer args in rdi, rsi, rdx, rcx, r8, r9; floating args in xmm0–7; return in
  rax(:rdx) / xmm0(:xmm1); structs > 16 bytes returned through a hidden pointer in rdi; varargs with
  `al` = number of vector registers used; red zone 128 bytes; callee-saved rbx, rbp, r12–r15; MXCSR and
  x87 CW callee-saved; DF clear on entry.
* Errors are returned as SCE error codes (`0x8002xxxx`) or POSIX `-1`+guest errno depending on the
  family (`_nid_postfix` POSIX names vs `sceKernel*`). Unsupported states throw `std::runtime_error`
  and abort the process — we keep that (project rule: fail loudly).
* Some exports are not C functions but assembly entry points with their own contract (setjmp/longjmp,
  context functions, fiber switch, the Windows `Aps5Redirected*` stubs). These are listed in §2 and become
  recompiler intrinsics or bridge-level code.
* libc exports Itanium C++ ABI symbols (`__cxa_*`, `_Unwind_*`) that guest C++ code binds to.

## 4. Per-library table

Columns: LOC/exports/NotImplemented from the scanner; *Host dependencies* = families with ≥1 match;
*x86 assumptions* = match counts; *Effort* to port to macOS arm64 under our ABI bridge (S = builds as-is
or with build glue, M = a few host calls need a macOS path, L = real platform work, XL = backend rewrite,
alias = re-exports another directory's sources, dummy = empty module so imports resolve);
*Needed*: **SH** = Silent Hill import observed in the Kyty logs (`work/audio_analysis.md`: AudioOut2, Ajm,
Agc/AgcDriver, libkernel, Np*, VoiceQoS, WebBrowserDialog), **UE** = required by UE4/UE5 PS5 titles
generally, opt = online/social/dialog/periphery, no = not on a UE path.

Caveat: SH's exact import table is now recorded in
`results/silent_hill_imports.regenerated.json`, generated with
`tools/allimports.py` from the extracted package plus the plaintext ELF produced
by the SELF extraction step. It contains 2,057 eboot NIDs across 53 libraries
and 2,877 imports across all 42 parsed images. The current fork has native source
directories for 19 of the 59 observed libraries; the measured gap is recorded
in `results/silent_hill_compat_coverage.json` (1,128 imports now land in a
source-backed directory; 1,749 remain in directory-level gaps). Kyty's log still shows 1,090
load-time stubs on the separate Rosetta path, including 942 in **NpCppWebApi**,
which AnyPS5 has no module for.

The stricter source-NID comparison is in
`results/silent_hill_runtime_export_coverage.json`: the current native source
tree exposes 660 export definitions and matches 264 of the 2,057 eboot
imports (12.83%). The new `libkernel/TitleExports.cpp` publishes 98 exact
NID aliases for functions already implemented in the arm64 libkernel (AIO,
APR, pthread, equeue, file, memory, and event-flag paths). The focused check
is `tools/check_libkernel_aliases.py`, with its source-and-binary report in
`results/silent_hill_libkernel_aliases.json`. Directory presence therefore
must not be read as per-NID resolution; runtime export registration remains an
open startup gate.

The native `libSceNpUniversalDataSystem` service now publishes the exact 30
Silent Hill NIDs identified in Kyty's `libTrophy.cpp` registration. Its
contexts, event/property objects, and arrays have deterministic offline
semantics: validation and lifecycle work locally, while `PostEvent` drops
events without contacting PSN or opening host UI.

The native `libSceAmpr` slice now publishes all 60 `libSceAmpr` NIDs imported
by Silent Hill's eboot. Its command-buffer constructors, bounded backing-buffer
management, getters, NOP/marker records, wait/write records, APR read and
gather/scatter records, APR map records, and measurement helpers use the
shared `AprCommandBuffer` encoding consumed by the libkernel APR executor.
`prx_tests ampr` validates arm64 record layout, capacity checks, map lifecycle,
and measurement behavior. This resolves the title's Ampr import surface while
leaving the larger Agc/AgcDriver rendering path and full UE I/O integration as
separate work.

Kyty's source tree provides symbol-name evidence for 750 of the 889 keys that
remain after linking the title's decrypted PRXs. The reproducible mapping is
`results/silent_hill_missing_nid_resolution_kyty.json`; it prioritizes real
implementations for Agc/AgcDriver, libkernel, Ampr, AudioOut2, Pad and the
network/system libraries.

The three title-facing `libSceSysmodule` imports now have a reference-counted
native implementation and an arm64 lifecycle test. The two title-facing
`libSceCommonDialog` imports (`Initialize` and `IsUsed`) now have an offline
native implementation and arm64 contract test; it reports no host modal UI in
the current runtime. `libSceVoiceQoS` now publishes all 12 Silent Hill import
NIDs. Kyty documents only `VoiceQoSInit(void*, uint32_t, int32_t)`; the other
11 entries are deterministic offline status stubs until their SDK signatures
are recovered. The remaining startup gate is dominated by the larger
`libc` (214 missing NIDs), `libSceAgc` (192), and `libSceNpCppWebApi` (942)
gaps.

The table also covers `libSceGnmDriver`: it does not exist in AnyPS5 because PS5 titles use **Agc**
(`libSceAgc` + `libSceAgcDriver`); GNM is PS4-only.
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
| libSceVoiceQoS | 98 | 14 | 12 | locks | - |  | S | SH | all 12 SH NIDs publish offline status stubs; Kyty documents only `VoiceQoSInit` |
| libSceWebBrowserDialog | 84 | 10 | 3 | - | - |  | S | SH | imported by SH |
| libSceAjm | 10 | 0 | 0 | - | - |  | alias | SH | imports bound to libSceAjm.native sources |
| libSceAvPlayer | 1835 | 31 | 1 | threads, locks, FFmpeg, FS, time | - |  | M | UE | FFmpeg demux/decode (UE media / movies) |
| libSceNet | 1557 | 53 | 2 | Win32, locks, sockets, time, TLS | - |  | M | UE | BSD sockets + MSG_NOSIGNAL (-> SO_NOSIGPIPE) |
| libSceSaveData | 1518 | 13 | 0 | Win32, locks, FS, time | - | varargs | M | UE | std::filesystem paths; mount/overlay semantics |
| libSceAmpr | 1071 | 156 | 8 | Win32, futex/WaitOnAddress, threads, FS | - |  | M | UE | native slice publishes all 60 Silent Hill eboot NIDs; APR/AMM command buffers are shared with libkernel; full UE5 PS5 I/O integration remains |
| libSceSaveData.native | 984 | 30 | 2 | locks, FS, time | - | varargs | S | UE |  |
| libSceVideodec2 | 677 | 12 | 0 | locks, FFmpeg | - |  | M | UE | FFmpeg |
| libkernel_sys | 676 | 22 | 4 | Win32, FS | - | varargs | M | UE | FS-heavy helpers; path mapping |
| libSceAudiodec | 591 | 6 | 1 | locks, FFmpeg, FS | - |  | M | UE | FFmpeg |
| libSceFiber | 557 | 13 | 0 | Win32, VM, TLS | asm(4), SSE/AVX intrin(2), x86 regs/ctx(45) |  | L | UE | x86 stack-switch asm saving xmm6-15/MXCSR/x87 CW; MAP_NORESERVE stacks; must switch guest rsp AND host sp |
| libSceRtc | 547 | 34 | 0 | time | - |  | S | UE |  |
| libSceNpUniversalDataSystem | 443 | 41 | 0 | - | - |  | S | UE | native offline compatibility publishes all 30 Silent Hill import NIDs; Kyty names/signatures are the source of truth |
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
