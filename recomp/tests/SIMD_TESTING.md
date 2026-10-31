# SIMD / string / div / BMI differential tests

`ctest -R difftest_simd` runs `run_simdtest.sh`: `gen_simd.py` writes one guest function per snippet,
recompc lifts the ELF, and `harness_simd.c` runs every snippet on several random register/memory
states twice: on `qemu-x86_64 -cpu max` (the oracle) and as recompiled arm64 code. It runs at
-O0 and -O2, each with TSO fences on and off. Without qemu, `golden/simd.txt.gz` is the oracle
(regenerate with `UPDATE_GOLDEN=1`).

Coverage (2026-10-14): 3,222 snippets, 124,666 checked lines per variant, 0 mismatches. Groups: str div bmi sse sse2 sse3 ssse3 sse41 sse42 avx avx2 fma f16c golden review.
The `review` group (review RC-1) adds 341 adversarial snippets: vector/MXCSR state across guest calls, FTZ/DAZ
with directed rounding, rep movs overlaps smaller than an element, BMI and cvt boundaries, self-aliasing operands.
`difftest_simd_ubsan` reruns the suite group by group with -fsanitize=undefined at -O2 (needs qemu).
Each FP snippet runs under 8 MXCSR modes: RN, RD, RU and RZ, each with FTZ+DAZ off and on.
Lanes are biased toward edge values: ±0, ±inf, QNaN and SNaN with payloads, denormals,
FLT_MIN/MAX and their neighbours, values on either side of FTZ tininess, 2^31 and 2^63
conversion edges, and integer min/max.

## Where QEMU is not a valid oracle (handled explicitly in compare_simd.py)

| Behaviour | QEMU 10 | x86 (SDM / Intel FP reference sheet) | How the test handles it |
|---|---|---|---|
| Two-NaN operand choice for SSE/AVX 2-source ops | x87 rule (larger significand, QNaN over SNaN) | first source NaN, quieted (SDM Vol.1 Table 4-7) | Random FP snippets allow NaNs in only one source. 26 `GOLDEN` snippets have hand-checked expected values (QEMU differs on 10 of them). dpps/dppd/hadd/hsub (which add two lanes of the same register) run without NaN inputs. |
| rcpps/rcpss/rsqrtps/rsqrtss | exact 1/x and 1/sqrt(x), no flushing | ≤1.5·2^-12 relative error; denormal input → ±inf, tiny result → ±0, rsqrt(-denormal) → -inf | Lines marked `APPROX` are compared by tolerance plus these special cases. Native code is correctly rounded. |
| vcvtps2ph with MXCSR.FTZ=1 | flushes tiny half results to 0 | FTZ is ignored and half denormals are produced | Accepted only when the oracle is ±0 and native is a same-sign half denormal. These are counted separately in the summary line. |
| PCMPESTRI/PCMPESTRM with REX.W (66 REX.W 0F 3A 60..61) | REX.W dropped (new decoder passes only imm8): 32-bit lengths | 64-bit lengths from rax/rdx | 6 hand-checked `GOLDEN pcmpestri` snippets (review RC-1); random pcmpestr snippets use no REX.W. |
| MXCSR.DE / sticky exception bits | DE is never set | set | Not compared. Status bits are not modelled yet (item RC-SIMD-MXCSR-FLAGS). |

FMA with NaNs in several sources follows the arithmetic order X, Y, Z of X·Y+Z (Intel FP reference
sheet, "NaN Behavior: FMA"). QEMU uses the same rule (`float_3nan_prop_abc`, from SDM 14.5.2), so
those snippets (marked `multi-NaN`) compare directly.

## Instructions QEMU cannot execute

None in the lifted set: `-cpu max` runs SSE through SSE4.2, AVX, AVX2, FMA3, F16C, BMI1 and BMI2.
AES-NI, PCLMULQDQ and SHA-NI are lifted and checked by the opt-in `crypto` group (ctest difftest_crypto,
qemu only, run twice: portable C and the arm64 AESE/AESD/AESMC/AESIMC/PMULL path). SSE4a, MMX,
AVX-512 and VAES/VPCLMULQDQ on ymm (Zen 3+) are not lifted. recompc refuses them at build
time (see run_failloud.sh).

## Second oracle: the difftest corpus

`tests/dtbackend/run_dtcorpus.sh` recompiles `difftest/corpus/snippets.elf` (8,097 tests) with
`--allow-unsupported` and runs it under the runner ABI. Tests outside coverage trap and count as
failures. Run it with `--ignore x87,mxcsr-flags` until x87 and the MXCSR sticky flags exist.
