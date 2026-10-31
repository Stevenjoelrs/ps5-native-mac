# Review RC-EBOOT-DIAG — independent review of the eboot-diagnostics commits

Scope: recomp `80dc140` (unbounded tables stop at next data ref), `46d9d18` (second self-guarded entry),
`8ec7dcf` (straight-line table load), `c1d12d8` (index copy before the guard), `fbc4733` (copy across a call),
`9c465eb` (relative base lea across calls), `00fa095` (`int n` -> `recomp_rt_int`). Read against the x86 SDM,
FreeBSD amd64 `trap()` (sys/amd64/amd64/trap.c) and the generated C. Branch `ebootc` (worktree recomp-ebootc).

Runtime consequence model: a lifted jump table is `switch (target - rb) { case <entry>: goto L; ... }`, so a wrong
table never silently runs wrong code; it loses targets (abort) or, before #3, turned a legal tail call into an abort.

## Findings

| # | Sev | Commit | Finding | Status |
|---|---|---|---|---|
| 1 | Medium | 8ec7dcf / 9c465eb (add-form search predates) | Relative-table load `movsxd d,[o+i*4]; add y,x` accepted without dataflow: a write to x/y between the movsxd and the add (`mov rax,[rdi]` reloading a function pointer), a rewritten base, or `movsxd rcx,[rcx+i*4]` overwriting its own base all became phantom switches over the wrong targets (a correct tail call then aborts). | FIXED `4609cda`: nothing writes x/y between movsxd and add; base must be the other add operand o (d != o); nothing writes o back to its lea (calls only for callee-saved o). liftchecks jt_add_clobber_dest, jt_add_clobber_base, jt_add_dest_is_base (all failed before). |
| 2 | Medium | add-form search | The movsxd displacement was ignored: `movsxd rax,[rcx+i*4+8]` read entries at T instead of T+8 (wrong targets; a proven bound then errors "not code"). | FIXED `6886a8d`: tableAddr = lea+disp (entry 0), relBase = lea value. liftchecks jt_entry_disp (failed before). |
| 3 | Medium | 80dc140 / all tables | (load, jmp] of an UNBOUNDED table was never checked for other entries (bounded ones are, by the dominance check), and every lifted switch defaulted to `recomp_bad_jump`: a misidentified table or a second path carrying a function pointer aborted on correct code. | FIXED `c4af59f`: switch default is a tail dispatch through `recomp_resolve` (what the x86 `jmp` does: function entry = tail call, anything else aborts loudly there); a warning names an unbounded table whose load..jmp range is entered by a branch. liftchecks jt_default_dispatch. |
| 4 | Low | 00fa095 | With no exception hook, `int 4` raised SIGTRAP; FreeBSD trap() maps T_OFLOW to SIGFPE/FPE_INTOVF (T_BPTFLT is SIGTRAP). | FIXED `c373cc0`; rt faults do_int4n (hook #OF at +7, resume-after, no-hook SIGFPE). |
| 5 | Low | 9c465eb | The base lea may sit above a loop; branches into (lea, movsxd] (the loop back-edge) are not checked, so a path that re-points the base at a second table shares the dispatch with targets we never read. Consequence after #3: those values dispatch through the function table (abort unless a function entry). | OPEN (needs RC-DISC-JT2 reaching-definitions) |
| 6 | Low | pre-existing, also 46d9d18 | A guard narrower than the index register (`cmp al,5; ja; jmp [rax*8+T]`) is accepted as a bound for the 64-bit index (direct guard and selfGuarded). Compilers emit a zero-extension first; hand-written code could lose targets (abort). | OPEN (RC-DISC-JT2) |
| 7 | Low | 80dc140 | The next-data-ref limit depends on discovery order (dataRefs_ grows while functions are explored); an unbounded table resolved before the next table's lea is decoded reads on to the first non-code entry. Over-long reads only add junk targets (or overlap errors); results are deterministic per input. | OPEN (re-resolve unbounded tables after discovery) |

## Checked, no finding
- c1d12d8 copy before the guard: the copy must zero-extend a source no wider than the compared width
  (mov r32,r32; mov r64,r64 under a 64-bit cmp; movzx), neither register written in between, and (copy, jmp]
  entered only by fall-through (dominance check uses guardLo). Sound.
- fbc4733 copy across a call: relies on SysV callee-saved rbx/rbp/r12-r15 (guest code is clang-compiled; a
  callee violating the ABI would only lose targets -> loud dispatch).
- 46d9d18 selfGuarded: jbe/jb only, jcc not a branch target, cmp immediately before it on the register that
  holds the index at the entry, bound <= table size. Sound modulo #6.
- 8ec7dcf straight-line load: the load must reach the jmp with the target register unwritten and no transfer.
- 00fa095 lowering: #GP error code (n<<3)|2 (IDT bit), fault rip = the int, traps for 3/4 at site+2, int 0x80
  refused. FreeBSD under KDTRACE_HOOKS also has a SEL_UPL gate at 0x92 (DTrace return); not in this eboot.

## Full-eboot compile (Apple clang -O2, arm64) findings fixed here
- `ef1eb29` cvt(t)ss2si/cvt(t)sd2si with a memory source: `mx` undeclared (5 shards failed). liftchecks cvt2si_mem_mx.
- `e9d3cb9` INT64_MIN emitted as `-9223372036854775808ll` (-Wimplicitly-unsigned-literal). liftchecks imm_int64_min.
