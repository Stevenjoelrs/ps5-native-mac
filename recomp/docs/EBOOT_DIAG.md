# Silent Hill eboot diagnostics (merged into recomp master)

Input: Mac `<workdir>/elf/eboot.elf` (PPSA10112, 148,027,208 B, sha256 a8c7cb4e…0ce0ff).
Compile only (`recompc eboot.elf -o …`, fail-loud, nothing executed). Built and run on the Mac
(`mac/diag_sync.sh`, `diag_run.sh NAME`); the sandbox OOMs (peak footprint ~19 GB).

| class | 09b55fd | 80dc140 (JT next-ref) | 46d9d18 (two guards) | master 9c465eb |
|---|---:|---:|---:|---:|
| overlap | 677 | 5 | 5 | 0 |
| undecodable | 56 | 1 | 1 | 0 |
| jump-table dominance | 51 | 43 | 3 | 0 |
| unlifted `int N` | 8 | 8 | 8 | 0 |
| unsupported operand form | 8 | 0 | 0 | 0 |
| **total** | **800** | **57** | **17** | **0** |

Instructions 17,340,778 -> 17,314,899 (junk decoded through bad table entries removed); 296,977 functions
on eboot-diag. Master (with c01d5ec RIP-relative LEA seeding): **332,373 functions, 18,958,984
instructions, 0 errors, exit 0** (Mac run m2, `mac/diag_run.sh m2`). Warnings: 97 jump tables with no
proven bound (each limited by next-ref), 15,048 indirect jmps dispatched through the function table.

## Root causes
- **Overlap / undecodable / operand forms (741)**: not shared tails or interior entries. All 55 affected
  functions contained an *unbounded* relative jump table that read on (up to 4096 entries) into the
  next table, whose entries are relative to another base. Junk targets landed inside instructions.
  Fix 80dc140: an unproven table stops at the next data address referenced by any decoded instruction.
- **Dominance (40 of 43)**: clang's second `cmp idx, imm; jbe dispatch` into a shared switch dispatch.
  Fix 46d9d18 accepts such an entry when the cmp checks the register that holds the index at the entry
  point and its bound fits the proven table size.

## Remaining 17 -> 0 (master 8ec7dcf..9c465eb)
- **3 dominance (8ec7dcf, 9c465eb)**: not table-into-table. `jmp rax` at 0x4a3f836 / 0x55cf683 /
  0x55cf69c are function-pointer tail calls in a switch's case blocks (`mov rax, [rax+0x38]; jmp rax`);
  the backward load search crossed the switch's own `jmp rax` and took its `movsxd; add` as their table
  load, making phantom tables whose "guarded range" the real table's targets entered. The load must now
  reach the jmp straight-line with the target register unwritten. A fourth site, 0x1559f92, was a
  *silent* misidentification of the same kind (it would have lifted a tail call as a switch). The base
  `lea r, [rip+T]` may still be found across calls when r is SysV callee-saved and nothing else writes
  it (9c465eb; 4 real tables 0x53ed738, 0x53ed87c, 0x53fde6f, 0x53fe4ca hoist `lea r12/r13/r15` above a
  loop that calls out). Across the whole eboot exactly those 4 jmps changed classification
  (table -> dispatch) versus the old search; none was lost.
- **6 in sub_25e22d0 (c1d12d8)**: `mov edx, ebx; cmp ebx, 0xf; ja; mov eax, edx; table[rax]`. A copy
  t <- g before the guard, with neither written in between, makes `cmp g` bound t. The copy must
  zero-extend a source no wider than the compared width (mov r32,r32; mov r64,r64 under a 64-bit cmp;
  movzx), and (copy, jmp] must be entered only by fall-through (JumpTable::guardLo).
- **1 overlap in sub_40b1ed0 (fbc4733)**: `movzx r12d, bl; ...; call; ...; cmp bl, 0x11; ja; table[r12]`.
  The copy survives the call because rbx and r12 are SysV callee-saved; bound 18 instead of an
  unbounded read into junk entries.
