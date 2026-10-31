#!/bin/bash
# Review RC-2 adversarial sweep: run from a scratch dir containing copies of *.S (cp tests/review_rc2/* .).
# mk.sh name.S : build oracle (qemu) and recompiled (-O0/-O2) variants
set -e
G=${RECOMP_SRC:-$(cd "$(dirname "$0")/../.." && pwd)}
RC=${RECOMPC:-$RC}
H=$(cd "$(dirname "$0")" && pwd)
n=${1%.S}
X86CC="$G/tools/zigcc -target x86_64-linux-musl"
fns=$(grep -oP '^\.globl \K\w+' $n.S; grep -oP '^(SH|BTS|ENT|MX\w*|GP\w*) \K\w+' $n.S)
{ echo "typedef unsigned long long (*F)(unsigned long long,unsigned long long,unsigned long long,unsigned long long,unsigned long long,unsigned long long);"
  for f in $fns; do echo "extern unsigned long long $f();"; done
  echo "static struct { const char* n; F f; } fns[] = {"; for f in $fns; do echo "{\"$f\", (F)$f},"; done; echo "{0,0}};"; } > fns_$n.h
cp fns_$n.h fns.h
$X86CC -O1 -static $H/drv.c $n.S -o $n.x86
$X86CC -ffreestanding -nostdlib -Wl,-e,0 -Wl,--no-gc-sections -fPIE -pie $n.S -o $n.elf
$RC $n.elf -o $n.c 2> $n.err || { cat $n.err; exit 1; }
for opt in -O0 -O2; do clang $opt -march=armv8-a+aes -I$G/runtime $H/hb.c $G/tests/guest_loader.c $n.c $G/runtime/recomp_rt.c $G/runtime/recomp_simd.c -lm -o $n$opt; done
