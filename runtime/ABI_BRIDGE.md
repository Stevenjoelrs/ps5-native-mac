# ABI_BRIDGE — recompiled x86-64 guest code ↔ native arm64 system libraries

Status: design v1 (runtime workstream, 2026-10-14). Needs the independent review required by the independent-review rule
before the recompiler and the libraries build on it. Normative parts are marked **MUST**.
Companion code: `bridge/include/rt/guest_context.h` (the context layout, with `static_assert`ed offsets) and
`platform/` (the host layer this design sits on). PRX_AUDIT.md lists the library sites this design changes.

## 0. Goals and constraints

* Project rule: no interpreter, no JIT, no fallback. Every guest instruction is recompiled ahead of time; anything
  the bridge cannot classify at build time is a **build error**, anything unexpected at run time aborts with
  a diagnostic (guest PC, symbol, NID).
* System libraries are ordinary AAPCS64 C++ (Apple arm64 variant). They never see x86 registers.
* Zero-copy: guest pointers are host pointers (identity mapping, §2). A library receives a guest
  `char*` and uses it directly; Metal wraps guest pages with `newBufferWithBytesNoCopy`.

## 1. Execution model of recompiled code (what the bridge assumes)

The recompiler owns the details; the bridge relies only on these properties (**MUST**):

1. **One native function per guest function entry**, signature `void f(GuestContext* ctx)` at the ABI level
   (internally the recompiler may keep guest registers pinned in host registers, §1.1). Guest `call` is a
   native `bl`/`blr`; guest `ret` is a native `ret`. Native call/return keeps the return-stack predictor
   working, which matters for 30–60 fps.
2. **The guest stack is real.** Guest `rsp` points into guest memory, and a guest `call` still pushes the
   8-byte guest return address there (`ctx->rsp -= 8; *(u64*)rsp = guest_ret`), and `ret` pops it. Guest code
   that reads `[rsp]` (setjmp, stack-argument access, `__builtin_return_address`, unwinders,
   stack-protector checks) then sees exactly what it would on a PS5. The recompiled `ret` compares the popped
   value with the statically expected return site and, on mismatch (return-address games), takes the
   indirect-branch path through the address table (§1.2); a miss there is fatal.
3. **The host stack is separate** and holds only native frames. Each guest thread owns one host stack
   (§6.1).
4. **Indirect branches and calls** (`call rax`, `jmp [table]`, guest function pointers handed back by a
   library) resolve through the build-time `GuestAddressTable` (guest VA → native entry), a sorted array per
   recompiled image plus a per-thread small cache. A miss **MUST** abort with the guest VA and the nearest
   symbol.
5. Guest memory accesses use the guest effective address unchanged (identity mapping), except
   `fs:`/`gs:`-prefixed ones (§7).

### 1.1 Register mapping (recommendation to the recompiler; the bridge only needs `GuestContext`)

The recompiler currently lifts to C (`recomp/src/LiftC.cpp`: guest GPRs are C locals, spilled to
`RecompCtx` at calls) and lets clang allocate registers, which needs no fixed map. The table below matters
only if it moves to direct arm64 emission; the fault handler (§8.1) needs whichever map is used, so the
C-lift path must instead publish where each guest register lives at each potentially faulting PC, or spill
before such PCs.

x86-64 has 16 GPRs; arm64 has 31. A fixed mapping keeps the hot state in registers:

| Guest | Host | Notes |
|---|---|---|
| rax rcx rdx rbx rsp rbp rsi rdi | x19–x26 | callee-saved under AAPCS64, so they survive calls into native libraries without spills |
| r8–r15 | x9–x15, x27 | r8–r14 in caller-saved temporaries **MUST** be spilled to `ctx` before any native call; r15 in x27 |
| `GuestContext*` | x28 | callee-saved |
| `fs_base` | read from `ctx` (cheap, one load) | §7 |
| RFLAGS | NZCV + lazy-flag state in `ctx` | recompiler internal |
| xmm/ymm 0–15 | v0–v31 pairs (ymm = 2 × q) | caller-saved in AAPCS64 above v8–v15 low halves; spill before native calls |

