# difftest runner ABI, version 1

This is the contract a recompiler backend must meet so its arm64 output can be compared with
native x86-64 execution. The normative definitions are in `abi/difftest_abi.h`, and this document
explains them. `tools/dtlib.py` is the Python mirror of the header.

```
gen/gen_corpus.py ──► corpus/corpus.dtbin ─┬─► dt_driver + backend_x86_64 (reference) ─► golden.dtres ─► golden/<cat>.jsonl
                     corpus/snippets.elf   └─► dt_driver + YOUR arm64 backend ───────► cand.dtres
                                                         tools/dt_compare.py cand.dtres  ─► PASS/FAIL per test
```

## 1. Model

A **test** is a short x86-64 snippet, usually one instruction, at guest address `code_addr`.
The driver:

1. maps a 64 KiB **arena** at host VA `DT_ARENA_BASE = 0x7_0000_0000` (MAP_FIXED_NOREPLACE).
   This works on Linux and on macOS arm64, where the address is above the 4 GiB `__PAGEZERO`.
2. fills the arena with `dt_arena_pattern(off) = (u8)(off*0x9D + (off>>8)*0x3B + 0x5A)`, then
   applies the test's patches.
3. copies `init` into a `dt_state` and calls `dt_backend_run(t, &st, arena)`.
4. writes the final `dt_state` plus every arena byte that differs from step 2 into the result
   file.

The backend has to make the snippet's architectural effect visible in `st` and in `arena`.
Execution begins at `code_addr` and **ends when control reaches `code_addr + code_len`** (the
exit address). Internal branches (jcc, loop, call/ret) stay inside the range or go to the exit.

### Guest addresses
| Range | Meaning |
|---|---|
| `0x7_0000_0000 .. +0x10000` | arena. RSP starts at `+0xF000`. R15 points at `+0x2000` (± small offset) for memory operands |
| `0x6_0000_0000 ..` | snippet code (`.dtcode` of `corpus/snippets.elf`) |

Snippets never use RIP-relative data. The one case where a guest code address becomes data is
`call`, which pushes the guest return address (`misc.call_*`). The recompiled code must push
the **guest** address, and the golden files record it.

A backend may map guest memory any way it likes, but guest VA `DT_ARENA_BASE+o` must alias
`arena+o`. Because the driver gives identity mapping, a recompiler that addresses guest memory
directly (guest VA == host VA) works unchanged.

## 2. dt_state (816 bytes, little-endian)

| Offset | Field | Notes |
|---|---|---|
| 0x000 | `gpr[16]` | x86 encoding order: rax rcx rdx rbx rsp rbp rsi rdi r8..r15 |
| 0x080 | `rflags` | inputs always have bit1 and IF set, and never TF, AC or DF unless the test sets DF |
| 0x088 | `mxcsr` | |
| 0x08C | `exception` | results only: `dt_exception` |
| 0x090 | `fault_off` | results only: faulting RIP − code_addr |
| 0x098 | `fcw`, `fsw`, `ftw` | FXSAVE semantics: TOP in fsw[13:11], **abridged** tag, bit p = physical R[p] valid |
| 0x0A0 | `st[8][16]` | **ST(i)** order (= R[(TOP+i)&7]). 80-bit value in bytes 0..9 |
| 0x120 | `ymm[16][32]` | bytes 0..15 = xmm, 16..31 = upper lane |
| 0x320 | `valid` | results only: `DT_VALID_*` bits for the parts the backend captured |

The driver zeroes `exception`, `fault_off` and `valid` before calling the backend. A backend sets
`valid = DT_VALID_ALL` (0x3F) on a normal run. If it cannot represent part of the state, for
example a backend that keeps x87 in double precision, it must still report what it computed. The
comparator does not excuse missing parts, except with `--ignore` during triage.

## 3. Backend interface

```c
int         dt_backend_init(uint8_t *arena, uint64_t arena_size);   // once per process
int         dt_backend_run(const dt_test *t, dt_state *st, uint8_t *arena);
const char *dt_backend_name(void);
```

* `dt_backend_run` returns 0 when the snippet ran, whether or not it faulted. It returns nonzero
  only when the harness could not run the test, for example "no recompiled code for this
  `code_addr`". That is recorded as a failure, never skipped.
* **Exceptions are precise.** On #DE, #GP, #UD and the others, `st` holds the state *before* the
  faulting instruction, `exception` names the vector and `fault_off` gives its offset. The corpus
  expects 32 #DE results (div/idiv by zero or quotient overflow) and 8 #GP results
  (misaligned legacy-SSE memory operand, `movaps`, `vmovaps`, `cmpxchg16b`). A recompiler that
  turns `div` into arm64 `udiv`, which returns 0 on divide-by-zero, fails these tests unless it
  emits the explicit checks.
* **Thread safety.** `dt_litmus` calls `dt_backend_run` concurrently from 2 to 4 threads that
  share one arena. Each thread has its own `dt_state`. Litmus tests carry `DT_TF_LITMUS` and are
  never in the single-thread corpus. A backend may also define
  `int dt_backend_thread_init(void)`, which is optional and weak. It is called once in every
  litmus worker thread.

### Implementing it in the recompiler (recommended shape)

1. Feed `corpus/snippets.elf` to the recompiler like any other guest image. Every test is the
   function symbol `dt_t<N>`, with N = corpus index and `t->code_addr == &dt_t<N>`. The bytes
   after each snippet are `jmp [rip+dt_exit_slot]`, and `dt_exit_slot` holds the address of the
   `dt_exit` symbol (a `ud2` in snippets.elf). Either treat `code_addr+code_len` as a function
   exit, or recompile the trailer and bind the guest address `dt_exit` in the build-time
   address→native table to a native "return to harness" stub. The second option also exercises
   the indirect-branch table.
