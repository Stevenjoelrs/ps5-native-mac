# difftest: differential testing for the x86-64 → arm64 recompiler

difftest runs the same x86-64 snippet natively (reference) and as recompiled arm64, then
compares the full architectural state and memory.

| Piece | Where | Size |
|---|---|---|
| Instruction-semantics corpus | `gen/` → `corpus/` | 8097 tests, 1889 distinct forms, 15 categories |
| x86 reference runner | `runner/` (+ `abi/difftest_abi.h`) | static x86-64 binary; precise #DE/#GP capture |
| Golden files | `golden/<cat>.jsonl`, `golden/corrections.json` | 8097 records (113 reviewed corrections) |
| Runner ABI for the recompiler | `abi/difftest_abi.h`, `abi/RUNNER_ABI.md` | load-state / run / dump-state, ABI v1 |
| Comparator | `tools/dt_compare.py` | masked compare: GPR, RFLAGS, MXCSR, YMM, x87, memory |
| TSO litmus tests | `litmus/` | 15 tests (MP, SB, IRIW, WRC, LB, 2+2W, R, CoRR, NT-store variants) |
| Second-pass review | `tools/refmodel*.py`, `REVIEW.md` | 7877/7877 modelled records agree |
| arm64 self-test fixtures | `fixtures/` | ABI plumbing plus negative checks |

Corpus categories and counts:
- alu 853
- shift 1256
- muldiv 344 (32 expect #DE)
- bitops 410
- cond 375
- misc 310
- string 150
- bmi 370
- sse 1683 (SSE..SSE4.2, AES, PCLMUL, 4 expect #GP)
- avx 729
- avx2 532 (including gathers and mask moves)
- fma 380
- f16c 70
- x87 470
- atomic 165

## Quick start
```
make toolchain          # cross binutils/gcc + qemu-user (re-run after a sandbox reset)
make corpus runner golden
make check              # golden sanity + reference-model review + arm64 fixture
make litmus             # x86 TSO litmus run + check
make -C fixtures litmus # arm64: correct barriers pass, missing barriers are caught
```
To compare a recompiler backend, link it with `runner/dt_driver.c runner/dt_corpus.c`, run
`dt_driver corpus/corpus.dtbin out.dtres`, then run `python3 tools/dt_compare.py out.dtres`.
See `abi/RUNNER_ABI.md`.

The sandbox host is aarch64. The reference runs under `qemu-x86_64 -cpu max`, and that is used
only for synthetic snippets: the rule against running game code in tests still applies. arm64 code
runs natively. Known QEMU deviations are documented and corrected in `REVIEW.md`.
