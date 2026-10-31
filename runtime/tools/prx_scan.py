#!/usr/bin/env python3
"""Static scan of AnyPS5 core/libs/prx: per-library host dependencies and x86 assumptions.

Usage: prx_scan.py <anyps5-ref>/core/libs/prx  > prx_scan.json
Counts are matching *lines* (comments included, so treat as indicators, not proof).
Test sources are skipped: only what ships in the library is counted.
"""
import json
import os
import re
import sys

CATS = {
    # host OS / API families
    "win32": r"#\s*include\s*<(windows|winsock2|ws2tcpip|synchapi|processthreadsapi|memoryapi)\.h>|\bVirtualAlloc|\bCreateThread\b|\bWaitForSingleObject|\bCreateEvent|\bCreateFileW?\b|\bGetLastError\b|\bSRWLOCK\b|\bCRITICAL_SECTION\b|\bWaitOnAddress\b|\bQueryPerformance",
    "ifdef_win32": r"#\s*if.*_WIN32",
    "ifdef_linux": r"#\s*if.*__linux__",
    "ifdef_apple": r"#\s*if.*__APPLE__",
    "linux_syscall": r"\bsyscall\s*\(|\bSYS_[a-z]|#\s*include\s*<(linux/|sys/syscall|sys/epoll|sys/eventfd|sys/prctl|sys/inotify)|\bmemfd_create\b|\bepoll_|\beventfd\b|\bprctl\s*\(|\bgettid\s*\(",
    "vmem": r"\bmmap\s*\(|\bmunmap\s*\(|\bmprotect\s*\(|\bmremap\s*\(|\bmadvise\s*\(|\bVirtualAlloc|\bVirtualProtect|\bVirtualFree|\bMapViewOfFile|\bCreateFileMapping|\bshm_open\b|\bmemfd_create\b|MAP_FIXED|\bmach_vm_",
    "futex": r"\bfutex\b|FUTEX_|\bWaitOnAddress\b|\bWakeByAddress|\b__ulock_|\bstd::atomic_wait\b|\.wait\s*\(\s*[a-zA-Z_]+\s*,\s*std::memory_order",
    "threads": r"\bpthread_[a-z_]+\s*\(|\bstd::thread\b|\bstd::jthread\b|\bCreateThread\b|\b_beginthreadex\b|\bSetThreadPriority|\bsched_setaffinity|\bpthread_setaffinity",
    "sync": r"\bstd::(recursive_|shared_|timed_)?mutex\b|\bstd::condition_variable|\bstd::counting_semaphore|\bSRWLOCK\b|\bCRITICAL_SECTION\b|\bsem_(wait|post|init|timedwait)\b|\bpthread_(mutex|cond|rwlock)_",
    "atomics": r"\bstd::atomic\b|\bstd::atomic<|__atomic_|__sync_|\bInterlocked[A-Z]",
    "sdl": r"\bSDL_[A-Za-z]+|#\s*include\s*[<\"]SDL",
    "ffmpeg": r"\bavcodec_|\bavformat_|\bav_[a-z_]+\s*\(|\bsws_|\bswr_|#\s*include\s*<lib(avcodec|avformat|avutil|swscale|swresample)",
    "audio_host": r"\bSDL_(OpenAudioDevice|QueueAudio|AudioSpec|PauseAudioDevice|GetQueuedAudioSize)|\bsnd_pcm_|\bpa_simple|\bIAudioClient|\bWASAPI|\bXAudio2",
    "vulkan": r"\bvk[A-Z][A-Za-z]+\s*\(|\bVk[A-Z][A-Za-z]+\b|#\s*include\s*[<\"]vulkan|\bVmaAllocat",
    "filesystem": r"\bstd::filesystem\b|\bfopen\s*\(|\bstd::[io]?fstream\b|\b(open|openat|read|pread|pwrite|lseek|fstat|stat|lstat|opendir|readdir|unlink|rename|mkdir|fsync)\s*\(|\bCreateFileW?\b|\bReadFile\b|\bFindFirstFile",
    "sockets": r"\bsocket\s*\(|\bconnect\s*\(|\bbind\s*\(|\bgetaddrinfo\b|\bsetsockopt\b|\brecv(from|msg)?\s*\(|\bsend(to|msg)?\s*\(|\bWSA[A-Z]|#\s*include\s*<(sys/socket|netinet/|arpa/inet|winsock2|ws2tcpip|ifaddrs|net/if)",
    "time": r"\bclock_gettime\b|\bCLOCK_(MONOTONIC|REALTIME|PROCESS|THREAD)|\bstd::chrono::|\bgettimeofday\b|\bnanosleep\b|\busleep\s*\(|\bQueryPerformance|\bSleep\s*\(|\btimeBeginPeriod|\bmach_absolute_time",
    "tls": r"\bthread_local\b|\b__thread\b|\bTlsAlloc\b|\bTlsGetValue|\bFlsAlloc|\bpthread_key_create|\bpthread_getspecific|\bpthread_setspecific|\b__tls_get_addr|TlsGetAddr",
    "signals_exc": r"\bsigaction\b|\bsignal\s*\(\s*SIG|\bSIGSEGV\b|\bSIGBUS\b|\bucontext_t\b|\bmcontext_t\b|AddVectoredExceptionHandler|\bEXCEPTION_POINTERS\b|\bsigaltstack\b|\b_Unwind_|\bsetjmp\b|\blongjmp\b|\bmach_port_|\bexc_server\b",
    "dynload": r"\bdlopen\b|\bdlsym\b|\bdladdr\b|\bdl_iterate_phdr\b|\bLoadLibrary|\bGetProcAddress\b|\bGetModuleHandle",
    "mbedtls": r"\bmbedtls_|#\s*include\s*[<\"]mbedtls",
    "zlib_png_jpeg_ft": r"\binflate(Init|End)?\s*\(|\bdeflate\s*\(|#\s*include\s*[<\"](zlib|png|jpeglib|ft2build|freetype)|\bFT_[A-Z][a-z]|\bjpeg_|\bstbi_|decoder_png|Decoder/(Png|Jpeg)",
    "libusb": r"\blibusb_",
    # x86-specific assumptions
    "inline_asm": r"\b__asm__\b|\basm\s+volatile\b|\basm\s*\(|\b__asm\b",
    "x86_intrin": r"#\s*include\s*<(immintrin|xmmintrin|emmintrin|pmmintrin|smmintrin|nmmintrin|tmmintrin|x86intrin|ammintrin|wmmintrin|cpuid)\.h>|\b_mm(256|512)?_[a-z0-9_]+\s*\(|\b__m(128|256|512)[id]?\b",
    "rdtsc": r"\brdtscp?\b|__rdtsc|_rdtsc",
    "cpuid": r"\bcpuid\b|__cpuid|__get_cpuid",
    "fs_gs_register": r"%%?fs\b|%%?gs\b|\bfs:(?!:)|\bgs:(?!:)|ARCH_SET_FS|ARCH_GET_FS|\bwrfsbase|\brdfsbase|_readfsbase|_writefsbase|\bFSBASE\b|\bfsbase\b|\bamd64_set_fsbase|\b(Fs|Gs)Base\b",
    "x86_regs_ctx": r"\bR(AX|BX|CX|DX|SI|DI|BP|SP|IP)\b|\bREG_R(IP|SP|AX)\b|\b(rip|rsp|rbp)\b|\buc_mcontext\b|\bgregs\b|\bxmm[0-9]",
    "sysv_abi": r"__attribute__\s*\(\(\s*sysv_abi|\bAPS5_VABI\b|\bms_abi\b",
    "varargs": r"\bva_list\b|\bva_start\b|\.\.\.\s*\)",
    "x86_ifdef": r"#\s*if.*(__x86_64__|_M_X64|__amd64__|__i386__|__SSE|__AVX)",
}
CRE = {k: re.compile(v) for k, v in CATS.items()}
EXPORT_RE = re.compile(r"\bAPS5_VABI\b[^;{]*\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")
NIDEXP_RE = re.compile(r"\bAPS5_EXPORT\s*\(")
STUB_RE = re.compile(r"\bNotImplemented(_nid_no_patch)?\s*\(")
SRC_EXT = (".cpp", ".hpp", ".h", ".c", ".cc", ".inl", ".S", ".s", ".asm")