2. In `dt_backend_run`: look up the native entry for `t->code_addr` and fail with status 1 if
   there is none. Copy `st` into the recompiler's guest-CPU context (GPRs, NZCV/flags
   representation, vector registers, MXCSR→FPCR mapping, x87 model), set the guest memory base
   so the arena aliases, call the entry, then copy the context back into `st`. Translate host
   SIGFPE/SIGSEGV/SIGILL, or the explicit checks your code emits, into `dt_exception` with the
   precise state.
3. Link with `runner/dt_driver.c runner/dt_corpus.c` and run
   `dt_driver corpus/corpus.dtbin cand.dtres`, then
   `python3 tools/dt_compare.py cand.dtres`.

`fixtures/backend_selftest.c` is a tiny backend that handles only 64-bit reg-reg ALU forms.
It shows the plumbing on arm64: `make fixture` builds it natively and checks it with 28/28
passing, then checks that an injected OF bug is reported.

## 4. File formats

All little-endian, records 8-byte aligned.

* **Header** (72 bytes): `magic[8]` ("DTCORPS1" or "DTRESLT1"), `u32 version=1`, `u32 count`,
  `u64 arena_base`, `u64 arena_size`, `u64 code_base`, `char producer[32]`.
* **Corpus record**: `char id[64]`, `u64 code_addr`, `u32 code_len`, `u32 n_patches`, `u32 flags`,
  `u32 pad`, `dt_state init` (904 bytes total). Then the code bytes padded to 8, then
  `n_patches` × {`u32 off`, `u32 len`, data padded to 8}.
* **Result record**: `char id[64]`, `u32 status`, `u32 n_changes`, `dt_state final` (888 bytes
  total). Then `n_changes` × {`u32 off`, `u32 len`, data padded to 8}, which are the maximal runs
  of arena bytes that differ from the initial arena.
* **corpus/<cat>.jsonl**: canonical, human-readable test records. Fields: `id`, `cat`, `asm`
  (Intel syntax), `code_addr`, `code_hex`, `sym`, `init`, `mem` patches, `compare`
  {`rflags_mask`, `undef`, `fsw_mask`}, `expect`, `notes`.
* **golden/<cat>.jsonl**: final state per test: `exception`, `fault_off`, `gpr`, `rflags`,
  `mxcsr`, `x87`, `ymm`, `mem` (changed runs) and `valid`.

## 5. Comparison rules (`tools/dt_compare.py`)

A test passes only when all of the following hold:
* `exception` is equal, and so is `fault_off` when a fault occurred;
* all 16 GPRs are equal, except those listed in `compare.undef`;
* `(golden.rflags ^ cand.rflags) & compare.rflags_mask == 0`. The mask holds only the
  **architecturally defined** flags after the snippet: where Intel SDM and AMD APM disagree,
  the flag is treated as undefined (Zen 2 is the PS5 CPU);
* MXCSR is equal, including the sticky exception flags. The exception is tests whose
  `compare.undef` lists `mxcsr.DE` (801 tests that read a denormal lane), where the emulator
  reference cannot be trusted for DE;
* YMM0-15 are equal in both halves. This checks VEX.128 zeroing and legacy-SSE preservation;
* x87: FCW, `FSW & fsw_mask` and the abridged FTW are equal, and so are ST(i) for every valid
  register;
* the set of changed arena bytes is identical.

`--ignore mxcsr-flags,x87,mem,ymm,ymm-hi` exists for triage only. The summary then states
"NOT a full pass".

## 6. Toolchains (installed in the sandbox, Debian 13 aarch64)

The sandbox host is **aarch64**, so arm64 test binaries run natively and need no cross compiler.
x86 code needs a cross toolchain and an emulator. The emulator is used **only** to generate
goldens from synthetic snippets. Game code is never run as part of these tests.

```
sudo apt-get install -y gcc g++ make qemu-user binutils-x86-64-linux-gnu \
                        gcc-x86-64-linux-gnu libc6-dev-amd64-cross
# x86 reference:  x86_64-linux-gnu-gcc 14.2 (static), qemu-x86_64 10.0.13 -cpu max
#                 (AVX2, FMA, F16C, BMI1/2, ADX, MOVBE, AES, PCLMUL, CX16 present; verified via CPUID)
# arm64 side:     native gcc 14.2 (aarch64-linux-gnu); qemu-aarch64 10.0.13 is also installed
```

On an **x86-64 host** the roles flip. Run the reference natively with `make golden X86_EXEC=`,
and run arm64 backends with `apt install gcc-aarch64-linux-gnu qemu-user` and
`make -C fixtures CC=aarch64-linux-gnu-gcc EXEC="qemu-aarch64 -L /usr/aarch64-linux-gnu" run`.
On the Mac (arm64 macOS) the driver builds with Apple clang, since it uses POSIX `mmap` only, and
recompiled code runs natively. a project rule still applies: one Mac builder at a time.

**Golden corrections:** `golden/corrections.json` lists 113 records where QEMU deviates from
the architecture: SSE/AVX two-NaN choice, x87 C1/DE/stack faults, and x87 PC applied to
loads. `tools/dt_golden.py` applies these corrections, and each one comes from the reference
model (see `REVIEW.md`). A corrected record keeps QEMU's value under `reference`. The raw
reference run therefore "fails" exactly those 113 records.

**Golden provenance caveat:** the goldens come from QEMU TCG, not from Zen 2 silicon. The second
review pass (`tools/refmodel.py`, `REVIEW.md`) independently re-derives the integer, flag and
basic FP results from the SDM/APM definitions. Regenerate the goldens on a real AMD Zen 2 or
Zen 3 machine with `make golden X86_EXEC=` whenever one is available, and treat any disagreement
as a finding.
