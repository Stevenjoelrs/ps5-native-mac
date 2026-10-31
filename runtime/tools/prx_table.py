#!/usr/bin/env python3
"""Render the per-library table of PRX_AUDIT.md from prx_scan.json plus hand-made judgements.

Usage: prx_table.py tools/prx_scan.json > tools/prx_table.md
"""
import json
import sys

# Dependency tags shown in the table: (scan key, label)
TAGS = [
    ("win32", "Win32"), ("linux_syscall", "Linux-only"), ("vmem", "VM"), ("futex", "futex/WaitOnAddress"),
    ("threads", "threads"), ("sync", "locks"), ("sdl", "SDL2"), ("ffmpeg", "FFmpeg"), ("audio_host", "audio"),
    ("vulkan", "Vulkan"), ("filesystem", "FS"), ("sockets", "sockets"), ("time", "time"), ("tls", "TLS"),
    ("signals_exc", "signals/unwind"), ("dynload", "dlopen"), ("mbedtls", "mbedTLS"),
    ("zlib_png_jpeg_ft", "zlib/png/jpeg/FreeType"), ("libusb", "libusb"),
]
X86 = [("inline_asm", "asm"), ("x86_intrin", "SSE/AVX intrin"), ("rdtsc", "rdtsc"), ("cpuid", "cpuid"),
       ("fs_gs_register", "fs/gs"), ("x86_regs_ctx", "x86 regs/ctx")]

# Hand judgements, from reading the code (see PRX_AUDIT.md section 3). Effort:
#  S  = builds for macOS arm64 as-is or with build glue only
#  M  = a few host calls need a macOS path (Linux-only API, SDL detail, etc.)
#  L  = real platform work (memory, threads/signals, x86 asm, guest-context code)
#  XL = backend rewrite (Vulkan -> Metal) owned by the graphics workstream
#  alias = directory only re-exports another library's sources (no own code)
#  dummy = APS5_DUMMY_FUN only: an empty module so the import table resolves
# UE: SH = import observed for Silent Hill (Kyty logs, work/audio_analysis.md);
#     UE = any UE4/UE5 PS5 title needs it; opt = online/social/dialog, may be loaded but not on the
#     boot path; no = not used by UE titles we know of.
JUDGE = {
    "libkernel": ("L", "SH", "x86 asm (UserContext, SignalSets, Exception), rdtsc, cpuid/xgetbv, ucontext REG_RIP, memfd/MAP_FIXED_NOREPLACE, eventfd, inotify, sem_init/sem_timedwait, pthread_spin, pthread_mutex_timedlock, pthread_getattr_np, sendfile, MSG_NOSIGNAL"),
    "libc": ("L", "SH", "setjmp/longjmp + RegisterContext asm, x87/MXCSR env (fnstenv/_mm_getcsr), Itanium C++ EH bridge (__cxa_*, _Unwind_*), userfaultfd write watch (has macOS mprotect path), mremap, malloc_usable_size, dl_iterate_phdr (has macOS GuestImages.cpp)"),
    "libSceLibcInternal": ("M", "SH", "makecontext/swapcontext for guest (x86 register file), varargs"),
    "libSceAgcDriver": ("XL", "SH", "Vulkan backend (1700+ lines of vk*), memfd host import, SYS_gettid; PM4 parsing/registry is portable"),
    "libSceAgc": ("S", "SH", "pure command-buffer packing; portable C++"),
    "libSceVideoOut": ("L", "SH", "SDL2 window + Vulkan swapchain -> CAMetalLayer present; flip/vblank timing"),
    "libSceAudioOut": ("M", "SH", "SDL2 audio (works on CoreAudio); AudioOut2 is what Wwise uses in SH"),
    "libSceAjm": ("alias", "SH", "imports bound to libSceAjm.native sources"),
    "libSceAjm.native": ("M", "SH", "FFmpeg (Opus) + LibAtrac9: rebuild for arm64"),
    "libScePad": ("S", "SH", "SDL2 game controller; portable"),
    "libSceUserService": ("S", "UE", ""),
    "libSceSaveData": ("M", "UE", "std::filesystem paths; mount/overlay semantics"),
    "libSceSaveData.native": ("S", "UE", ""),
    "libSceSaveDataDialog": ("S", "UE", ""),
    "libSceSaveDataDialog.native": ("S", "UE", ""),
    "libSceNpManager": ("S", "SH", "Kyty saw Np* imports for SH"),
    "libSceNpTrophy2": ("S", "UE", ""),
    "libSceNpEntitlementAccess": ("S", "UE", "has __APPLE__ branch already"),
    "libSceNpUniversalDataSystem": ("S", "UE", ""),
    "libSceNpWebApi2": ("S", "SH", "SH also imports NpCppWebApi (942 NIDs unresolved under Kyty), which AnyPS5 has no module for"),
    "libSceNpAuth": ("S", "opt", ""),
    "libSceFiber": ("L", "UE", "x86 stack-switch asm saving xmm6-15/MXCSR/x87 CW; MAP_NORESERVE stacks; must switch guest rsp AND host sp"),
    "libSceUlt": ("M", "opt", "user-level threads on std::mutex/condvar"),
    "libSceSystemService": ("S", "SH", ""),
    "libSceSysmodule": ("S", "SH", "module table; load requests for game PRX (Wwise plugins)"),
    "libSceRtc": ("S", "UE", ""),
    "libSceNet": ("M", "UE", "BSD sockets + MSG_NOSIGNAL (-> SO_NOSIGPIPE)"),
    "libSceNetCtl": ("M", "UE", "getifaddrs; Win32 branch"),
    "libSceHttp": ("M", "opt", "Win32 branch; no real transport on POSIX yet"),
    "libSceHttp2": ("S", "opt", ""),
    "libSceSsl": ("S", "opt", ""),
    "libSceAmpr": ("M", "UE", "APR/AMM command buffers: UE5 PS5 file I/O path; WaitOnAddress semantics"),
    "libSceAppContent": ("S", "UE", ""),
    "libSceIme": ("S", "opt", ""),
    "libSceImeDialog": ("S", "opt", ""),
    "libSceMsgDialog": ("S", "UE", ""),
    "libSceMsgDialog.native": ("S", "UE", ""),
    "libSceCommonDialog": ("S", "UE", ""),
    "libSceErrorDialog": ("S", "UE", ""),
    "libSceRazorCpu": ("S", "UE", "UE profiler markers; no-op is fine"),
    "libScePlayGo": ("S", "UE", ""),
    "libSceAvPlayer": ("M", "UE", "FFmpeg demux/decode (UE media / movies)"),
    "libSceAvPlayer.native": ("alias", "UE", ""),
    "libSceVideodec2": ("M", "UE", "FFmpeg"),
    "libSceAudiodec": ("M", "UE", "FFmpeg"),
    "libSceAudiodec.native": ("alias", "UE", ""),
    "libSceNgs2": ("alias", "opt", "SH mixes in Wwise; Ngs2 is for titles using Sony's mixer"),
    "libSceNgs2.native": ("S", "opt", ""),
    "libSceVoiceQoS": ("S", "SH", "imported by SH (voice chat), stubs suffice"),
    "libSceWebBrowserDialog": ("S", "SH", "imported by SH"),
    "libSceGameLiveStreaming": ("S", "UE", ""),
    "libSceRandom": ("S", "UE", ""),
    "libSceKeyboard": ("S", "opt", ""),
    "libSceMouse": ("S", "opt", ""),
    "libSceAudioIn": ("M", "opt", "SDL2 capture"),
    "libSceFont": ("S", "opt", ""),
    "libSceFontFt": ("S", "opt", ""),
    "libSceJson2": ("S", "opt", ""),
    "libSceZlib": ("S", "opt", ""),
    "libSceShare": ("S", "opt", ""),
    "libSceContentExport": ("S", "opt", ""),
    "libScePosixForWebKit": ("M", "no", ""),
    "libkernel_sys": ("M", "UE", "FS-heavy helpers; path mapping"),
    "libkernel_web": ("dummy", "no", ""),
    "libSceJobManager": ("S", "opt", ""),
    "libSceAudio3d": ("S", "opt", ""),
    "libSceAudioPropagation": ("S", "opt", ""),
    "libSceDbgThreadSanitizer": ("S", "no", ""),
}


