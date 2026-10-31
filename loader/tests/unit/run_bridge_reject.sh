#!/usr/bin/env bash
# The bridge must refuse (at compile time) every signature it cannot marshal exactly.
set -u
cxx=$1; inc=$2; shared=$3
src=$(dirname "$0")/bridge_reject.cpp
fail=0
if ! $cxx -std=c++20 -fsyntax-only -I"$inc" -I"$shared" "$src" 2>/dev/null; then echo "FAIL control case does not compile"; fail=1; else echo "PASS control compiles"; fi
for c in STRUCT_ARG STRUCT_RET LONG_DOUBLE INT128 VARIADIC REF_RET; do
  if $cxx -std=c++20 -fsyntax-only -DCASE_$c -I"$inc" -I"$shared" "$src" 2>/dev/null; then echo "FAIL $c compiled"; fail=1; else echo "PASS $c refused"; fi
done
exit $fail
