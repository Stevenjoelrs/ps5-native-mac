# AF-RECOMP — review of an earlier recompiler branch (now merged)

Independent review of 23 commits that extended the recompiler's ELF/import/TLS handling. The findings are numbered
#1-#9 and are referenced from source comments ("review AF-RECOMP #n") and from the regression tests
`af_review_*` in `recomp/tests`.

## Scope and baseline

- Tests (excl. `difftest_simd*`): before fixes 15/15 PASS; after fixes **19/19 PASS**
  (adds `af_review_jmprel`, `af_review_idns`, `af_review_align`, `af_review_tag0`).
  Pre-fix output of the new test: `reviews/AF-RECOMP_prefix.log` (6 failures, all predicted).
  Difftest corpus (dtcorpus) not re-run in this review.

## Findings

Severity: High = wrong results/crash on the real title; Medium = wrong in a plausible case or a
project-rule gap; Low = latent/robustness; Info = checked and accepted.
Line numbers are at `review-af` HEAD `9c0b733`.

### 1. High — FIXED `ff45873` — PS5 PLT relocations never read
`src/Elf.cpp` (applyRelocations call, ~l.262 before fix). Sectionless images were read with
`dynamicTableOffset(DT_JMPREL, 0)` / `DT_PLTRELSZ`; PS4/PS5 images keep the PLT table behind
`DT_SCE_JMPREL 0x61000029` / `DT_SCE_PLTRELSZ 0x6100002d` (AnyPS5
`GuestImageReader.cpp:324 copyRelocations(23, 0x61000029, 2, 0x6100002d, …, true)`). Every
`R_X86_64_JUMP_SLOT` (all function imports) was missing from `relocations()`, so `LoadedImage::link`
never bound them and `--link-inspect` never reported them missing. Consistent with the fork's own
evidence (`evidence/results/silent_hill_title_link_smoke.json`: eboot 2,057 imports but only 889
unresolved relocations). **Repro:** `af_review_test jmprel` (synthetic ET_SCE image with one
JUMP_SLOT): before fix `sawSlot` false, `applied` 0. Follow-up: re-run `recompc --link-inspect` on the
Mac (static, allowed) and refresh the evidence numbers.

### 2. Medium — FIXED `9f657cf` — import and export IDs shared one name map
`src/Elf.cpp` (SCE symbol classification). Library/module names from IMPORT_LIB, EXPORT_LIB,
NEEDED_MODULE and MODULE_INFO went into one `id → name` map, so an export entry with the same numeric
ID overwrote the import's name (and vice versa). AnyPS5 keeps them apart (`moduleImports` vs
`moduleExports`, `GuestImageReader.cpp:142-151, 233, 279`). A renamed import resolves against the wrong
`(library, module)` key or not at all. **Repro:** `af_review_test idns` (import lib/module ID 1 "libImp"
/"modImp", export ID 1 "libExp"/"modExp"): before fix the import was named `libExp/modExp`.
Whether real images reuse IDs across the two tables is unverified; the fix is correct either way.

### 3. Medium — FIXED `84750fd` — nested `recomp_guest_call` entered misaligned
`runtime/recomp_rt.c` `recomp_guest_call`. It pushed the sentinel at `c->r[4]-8` without aligning.
The bridge's first entry starts at a 16-aligned top, but a callback from a PRX the guest called starts
from the guest's function-entry rsp (≡ 8 mod 16), so the callee saw rsp ≡ 0 mod 16, breaking SysV
entry alignment (`movaps` spills fault in recompiled code). Fix: align down to 16 before the push,
restore the caller's rsp after the balance check. **Repro:** `af_review_test align`: before fix the
nested case had `(entry_rsp + 8) % 16 == 8`.

