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

Caveat: SH's exact import table has **not** been extracted in this workspace; it is on the Mac. Open
item R-1: dump the eboot's and `sce_module/*` import NIDs (reading the user's own files as data) and replace the "UE" guesses with facts. Kyty's log showed 1,090 unresolved imports for SH,
942 of them in **NpCppWebApi, which AnyPS5 has no module for** (open item R-2), plus 61 Agc, 17
AgcDriver, 11 libkernel, 11 VoiceQoS.

The table also covers `libSceGnmDriver`: it does not exist in AnyPS5 because PS5 titles use **Agc**
(`libSceAgc` + `libSceAgcDriver`); GNM is PS4-only.