def main():
    d = json.load(open(sys.argv[1]))
    rows = []
    for lib, v in d.items():
        c = v["counts"]
        deps = [lab for k, lab in TAGS if c.get(k, 0) > 0]
        x86 = [f"{lab}({c[k]})" for k, lab in X86 if c.get(k, 0) > 0 and k != "x86_regs_ctx"]
        if c.get("x86_regs_ctx", 0) > 0 and lib in ("libkernel", "libc", "libSceFiber", "libSceLibcInternal"):
            x86.append(f"x86 regs/ctx({c['x86_regs_ctx']})")
        effort, ue, note = JUDGE.get(lib, (None, None, ""))
        if effort is None:
            if v["files"] == 0:
                effort = "alias"
            elif v["exports"] == 0 and v["loc"] <= 12:
                effort = "dummy"
            elif v["exports"] and v["stubs"] >= v["exports"] * 0.8:
                effort = "S"
            else:
                effort = "S" if not deps or deps == ["locks"] or set(deps) <= {"locks", "FS", "time"} else "M"
            ue = "opt" if lib.startswith(("libSceNp", "libSceVoice", "libSceHmd", "libSceVr", "libScePsml")) or "Dialog" in lib else "no"
        rows.append((lib, v["loc"], v["exports"], v["stubs"], ", ".join(deps) or "-", ", ".join(x86) or "-",
                     "varargs" if c.get("varargs", 0) else "", effort, ue, note))
    order = {"SH": 0, "UE": 1, "opt": 2, "no": 3}
    rows.sort(key=lambda r: (order[r[8]], -r[1]))
    print("| Library | LOC | Exports | NotImplemented | Host dependencies | x86 assumptions | Varargs | Effort | Needed | Notes |")
    print("|---|---:|---:|---:|---|---|---|---|---|---|")
    for r in rows:
        print("| " + " | ".join(str(x) for x in r) + " |")
    tot = {"S": 0, "M": 0, "L": 0, "XL": 0, "alias": 0, "dummy": 0}
    for r in rows:
        tot[r[7]] += 1
    print()
    print("Effort totals: " + ", ".join(f"{k} {v}" for k, v in tot.items()) + f"; {len(rows)} directories.")


if __name__ == "__main__":
    main()