### 4. High — FIXED `c01d5ec` — sectionless images never seed functions from RIP-relative LEA
`src/Cfg.cpp:450-466` (`else { … return; }`), dead code at `:481`. For a sectionless image only
relocated data words seed address-taken functions; the `lea r, [rip+fn]` scan is skipped completely.
PIE code takes function addresses with RIP-relative LEA and **no relocation** (thread entry points,
callbacks passed to PRX/libc such as `pthread_create`/`qsort`/`atexit`, `std::function` thunks).
Such functions are missing from `recomp_table`, and the first indirect call aborts at run time
("target is not a recompiled function entry"), which is the build-time failure the no-run-time-translation rule wants to
avoid. **Repro (reasoning; needs a sectionless fixture):** `lea rdx,[rip+worker]; call pthread_create`
with `worker` reached only through that LEA → `worker` absent from the generated table. Fix
direction: keep the LEA scan for sectionless images, filtered by the new `plausibleSeed` /
`alreadyCovered`, and report LEA targets that land inside an explored function (see #5) instead of
dropping them.
**Fix `c01d5ec`:** the LEA scan runs for every image (exec target, not in a jump table, plausibleSeed);
an interior LEA target is warned once; `mov r,imm` stays sectioned-only. Test `af_review_leaseed`
(pre-fix: `reviews/AF-RECOMP-4_prefix.log`, 3 failures). Follow-up: static `recompc` run on the eboot to
count new LEA seeds/false seeds (rodata in an exec segment would decode-fail loudly at build time).

### 5. Medium — OPEN — interior seeds silently erased
`src/Cfg.cpp:500-522`. A seed that lands inside an explored function is erased. Seeds at that point come
from relocations (proven address-taken) or `--seed`, so they are indirect-branch targets; erasing them
turns a build-time diagnostic into a run-time abort (the dispatch table needs an exact entry). Fix
direction: keep it as a hard error, or emit a secondary entry that maps onto the containing function's
label.

### 6. High — FIXED `d15ce8f` — bridge guest TLS is not FreeBSD/PS5 TLS
`runtime/recomp_guest_bridge.cpp:34, 105`. `fs_base` points at the start of a zeroed 4 KiB buffer that
directly follows `RecompCtx state` in `ThreadState`. On FreeBSD amd64 (TLS variant II) static TLS sits
at **negative** offsets from the thread pointer, and `fs:[0]` must hold the TCB self-pointer. Guest
`mov rax, fs:[-0x10]`-style accesses therefore write into the tail of `g_thread.state` (guest register
state), `mov rax, fs:0` reads 0, and no module `.tdata` is copied in. This must be replaced by the
loader's TLS block (L-0 TLS work) before any real run; until then it is a stub under the fail-loudly rule.
**Fix `d15ce8f`:** per-thread variant-II block in its own allocation: fs:[0] = self, fs:[8] = DTV,
module blocks at fs_base - roundup(prev + memsz, align), .tdata copied, .tbss zeroed; templates via
`RegisterStaticTls` (returns DTV index + tp offset for TPOFF), frozen at first thread_enter. Test
`af_review_bridge_tls`. Follow-up: the launcher must register each module's PT_TLS and apply TPOFF/DTPMOD
relocations with these offsets (LoadedImage::link still skips TLS relocs, AF-LDR-FAILLOUD); dynamic
(`__tls_get_addr`) TLS for late-loaded modules stays with the loader (R-10).

### 7. Medium — OPEN — IRET/IRETQ and RETF lowered to #GP at CPL 3
`src/LiftC.cpp:883-893`, `src/Cfg.cpp:43-49`. CLI/STI/IN/OUT/INS/OUTS → #GP(0) is right for user mode
(IOPL 0). But IRET/IRETQ and far RET to the **same** privilege level are legal at CPL 3 (SDM Vol. 2A
IRET "return to same privilege level", RET "far return to same privilege level"); `iretq` is used in
user code as a serialising return. Lowering them to a run-time #GP changes behaviour silently. Charter
rule 1: refuse at build time (`F.fail`, "iret/retf not supported") rather than emit a fault. Low
likelihood in UE code, so not urgent, but it should fail loudly.

### 8. Medium — OPEN — module registry is pre-launch only, but PS5 titles load PRX at run time
`runtime/recomp_rt.c:31, 61, 106-127`. `recomp_modules[]` and `recomp_module_count` are plain
globals; register/unregister race with lock-free lookups on other guest threads
(`sceKernelLoadStartModule` and `sceSysmoduleLoadModule` run while the game is running). `unregister`
also swaps entries under readers. Lookup is first-match by exact entry with no image-range ownership.
Fix direction: append-only records published with a release store of the count (acquire in lookup),
tombstones instead of swaps, optional range check per module.

### 9. Low — FIXED `9c0b733` — an SCE table at dynlibdata offset 0 was treated as absent
`src/Elf.cpp` `dynamicTableOffset`. Presence was tested by value (`firstTag(...) != 0`), but SCE table
tags are offsets inside PT_SCE_DYNLIBDATA, where 0 is valid. **Repro:** `af_review_test tag0`
(DT_SCE_STRTAB = 0): before fix 0 imports and 0 exports were parsed. Found while building the #1 fixture.

### 10. Low — OPEN — non-SCE sectionless dynsym size
`src/Elf.cpp:170`. The symbol count comes only from `DT_SCE_SYMTABSZ`; a sectionless image with only
`DT_SYMTAB` silently yields no symbols. AnyPS5 derives it from DT_HASH or DT_GNU_HASH, and otherwise
fails ("Missing dynamic symbol count"). Do the same, or fail loudly.

### 11. Medium — OPEN — export registration too broad; duplicate rules too strict
`src/Elf.cpp` (export classification), `src/ImportResolver.cpp:13-16`. Every defined `#`-encoded symbol
is exported, including LOCAL binding and hidden/internal visibility (AnyPS5 requires bind ≠ LOCAL and
visibility ∉ {1, 2}). WEAK vs GLOBAL for the same key throws "conflicting PS5 export" instead of the
global winning. Unnamed IDs fall back to `?N`, so unrelated images collide on `?N` keys. Load-order
independence (the stated goal) holds only for exact duplicates.

### 12. Low — OPEN — `LoadedImage` keeps a raw `const ElfFile*`
`src/ImageLoader.cpp:25`. `LoadedImage::map(ElfFile::load(p))` compiles and dangles (use after free in
`link`). Delete the rvalue overload or take shared ownership.

### 13. Low — OPEN — relocation edge cases in `LoadedImage::link`
`src/ImageLoader.cpp:79-99`. A defined symbol whose value is 0 falls into the import path and is
dropped. GLOB_DAT/JUMP_SLOT add the addend (psABI: S, not S+A; harmless when A = 0). Unresolved and
out-of-image targets and TLS types are skipped silently (already tracked as tracker `AF-LDR-FAILLOUD`).

### 14. Low — OPEN — `recomp_guest_call` ignores the red zone
`runtime/recomp_rt.c` `recomp_guest_call`. This is correct for host→guest callbacks, where the guest is
at a call boundary. It is wrong if reused for asynchronous signal delivery into a guest mid-function
(the 128-byte red zone would be clobbered). Document this, or add a `skip_red_zone` variant for the
signal path.

### 15. Info — ACCEPT
- `prefetchw` / `prefetchwt1` as no-ops: these are hints and never fault (SDM). OK.
- XLATB (`b846a45` + `0ae46cc`): `seg:[rBX + zx(AL)]`, 0x67 wraps EBX+AL mod 2^32 before the base,
  FS/GS add the base, CS/DS/ES/SS take no base, upper RAX preserved. OK; covered by `xlat_seg_addr32`.
- Privileged CLI/STI/IN/OUT/INS/OUTS → precise #GP(0), terminal in the CFG (`75d23cf`/e04e699). OK
  apart from #7.
- Per-context module bias: resolve/resume/guest_call set the target's bias; call_indirect/guest_call
  restore it; direct call/tail re-publish `rb` (`4328c32`). OK. Design follow-up is already tracked as
  `AF-BIAS-DESIGN`.
- `--prefix` identifier validation, prefixed tables and `<prefix>recomp_register_module`, and the
  sorted-table check in `recomp_register_module`. OK.
- Bridge `ThreadLeave` releases the atom slot (`807094a`). OK.
- `RecompCtx = rt_guest_state` typedef with offset static_asserts. OK.

## Summary
6 fixed (3 High, 2 Medium, 1 Low), each with its own commit and regression test. Open items: 0 High
(#4 fixed `c01d5ec`, #6 fixed `d15ce8f`), 4 Medium (#5, #7, #8, #11), 4 Low (#10, #12, #13, #14). Both Highs fixed; after
them clang -j2 ctest 21/21 (excl. difftest_simd*), difftest corpus 8097/8097 (gaps_tmp/afhigh/).
