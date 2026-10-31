# Review RC-2 adversarial sweeps (not part of ctest)
Differential sweeps written by the RC-2 reviewer (`../../../reviews/RC-2.md`) against qemu-x86_64 11.1:
- `ri.S`: rcl/rcr (all widths, cl counts 0..69, imm 1/9/17/32), shld/shrd 16/32/64 (counts up to 69, 16-bit
  counts > 16 skipped as undefined), adcx/adox, movbe, register cmpxchg/xadd, lahf/sahf, pushf/popf (16/64),
  bt*/lock bt* bit strings with signed offsets and misaligned bases, cmpxchg8b, enter levels 0..3 and 33.
  Undefined flags are masked per the SDM. Result at the fixes: 44,373 cases, 0 mismatches.
- `rs.S` + `rs_cases.py`: scalar/packed SSE/AVX/FMA/F16C results and MXCSR under 9 MXCSR modes (RC, FTZ, DAZ,
  sticky preset) over NaN/inf/denormal/MIN/MAX edge operands: 195,264 cases; the only mismatches left are
  documented QEMU deviations (two-NaN choice, rcp approximation, vcvtps2ph under FTZ, vcvtph2ps DAZ/DE).
- `rh.S`: hook-based checks run with `tests/rt/harness_call.c` (RT_RESUME=handler): #GP classification of
  34 aligned/unaligned SSE/AVX/AES/SHA/PCLMUL forms, packed #XM flag recording, UE-unmasked exact tiny,
  PE-unmasked-while-sticky, MXCSR across calls.
Usage: `mkdir w && cp tests/review_rc2/* w && cd w && QEMU_X86_64=.../qemu-x86_64 ./mk.sh ri.S && python3 cmp.py ri`.
