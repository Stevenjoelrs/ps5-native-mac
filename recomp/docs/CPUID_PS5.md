# CPUID, XGETBV, TSC as seen by recompiled code (item RC-SYS)

## Source of the CPUID values
The PS5 SoC ("Ariel"/Oberon) has 8 Zen 2 cores / 16 threads, AMD family 17h model 47h stepping 0,
`CPUID Fn0000_0001_EAX = 0x00840F70`. AMD sold harvested PS5 SoCs as the **AMD 4700S Desktop Kit**;
its CPUID was dumped by InstLatx64:

- https://instlatx64.github.io/InstLatx64/AuthenticAMD/AuthenticAMD0840F70_K17_CPUID.txt
  (logical CPU #0 kept verbatim in `docs/cpuid_4700s_cpu0.txt`, fetched 2026-10-14)
- 00840Fxx = PS5 "Ariel", 00880Fxx = Xbox Series "Arden" (VideoCardz, 2021-06-26,
  https://videocardz.com/newz/amd-launches-4700s-desktop-kit-featuring-zen2-apu-from-xbox-series;
  TechPowerUp 284166 "AMD 4700S Desktop Kit Features PlayStation 5 SoC").

`tools/gen_cpuid.py docs/cpuid_4700s_cpu0.txt` generates `runtime/recomp_cpuid.inc`. `recomp_cpuid()`
returns the table entry for (leaf, subleaf), zeros for anything not listed (AMD returns 0 for
unsupported leaves, APM Vol.3 CPUID), and patches the per-logical-CPU fields with the CPU number
from `recomp_cpu_hook` (default 0): Fn1 EBX[31:24] (initial APIC ID), FnB EDX (x2APIC ID),
Fn8000_001E EAX (extended APIC ID) and EBX[7:0] (core ID = cpu/2, 2 threads per core). The dump's
CPUs 0..15 follow exactly that pattern.

Key values (CPU #0):
| Leaf | EAX | EBX | ECX | EDX | Notes |
|---|---|---|---|---|---|
| 0 | 0x10 | AuthenticAMD | | | max basic leaf 0x10 |
| 1 | 0x00840F70 | 0x00100800 | 0x7ED8320B | 0x178BFBFF | SSE3 PCLMUL SSSE3 FMA CX16 SSE4.1/4.2 MOVBE POPCNT AES XSAVE OSXSAVE AVX F16C RDRAND |
| 7.0 | 0 | 0x219C91A9 | 0x00400004 | 0 | FSGSBASE BMI1 AVX2 SMEP BMI2 RDSEED ADX SMAP CLFLUSHOPT CLWB SHA; UMIP RDPID |
| 0xD.0 | 0x207 | 0x340 | 0x400 | 0x40000000 | XCR0 supported x87/SSE/AVX/PKRU; 0x340 = size for XCR0 = 7 |
| 0xD.1 | 0xF | 0x340 | 0 | 0 | XSAVEOPT XSAVEC XGETBV(ECX=1) XSAVES |
| 0xD.2 | 0x100 | 0x240 | | | AVX state: 256 bytes at offset 576 |
| 0x80000001 | 0x00840F70 | 0 | 0xF5C2B7FF | 0x2FD3FBFF | LAHF LZCNT SSE4A MisAlignSse PREFETCHW; RDTSCP LM NX FFXSR 1GB |
| 0x80000008 | 0x3030 | 0x01023EFF | 0x700F | 0x000100FF | EBX[2] XSaveErPtr: FXSAVE/XSAVE always store FOP/FIP/FDP |

Deviations from real PS5 hardware that we know of: the brand string is the 4700S kit's
("AMD 4700S 8-Core Processor Desktop Kit"); the PS5's own string has not been published. Cache and
topology leaves are the 4700S's (same silicon).

## XGETBV
ECX = 0: XCR0 = 0x7 (x87 | SSE | AVX), consistent with Fn0xD.0 EBX = 0x340 and with leaf 1 OSXSAVE.
ECX = 1: XINUSE computed from the guest state (a component is reported in use unless it is in its
init state, SDM Vol.1 13.6). Any other ECX: #GP(0).

## TSC
`rdtsc`/`rdtscp` return `recomp_rdtsc()`. The runtime must set `recomp_tsc_hook` to its
`sceKernelReadTsc` so the guest sees one counter whatever TimeScale is (item P-12). With no hook
the value is `platform::ReadCycleCounter`'s source: `mach_absolute_time()` on macOS (24 MHz on Apple
Silicon), `isb; mrs cntvct_el0` on Linux arm64. `rdtscp` is ordered after all earlier memory
accesses (full fence) and loads ECX with IA32_TSC_AUX = `recomp_cpu_hook()` (FreeBSD keeps the CPU
number there; default 0); `rdpid` returns the same value.