def is_test(path):
    parts = path.split(os.sep)
    return any(p in ("tests", "test", "unittests") for p in parts)


def scan_lib(root):
    res = {k: 0 for k in CATS}
    files = loc = 0
    exports = set()
    nid_exports = stubs = 0
    hits = {k: [] for k in CATS}
    for dp, _, fns in os.walk(root):
        for fn in fns:
            if not fn.endswith(SRC_EXT):
                continue
            p = os.path.join(dp, fn)
            if is_test(os.path.relpath(p, root)):
                continue
            files += 1
            try:
                text = open(p, encoding="utf-8", errors="replace").read()
            except OSError:
                continue
            lines = text.splitlines()
            loc += len(lines)
            for m in EXPORT_RE.finditer(text):
                exports.add(m.group(1))
            nid_exports += len(NIDEXP_RE.findall(text))
            stubs += len(STUB_RE.findall(text))
            rel = os.path.relpath(p, root)
            for i, line in enumerate(lines, 1):
                for k, r in CRE.items():
                    if r.search(line):
                        res[k] += 1
                        if len(hits[k]) < 4:
                            hits[k].append(f"{rel}:{i}")
    return {
        "files": files, "loc": loc, "exports": len(exports),
        "nid_exports": nid_exports, "stubs": stubs, "counts": res, "examples": hits,
    }


def main():
    prx = sys.argv[1]
    out = {}
    for lib in sorted(os.listdir(prx)):
        p = os.path.join(prx, lib)
        if os.path.isdir(p):
            out[lib] = scan_lib(p)
    json.dump(out, sys.stdout, indent=1, sort_keys=True)


if __name__ == "__main__":
    main()
