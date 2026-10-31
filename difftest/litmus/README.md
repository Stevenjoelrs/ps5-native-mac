# TSO litmus tests

There are 15 multithreaded memory-ordering tests. Their thread bodies are written in x86-64
assembly and use the same runner ABI v1 as the semantics corpus. Each test runs as N
concurrent `dt_backend_run` calls on one shared arena.

| Test | Threads | What TSO forbids | Purpose |
|---|---|---|---|
| MP | 2 | (1,0) | store→store and load→load order (message passing) |
| MP+nt | 2 | nothing | `movnti` is weakly ordered, so (1,0) is allowed |
| MP+nt+sfence | 2 | (1,0) | `sfence` orders NT stores (UE streaming-store pattern) |
| SB | 2 | nothing | store→load reordering is allowed, so (0,0) is legal |
| SB+mfences / +xchgs / +lockadds | 2 | (0,0) | `mfence`, implicitly locked `xchg`, and `lock add` are full barriers |
| SB+rfi | 2 | see expect file | store forwarding from your own store buffer |
| LB | 2 | (1,1) | load→store order |
| IRIW | 4 | (1,0,1,0) | multi-copy atomicity: all observers agree on store order |
| WRC | 3 | (1,1,0) | causality / cumulativity |
| 2+2W | 2 | x=1,y=1 | store→store order on final memory |
| R / R+mfence | 2 | — / (y=2,r=0) | a store followed by a load needs `mfence` |
| CoRR | 2 | (2,1),(2,0),(1,0) | read-read coherence |

`litmus_expect.json` holds every allowed outcome. `tso_model.py` computes these sets by
exhaustively exploring an x86-TSO operational model (FIFO store buffers plus an unordered
pool for NT stores). `gen_litmus.py` aborts if the model disagrees with the hand-written
outcomes from the literature (Sewell et al., *x86-TSO*, CACM 2010, and Intel SDM Vol. 3A §9.2).

```
make -C litmus run ITERS=100000        # x86 reference (qemu-x86_64 here; natively on x86)
make -C fixtures litmus                # arm64: correct mapping passes, barrier-less mapping is caught
```

A run **fails** when it observes any outcome outside the allowed set. When a relaxed outcome
does not show up, that is reported but it is not a failure, because it depends on timing.

Result at 100k iterations under qemu-x86_64 on this 2-core aarch64 host: all 15 OK, with SB
(0,0) and SB+rfi relaxed outcomes observed. MP+nt (1,0) was not observed, because QEMU
treats `movnti` as an ordinary store.

On the arm64 host (Neoverse-class, 2 cores, 300k iterations), the hand-written fixture
gave these results:
- TSO-correct mapping: MP `str;stlr / ldar;ldr` and SB `str;dmb ish;ldr` both passed.
- Barrier-less mapping: 2212 MP (1,0) violations and 10333 SB+mfences (0,0) violations, so the
  harness catches a recompiler that drops x86 ordering.

The recompiler links its backend with `dt_litmus.c` and runs `build/litmus.dtbin`. The
thread bodies are the `dt_t<N>` symbols in `build/litmus.elf`, which is a separate image
from `corpus/snippets.elf`.
