#!/usr/bin/env bash
# Control-flow tests for scripts/build_metallib.sh with scripts/tests/fake_xcrun standing in for
# xcrun (Linux sandbox). usage: test_build_metallib.sh ANYPS5_SHADERC_BINARY
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
script="$here/../build_metallib.sh"
fixtures="$here/../../shaderc/tests/fixtures"
export FAKE_XCRUN_SHADERC=${1:?usage: $0 path/to/anyps5-shaderc}
xcrun="$here/fake_xcrun"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
fails=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1 ($2)"; fails=$((fails + 1)); fi; }

good='#include <metal_stdlib>
using namespace metal;
kernel void k(device float* o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = float(i); }'
long=$(printf 'd%.0s' $(seq 1 120))
mkdir -p "$t/good/a" "$t/good/b with space/$long/$long" "$t/mixed"
printf '%s\n' "$good" > "$t/good/a/same.metal"
printf '%s\n' "$good" > "$t/good/b with space/same.metal"
printf '%s\n' "$good" > "$t/good/b with space/$long/$long/deep.metal"
cp "$fixtures/pinned_300681bb_mesh_ngg_triangle.metal" "$t/good/a/mesh.metal"
cp "$fixtures/pinned_300681bb_mesh_ngg_triangle.metal" "$t/mixed/ok_mesh.metal"
cp "$fixtures/debian_1.4.304_mesh_ngg_triangle.metal" "$t/mixed/debian_mesh.metal"
echo "not msl" > "$t/notes.txt"

"$script" --xcrun "$xcrun" -j 3 -o "$t/out/good.metallib" "$t/good" > "$t/log1" 2>&1; rc=$?
check "batch of good files links (paths with spaces, >255-byte paths, same basenames)" '[ $rc -eq 0 ] && [ -s "$t/out/good.metallib" ]'
check "four inputs compiled" 'grep -q "^4/4 compiled, 0 failed" "$t/log1"'
check "air for each input" '[ $(grep -c "^AIR " "$t/out/good.metallib") -eq 4 ]'
check "report written" 'grep -q "compiled: 4 ok, 0 failed" "$t/out/good.metallib.d/report.md"'
check "tsv has one row per file" '[ $(wc -l < "$t/out/good.metallib.d/report.tsv") -eq 5 ]'

"$script" --xcrun "$xcrun" -o "$t/out/mixed.metallib" "$t/mixed" > "$t/log2" 2>&1; rc=$?
check "a failing file fails the batch (exit 1)" '[ $rc -eq 1 ]'
check "no metallib when a file failed" '[ ! -e "$t/out/mixed.metallib" ]'
check "report names the Debian mesh file and its error" 'grep -q "debian_mesh.metal.*gl_WorkGroupSize" "$t/out/mixed.metallib.d/report.md"'
check "frequent-error section present" 'grep -q "Most frequent error messages" "$t/out/mixed.metallib.d/report.md"'
check "console lists the failure" 'grep -q "FAIL debian_mesh.metal" "$t/log2"'
check "deep tree mirrored in air/" '[ -s "$t/out/good.metallib.d/air/b with space/$long/$long/deep.air" ]'
check "full compiler log kept" 'grep -q "gl_WorkGroupSize" "$t/out/mixed.metallib.d/logs/debian_mesh.metal.log"'

"$script" --xcrun "$xcrun" --partial -o "$t/out/partial.metallib" "$t/mixed" > /dev/null 2>&1; rc=$?
check "--partial links the good files but still exits 1" '[ $rc -eq 1 ] && [ $(grep -c "^AIR " "$t/out/partial.metallib") -eq 1 ]'

"$script" --xcrun "$xcrun" --compile-only --work "$t/co" "$t/good/a/mesh.metal" > /dev/null 2>&1; rc=$?
check "--compile-only on a single file" '[ $rc -eq 0 ] && [ -s "$t/co/air/mesh.air" ] && [ ! -e "$t/co/../good.metallib" ]'

"$script" --xcrun "$xcrun" --per-file -o "$t/out/pf.metallib" "$t/good/a" > /dev/null 2>&1; rc=$?
check "--per-file writes one metallib per input" '[ $rc -eq 0 ] && [ -s "$t/out/pf.metallib.d/air/same.metallib" ] && [ -s "$t/out/pf.metallib.d/air/mesh.metallib" ]'

FAKE_XCRUN_DUPLICATE=mesh "$script" --xcrun "$xcrun" -o "$t/out/dup.metallib" "$t/good/a" > "$t/log3" 2>&1; rc=$?
check "link failure exits 3" '[ $rc -eq 3 ] && grep -q "LINK FAILED" "$t/log3"'

METALLIB_DIRECT_LINK_MAX=1 "$script" --xcrun "$xcrun" -o "$t/out/ar.metallib" "$t/good" > /dev/null 2>&1; rc=$?
check "large batches link through metal-ar" '[ $rc -eq 0 ] && [ $(grep -c "^AIR " "$t/out/ar.metallib") -eq 4 ] && [ -s "$t/out/ar.metallib.d/all.metalar" ]'

"$script" --xcrun "$xcrun" -o "$t/x.metallib" > /dev/null 2>&1; rc=$?
check "no input is a usage error (2)" '[ $rc -eq 2 ]'
"$script" --xcrun "$xcrun" -o "$t/x.metallib" "$t/notes.txt" > /dev/null 2>&1; rc=$?
check "non-.metal input is a usage error (2)" '[ $rc -eq 2 ]'
"$script" --xcrun "$t/no-such-xcrun" -o "$t/x.metallib" "$t/good" > /dev/null 2>&1; rc=$?
check "missing xcrun is a usage error (2)" '[ $rc -eq 2 ]'
"$script" --xcrun "$xcrun" -j 0 -o "$t/x.metallib" "$t/good" > /dev/null 2>&1; rc=$?
check "-j 0 rejected (2)" '[ $rc -eq 2 ]'
"$script" --xcrun "$xcrun" --std metal3.0 -o "$t/out/std.metallib" "$t/good/a/same.metal" > /dev/null 2>&1; rc=$?
check "flags reach the compiler (fake insists on -std=metal3.1)" '[ $rc -eq 1 ]'

# Guest shaders must not be compiled with Metal's default fast math, and [[invariant]] positions
# are ignored without -fpreserve-invariance (MSL spec 1.6.3 / 1.6.4).
FAKE_XCRUN_FLAGS_LOG="$t/flags.log" "$script" --xcrun "$xcrun" --compile-only --work "$t/fl" "$t/good/a/same.metal" > /dev/null 2>&1; rc=$?
check "safe math mode by default" '[ $rc -eq 0 ] && grep -qx -- "-fmetal-math-mode=safe" "$t/flags.log"'
check "invariance preserved by default" 'grep -qx -- "-fpreserve-invariance" "$t/flags.log"'
check "flags recorded in the report" 'grep -q -- "-fmetal-math-mode=safe -fpreserve-invariance" "$t/fl/report.md"'
"$script" --xcrun "$xcrun" --compile-only --math-mode quick --work "$t/fl2" "$t/good/a/same.metal" > /dev/null 2>&1; rc=$?
check "unknown --math-mode is a usage error (2)" '[ $rc -eq 2 ]'

echo "$fails failure(s)"
[ "$fails" -eq 0 ]
