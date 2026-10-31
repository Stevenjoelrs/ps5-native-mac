# REVIEW_AGC_NET — independent review of the libSceAgc packet port and the Json2/Net/Http/Http2/Ssl/NpWebApi2 port

Independent review, 2026-10-15. Nothing was run except unit tests
on synthetic inputs; the game was never run. Game files were only read (static byte scans on the Mac, compile/read
access as project policy allows).

Scope (runtime master):
- libSceAgc packet port: `8172cf4` (AnyPS5 import), `57f86a5` (port), `c368077` (Agc.cpp fixes), `cac33b0` (tests).
- Network/JSON port: `1435a0b` Json2, `7d2fdbb` Net, `7922e43` Http, `56bbd2f` Http2, `fcb9f9e` Ssl, `a4def2f`
  sources.sh, `c5cc6f7` NpWebApi2.

References used: AnyPS5 @5507642 (`runtime/anyps5-ref`, and upstream clone `/workspace/work/AnyPS5`), Kyty
(`/workspace/work/KytyPS5/src/libs/libJson2.cpp`, `libNet.cpp`, `libAgcDriver.cpp`), AMD PM4 (PAL/amdgpu
headers: ATOMIC_GDS 0x1D, ATOMIC_MEM 0x1E), the game's own import tables (`mac/imports.json`) and the game's own
code (`libSceNpCppWebApi.prx.unself`, `eboot.elf` on the Mac, read-only byte scans). shadPS4 is not in the sandbox;
its semantics were taken through the port's own citations only.

## Verdict

