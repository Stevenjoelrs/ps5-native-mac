#!/usr/bin/env bash
# Review RC-3 #6: pack80 with a re-biased (unmasked UE) result still below the denormal range must be
# defined (UBSan, no recovery) and give the chopped denormal / signed zero.  pack80_ubsan.sh <cc> <src> <work>
set -euo pipefail
cc=$1 src=$2 work=$3
mkdir -p "$work"
$cc -O1 -fsanitize=undefined -fno-sanitize-recover=all -I"$src/runtime" -I"$src/../shared" "$src/tests/x87/x87_unit.c" \
  "$src/runtime/recomp_x87.c" -o "$work/x87_unit_ubsan"
# fscale, FCW 0x36F (UE unmasked, PC 64, RN): ST0 * 2^trunc(ST1); expected FSW = TOP 6 | ES | B | UE
got=$("$work/x87_unit_ubsan" <<'IN'
fscale 36f 8000000000000000 3fff 9fff000000000000 c00e
fscale 36f 8000000000000000 3fff 8000000000000000 c013
fscale 36f 8000000000000000 bfff 8000000000000000 c013
fscale 36f c000000000000000 3fff a03d000000000000 c00e
IN
)
want="b090 c0 4000000000000000 0000 9fff000000000000 c00e
b090 c0 0000000000000000 0000 8000000000000000 c013
b090 c0 0000000000000000 8000 8000000000000000 c013
b090 c0 0000000000000001 0000 a03d000000000000 c00e"
# 1.0 * 2^-40959: re-biased exponent XEMIN-1 -> denormal 2^62 significand
# 1.0 * 2^-1048576 and -1.0 * 2^-1048576: far below -> +0 / -0
# 1.5 * 2^-41021: re-biased exponent XEMIN-63 -> significand 1 (low bit chopped)
if [[ "$got" == "$want" ]]; then echo "PASS pack80_ubsan (4 cases)"; else echo "FAIL pack80_ubsan:"; echo "$got"; exit 1; fi
