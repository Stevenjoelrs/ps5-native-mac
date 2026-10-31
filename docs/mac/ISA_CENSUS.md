# ISA_CENSUS — PPSA10112 instruction census (eboot + the game's own prx)

Point-in-time survey (2026-10-14) of a local copy of the title. The helper scripts named below (`mac/*.py`, `mac/*.sh`) are not part of this repository. **Static, data-only**: each
module's executable PT_LOAD(s) were copied into a section-bearing x86-64 ELF (`mac/mkwrapx.py`) and linear-swept with
`xcrun objdump -d` (Apple LLVM 21). Nothing was executed or loaded; the game folder was only read.

Inputs: `<workdir>/elf/eboot.elf` (X segment 91,575,500 B) + 41 unwrapped prx/sprx (`elf/*.unself`: 6 sce_module,
34 prx/, right.sprx); 99,182,036 B of executable bytes in total.
Scripts: `mac/census3.sh` (histograms + up to 4 distinct encodings per mnemonic per module; prefix-only lines such as
`lock` are merged into the following instruction), `mac/forms.sh` (fs:/gs:/addr32 operand forms, special-instruction
sites), `mac/isa_classify.py` (grouping). Raw data: `mac/data/census/v3/*.tsv|*.samp`, `mac/data/census/forms/`,
`mac/data/isa_summary.json`.

**Caveat:** linear sweep also decodes int3 padding, jump tables and any data inside text, so rare-opcode counts are
upper bounds (e.g. the 5 `insb/insl` in libc.prx and its 4 `<unknown>` are almost certainly data). Exact figures need
recomp's recursive-descent coverage (RC-DISC-COV). VEX `vp*` integer ops are not split into AVX(xmm) vs AVX2(ymm) by
mnemonic; both are lifted.

## Totals
- eboot: **25,316,856** instructions (of which 2,953,854 `int3` + ~260k `nop*` padding/alignment).
- 41 prx/sprx: **2,314,533** instructions (libSceNpCppWebApi 1.42 M, libScePfs 278 k, libc 239 k, izotope 82 k, rest < 50 k).

## By ISA extension
| Group | eboot | % of eboot | prx (all 41) | distinct mnemonics |
|---|---:|---:|---:|---:|
| base x86-64 | 19,634,449 | 77.555% | 1,724,351 | 206 |
| trap/nop/pause | 3,214,057 | 12.695% | 402,423 | 7 |
| SSE..SSE4.1 (legacy enc.) | 1,338 | 0.005% | 96 | 21 |
| AVX fp (VEX) | 2,114,955 | 8.354% | 144,124 | 140 |
| AVX/AVX2 int (VEX vp*) | 187,286 | 0.740% | 23,655 | 120 |
| AVX/AVX2 fp | 66,845 | 0.264% | 3,683 | 2 |
| FMA3 | 39,045 | 0.154% | 5,661 | 53 |
| F16C | 154 | 0.001% | 12 | 2 |
| BMI1 | 25,874 | 0.102% | 1,206 | 10 |
| BMI2 | 18,174 | 0.072% | 3,037 | 11 |
| LZCNT(ABM) | 12,083 | 0.048% | 265 | 2 |
| ADX | 14 | 0.000% | 0 | 1 |
| MOVBE | 1,755 | 0.007% | 240 | 3 |
| SSE4.2/POPCNT | 728 | 0.003% | 126 | 8 |
| base (CX8/CX16) | 0 | 0.000% | 41 | 1 |
| PRFCHW | 34 | 0.000% | 52 | 1 |
| SSE4a | 2 | 0.000% | 0 | 1 |
| CPUID | 15 | 0.000% | 0 | 1 |
| x87/FXSR | 38 | 0.000% | 5,157 | 63 |
| system (syscall/int/io) | 10 | 0.000% | 400 | 3 |
| undecodable | 0 | 0.000% | 4 | 1 |

