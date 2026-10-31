#!/usr/bin/env bash
# run_mt.sh <recompc> <src_dir> <work_dir> "<x86 cc>" "<host cc>"
# Multithreaded atomicity regression test (TSO=1, -O2; also -O0).
set -euo pipefail
recompc=$1 src=$2 work=$3 x86cc=$4 hostcc=$5
source "$(dirname "${BASH_SOURCE[0]}")/../host_ldlibs.sh"
hostlibs=$(host_ldlibs "$hostcc")
mkdir -p "$work" && cd "$work"
$x86cc -ffreestanding -nostdlib -Wl,-e,0 -Wl,--no-gc-sections -fPIE -pie "$src/tests/mt/mt_guest.S" -o mt.elf
"$recompc" mt.elf -o mt.c
fail=0
for opt in -O2 -O0; do
  $hostcc $opt -DRECOMP_TSO=1 -I"$src/runtime" -I"$src/../shared" "$src/tests/mt/harness_mt.c" "$src/tests/guest_loader.c" mt.c "$src/runtime/recomp_rt.c" -lpthread $hostlibs -o mt_$opt
  echo "== $opt"; timeout 120 ./mt_$opt mt.elf || { echo "FAIL (exit $?; 124 = hung: a lock lost mutual exclusion)"; fail=1; }
done
exit $fail
