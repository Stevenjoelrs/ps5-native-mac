# ARCH_NOTES — AnyPS5 internals that the native-Mac port depends on

Source: shallow clone of github.com/boykopovar/AnyPS5 at `7181fe9` (merge of PR #5616; not vendored here).
Files cited are relative to that tree. Deeper notes: `gfx/GFX_ARCH.md` (graphics), `runtime/PRX_AUDIT.md`
(per-library audit), `runtime/ABI_BRIDGE.md` (bridge design). This file is the cross-cutting summary of what the port had to replace.

## 0. One-paragraph model

AnyPS5 does no emulation. `relinker` (`core/relinker`) rewrites a PS5 ELF (FreeBSD-flavoured x86-64, `ET_SCE_*`,
NID-named imports in `PT_SCE_DYNLIBDATA`) into an ordinary host executable (Linux ELF, Windows PE, or an x86-64
Mach-O for Rosetta) whose imports are SysV-style symbols named by NID. Each PS5 system library is a native shared
library (`core/libs/prx/*`, 126 directories) whose exports are renamed to their NIDs after the build
(`core/libs/nid`, `nid_patcher`). The host OS loader then binds game imports straight to native code. Guest code
therefore runs as native x86-64 machine code in a normal process, which is exactly the assumption the Mac port must
remove: on arm64 there is no x86 to run it.

## 1. Loading, relocation and imports (`core/relinker`)

Pipeline, in `core/relinker/main.cpp` → `relinker/src/pipeline/Conversion.cpp` → `RelinkerPipeline.cpp`:

1. **Optional `--to-intel` / `--to-rosetta`** (`codegen/src/Amd64OnlyConverter.cpp`): AMD-only instructions the
   PS5's Zen 2 has but Intel/Rosetta do not (SSE4a, SHA, …; `Sse4aLowering.cpp`, `Sha1Lowering.cpp`,
   `Sha256Lowering.cpp`) are replaced by jumps to trampolines in an `.amdstub` section. *Relevance:* our lifter must
   implement these instructions directly (SSE4a `extrq/insertq`, SHA-NI), since we never execute x86.
2. **Parse** (`relinker/src/parsing/ElfReader.cpp`): program headers, `PT_DYNAMIC` with both `DT_*` and Sony's
   `DT_OS_*` tags (`DT_OS_STRTAB`, `DT_OS_SYMTAB`, `DT_OS_JMPREL`, `DT_OS_RELA`, …), exactly one `PT_SCE_DYNLIBDATA`.
   `ET_REL` is rejected. Accepted relocation types: `R_X86_64_64/GLOB_DAT/JUMP_SLOT/RELATIVE/32/DTPMOD64/DTPOFF64/TPOFF64`
   (+ `IRELATIVE`/`PC32`/`COPY` on rebase); anything else is an error (`ValidationPolicy.cpp`).
3. **Imports by NID**: symbol names are NIDs (base64 of a SHA-1 of the export name + suffix). The pipeline reads
   imports, optionally filters unused NIDs by reachability (`analysis/UnusedNidFilter/*`: a real CFG over the
   guest code using `ControlFlowGraph.cpp`, `EntryPointCollector.cpp`, `EhFrameReader.cpp`,
   `RelativeRelocationIndex.cpp`, `StrictReachability.cpp`) and builds a SysV `.dynamic`
   (`output/SysVDynamicSectionBuilder.cpp`).
   *Relevance:* this CFG/eh_frame/relocation machinery is a ready-made seed source for our code discovery.
4. **Syscall check** (`analysis/SyscallScanner.cpp`): scans for `syscall`, `int 0x80`, `sysenter`, `sysret`.
   Known SDK syscall stubs (the 23-byte generic stub, `mov rax,N; mov r10,rcx; syscall; ret`, an inlined
   `mprotect`) are recognised; with `--trap-sdk-syscall-stubs` they are rewritten to traps, otherwise any raw
   syscall fails the conversion. Games are expected to make no raw syscalls; libkernel provides every service.