The eboot is built for Zen 2 with AVX on by default: SSE arithmetic is almost entirely VEX-encoded (2.11 M VEX fp vs
1,338 legacy SSE). No AVX-512, no VAES/VPCLMUL, no AES-NI/PCLMUL/SHA, no RDRAND/RDSEED, no TSX, no rdfsbase/wrfsbase.

## Per module (modules with > 20 k instructions or any special instruction)
| Module | instructions | x87 | int/ins | prefetchw |
|---|---:|---:|---:|---:|
| eboot | 25,316,856 | 38 | 10 | 34 |
| libSceNpCppWebApi.prx | 1,415,679 | 0 | 0 | 0 |
| libScePfs.prx | 278,319 | 0 | 229 | 52 |
| libc.prx | 239,496 | 5,157 | 170 | 0 |
| izotope.prx | 82,018 | 0 | 0 | 0 |
| libSceFace.prx | 45,135 | 0 | 0 | 0 |
| mcdsp.prx | 25,317 | 0 | 0 | 0 |
| auro.prx | 21,335 | 0 | 0 | 0 |
| libSceJobManager.prx | 12,156 | 0 | 1 | 0 |

## x87 (RC-X87-AUDIT)
- **eboot: 38 x87 instructions in total** — fstpl 12 faddl 11 fld 6 fldt 4 fld1 3 fstpt 1 fmull 1. No transcendental, no fsave/fxsave, no control-word writes.
- **prx: 5,157, all in the game-shipped `sce_module/libc.prx`** (long-double libm/printf paths); every other prx has 0.
  libc.prx: fldt 973, fstpt 664, fstp 644, fxch 473, fld 391, fldz 246, faddp 214, fmul 209, fucompi 172, fucomi 119, fmulp 113, fchs 89, fld1 75, flds 72, fadd 65, faddl 63, fsub 48, fsubp 46, fldl 46, fsubrp 43, fcmovne 36, fdivp 34, fabs 31, fmuls 23, fadds 22, fmull 21, fsubr 19, fdivrp 16, fcmovnbe 13, fstpl 11, fdiv 10, fnstsw 9, fnstcw 9, fisttpll 9, fildll 9, fcmovnb 9, wait 8, fstps 8, fnstenv 8, fisttpl 8, fcmove 8, fldcw 7, fprem1 6, fldenv 6, fisubl 6, fildl 6, fdivrl 6, fsqrt 5, fstl 4, fdivrs 4, fscale 3, fnclex 2, fistpll 2, filds 2, fdivs 2, fcmovu 2, fcmovb 2, fxtract 1, fxsave 1, fxrstor 1, fsts 1, frndint 1, fiadds 1.
- `fxsave`/`fxrstor` appear once each, only in libc.prx (setjmp/context-style code at 0x3b867/0x3b80b). No `xsave*`/`xrstor*` anywhere.
- Consequence: RC-X87's soft-extF80 runtime is needed for the 38 eboot sites (plus libc.prx only if libc.prx is
  recompiled rather than replaced by our libc port). The transcendentals in the lifter are not reached by the eboot.

## The specific instructions asked for
| Instruction | eboot | prx | Where |
|---|---:|---:|---|
| syscall | 0 | 0 | — (no raw syscalls; all kernel calls are imports) |
| rdtsc / rdtscp | 0 / 0 | 0 / 0 | — (time comes from sceKernelReadTsc imports) |
| cpuid | 15 | 0 | eboot 0x6bf723.. (one vendor/feature probe function, `xchg rbx,rbx` around each cpuid; compares "Auth"/"AMDi") |
| xsave/xsaveopt/xsavec/xrstor | 0 | 0 | — |
| fxsave / fxrstor | 0 | 1 / 1 | libc.prx |
| xgetbv | 0 | 0 | — |
| int imm8 | 10 | 395 | all `int $0x41` except 6× `int $0x45` (libc.prx); libScePfs 229, libc 165, JobManager 1. eboot site 0x124d735 is guarded by a global flag right after a call (debug-break/assert pattern) |
| prefetchw | 34 | 52 | eboot 0x51018c7.., libScePfs |
| insertq (SSE4a) | 2 | 0 | eboot 0x3c6e17c, 0x3c7f384 |
| crc32q | 0 | 2 | libSceJobManager |
| lock cmpxchg16b | 0 | 41 | libc.prx |
| mfence / sfence / lfence | 24 / 0 / 0 | 7 / 3 / 0 | |
| hlt | 0 | 5 | libc.prx (abort paths) |
| ud2 | 57,234 | 5,278 | trap after noreturn calls |

