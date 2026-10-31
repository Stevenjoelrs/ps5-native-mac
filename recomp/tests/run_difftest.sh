#!/usr/bin/env bash
# Differential test: x86-64 oracle vs AOT-recompiled arm64.
#   run_difftest.sh <suite: cases|snippets> <recompc> <src_dir> <work_dir> "<x86 cc cmd>" "<host cc cmd>" [qemu-x86_64]
# Without qemu the oracle output is taken from tests/golden/<suite>.txt.gz
# (generated on the sandbox with qemu-x86_64; regenerate with UPDATE_GOLDEN=1).
# Variants: every suite is checked with the generated C at -O0 and -O2, and
# with RECOMP_TSO=1 (barriers) and RECOMP_TSO=0, so the barrier path and the
# optimiser are both exercised.
set -euo pipefail
suite=$1 recompc=$2 src=$3 work=$4 x86cc=$5 hostcc=$6 qemu=${7:-}
source "$(dirname "${BASH_SOURCE[0]}")/host_ldlibs.sh"
hostlibs=$(host_ldlibs "$hostcc")
mkdir -p "$work"
cd "$work"
golden="$src/tests/golden/$suite.txt.gz"
GUEST_COMMON="-ffreestanding -fno-builtin -nostdlib -Wl,-e,0 -Wl,--no-gc-sections"
GUEST_NOSIMD="-mno-sse -mno-sse2 -mno-mmx -fno-vectorize -fno-slp-vectorize -fno-stack-protector -fcf-protection=none"

declare -a guests
if [[ $suite == cases ]]; then
  $x86cc -O2 $GUEST_COMMON $GUEST_NOSIMD -fPIE -pie "$src/tests/guest/cases.c" -o guest_pic.elf
  guests=(guest_pic.elf)
  if [[ $(uname -s) == Linux ]]; then   # non-PIE image must sit below 2 GiB: impossible under macOS __PAGEZERO
    $x86cc -O2 $GUEST_COMMON $GUEST_NOSIMD -static -fno-pic -fno-pie -Wl,--image-base=0x10000000 "$src/tests/guest/cases.c" -o guest_nopic.elf
    guests+=(guest_nopic.elf)
  fi
  harness="$src/tests/harness.c"
  oracle_build() { $x86cc -O2 -static -fno-stack-protector -I"$src/tests" "$src/tests/harness.c" -o oracle; }
  incs=(-I"$src/tests")
else
  python3 "$src/tests/gen_snippets.py" snippets.S snippets_meta.h
  $x86cc $GUEST_COMMON -fPIE -pie snippets.S -o snippets.elf
  guests=(snippets.elf)
  harness="$src/tests/harness_snip.c"
  # zig cc's cache does not notice a regenerated snippets_meta.h found via -I.
  # (stale oracle with the previous snippet list); key the build on its hash.
  oracle_build() { $x86cc -O1 -static -I. -DSNIP_META_HASH=0x$(cat snippets_meta.h snippets.S | sha1sum | cut -c1-12) "$src/tests/harness_snip.c" snippets.S -o oracle; }
  incs=(-I.)
fi

if [[ -n $qemu && -x $qemu ]]; then
  oracle_build
  "$qemu" -cpu max ./oracle > oracle.txt
  if [[ ${UPDATE_GOLDEN:-0} == 1 ]]; then mkdir -p "$(dirname "$golden")"; gzip -9n < oracle.txt > "$golden"; fi
  if [[ -f $golden ]] && ! cmp -s oracle.txt <(gzip -dc "$golden"); then
    echo "NOTE: oracle output differs from committed golden $golden (guest compiler or generator changed?)" >&2
  fi
elif [[ -f $golden ]]; then
  gzip -dc "$golden" > oracle.txt
else
  echo "no qemu-x86_64 and no golden file for $suite" >&2; exit 1
fi

fail=0
for g in "${guests[@]}"; do
  "$recompc" "$g" -o "${g%.elf}.c" --listing "${g%.elf}.lst"
  for opt in -O0 -O2; do
    for tso in 1 0; do
      exe="native_${g%.elf}_${opt#-}_tso$tso"
      $hostcc $opt -DNATIVE -DRECOMP_TSO=$tso -I"$src/runtime" -I"$src/../shared" "${incs[@]}" "$harness" "$src/tests/guest_loader.c" "${g%.elf}.c" "$src/runtime/recomp_rt.c" "$src/runtime/recomp_x87.c" $hostlibs -o "$exe"
      ./"$exe" "$g" > "$exe.txt" 2> "$exe.err" || { echo "FAIL: $exe exited non-zero"; cat "$exe.err"; fail=1; continue; }
      if cmp -s oracle.txt "$exe.txt"; then
        echo "PASS $suite $g $opt TSO=$tso ($(wc -l < oracle.txt) lines identical)"
      else
        echo "FAIL $suite $g $opt TSO=$tso"; diff oracle.txt "$exe.txt" | head -20; fail=1
      fi
    done
  done
done
exit $fail