5. **Bundled modules** (`guest/GuestModuleBuilder.cpp`, `GuestImageReader.cpp`): `sce_module/*.prx` shipped with
   the game (e.g. libc, libSceFios2, middleware) are converted the same way into `app0/sce_module/*` artifacts.
   Runtime loading (`sceKernelLoadStartModule`) is `libkernel/Module/src/DynamicLoader.cpp`; module metadata
   (incl. `PT_TLS`) is `ModuleInfo.cpp`.
6. **Patch/emit** per target (`elfpatcher/src/{linux,windows,macos}`): `LinuxElfPatcher.cpp` rebases to a fixed
   base when asked (`--linux-fixed-base`); `WindowsPePatcher.cpp` + `WindowsTlsBuilder.cpp` +
   `WindowsEntryStubBuilder.cpp` build a PE; `macos/MacOsImage.cpp` builds an **x86-64** Mach-O (`CPU_TYPE_X86_64`)
   with `__PAGEZERO`, guest segments as `__ELFn`, rebase/bind opcodes, a metadata block (load bias, allocate/register
   slots, TLS descriptor + key, `__cxa_atexit` slot, the original program headers).

Address model: guest VA == host VA (load bias applied once). Guest pointers handed to libraries are host pointers.
PS5 executables are base-0 relocatable images; the native port keeps this (our recompiler emits every guest
address as `load_bias + link_address`).

## 2. How prx HLE calls bind (ABI)

* Library functions are plain C++ declared `APS5_VABI` (`libs/prx/libc/include/general/VabiMacros.hpp`):
  `__attribute__((sysv_abi))` on Windows, empty elsewhere — i.e. **every library function is called with the
  SysV x86-64 calling convention directly from guest code**, through the guest's PLT/GOT, with no thunk.
* Export naming: function names carry `_nid_postfix` / `_nid_no_patch` suffixes; `APS5_EXPORT("<nid>", fn)`
  (`ExportMacros.hpp`) emits a `.set` alias when the NID's name is unknown. `nid_patcher` renames exports after
  linking (ELF, PE and Mach-O patchers in `core/libs/nid/src`).
* Pending functions call `NotImplemented_nid_no_patch` (tracked by `tools/progress.py`).
* Callbacks go the other way: libraries call guest function pointers directly (thread entry points, AJM/NGS2
  callbacks, `atexit`, C++ personality routines, sort comparators in libc, etc.).
* *Consequence for arm64:* every boundary crossing becomes an explicit bridge — guest→native (read SysV args from
  the guest context, call AAPCS64) and native→guest (build a guest frame, run the recompiled callee). The bridge
  needs each function's signature (integer vs. vector/float args, structs by value, varargs); AnyPS5's headers are
  the source of truth. Design: `runtime/ABI_BRIDGE.md`.

## 3. TLS, fs segment, syscalls, threading

* **TLS**: guest code uses FreeBSD x86-64 TLS variant II: `fs:0` holds the TCB self-pointer, static TLS sits below
  it, `R_X86_64_TPOFF64` gives negative offsets, and the compiler emits `mov rax, fs:0` / `mov rax, fs:[off]`.
  * Linux: works natively because glibc uses the same variant II layout; the guest `PT_TLS` becomes the
    executable's static TLS block.
  * Windows: `WindowsTlsBuilder.cpp` finds every `fs:`-prefixed access (and `__tls_get_addr` paths) and rewrites
    it into stubs that use a Windows TLS slot.
  * macOS (Rosetta path): `MacOsImage.cpp` `ScanTls` finds guest TLS accesses, allocates a TLS key (`MetaTlsKey`)
    and patches accesses to go through it (`gs` belongs to the host on macOS).
  * *Native port:* `fs_base` becomes a field of the per-thread guest context; the lifter turns `fs:[x]` into
    `ctx->fs_base + x`. libkernel's thread creation allocates the TLS block + TCB and sets `fs_base`. No
    instruction patching needed.
* **Syscalls**: none at run time (see §1.4); the recompiler routes any survivor to a fatal runtime helper.
* **Threading**: `libkernel/Pthread/src/Thread.cpp` maps each guest thread's stack itself (`DoMapAnon` + guard page
  `GUEST_STACK_GUARD`), keeps a guest-stack registry (`guestStackMappings`), then runs the guest entry on a host
  thread (pthread on Linux/macOS, CreateThread on Windows). Cancellation follows FreeBSD libthr semantics
  (`Cancel.hpp`). Sync objects (Mutex/Cond/Rwlock/Sem, EventFlag, Equeue, SyncOnAddress) are host primitives.
  *Native port:* guest stack stays a guest mapping; each guest thread additionally gets a host stack for native
  frames and its own guest context.