The bridge contract is the **memory image** in `GuestContext` at the moment control crosses into native code:
the recompiler **MUST** store every guest register the callee may read (arguments, `rsp`, `al`) into `ctx`
before calling a thunk, and reload what the thunk writes (`rax`, `rdx`, `xmm0`, `xmm1`, `rsp` unchanged)
afterwards. Callee-saved guest registers (rbx, rbp, r12–r15, MXCSR, x87 CW) are never touched by thunks.

### 1.2 GuestContext

There is one guest-state definition for every workstream: `shared/guest_state.h`
(`rt_guest_state`, R-7 resolved by review R-0 as a proposal; the recompiler adopts it as
`typedef rt_guest_state RecompCtx`, item RC-CTX-UNIFY). `bridge/include/rt/guest_context.h` only aliases it
(`rt_guest_context`). GPR array in x86 encoding order, same order as `difftest/abi/difftest_abi.h`
`dt_state.gpr`; the layout is prefix-compatible with the recompiler's `RecompCtx` at every offset it emits:

```
gpr[16] (=r)      0x000  rax rcx rdx rbx rsp rbp rsi rdi r8..r15
cf pf af zf sf of df 0x080  status flags + DF, one byte each (0/1), as the lifter spills them
fs_base           0x088
gs_base           0x090
rip (=last_pc)    0x098  guest PC of the current crossing / fault
thread (=host_tls)0x0A0  GuestThread* (owning runtime thread object)
mxcsr             0x0A8   fcw 0x0AC  fsw 0x0AE (TOP in 13:11)
rflags_other      0x0B0  every RFLAGS bit except CF PF AF ZF SF DF OF (architectural value: rt_gs_get_rflags)
ftw 0x0B8 (abridged, physical-indexed)  fop 0x0BA
ymm[16][32]       0x0C0  xmm r = bytes 0..15, upper lane 16..31   (64-byte aligned)
st[8][16]         0x2C0  ST(i), 80-bit values in 16-byte slots
fip 0x340  fdp 0x348     x87 last instruction / data pointer
host_sp_top       0x350  top of this thread's host stack (for overflow diagnostics)
pending_signals   0x358  pending async guest-signal bitmask (§8.4)
size 0x380, alignment 64
```
The guest `va_list` (`rt_guest_va_list`, 24 bytes) is defined in the same header.

## 2. Address space

* **Identity mapping.** Guest virtual address == host virtual address. The PS5 user address space and
  macOS arm64's (MACH_VM_MAX_ADDRESS = 0x7FFF_FE00_0000, 128 TiB − 32 MiB) are both 47-bit, so every PS5
  address the game can be given fits.
* At startup the runtime reserves the guest arenas with `platform::Reserve(..., Placement::FixedNoReplace)`
  (Mach: `mach_vm_map` with `VM_FLAGS_FIXED`, cur/max prot NONE/RW): image area, flexible memory, direct
  memory window, guest stacks + TLS. All later guest mappings are carved **inside our own reservations** with
  `Placement::FixedReplace`, so replacing is always safe and never clobbers dyld, malloc or Metal mappings.
* Avoid on macOS arm64: `[0, 4 GiB)` (`__PAGEZERO`), the range the SDK's `mach/arm/vm_param.h` names
  `MACH_VM_{MIN,MAX}_GPU_CARVEOUT_ADDRESS` = `[0x10_0000_0000, 0x70_0000_0000)` (64–448 GiB; by its name
  set aside for GPU virtual addresses — whether user `VM_FLAGS_FIXED` allocations there are refused is to
  be verified on the Mac, open item R-9), and the malloc nano zone at `0x6000_0000_0000`. Proposed guest layout: images at `0x0080_0000_0000`, direct-memory window at
  `0x0100_0000_0000`, flexible at `0x0200_0000_0000`, stacks/TLS at `0x0300_0000_0000`. Because the recompiler
  relocates the images, any PS5 address the game sees is one we handed out; the only constraint is that
  the game does not hard-code VAs (checked by the relocation pass; a non-relocatable absolute reference is a
  build error).