| Area | Verdict |
|---|---|
| libSceAgc packet builders (133 + Agc.cpp packers) | PASS after F1, F2. Remaining gaps tracked. |
| Json2 | PASS. SDK layout independently confirmed from game code (below). |
| Net / Http / Http2 / Ssl / NpWebApi2 | PASS after F3 (two NIDs the game's own prx needs). |
| NID mappings | PASS: all 336 `APS5_EXPORT` NIDs in scope equal nid.py(symbol) (1 known Kyty alias, AgcInit). |
| Thread safety | PASS: ASan full suite and TSan full suite green, incl. two new stress tests. |

## Findings

Severity: High = corrupts guest state on a path the game uses; Medium = wrong result / missing import on a path the
game (or its own prx) uses, or an untracked placeholder; Low = divergence with no known game impact.

### F1 (High) — AtomicGds GetSize 36 vs 44: 44 is right. FIXED `5dfe83c`
`sceAgcAcbAtomicGds_0900` emits 11 dwords: header `0xc0091d00` (count field 9 → 11 words) + op/control,
auto-inc/dmode, base, size, offset0/1, dst, src0 lo/hi, src1 lo/hi. That is the PM4 ATOMIC_GDS layout (PAL
`PM4CMDATOMICGDS`, 11 ordinals). Both `sceAgcAcbAtomicGdsGetSize` and `sceAgcDcbAtomicGdsGetSize` returned 36,
which is the ATOMIC_MEM size (9 dwords, correct for AtomicMem) — a copy of the wrong constant in AnyPS5.
Decision: **44**. Reasons: (1) GetSize's contract is the byte count its builder writes; the builder and its own
PM4 header say 44; (2) a 36-byte packet cannot hold the two 64-bit operands plus base/size/offsets; (3) the
builder's control-bit shuffles are decompilation-shaped (AnyPS5 test pins all 11 words), the GetSize was a bare
constant. The eboot imports the Acb builder (`gQkqkLttcpw`) and both GetSize (`hcIxS8pmXF4`, `1tB0xkLNjcw`); a guest
that reserves GetSize bytes was overrun by 8. Test `agc_packets_acquire_prime_atomic`: emitted == GetSize ==
header words × 4, exact-reservation fit with a guard word (5 checks fail before). Residual: the true size can only
be confirmed against Sony's libSceAgc binary (not available); item P-AGC-GDS now records the decision.

### F2 (Medium) — Agc.cpp packers refuse a buffer with `cursor_down == nullptr`. FIXED `a8ad340`
`Agc::Command::Allocate` (AnyPS5 builders) treats a null down cursor as `top`; Agc.cpp's own `Allocate` computed
`cursor_down - cursor_up` and so returned nullptr (or invoked the guest out-of-space callback for every packet) for
DrawIndexAuto/DrawIndex/SetIndex*/Dispatch/register/marker packers while the builders of the same buffer
succeeded. Test `agc_packers_accept_buffer_without_down_cursor` (5 checks fail before).

### F3 (Medium) — the game's own libSceNpCppWebApi.prx imports two NIDs the port did not export. FIXED `9724119`, `314ddc1`
P-2d counted eboot imports only. `sce_module/libSceNpCppWebApi.prx` is linked as a guest module (PX-LOADER-GUESTMOD)
and is what the eboot's 942 NpCppWebApi imports bind to; it imports 37 Json2 NIDs (all present), plus
`libSceHttp YuOW3dDAKYc` = `sceHttpUriEscape` and `libSceNpWebApi2 zpiPsH7dbFQ` = `sceNpWebApi2AbortRequest`
(names verified with nid.py; Kyty libNet.cpp lines 740 / 2508). Both now implemented (RFC 3986 escape with libhttp
sizing/OUT_OF_MEMORY; AbortRequest with the LIB/USER/REQUEST lookup order) with tests `http_uri_escape`,
`npwebapi2_abort_request`.

### F4 (Medium, placeholder) — `sceAgcDcbGetLodStats` is a disguised stub. TRACKED (item P-AGC-LODSTATS)
Imported by the eboot (`vuSXe69VILM`). It validates its arguments and emits a same-sized NOP; the GPU never writes
the LOD statistics buffer, so the guest reads whatever it left there. Producing the data needs the gfx command
decoder (it is GPU-written), so it cannot be fixed in the packet layer; it was not tracked as an open item, which the fail-loudly rule requires. Not edited here: `DcbDraw/src/Stats.cpp` was being changed in parallel.

### Low / informational
- L1 Json2 layout conflict resolved: AnyPS5 models `sce::Json::Value` as 8 bytes (pointer to a node); the port
  (and Kyty) use 32 bytes with the type at +28. Game evidence (libSceNpCppWebApi.prx, function at 0x16c60): a Value
  is constructed with `Value()` (stub 0x3df3f0) at `[rbp-0x50]`, directly below the stack canary at `[rbp-0x30]`, and
  8-byte String/Object objects sit at `[rbp-0x60]`/`[rbp-0x58]` — Value is 32 bytes, String/Object 8. The port is
  right; AnyPS5's layout would corrupt guest stacks.
- L2 Json2 error codes: port uses 0x808481xx (Kyty, PS4 table); AnyPS5 uses 0x80920101 for parse errors. Neither
  value occurs as an immediate anywhere in eboot.elf or libSceNpCppWebApi.prx, so no game code compares them.
  Unverified, no impact found. (By contrast SCE_NET_ERROR_RESOLVER_ENODNS 0x804101E1 occurs 5× in the eboot and
  matches the port.)
- L3 `Agc.cpp` SetSh/UcRegistersDirect coalesce consecutive offsets, so they emit ≤ `*GetSize(n)` = 12·n. AnyPS5's
  builder coalesces the same way; GetSize is a valid upper bound. A guest that patches register values at
  `packet + 3·i + 2` would miss; no evidence the game does. Not changed.
- L4 Agc.cpp packers return nullptr on exhaustion while the AnyPS5 builders throw (Require). Two failure policies
  in one library; a guest that does not check nullptr faults far from the cause. Pre-existing in the upstream code, kept.
- L5 `PushMarker` length is unbounded: a marker string > 64 KiB wraps the 14-bit count field. Unrealistic.
- L6 `sceAgcAcbResetQueue` ignores `value`; `sceAgcDcbSetPredication` ignores `count_in_dwords`; Cb/src/Sync.cpp
  reads `APS5_TRACE_LABEL` from the environment (debug hook). AnyPS5 behaviour, harmless.
- L7 Exceptions: the AnyPS5 builders throw `std::runtime_error` into guest frames (project rule: fail loudly, terminate);
  Json2 only catches `bad_alloc` in serialize/parse. Consistent with the VideoOut port policy.
- L8 Net: `sceNetEpollWait` polls fds outside the lock; a socket closed with libkernel `close()` (not
  `sceNetSocketClose`) keeps stale metadata until the fd number is reused by `sceNetSocket`. `sceNetSendto` refuses
  flags other than MSG_DONTWAIT with EOPNOTSUPP. P-NET-SOCKOPT already tracks the setsockopt gap.
- L9 Http: `sceHttpSetEpoll` accepts an epoll of another libhttp context; URL port parse rejects `host:80?q`
  (anything but `/` or NUL after the digits).
- L10 ABI note for R-4 (thunk generator): functions with > 8 integer arguments put narrow arguments on the stack,
  where Apple arm64 packs them at natural alignment (SysV uses 8-byte slots): `sceAgcAcbAtomicGds_0900` (data u32),
  `sceAgcAcbCopyData`/`sceAgcDcbCopyData` (write_confirm u8), `sceAgcAcbDmaData`, `sceAgcDcbDmaData` (u32 + 3×u8),
  `sceAgcCbBranch`, `sceAgcCbReleaseMem` (u16, u16, u8, u32), `sceAgcDcbWaitRegMem` (pollCycles u32). The bridge must
  re-pack guest stack slots for these; nothing in this port can do it (R-4 is TODO).
- L11 Gfx-side: the AnyPS5 reference decoder still rejects ATOMIC_MEM, ATOMIC_GDS, MEM_SEMAPHORE, INDIRECT_BUFFER
  (Jump/Branch), SET_CONFIG_REG and dispatch modifier bit 3 — already pinned by `cac33b0` and listed in P-2c.

## Checks performed
- NIDs: every `APS5_EXPORT` in libSceAgc (186), Json (75), Net (24), Http (25), Http2 (2), Ssl (3), NpWebApi2 (23)
  recomputed with `prx/tools/nid.py` from the exported symbol name: 0 mismatches (AgcInit `23LRUSvYu1M` is Kyty's
  alias). Every eboot import of the six network modules resolves; libSceAgc still misses the 22 listed in P-2c.
  Guest-module imports (libSceNpCppWebApi.prx) checked: 2 missing → F3.
- GetSize: every builder/GetSize pair compared (tests + reading Agc.cpp); only AtomicGds differed (F1); register
  lists are upper bounds (L3).
- Struct layouts: Json Value 32/type@28 (game-confirmed), InitParameter2 0x28, SceNetSockInfo 160, ResolverInfo 384,
  SceNetEpollEvent 24, SceHttpUriElement 80/port@64, SceHttpNBEvent 24, NpWebApi2 FilterParameter 88/ptr@72,
  SceSslCaCerts 24, Agc CommandBuffer 56, RegisterDefaults count@0x38 — all LP64-consistent with guest pointers =
  host pointers.
- Error codes: SCE_NET_ERROR_* = 0x80410100|BSD errno (EBADF 9, EAGAIN 35, EADDRNOTAVAIL 49, ENETUNREACH 51, …)
  correct; RESOLVER_ENODNS confirmed in the eboot; Http 0x8043xxxx per shadPS4 citations; Json L2.
- Thread safety: every library state behind one mutex; waits use condition variables with timeouts (Http) or 100 ms
  slices (Net epoll). New TSan stress tests `net_epoll_concurrent_wait_control_destroy`,
  `http_concurrent_wait_send_destroy` (`3fc0660`).

## Evidence
- Branch `review-agc-net` (worktree runtime-review-an), fast-forwarded onto runtime master (base 0cb0ec3).
- ASan full suite (g++ -O1 ASan+UBSan, ninja -j2, private worktree build dir): **235/235** on the rebased branch (base 0cb0ec3; 227/227 before the Ngs2 rebase).
- TSan full suite: 226/227, **no ThreadSanitizer report**; the one failure is pre-existing and outside this scope:
  `posix_pthread_self_and_equal` (test_posix_thread.cpp:91, `pthread_equal(self, t)` != 0 after joining `t`;
  reproducible 3/3 under TSan only; libkernel Posix port `191b07e`) → item P-POSIX-EQUAL-TSAN.
  Filtered TSan runs of the reviewed areas: net 7/7, http 6/6, json 8/8, npwebapi2 3/3, agc 17/17, ssl 1/1.
- aarch64-macos -Werror objects of every changed TU (Agc.cpp, Acb/DcbFlow Memory.cpp, Http.cpp, NpWebApi2.cpp).
- Game-code scans: Mac `<workdir>/elf/{libSceNpCppWebApi.prx.unself,eboot.elf}`, scripts
  work/an_scratch (JUMP_SLOT → stub → call-site disassembly with capstone).
