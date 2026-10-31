# Second-pass semantic review

This review covers the corpus semantics, the compare masks and the golden files.
Reviewer: the difftest author's own review pass (a second independent review is still
recommended). Date: 2026-10-14.

## Method

1. **Independent reference model.** `tools/refmodel.py`, `refmodel_simd.py`, `refmodel_x87.py`
   and `softfloat_ref.py` re-derive each test's final state from the instruction definitions in
   the Intel SDM Vol. 1–2 and the AMD APM Vol. 3. They do not use QEMU. FP results come from
   exact `Fraction` arithmetic with the x86 rules for rounding control, DAZ, NaN propagation,
   real indefinite and integer indefinite. x87 results use the same exact arithmetic in the
   80-bit format with PC, RC, C1 and masked exceptions. The model is compared with
   `golden/*.jsonl` on every element the corpus marks as defined.
2. **Flag masks checked against both vendors.** Every `rflags_mask` was checked against the
   per-instruction flag definitions in the Intel SDM. It was also checked against **AMD APM
   Vol. 3 rev 3.36, Table F-1 "Instruction Effects on RFLAGS"** and the BMI pages
   (mirror: https://www.scs.stanford.edu/~zyedidia/docs/x86/amd-manual-v3.pdf). Zen 2 is the
   PS5 CPU, so a flag counts as defined only when **both** vendors define it.
3. **Primary sources for NaN rules.** SDM Vol. 1 Table 4-7, and the Intel *Floating-Point
   Reference Sheet for Intel Architecture* v2.13
   (https://cdrdv2-public.intel.com/786447/floating-point-reference-sheet-for-intel-architecture.pdf),
   which gives the SSE add/sub/mul/div and FMA NaN tables.
4. **Targeted QEMU probes.** Small x86 programs run under qemu-x86_64 where a suspicion needed
   confirmation, for example the MXCSR.DE probe.

## Result

| | Records |
|---|---|
| Golden records | 8097 (116 corrected) |
| Agree with the reference model after the fixes below | **7877** |
| Disagree | **0** |
| Not modelled (still differential-tested against QEMU goldens) | 220 |

The 220 records that are not modelled are:
- PCMPxSTRx: 96
- multi-instruction misc snippets (push/pop/call/enter/popf sequences): 81
- AES-NI: 18
- x87 fprem/fprem1/fscale/fxtract/ftst/fxam: 39
- jrcxz/loop variants with 3-line bodies: 3
- cmpxchg/fence sequences: 3
- FTZ with a denormal result: 11

These goldens are QEMU output and have not been independently verified.

## Findings and fixes (each one committed separately)

### Corpus and mask findings
| # | Finding | Fix |
|---|---|---|
| R1 | BT/BTS/BTR/BTC leave ZF unaffected on Intel, but AMD Table F-1 marks ZF **U** | Mask kept as CF\|DF (confirmed correct) |
| R2 | FCOMI/FUCOMI(P): AMD Table F-1 lists only ZF/PF/CF as affected, so OF/SF/AF are left alone on AMD. The Intel text treats them differently | Mask kept as ZF\|PF\|CF\|DF to stay vendor-neutral |
| R3 | SHL/SHR/SAR on 8- or 16-bit operands with count ≥ size: Intel says CF is undefined, AMD says Mod | CF masked (Intel-undefined) |
| R4 | BSF/BSR with a zero source and a 32-bit destination: whether the upper half is zeroed is vendor-specific (AMD: destination unchanged) | Destination marked undefined for that case only. The 16- and 64-bit forms check "unchanged" |
| R5 | MXCSR.DE is never set by QEMU for denormal SSE/AVX/FMA/F16C inputs. Probe: `addss 0x00000001, 1.0` gives MXCSR 0x1fa0, where hardware gives 0x1fa2 | `mxcsr.DE` is marked undefined in the 801 tests that read a denormal lane with DAZ=0. The other MXCSR bits are still compared |

All other masks match both manuals: IMUL/MUL (SF/ZF/AF/PF U), DIV/IDIV (all U), BZHI, BEXTR
(SF U), ANDN, BLSI/BLSMSK/BLSR, LZCNT/TZCNT (OF/SF/AF/PF U), POPCNT (all defined),
logic ops (AF U), rotates (OF U for count ≠ 1), and SHLD/SHRD (OF U for count ≠ 1, AF U).

### Golden findings (QEMU 10.0.13 vs the architecture), corrected via `golden/corrections.json`
| # | Deviation | Records |
|---|---|---|
| Q1 | SSE/AVX two-NaN propagation: QEMU uses the x87 rule (prefer the QNaN or the larger significand). The architecture returns the **first source NaN, quieted** | 52 |
| Q2 | x87 C1 round-up indicator is never set after an inexact rounding | 52 |
| Q3 | x87 stack overflow/underflow is not detected. Expected: IE+SF, C1, and real indefinite pushed | 4 |
| Q4 | x87 DE is not raised for denormal 80-bit operands | 3 |
| Q5 | x87 precision control is wrongly applied to FLD/FCOM m32/m64 operands, giving a rounded load and a spurious PE | 2 |
| Q6 | FPREM: precision control applied to the (always exact) remainder, plus a spurious PE. `x87.fprem.0005` (PC=24, exponent(ST0) < exponent(ST1)) must leave ST0 unchanged with no PE. SDM Vol.1 8.1.5.2 (PC affects only FADD/FSUB/FMUL/FDIV/FSQRT and their variants), SDM Vol.2 FPREM (exact result, no #P), AMD APM Vol.5 FPREM | 1 |
| Q7 | FPREM1: no DE for a denormal 80-bit operand (the Q4 deviation on an instruction the model does not cover). SDM Vol.2 FPREM1 "#D Source operand is a denormal value"; AMD APM Vol.5 FPREM1 "DE" | 2 |

Each correction is applied only when the model and QEMU differ **solely** in the deviating
field: NaN lanes, or the listed FSW bits and ST values. QEMU's original values stay in each
golden record under `reference`, and the record's `corrected` field holds the reason. The raw
QEMU run therefore differs from golden on exactly these 116 records, by design. Q6/Q7 (3 records,
2026-10-14, [recomp-x87]) were found by the recompiler's exact soft-x87 runtime on records the
reference model does not cover (fprem/fprem1); each was checked by hand against the cited pages. FMA NaN
propagation (first NaN of X, Y, Z) was checked against the Intel table, and QEMU is **correct**
there: all 380 FMA records agree, including the multi-NaN stress tests.

### Model bugs found and fixed during the review (not in the corpus)
- crc32 r64: the initial CRC was not masked to 32 bits.
- Gather element count for q-index/d-element forms.
- Missing alignment #GP rules for legacy SSE and CMPXCHG16B.

All of these were fixed in the model before the goldens were judged.

## What the recompiler should take from this
- x86 NaN selection differs from ARM's default (ARM prefers the first SNaN, then the first
  QNaN). The `nan2.*` and `nan3.*` tests check this.
- x87 C1, DE and stack-fault behaviour are now in the goldens. A double-precision x87 lowering
  will fail the 80-bit-value and status tests. That is intended: any such deviation has to be a
  documented decision.
- The `recomp/` workstream uses qemu-x86_64 11.1.2 as its own oracle. Its Q1–Q5 behaviour
  should be assumed the same until checked.

## Residual risk
- Goldens come from emulation, not Zen 2 silicon. Regenerate them with `make golden X86_EXEC=`
  on a real AMD machine when one is available, and diff against `reference`/`corrected`.
- MXCSR IE/ZE/OE/UE/PE flags were spot-checked by probe but not modelled exhaustively.
- MP+nt's relaxed outcome cannot be observed under QEMU, which treats `movnti` as a normal
  store. The allowed set is still correct.