* Executable permission: guest memory is **never host-executable** (macOS forbids W^X violations outside
  `MAP_JIT`, and we have no JIT). A guest `PROT_EXEC` request is recorded in libkernel's region table (so
  `sceKernelQueryMemoryProtection` reports it) but the host mapping stays R/RW. Guest attempts to execute
  generated code fail at the indirect-branch table miss, loudly.

## 3. Guest → native calls (imports)

Each imported NID that resolves to a library function gets a **thunk**, generated at build time from a
signature database:

1. The database is produced by running `clang -Xclang -ast-dump=json` over the prx sources and recording, for
   each exported symbol (`*_nid_postfix`, `APS5_EXPORT`), its exact parameter and return types with sizes,
   alignments and member layout. Hand-written signatures are not allowed: they drift.
2. The generator classifies each parameter twice — SysV x86-64 (INTEGER / SSE / SSEUP / X87 / MEMORY per
   eightbyte) and Apple AAPCS64 (GPR / FPR / HFA / HVA / indirect) — and emits a C++ thunk:
   ```
   extern "C" void thunk_sceKernelMapDirectMemory(GuestContext* c) {
     c->gpr[RAX] = (u64)(s64) sceKernelMapDirectMemory(
         (void**)c->gpr[RDI], c->gpr[RSI], (int)c->gpr[RDX], (int)c->gpr[RCX], c->gpr[R8], c->gpr[R9]);
   }
   ```
   Arguments that do not get registers come from the guest argument area at `c->gpr[RSP] + 8` (the +8 skips
   the pushed guest return address). **MUST:** the generator lays that area out exactly like the SysV
   classifier, not as "k-th overflowing INTEGER arg at `8 + 8*k`" (review R-0; pinned by
   `tests/abi/check_sysv_ps5.py`, compiled for `x86_64-sie-ps5`):
   * stack slots are assigned **in argument order across all classes** — `f(long×7, double×9, long h)`
     has the 7th long at +8, the 9th double at +16 and `h` at **+24**;
   * each stack argument occupies its size rounded up to 8 and is aligned to its own alignment, minimum 8:
     `long double`, `__int128` and `alignas(16)` aggregates at 16, `__m256` at 32
     (`f(long×7, long double x)` has `x` at +24, not +16);
   * a MEMORY-class aggregate occupies all its eightbytes in the area;
   * an aggregate that needs two registers when only one is left goes to the stack **whole**, and the
     register it skipped is still used by the next argument that fits (`f(long×5, struct{long,long} s,
     long z)`: `s` at +8/+16, `z` in **r9**).
3. Integer narrowing: SysV leaves bits above the declared width undefined for `int`/`short`/`char`/`bool`
   arguments; the thunk casts to the declared type (truncation) — never trusts upper bits. Return values
   are widened per the declared type (sign/zero-extend into `rax`), which SysV callers of `bool`/`char`
   returns rely on only for the low bits but costs nothing.
4. Floating args: `float`/`double` from `ymm[i]` low bits; the thunk copies the 4/8 bytes.
5. An import with no library implementation **MUST** fail the build (listed with its NID and importing
   module), unless it is on the explicit `UnresolvedImports.allow` list, which binds it to a thunk that aborts
   with the NID when called. That list is kept so that nothing unimplemented is hidden (the fail-loudly rule).

### 3.1 Struct and union arguments/returns

