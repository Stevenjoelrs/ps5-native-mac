#!/usr/bin/env bash
# SIMD / string / div8-16 / BMI differential test (see gen_simd.py, harness_simd.c).
#   run_simdtest.sh <recompc> <src_dir> <work_dir> "<x86 cc>" "<host cc>" [qemu-x86_64] [groups] [opts]
# The guest is linked (ET_EXEC) at 8 GiB so that no 32-bit test immediate looks like a code address to
# discovery (RC-DISC-ADDR seeds functions from imm32 operands that point into .text).
# Oracle: qemu-x86_64 -cpu max (or tests/golden/simd.txt.gz without qemu).
set -euo pipefail
recompc=$1 src=$2 work=$3 x86cc=$4 hostcc=$5 qemu=${6:-} groups=${7:-} opts=${8:-"-O0 -O2"}
source "$(dirname "${BASH_SOURCE[0]}")/host_ldlibs.sh"
hostlibs=$(host_ldlibs "$hostcc")
mkdir -p "$work"; cd "$work"
golden="$src/tests/golden/simd.txt.gz"
python3 "$src/tests/gen_simd.py" simd.S simd_meta.h "$groups"
$x86cc -ffreestanding -fno-builtin -nostdlib -Wl,-e,0 -Wl,--no-gc-sections -static -fno-pie -no-pie -Wl,--image-base=0x200000000 simd.S -o simd.elf
if [[ -n $qemu && -x $qemu ]]; then
  $x86cc -O1 -static -I"$PWD" "$src/tests/harness_simd.c" simd.S -o oracle   # absolute -I: zig's cache keys on the path
  "$qemu" -cpu max ./oracle > oracle.txt
  if [[ ${UPDATE_GOLDEN:-0} == 1 && -z $groups ]]; then gzip -9n < oracle.txt > "$golden"; fi
elif [[ -f $golden && -z $groups ]]; then
  gzip -dc "$golden" > oracle.txt
else
  echo "no qemu-x86_64 and no golden file" >&2; exit 1
fi
"$recompc" simd.elf -o simd.c
fail=0
for opt in $opts; do
  for tso in 1 0; do
    exe="native_${opt#-}_tso$tso"
    $hostcc $opt -DNATIVE -DRECOMP_TSO=$tso -I"$src/runtime" -I"$src/../shared" -I. "$src/tests/harness_simd.c" "$src/tests/guest_loader.c" simd.c \
        "$src/runtime/recomp_rt.c" "$src/runtime/recomp_simd.c" "$src/runtime/recomp_x87.c" -lm $hostlibs -o "$exe"
    ./"$exe" simd.elf > "$exe.txt" 2> "$exe.err" || { echo "FAIL: $exe exited non-zero"; tail -3 "$exe.err"; fail=1; continue; }
    if python3 "$src/tests/compare_simd.py" oracle.txt "$exe.txt" > "$exe.cmp"; then
      echo "PASS simd $opt TSO=$tso: $(tail -1 "$exe.cmp")"
    else
      echo "FAIL simd $opt TSO=$tso"; head -60 "$exe.cmp"; fail=1
    fi
  done
done
exit $fail