* **Memory**: `libkernel/DirectMemory/DirectMemory.cpp` emulates PS5 direct/flexible memory with a physical backing
  file and `MAP_FIXED` views at guest VAs (Windows: `VirtualAlloc`). PS5 pages are 16 KiB — same as Apple Silicon.
* **Exceptions/signals**: guest C++ exceptions run on AnyPS5's own Itanium EH runtime in libc
  (`libc/src/exception/{Unwind,Personality,Runtime}.cpp`): `_Unwind_*` over an **x86-64 register context**
  (`specifics/x86_64/RegisterContext.cpp`, 17 regs) walking DWARF CFI from the guest's `.eh_frame` (Mach-O: reads
  `__TEXT,__eh_frame`). Signals/user contexts: `libkernel/System/src/{Signals,Exception,UserContext}.cpp` (FreeBSD
  `mcontext` layout incl. `fsbase` at 0x2e0). GPU coherence relies on a guest write watch
  (`libc/src/GuestWriteWatch.cpp`: userfaultfd WP on Linux, Mach VM protection on macOS).
  *Native port:* the unwinder keeps working on guest state if recompiled frames keep the guest stack and a
  guest-PC↔native-PC map exists (plan §A.10).

## 4. Shader path and Vulkan backend

* Submission: `libSceAgcDriver/Submit` (DCB/ACB) → `Execution/Pm4` (state, draws, dispatches) → `Driver` registers
  shaders (`Execution/src/Driver/Shaders/ShaderRegistry.cpp`, background prepare pool of
  `hardware_concurrency()/2` threads, per-code-address header registry, user-data call linking for
  `s_swappc_b64`).
* Recompiler (`core/shader/recompiler`, ~53k LOC): `RdnaDecoder` → `ControlFlow` (graph + structurize) →
  `Translation` (RDNA → AnyPS5 IR) → `Optimization` (SSA, resources, bindings) → `SpirvBackend` (SPIR-V incl.
  BDA reads, image emitter, rect-list/barycentric GS helpers). Variants cached in memory and on disk
  (`ShaderDiskCache`). Only a SPIR-V backend exists.
* Vulkan backend (`libSceAgcDriver/Graphics`, part of ~166k LOC driver): graphics-pipeline-library + dynamic
  rendering fast path (`PipelineLibrary.cpp`), whole pipelines otherwise; host-memory imports
  (`VK_EXT_external_memory_host`, `GuestBufferMemory.cpp`) with 64 MiB windows and an LRU budget; texture cache,
  detiling (`TextureDetiler*.cpp`, `TextureTiling.cpp`), DCC metadata, MSAA targets, depth-surface texturing,
  write-tracked storage images; most-used commands `vkCmdPipelineBarrier`, `vkCmdCopyImageToBuffer`,
  `vkCmdClearColorImage`, `vkCmdBindPipeline`, `vkCmdCopyBuffer`. Video out: `libSceVideoOut`.
* *Native port:* replace SpirvBackend consumers with MSL (stage 1: SPIR-V → SPIRV-Cross → MSL → `.metallib`
  offline; stage 2: IR → MSL/AIR directly) and the Vulkan objects with Metal (`gfx/METAL_DESIGN.md`).

## 5. What assumes an x86 host today (the list the port must clear)

1. Guest code executes natively (whole design) → AOT recompiler.
2. `APS5_VABI` direct calls guest↔library → generated bridges.
3. `fs:` TLS works because the host shares the FreeBSD layout → `ctx->fs_base`.
4. Unwinder over x86 register context + guest `.eh_frame` → guest-state unwinding + PC maps.
5. `register_context` tests and `UserContext` capture real x86 registers → capture guest context instead.
6. Relinker emits x86 PE/ELF/Mach-O → emit an arm64 Mach-O dylib of recompiled code + guest data segments.
7. Vulkan everywhere (MoltenVK on Mac) → Metal.
8. AMD-only instruction lowering exists only for x86 hosts → lifter semantics.