| Case | SysV x86-64 | Apple AAPCS64 | Thunk action |
|---|---|---|---|
| return ≤16 B, all INTEGER eightbytes | rax(:rdx) | x0(:x1) unless HFA | copy native result bytes into rax/rdx per eightbyte class |
| return ≤16 B with SSE eightbytes (e.g. `struct{float x,y,z,w;}`) | xmm0(:xmm1), mixed INTEGER/SSE uses rax+xmm0 | HFA → v0–v3, else x0/x1 | per-eightbyte repack: SSE eightbyte → next of xmm0/xmm1 low 8 bytes, INTEGER → next of rax/rdx |
| return >16 B (or non-trivially-copyable C++ type) | caller passes buffer in rdi, callee returns it in rax; remaining args shift by one register | buffer in **x8**, args not shifted | thunk passes `(T*)c->gpr[RDI]` as the x8 result pointer (direct placement in guest memory, no copy), takes args from rsi…, sets `rax = rdi` |
| argument ≤16 B | packed into one or two eightbytes across GPR/XMM by class, or all on stack if registers run out (never split; later arguments still use the registers it skipped, §3 item 2) | x-regs pair / HFA in v-regs | gather eightbytes from ctx regs or guest stack, `memcpy` into a local `T`, pass by value |
| argument of a non-trivially-copyable C++ type (any size) | passed by invisible reference: a pointer in the next INTEGER register / stack slot | same (pointer) | pass the guest pointer through as `T*`/`T&`; never copy |
| argument >16 B | copied onto the guest stack (MEMORY) | caller makes a copy and passes a pointer | pass a pointer to the guest-stack copy (it is the caller's temporary, so the callee may modify it, as AAPCS64 allows) |
| `long double` (x87, 16-B slot), also `struct{long double}` and `_Complex long double` | argument: memory, 16-byte aligned in the argument area (class X87 never uses registers); result: st(0) (complex: st(0) real, st(1) imaginary) | Apple: `long double` == `double` | libraries take/return `GuestLongDouble` (16-byte struct, 64-bit mantissa) and convert with a soft-float helper; a return writes x87 `st0` in ctx. Any export using host `long double` is a build error |
| `__m128`/`__m256` by value | SSE+SSEUP in one xmm/ymm (AVX build) | — | libraries take `Vec128`/`Vec256` (aligned byte structs), thunk copies `ymm[i]`. None of the 3,748 current exports takes one (PRX_AUDIT); the generator supports it for callbacks |

### 3.2 Varargs

* **Calling a variadic import** (`printf`, `sceKernelFcntl`, `_open`, `asprintf`, …): the native implementation
  is written as a `v`-form taking `GuestVaList*`. The thunk builds a SysV-compatible `va_list` from the ctx:
  ```
  struct { u64 gp[6]; u8 xmm[8][16]; } save;   // reg_save_area, 176 bytes, filled from ctx
  GuestVaList va{ .gp_offset = 8*fixed_gp, .fp_offset = 48 + 16*fixed_fp,
                  .overflow_arg_area = c->gpr[RSP] + 8 + named_stack_bytes, .reg_save_area = &save };
  // named_stack_bytes: size of the named arguments' stack area, laid out per §3 item 2
  ```
  `al` (number of vector regs used) is ignored for correctness (all 8 xmm are copied, 128 bytes).
  The save area lives on the host stack; the struct layout is identical to what guest code would build, so
  a `GuestVaList*` can be passed on to guest `v*` functions too.
* **Receiving a guest `va_list`** (`vprintf(fmt, ap)`): the argument is a pointer to the guest's 24-byte
  `{gp_offset, fp_offset, overflow_arg_area, reg_save_area}` in guest memory; the library reads it in place
  (identity mapping). libc's existing SysV decoder (`WindowsFormatting.hpp` `FormatArguments`) is reused for
  both cases; the Linux path that forwards a guest `va_list` to host `vfprintf` is deleted on our build.
* **Native → guest variadic calls** do not occur in the libraries (checked: no library calls a guest
  variadic callback); if one appears the generator fails the build.

## 4. Library-side declarations

* `APS5_VABI` expands to nothing on our build. The thunk layer is the only code that knows SysV.
* Every guest callback type in a library **MUST** be spelled `rt::GuestFn<R(Args...)>` (a 64-bit guest
  address wrapper; calling it goes through §5). A raw C function pointer to guest code is a type error.
  Porting step: replace the 112 `APS5_VABI*` callback typedefs and all unattributed callback parameters
  (PRX_AUDIT §1).
* Diagnostics use `rt::CurrentGuestReturnAddress()` (reads `[ctx.rsp]` at thunk entry) instead of
  `__builtin_return_address(0)`.

## 5. Native → guest calls (callbacks, thread entries)

`GuestFn<R(Args...)>::operator()(args...)`:

1. `GuestContext* c = rt::CurrentContext()` (host `thread_local`; every thread that may run guest code has
   one, §6). If the thread has none (a host-created worker such as the audio callback or a Metal completion
   handler), the call is **forbidden**: such callbacks are marshalled to a guest thread (e.g. libSceAudioOut
   never calls guest code from the CoreAudio thread). Violations abort.
2. Save the caller-visible part of the context that a nested guest call may clobber and the outer guest
   frame still needs: the outer guest code is blocked inside a native call, and SysV lets callees clobber
   rax, rcx, rdx, rsi, rdi, r8–r11, xmm0–15 and flags — so only `rip`, `rsp` and the callee-saved set need
   to be equal on return, and guest code preserves the callee-saved set itself. The bridge therefore saves
   `rsp`, `rip` and (defensively, cheap) the full GPR block and restores it after the call.
3. Marshal arguments by the same generated classifier (§3.1, reversed): INTEGER → rdi, rsi, rdx, rcx, r8,
   r9, then guest stack; SSE → xmm0–7; MEMORY structs copied to the guest stack; >16-byte returns: allocate
   the buffer on the guest stack, pass it in rdi. Stack layout per §3 item 2. **MUST:** integer arguments
   narrower than 32 bits (`bool`, `char`, `short`) are sign/zero-extended to at least 32 bits in the
   register or stack slot: the PS5 compiler (clang) relies on the caller doing it
   (`int f(signed char c){return c;}` compiles to `movl %edi,%eax`, no `movsbl`; pinned by
   `tests/abi/check_sysv_ps5.py`), so upper garbage would reach guest code as a wrong value.
4. Align: `rsp = (rsp - 128 /*red zone of the interrupted frame, see §8*/ - argbytes) & ~(A - 1)` with
   `A = max(16, largest alignment of a stack argument)` — 32 when an `__m256` goes on the stack, whose callee
   reads it with an aligned `vmovaps` — store stack args, then push the **return sentinel** (a guest VA inside
   a reserved, never-mapped page registered in the address table as `rt_return_to_host`), so a guest frame
   walker sees a terminated chain. Entry `rsp + 8` ≡ 0 (mod A), as SysV requires.
5. `native_entry = GuestAddressTable::Lookup(fn.address)` (miss → abort with VA), then call
   `native_entry(c)`. When the recompiled callee executes `ret`, it pops the sentinel and returns natively
   to the bridge (the recompiled `ret` sees an unexpected return value only if the stack was smashed).
6. Read the result from rax/rdx/xmm0/xmm1/st0 by class, **truncated to the declared type** (the guest
   leaves bits above a `bool`/`char`/`short`/`int` result undefined); restore the saved context.

Re-entrancy (guest → native → guest → native …) needs nothing more: every level is a native frame on the one
host stack and a guest frame on the one guest stack.

## 6. Threads, fibers, contexts, setjmp

### 6.1 Threads

`scePthreadCreate(thread, attr, GuestFn<void*(void*)> entry, arg, name)`:

* Guest stack: allocated from the stack arena (guest memory), size from `attr` (PS5 default 64 KiB … several
  MiB), with a PROT_NONE guard page (16 KiB) below it.
* Host stack: `platform::CreateThread` with `stack_size = max(2 × guest_stack, 512 KiB)` rounded to 16 KiB.
  Native frames of recompiled code mirror guest frames one-to-one; ×2 covers spill-heavy native frames.
  Host stack overflow hits the platform guard page and is reported with the guest backtrace.
* Thread start: allocate `GuestContext` (64-byte aligned, host heap), guest TLS block (§7), set
  `ctx->rsp = guest_stack_top - 8` with the sentinel pushed, `rdi = arg`, then call through §5. The return value
  goes to `scePthreadExit`.
* Priorities/affinity: PS5 priority → QoS class (`platform::ThreadOptions::qos`); PS5 CPU masks are a hint
  only (`platform::SetThreadAffinityHint`; Apple Silicon has no hard affinity).

### 6.2 Fibers (libSceFiber), ucontext (libSceLibcInternal), libkernel UserContext

A fiber switch must switch **both** stacks. Each fiber owns: guest stack (game-provided memory, as on PS5),
a saved guest callee-saved set (rbx, rbp, r12–r15, rsp, rip, MXCSR, x87 CW) in the guest-visible
`FiberCpuContext`, and a **host stack slice** (allocated by the runtime, 256 KiB, pooled). The switch is a
small arm64 assembly routine (`platform/macos/context_switch_arm64.S`, open item) that saves x19–x29, lr, sp,
d8–d15 and FPCR of the current host context and loads the target's; the guest part is a plain struct copy in
`GuestContext`. A first switch into a fiber starts its guest entry through §5 on the new host slice. The x86
asm in `libSceFiber/Export.cpp:113-140` is deleted on our build.

### 6.3 setjmp/longjmp

Recompiler intrinsics, not library calls:
* `setjmp(buf)`: store the guest state exactly as AnyPS5's 96-byte layout (guest return address, rbx, rsp,
  rbp, r12–r15, MXCSR, x87 CW) into `buf` (so guest code that inspects it still works) **and** register a
  host record `{buf, host sp, host fp, host lr, resume block}` in a per-thread table keyed by `buf`.
