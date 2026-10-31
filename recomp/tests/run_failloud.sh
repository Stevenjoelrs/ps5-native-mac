#!/usr/bin/env bash
# recompc must refuse (exit 2, no output file) when it meets code it cannot lift.
set -uo pipefail
recompc=$1 src=$2 work=$3 x86cc=$4
mkdir -p "$work" && cd "$work"
cat > unsupported.S <<'EOF'
.intel_syntax noprefix
.text
.globl uses_rdrand
uses_rdrand:
  rdrand rax
  ret
.globl uses_mmx
uses_mmx:
  paddb mm0, mm1
  ret
.globl uses_avx512
uses_avx512:
  vaddps zmm0, zmm1, zmm2
  ret
.globl uses_addr32_rep_movs
uses_addr32_rep_movs:
  addr32 rep movsb
  ret
.globl uses_vaes256
uses_vaes256:
  vaesenc ymm0, ymm1, ymm2
  ret
EOF
$x86cc -ffreestanding -nostdlib -Wl,-e,0 -Wl,--no-gc-sections -fPIE -pie unsupported.S -o unsupported.elf || exit 1
rm -f out.c
"$recompc" unsupported.elf -o out.c 2> err.txt
rc=$?
cat err.txt
if [[ $rc -ne 2 ]]; then echo "FAIL: expected exit 2, got $rc"; exit 1; fi
if [[ -e out.c ]]; then echo "FAIL: a partial translation was written"; exit 1; fi
grep -q "0x" err.txt || { echo "FAIL: diagnostics lack addresses"; exit 1; }
echo "PASS: recompc refused unsupported code with diagnostics"