- **8 `int 0x41` (00fa095)**: see below.

## `int N` -> `recomp_rt_int(n, ctx, site)` (00fa095)
All 8 eboot sites are `int 0x41` in sub_124d6xx..124ebxx, each behind `mov al, [flag]; test al, al;
je skip; call <log>; int 0x41` with code continuing after the int: a debug-assert break taken only when
a debugger flag is set (0x45 is the same family; none in this eboot).
- **PS5 (FreeBSD amd64) semantics**: only vectors 3 (#BP) and 4 (#OF) are user gates (SEL_UPL); any
  other `int n` at CPL3 raises #GP with error code `n*8+2` (IDT bit) reported at the int (a fault).
  FreeBSD trap() maps a user T_PROTFLT to SIGBUS / BUS_OBJERR. With no debugger attached the process
  receives SIGBUS: its handler if it installed one, else the default action (abnormal termination).
- **AnyPS5**: never rewrites `CD 41` (its decoder only sizes it; Amd64OnlyConverterTests keep it); the
  byte runs natively, so the host faults the same way (Windows access violation, Linux SIGSEGV) and its
  CrashReport handler treats it as fatal.
- **Lowering**: the generated code spills state and calls `recomp_rt_int(n, c, site)`. It raises
  RECOMP_EXC_GP (info = error code, last_pc = the int) through recomp_exception_hook, which libkernel
  maps to the guest SIGBUS/BUS_OBJERR; `int 3`/`int 4` raise #BP/#OF as traps (last_pc = site+2,
  SIGTRAP). If the hook leaves last_pc at site+2 (a handler that resumes after the break, or a kernel
  that treats 0x41 as a user debug trap), recomp_rt_int returns 1 and execution falls through with the
  state reloaded; otherwise it resumes at last_pc via recomp_resume (aborts if not an entry). With no hook
  installed it raises host SIGBUS (SIGTRAP for 3, SIGFPE for 4 as FreeBSD trap() T_OFLOW) with the default disposition, i.e. the PS5 default
  action. `int 0x80` (FreeBSD ia32 syscall gate, no defined PS5 64-bit meaning) stays a compile error.
- **Open (tracker)**: libkernel's exception hook must translate RECOMP_EXC_GP with info `(n<<3)|2` to the
  guest SIGBUS/BUS_OBJERR (and #BP/#OF to SIGTRAP); the hook is not installed anywhere yet.
- Tests: liftchecks/int_n, int_0x80; tests/rt faults do_int41 (hook at +5 info 0x20a; resume after -> 7;
  no hook -> SIGBUS), do_int3n (#BP at +7; no hook -> SIGTRAP).

## PRX modules (41)
`mac/prx_run.sh m2` over <workdir>/elf/*.unself (40 .prx + right.sprx): **0 errors in all 41**, every
module exit 0. Largest: libSceNpCppWebApi 42,115 functions / 1,102,953 instructions, libc 2,640 /
183,195, izotope 560 / 44,826, libSceFace 517 / 31,084. Per-module table: Mac
<workdir>/recomp-diag/m2.prx.tsv.

## Previous remaining list (17, eboot-diag 85fedc7)
- 8 `int N` (unlifted; software interrupts, need a runtime trap decision).
- 6 in sub_25e22d0: unbounded table at 0x25e250e. The guard `cmp ebx, 0xf` checks ebx, and the index
  comes from `mov edx, ebx` placed *before* the guard (copy equivalence is not tracked), so 30 entries
  are taken and the tail runs past the real 16.
- 1 in sub_40b1ed0 (overlap at 0x40ba468, unbounded table at 0x40b20c7).
- 3 dominance: another jump table's targets land inside the guarded range (0x4a3f836, 0x55cf683, 0x55cf69c).
- 0x300d8-style cross-block bounds (`movzx ecx, al` in a predecessor block) stay unbounded; next-ref limits them.