Locked RMWs — eboot: lock decl 31,346, lock incl 7,959, lock cmpxchgq 4,107, lock cmpxchgl 3,480, lock orl 528, lock xaddl 469, lock addq 94, lock addl 52, lock xaddq 36, lock incq 29, lock cmpxchgb 24, lock decq 4, lock incb 1. prx: lock cmpxchgq 94, lock cmpxchgl 42, lock cmpxchg16b 41, lock xaddq 28, lock cmpxchgb 27, lock incq 17, lock addq 7, lock xaddl 7, lock subq 6, lock xchgq 4, lock xchgb 4, lock xaddb 4, lock decq 4, lock incl 3, lock xchgl 3, lock decl 2, lock orl 2.
Operand forms (mac/forms.sh): fs-relative memory operands only (eboot 9× `movq %fs:0x0,%rax`, libc.prx 164× `movl ..,%fs:..`); **no gs:, no 32-bit address-size memory operands, no rep string ops** (1 stray `rep`).

## Recompiler refusal check (recompc @ recomp-gaps `gaps` 763cd47, 2026-10-14 ~00:05 IST)
Method (`mac/probe/`): every distinct sampled (mnemonic, encoding) from all 42 modules except control transfers and
int3/ud2/hlt — **11,653 encodings covering 657 mnemonics** — was copied as bytes into its own function (`probe.S`
→ zig cc x86_64 ELF, `.byte` + `ret`) and fed to `recompc --allow-unsupported` (test-only flag). Errors map back to
encodings via `probe_meta.json`. Not covered: jcc/jmp/call/ret/loop forms (RC-CF suites cover them), and encodings
beyond the 4 sampled per mnemonic per module (the forms scan above covers the risky addr32/segment cases; fs: forms were
probed separately: lifted via `c->fs_base`).

**Refused at 763cd47 (would stop a game build):**
| Mnemonic | eboot | prx | Owner / tracker |
|---|---:|---:|---|
| `prefetchw` (0F 0D /1) | 34 | 52 | recomp-gaps → **RC-PREFETCHW** (new): lift as a no-op hint like prefetcht0 (or arm64 PRFM PSTL1KEEP) |
| `int $0x41` / `int $0x45` | 10 | 395 | recomp-gaps + prx-port → **RC-INT41** (new): decide PS5 semantics (debug-break/assert trap) and raise the matching guest signal instead of refusing |
| `insb` / `insl` | 0 | 5 | libc.prx only, almost certainly data in text; recursive descent should never reach them. If it does, they are #GP at CPL3 → fault, not refuse (RC-INT41 note) |

Lifted fine (no error) at 763cd47: all 38 eboot x87 forms, cpuid, insertq, crc32q, lock cmpxchg16b, fxsave/fxrstor,
adcx, movbe, BMI1/2, LZCNT, F16C, FMA3 (incl. fmaddsub/fmsubadd), vpcmpestri/istri(m), all VEX fp/int, mfence/sfence,
prefetcht0/nta, fs: loads/stores. `ldmxcsr/vldmxcsr` lift with a runtime trap only if MXCSR.MM is set (7 encodings).
At the earlier `gaps` 5d05596 the same probe also refused `cpuid` (15) and `insertq` (2); b162373 (RC-SYS) and
2b5ae18 (SSE4a) closed them.
One probe artefact (`sub_f818`, an address-taken guess into zero padding between probe functions) is not a game finding.