* `longjmp(buf, v)`: look up the host record (miss → abort), restore guest registers from `buf`, `rax = v ? v : 1`,
  and restore the host sp/fp/lr to the frame that called setjmp, continuing at the recompiled resume block.
  Host frames in between (library code) are discarded, same C semantics as on PS5. The record is dropped when
  the setjmp frame returns (its native epilogue pops entries whose host sp is below the current one).

## 7. TLS (`fs` base) on macOS

PS5 is FreeBSD amd64: TLS variant II. `fs:[0]` holds the TCB self pointer; the static TLS blocks of the
initially loaded modules sit **below** the TCB at fixed negative offsets; `fs:[8]` is the DTV pointer;
dynamic TLS goes through `__tls_get_addr(tls_index*)` (NID `vNe1w4diLCs`, which AnyPS5 already routes to
`Aps5GuestTlsGetAddr`).

* Per guest thread the runtime allocates, in the stack/TLS arena: `[static TLS image of all initial modules,
  aligned to max p_align][TCB {self, dtv, …}]`, initialises each block from the module's `PT_TLS` template
  (tdata copy + tbss zero), and sets `ctx->fs_base = &TCB`.
* The recompiler lowers every `fs:`-prefixed memory operand to `ctx->fs_base + ea` and `gs:` to
  `ctx->gs_base + ea`; `rdfsbase/wrfsbase/rdgsbase/wrgsbase` read/write those fields, as does the
  `amd64_set_fsbase` sysarch path. There is no host `fs` involvement at all, so macOS's TPIDRRO_EL0 (host
  TLS) is untouched and host `thread_local` in the libraries keeps working.
