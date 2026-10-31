# RC-3b — independent re-review of the RC-3 x87/system fix pass (branch `gaps`)

Reviewer: review-rc3b (independent; not the author). Base reviewed: `gaps` @ `397a4ce`
(commits `f10276d` `bcdcea6` `381864e` `1f27601` `b86c08e` `3bbe483` `397a4ce`, plus `tests/rt/review_rc3.S`).
Spec: Intel SDM Vol.2 instruction pages (FCOMI/FUCOMI, FST/FSTP, FIST/FISTP, FISTTP, FBSTP, FLDENV, XSAVE,
XSAVEC, XSAVEOPT, XRSTOR; read via https://www.felixcloutier.com/x86/), SDM Vol.1 8.5.2, FreeBSD amd64 syscall return.

## Verdict: 6 ACCEPT, 1 REJECT (#1). `gaps` is NOT merged into master.

| # | Commit | Item | Verdict |
|---|---|---|---|
| 1 | `f10276d` | FCOMI/FCOMIP/FUCOMI/FUCOMIP clear OF SF AF | **REJECT** (unmasked-IE path) |
| 2 | `bcdcea6` | no DE on FST m32/m64, FIST/FISTP/FISTTP/FBSTP | ACCEPT |
| 3 | `381864e` | FLDENV/FRSTOR/FXRSTOR(64)/XRSTOR recompute ES/B | ACCEPT |
| 6 | `1f27601` | pack80 re-biased tiny shift defined | ACCEPT |
| 4 | `b86c08e` | XSAVE/XSAVE64/XSAVEOPT/XSAVEC/XRSTOR: no #MF | ACCEPT |
| 5 | `3bbe483` | compacted XSAVEC/XRSTOR layout, MXCSR, XSTATE_BV/XCOMP_BV | ACCEPT |
| 7 | `397a4ce` | syscall: r11 = final RFLAGS incl. result CF | ACCEPT |

## #1 FCOMI family — REJECT
SDM Vol.2 FCOMI/FCOMIP/FUCOMI/FUCOMIP, Description: "The FCOMI/FCOMIP and FUCOMI/FUCOMIP instructions set the
OF, SF, and AF flags to zero in the EFLAGS register **(regardless of whether an invalid-operation exception is
detected)**." Only ZF/PF/CF are conditional ("set only if the exception is masked").

The fix (`src/LiftX87.cpp` both DB and DF sites) puts `of = 0; sf = 0; af = 0;` inside `if (v != 0x80u)`, so
with an unmasked #IS/#IA OF/SF/AF keep their old values. The commit message states this as intended ("an
unmasked IE still leaves RFLAGS unchanged"); the SDM says otherwise. The masked paths are correct.

Repro (`reviews/RC-3b_repro.S`, built and run like `tests/rt/run_rt.sh`, -O0 and -O2 identical):
- `fcomi_is_unmasked`: FCW 0x37E, `fld1`, `mov al,0x7f; add al,1` (OF SF AF set), `fcomi st, st(1)` with ST(1)
  empty → returns RFLAGS & 0x8D5. **Expected 0x000, got 0x890 (2192).**
- `fucomip_snan_unmasked`: FCW 0x37E, ST1 = 1.0, ST0 = SNaN (m80 7FFF A000000000000000), CF=1, OF SF AF set,
  `fucomip st, st(1)` → **expected 0x001 (CF kept, OF/SF/AF cleared), got 0x891 (2193).**

Fix: move `of = 0; sf = 0; af = 0;` out of the `!= 0x80u` guard (keep ZF/PF/CF inside); add both probes to
`review_rc3.S`. The `x87_fcomi` runtime side (`runtime/recomp_x87.c:700`, 0x80 sentinel, no pop on unmasked
IE, masked #IS → 111) is correct; the header comment in `recomp_x87.h` ("0x80 = unmasked IE, RFLAGS left
unchanged") needs the same correction.

## #2 DE on stores/integer conversions — ACCEPT
SDM FST/FSTP: "If the value being stored is a denormal value, the denormal exception (#D) is not generated.
This condition is simply signaled as a numeric underflow exception (#U) condition"; exception list #IS #IA #U #O
#P. FIST/FISTP and FBSTP: #IS #IA #P; FISTTP: Invalid, Stack Invalid, Precision. `to_ieee` (only caller
`fst_ieee`) now routes a denormal/pseudo-denormal straight to `rnd()`, which gives masked UE|PE + signed 0, or
unmasked UE → store suppressed (return 3). `x87_fist`/`x87_fbstp` round under RC (FISTTP chop) with PE/C1.
Loads (FLD m32/m64, FCOM m32/m64, arithmetic) still raise DE — unchanged and correct (SDM Vol.1 8.5.2).
Note for RC-ZEN2-CONFIRM: AMD APM Vol.5 FST table not cross-checked here; the brief was SDM.

## #3 ES/B recompute — ACCEPT
`env_load` and `fx_legacy_x87_load` call `resummarise()` (ES = B = FSW[5:0] & ~FCW[5:0] ≠ 0; SF not maskable,
correctly excluded). FRSTOR uses `env_load`; XRSTOR x87 restore uses `fx_legacy_x87_load`; XRSTOR x87 init sets
FSW = 0. Matches Bochs `fldenv`/`fxrstor` behaviour and the SDM rule that a pending unmasked flag is reported at
the next waiting instruction. FLDENV/FRSTOR still take the pre-instruction #MF check (SDM FLDENV lists #MF).

## #6 pack80 — ACCEPT
`sh >= 0`: left shift keeps r < 2^63 (E < XEMIN ⇒ sh < 63 − msb); `sh < 0`: right shift with `-sh >= 128` → 0.
No UB remains for any (r, q). Extra UBSan (-fno-sanitize-recover=all) sweeps beyond the 4 ctest cases:
13,312 FSCALE cases (8 FCWs incl. UM unmasked/PC/RC variants, scales −2^31+5…+50000, 4 significands × 4 ST0
exponents) and 3,528 FMUL/FDIV cases on denormal/tiny operands: 0 reports. Chop (no PE/rounding) for a value
still below 2^(XEMIN−63) after the 24576 re-bias is an implementation choice in an SDM-undefined corner; documented
in the code comment.

## #4 XSAVE #MF absence — ACCEPT
SDM XSAVE, XSAVEC, XSAVEOPT, XRSTOR exception lists contain no #MF (checked); FXSAVE/FXRSTOR already had none.
`waitcheck()` removed only from the XRSTOR and XSAVE/XSAVEOPT/XSAVEC lifts; FWAIT, EMMS and every D8–DF
waiting form keep it; FN* control forms still skip it. XSAVES/XRSTORS remain #GP(0) at CPL3 (tests expect #13).

## #5 Compacted XSAVEC/XRSTOR — ACCEPT
XSAVEC vs SDM Operation: TO_BE_SAVED = RFBM & XINUSE, |= bit 1 if MXCSR ≠ 1F80H && RFBM[1]; SSE (XMM, MXCSR,
MXCSR_MASK) only with TO_BE_SAVED[1]; extended components at NEXT_FEATURE_OFFSET from 576 over RFBM bits (AVX
576); XSTATE_BV := TO_BE_SAVED; XCOMP_BV := RFBM | 2^63; no other header byte written. XINUSE[1] ignores MXCSR
(`sse_in_init` checks XMM only) as required. Standard XSAVE unchanged and correct (MXCSR if RFBM[1]|RFBM[2],
XSTATE_BV merge, only bytes 0–7 of the header).
XRSTOR compacted vs SDM: FORMAT = XCOMP_BV[62:0]; TO_BE_RESTORED = FORMAT & RFBM & XSTATE_BV; TO_BE_INITIALIZED
= (RFBM & ~XSTATE_BV) | (RFBM & ~FORMAT) (identical to the code's expression); SSE restore loads XMM + MXCSR,
SSE init zeroes XMM and sets MXCSR := 1F80H; RFBM[2] alone does not load MXCSR (SDM footnote: only the standard
form makes that exception); #GP checks (XCOMP_BV ⊄ XCR0, XSTATE_BV ⊄ FORMAT, header bytes 16–63) before any
change; MXCSR reserved-bit #GP only when MXCSR is loaded. Reviewer probes (`RC-3b_repro.S`), both PASS:
`xrstorc_forceinit` (XCOMP_BV 2^63|4, RFBM 7, MXCSR 0x1FA0 before → 0x1F80, x87 FSW 0) and `xsavec_roundtrip`
(XSAVEC RFBM 6 with MXCSR 0x1FA0, XMM 0 → XSTATE_BV 2; XRSTOR restores 0x1FA0).
Still open (already on tracker): XSAVE/XRSTOR without REX.W use the 64-bit FIP/FDP image.

## #7 syscall R11 — ACCEPT
`recomp_syscall` now writes r11 = `recomp_get_rflags(c)` after CF is set/cleared on both the success and error
paths; EJUSTRETURN (handler owns the whole context) and ERESTART (loop) leave it to the handler/next pass;
rcx = site + 2 unchanged. Matches FreeBSD amd64 sysretq (r11 ← tf_rflags after cpu_set_syscall_retval sets PSL_C).
No in-tree handler reads r11 on entry. Tests `syscall_r11_ok/err` pass at -O0/-O2.

## Neighbouring x87 code — no regressions found
Read: `x87_fcomi`, `fst_ieee`/`x87_fst_f80`, `x87_fist`, `x87_fbstp`, `rnd`/`round80`, `env_load`,
`fx_legacy_x87_load`, `x87_xsave`/`x87_xrstor`, `x87_in_init`/`sse_in_init`, lifter state group and wait/record
logic. FST m80 still exception-free on denormals; DE on loads intact; XSAVEOPT lifted as XSAVE (architecturally
permitted).

## Evidence (this review, build `recomp-gaps/build-rc3rev`, clang/clang++ Release, `make -j2`)
- ctest (skipping difftest_simd, difftest_simd_ubsan; this tree has no difftest_crypto target): difftest_cases,
  difftest_snippets, failloud_unsupported, liftchecks, x87_pack80_ubsan, mt_atomics, rt_guests (includes all
  review_rc3 checks), x87_ref — 8/8 PASS.
- Toolchain note: configuring with the default gcc host compiler fails difftest_cases/snippets at link
  (`__atomic_compare_exchange_16`, needs -latomic for the RC-MEM-SPLITLOCK CAS path); clang (as in build-r5)
  links. Not an RC-3 defect, but the test scripts assume clang.
- difftest corpus (`tests/dtbackend/run_dtcorpus.sh`): **8097/8097** (x87 470/470).
- Logs: `gaps_tmp/rc3rev/` (ctest_long.log, dtcorpus.log, sweep*.{in,out,err}, probe/).