* Modules loaded later (`sceKernelLoadStartModule`) get dynamic TLS: the DTV grows lazily, blocks are
  allocated on first `__tls_get_addr`.
* Fibers do **not** switch `fs_base` (they share the thread's TLS, as on PS5).
* Guest thread exit runs TLS destructors registered through libc (`__cxa_thread_atexit`) via §5 before the
  block is freed.

## 8. Signals, faults and exceptions

Host: POSIX signals with `SA_SIGINFO | SA_ONSTACK`, a per-thread `sigaltstack` (64 KiB). (macOS raises Mach
exceptions first; with no Mach handler installed they become SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP. LLDB
intercepts EXC_BAD_ACCESS: use `process handle -s false SIGSEGV SIGBUS` when debugging.)

### 8.1 Classes of fault

1. **Write-watch / GPU-coherency faults** on guest pages (`GuestWriteWatch`, AgcDriver): resolved by
   address only (unprotect, mark dirty, return). Works unchanged on arm64: `si_addr` is the data address.
   Note: macOS reports these as **SIGBUS** for some mapping kinds and SIGSEGV for others — handle both.
2. **Guest bugs / guest exception handlers** (`sceKernelInstallExceptionHandler`, used by UE for crash
   reporting): reconstruct the guest view from the arm64 `mcontext` (pinned registers per §1.1 + `ctx` memory)
   and the recompiler's **PC map** (native PC range → guest instruction address; emitted per image, sorted).
   Build the FreeBSD `ucontext` the guest expects (AnyPS5's `UserMcontext`, `fsbase` at 0x2e0) on the guest
   signal stack, skipping the 128-byte red zone, and call the handler via §5. Resuming after the handler:
   * unchanged `rip` → resume the faulting native instruction (pinned registers rewritten from the possibly
     modified ucontext);
   * changed `rip` → only allowed when the new `rip` is in the address table (a block entry); otherwise abort
     with both addresses. This covers handlers that skip or redirect; arbitrary mid-block resumption is not
     supported and fails loudly.
3. **Faults inside library code** are host bugs: abort with the host backtrace plus the guest backtrace
   (walk guest rbp chain from `ctx`).

### 8.2 x86 exceptions without a host equivalent

`#DE` (integer divide by zero/overflow) does not trap on arm64: the recompiler emits explicit checks and
raises the guest SIGFPE path. Misaligned `movaps`/`cmpxchg16b` (`#GP`) are checked only where the difftest
corpus proves the game relies on them (default: not checked; arm64 tolerates the access).

### 8.3 C++ exceptions thrown by guest code

Guest code links the guest-facing Itanium ABI from libc (`__cxa_throw`, `_Unwind_RaiseException`, …), and
every frame between throw and catch is a recompiled guest frame. Design: **unwind in guest terms**.

* Because the guest stack is real (§1 item 2) and guest rbp/rsp are exact at every call site, a guest-side
  unwinder (libunwind's x86-64 DWARF engine compiled for arm64 hosts, operating on a `GuestContext` instead of
  machine registers, reading the game's own `.eh_frame`/`.gcc_except_table` from guest memory) can walk the
  guest frames and run the guest personality routine (itself recompiled guest code, called via §5).
* Landing pads are guest addresses; the recompiler adds every LSDA landing pad to the address table.
* To transfer control, the host stack must be cut back to the native frame of the catching function. Each
  recompiled function that has landing pads (known statically from its LSDA) registers a host frame record
  on entry (`{guest CFA, host sp, host fp}` pushed on a per-thread list, popped on exit); `_Unwind_Resume`/
  phase 2 restores that host frame, writes the guest registers recovered by the unwinder into `ctx`, and jumps
  to the landing pad's native entry. Functions without landing pads pay nothing.
* Native library frames in the middle (a guest callback throwing through `qsort`) are not unwound through;
  that throw aborts with a diagnostic (the PS5 libraries are C and do not support it either).
* AnyPS5's current approach (host `_Unwind_*` over relinked x86 frames, `libc/src/exception/*`) is replaced on
  our build.

### 8.4 Asynchronous guest signals

`pthread_kill`/`sceKernel*` signals aimed at a guest thread set a bit in `ctx->pending` and, if the thread is
blocked in a platform wait, interrupt it (the futex/condvar waits in `platform::sync` return `Interrupted`).
Delivery happens at the next bridge crossing (thunk entry/exit) — recompiled code is not interrupted
mid-block. Guest code that spins without ever calling a library and expects a signal is not supported
(not seen in UE titles); the recompiler may add a pending check on loop back-edges if one is found.

## 9. Pages: macOS 16 KiB vs PS5 4/16/64 KiB

* Host page = 16 KiB on macOS arm64 (`vm_page_size`), 4 KiB on the Linux test host; code queries
  `platform::PageSize()` and never hard-codes it. All `platform::` memory calls require page-aligned
  arguments and return `Err::Unaligned` otherwise (fail loudly).
* PS5 user mappings are 16 KiB-granular (AnyPS5 `PS5_PAGE_SIZE = 0x4000`; direct memory alignment ≥16 KiB;
  GPU-visible mappings use 64 KiB / 2 MiB alignment, which are multiples). These map 1:1 onto host pages.
* PS5 ELF segments are 16 KiB aligned; recompiled images are our own Mach-O dylibs, so guest data segments are
  placed at 16 KiB boundaries by construction.
* 4 KiB-granular requests (FreeBSD-level `mmap`/`mprotect` with 4 KiB alignment, e.g. guard pages carved by a
  game allocator) are handled by libkernel's region table, not the host:
  * protections are tracked per 4 KiB in the guest view; the host page gets the **union** of the
    protections of its four quarters (so legal accesses never fault);
  * a 4 KiB `PROT_NONE` guard inside an otherwise accessible host page therefore does not fault on the host;
    this is logged once per range. It changes behaviour only for a guest that relies on the guard faulting
    (crash detection);
  * unmapping part of a host page keeps the host page mapped until all four quarters are unmapped; partially
    unmapped quarters are zero-filled on the next guest map of that range.
* `MAP_FIXED` semantics: POSIX `mmap(MAP_FIXED)` on macOS silently replaces, like Linux; we never call it on
  addresses outside our reservations. `MAP_FIXED_NOREPLACE` does not exist on macOS → `mach_vm_map` with
  `VM_FLAGS_FIXED` (fails with `KERN_NO_SPACE` when occupied); replacement inside a reservation uses
  `VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE`.
* **Direct memory aliasing.** PS5 direct memory is physical memory that can be mapped at several VAs. Host:
  `platform::SharedMemory`, a set of named Mach memory entries of 1 GiB each (`mach_make_memory_entry_64`
  with `MAP_MEM_NAMED_CREATE`, lazily backed; chunked so 13.5 GiB never depends on the kernel's maximum
  size for one entry), and each `sceKernelMapDirectMemory` becomes
  `mach_vm_map(entry, offset, VM_FLAGS_FIXED|VM_FLAGS_OVERWRITE, copy=FALSE)` per chunk the view touches,
  placed contiguously — true shared aliases.
  (Linux test host: `memfd_create` + `mmap(MAP_SHARED|MAP_FIXED)`, matching AnyPS5.) Pages are committed on
  first touch, so 13.5 GiB of PS5 direct memory costs only what the game touches — which on a 16 GB Mac is
  the real budget (open item R-6: measure SH's resident set once runs are allowed).
* Metal sees guest memory through `newBufferWithBytesNoCopy:length:` on 16 KiB-aligned ranges of these
  mappings (shared storage, unified memory, zero copies).

## 10. Reconciliation with the recompiler's current contract

The recompiler workstream started in parallel and already has a contract in `recomp/runtime/recomp_rt.h`
(`RecompCtx`, read 2026-10-14). It agrees with this design on: identity mapping; one native function
`void f(RecompCtx*)` per guest function; guest `call` pushes the guest return address onto the guest stack and
calls natively; GPRs in x86 encoding order, spilled to the context at calls; `fs_base`/`gs_base` in the
context; a guest-VA → native table with a hard error on a miss (`recomp_lookup`, `recomp_bad_jump`); guest
tail calls as `musttail`.

The differences found here (vector state, MXCSR/x87, flags form, diagnostics PC name, bridge thread fields)
are settled by `shared/guest_state.h` (review R-0, R-7): the recompiler's unpacked flag bytes are kept
(thunks never read flags; the fault handler and `popfq`/signal frames use `rt_gs_get/set_rflags`), its field
names stay valid as union aliases, and the bridge fields were added after its `ymm` block. Still open on the
recompiler side: the `ret` check (item RC-CF-RETCHK) — without it, return-address manipulation silently
returns to the wrong place.

## 11. Open questions for review

1. Register pinning (§1.1) is a recommendation; the recompiler may choose a different map as long as it
   publishes it, because the fault handler (§8.1) depends on it.
2. Return-address check cost (§1 item 2): one compare per `ret`; measure in the recompiler benchmarks.
3. Whether UE on PS5 uses `gs:` at all (expect not); the recompiler should report counts per image.
4. The guest-side unwinder (§8.3) is the largest single piece of new runtime code; it needs its own design
   review and differential tests against x86 unwinding of the same snippets.
