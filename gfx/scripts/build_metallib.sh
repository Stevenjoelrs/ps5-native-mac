#!/usr/bin/env bash
# Compiles MSL from anyps5-shaderc into a .metallib on the Mac, with a per-file error report.
#
#   xcrun -sdk macosx metal -std=metal3.1 -c X.metal -o X.air      (every input, in parallel)
#   xcrun -sdk macosx metallib *.air -o OUT.metallib               (only when every file compiled)
#
# usage: build_metallib.sh [options] -o OUT.metallib INPUT...
#   INPUT                 a .metal file or a directory (searched recursively for *.metal: batch mode)
#   -o, --output FILE     metallib to write (required unless --compile-only)
#   --work DIR            where .air, per-file logs and the report go (default: OUT.metallib.d)
#   --std STD             Metal language standard (default metal3.1, the shaderc target)
#   --macos-min VER       -mmacosx-version-min (default 14.0, first macOS with Metal 3.1)
#   --math-mode MODE      -fmetal-math-mode (default safe; see "Fixed flags" below)
#   -j, --jobs N          parallel compiles (default: logical CPUs)
#   --werror              treat warnings as errors (internal kernels; not for guest shaders)
#   --debug               keep line tables and sources (-gline-tables-only -frecord-sources)
#   --per-file            also link one metallib per input next to its .air (variant debugging)
#   --compile-only        stop after compiling (no metallib)
#   --partial             link the files that compiled even if some failed (report still fails)
#   --sdk SDK             xcrun SDK (default macosx)
#   --xcrun PATH          xcrun to use (default: xcrun from PATH; tests point it at a stand-in)
#   env METALLIB_DIRECT_LINK_MAX (default 2000): above this many .air files, archive them with
#                         metal-ar first and link the archive
#
# Fixed flags (always passed; the Metal compiler's defaults would render guest shaders wrong):
#   -fmetal-math-mode=safe  Metal defaults to fast math, which lets the compiler assume no NaN/Inf
#                           (isnan() folds to false, NaN-propagating min/max/compares change) and
#                           re-associate. RDNA and the SPIR-V AnyPS5 emits (float controls,
#                           NoContraction) have IEEE semantics; MTLCompileOptions.mathMode = safe in
#                           METAL_DESIGN.md is the same choice. fp32 library functions stay at the
#                           default (fast: they honour INF/NaN on Apple GPU family 4+, MSL spec 1.6.3).
#   -fpreserve-invariance   AnyPS5 marks every vertex/mesh position Invariant and SPIRV-Cross emits
#                           [[position, invariant]], but the MSL spec (1.6.4) says [[invariant]] is
#                           ignored unless this flag is set. Without it a depth pre-pass and the
#                           later EQUAL-depth pass can compute different positions (z-fighting).
#
# Report: WORK/report.md (summary + one row per failed file with its first error), WORK/report.tsv
# (status, errors, warnings, input, first diagnostic for every file) and WORK/logs/<name>.log (full
# compiler output). Inputs are named by their path relative to the input directory, so two files
# with the same basename in different directories do not collide; air/ and logs/ mirror that tree.
#
# Exit status: 0 every file compiled (and linked); 1 at least one file failed to compile;
#              2 usage error or missing tool; 3 compile ok but the metallib link failed.
#
# Compile-only use on the Mac is fine (it never runs a shader or the game).
set -uo pipefail

die() { echo "build_metallib.sh: $*" >&2; exit 2; }

output=""
work=""
std="metal3.1"
macos_min="14.0"
math_mode="safe"
jobs=""
werror=0
debug=0
per_file=0
compile_only=0
partial=0
sdk="macosx"
xcrun_bin="xcrun"
inputs=()

while [ $# -gt 0 ]; do
    case "$1" in
        -o|--output) [ $# -ge 2 ] || die "$1 needs a value"; output=$2; shift 2 ;;
        --work) [ $# -ge 2 ] || die "$1 needs a value"; work=$2; shift 2 ;;
        --std) [ $# -ge 2 ] || die "$1 needs a value"; std=$2; shift 2 ;;
        --macos-min) [ $# -ge 2 ] || die "$1 needs a value"; macos_min=$2; shift 2 ;;
        --math-mode) [ $# -ge 2 ] || die "$1 needs a value"; math_mode=$2; shift 2 ;;
        -j|--jobs) [ $# -ge 2 ] || die "$1 needs a value"; jobs=$2; shift 2 ;;
        --werror) werror=1; shift ;;
        --debug) debug=1; shift ;;
        --per-file) per_file=1; shift ;;
        --compile-only) compile_only=1; shift ;;
        --partial) partial=1; shift ;;
        --sdk) [ $# -ge 2 ] || die "$1 needs a value"; sdk=$2; shift 2 ;;
        --xcrun) [ $# -ge 2 ] || die "$1 needs a value"; xcrun_bin=$2; shift 2 ;;
        -h|--help) sed -n '2,45p' "$0"; exit 0 ;;
        --) shift; while [ $# -gt 0 ]; do inputs+=("$1"); shift; done ;;
        -*) die "unknown option $1" ;;
        *) inputs+=("$1"); shift ;;
    esac
done

[ ${#inputs[@]} -gt 0 ] || die "no input (.metal file or directory)"
if [ "$compile_only" -eq 0 ] && [ -z "$output" ]; then die "-o OUT.metallib is required (or --compile-only)"; fi
case "$jobs" in
    "") jobs=$(sysctl -n hw.logicalcpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4) ;;
    *[!0-9]*|0) die "--jobs needs a positive integer" ;;
esac
if [ -z "$work" ]; then
    if [ -n "$output" ]; then work="$output.d"; else work="metallib-build.d"; fi
fi
command -v "$xcrun_bin" >/dev/null 2>&1 || die "$xcrun_bin not found (run on the Mac with Xcode or the Command Line Tools)"
metal_path=$("$xcrun_bin" -sdk "$sdk" --find metal 2>/dev/null) || die "xcrun cannot find 'metal' in SDK $sdk (install the Metal toolchain: xcodebuild -downloadComponent MetalToolchain)"
if [ "$compile_only" -eq 0 ] || [ "$per_file" -eq 1 ]; then
    "$xcrun_bin" -sdk "$sdk" --find metallib >/dev/null 2>&1 || die "xcrun cannot find 'metallib' in SDK $sdk"
fi

# ---- collect inputs: list of "<absolute path>\t<report name>" -------------------------------------
mkdir -p "$work/air" "$work/logs" || die "cannot create $work"
work=$(cd "$work" && pwd)
list="$work/inputs.tsv"
: > "$list"
for in in "${inputs[@]}"; do
    if [ -d "$in" ]; then
        base=$(cd "$in" && pwd)
        while IFS= read -r -d '' f; do
            rel=${f#"$base"/}
            printf '%s\t%s\n' "$f" "$rel" >> "$list"
        done < <(find "$base" -type f -name '*.metal' -print0)
    elif [ -f "$in" ]; then
        case "$in" in *.metal) ;; *) die "$in is not a .metal file" ;; esac
        abs="$(cd "$(dirname "$in")" && pwd)/$(basename "$in")"
        printf '%s\t%s\n' "$abs" "$(basename "$in")" >> "$list"
    else
        die "no such file or directory: $in"
    fi
done
LC_ALL=C sort -t "$(printf '\t')" -k2,2 -u "$list" -o "$list"
count=$(wc -l < "$list" | tr -d ' ')
[ "$count" -gt 0 ] || die "no .metal files in the inputs"
dups=$(cut -f2 "$list" | LC_ALL=C sort | uniq -d | head -n 1)
[ -z "$dups" ] || die "two inputs share the report name $dups; pass their common parent directory instead"

case "$math_mode" in safe|relaxed|fast) ;; *) die "--math-mode must be safe, relaxed or fast" ;; esac
flags=(-std="$std" -mmacosx-version-min="$macos_min" -fmetal-math-mode="$math_mode" -fpreserve-invariance)
[ "$werror" -eq 1 ] && flags+=(-Werror)
[ "$debug" -eq 1 ] && flags+=(-gline-tables-only -frecord-sources)

# ---- compile (one worker per file) --------------------------------------------------------------
# Each worker writes air/<name>.air, logs/<name>.log and logs/<name>.status ("ok" or "fail <rc>").
export XCRUN_BIN="$xcrun_bin" SDK="$sdk" WORK="$work"
# shellcheck disable=SC2317  # runs in the xargs workers
compile_one() {
    src=$1; name=$2; shift 2
    air="$WORK/air/${name%.metal}.air"
    log="$WORK/logs/$name.log"
    mkdir -p "$(dirname "$air")" "$(dirname "$log")"
    # gpu-shader: SPIRV-Cross emits spvFMul/spvFAdd/spvFSub as [[clang::optnone]] (= noinline): a real call per
    # float op. Same body, always_inline: 3.5-4x faster 4K passes, bit-identical output (FINDINGS.md).
    # Kill switch APS5_METAL_KEEP_OPTNONE=1 compiles the MSL as generated.
    if [ -z "${APS5_METAL_KEEP_OPTNONE:-}" ] && grep -q 'clang::optnone' "$src" 2>/dev/null; then
        patched="$WORK/src/${name%.metal}.metal"
        mkdir -p "$(dirname "$patched")"
        # optnone also kept the helpers' mul/add from being fused into fma (SPIR-V NoContraction); inlined, the
        # compiler may contract them (menu text vanished). fp contract(off) keeps RDNA's separate rounding.
        { echo '#pragma clang fp contract(off)'; sed 's/\[\[clang::optnone\]\]/[[clang::always_inline]]/g' "$src"; } > "$patched" && src=$patched
    fi
    "$XCRUN_BIN" -sdk "$SDK" metal "$@" -c "$src" -o "$air" > "$log" 2>&1
    rc=$?
    if [ "$rc" -eq 0 ] && [ -s "$air" ]; then echo ok > "$log.status"; else rm -f "$air"; echo "fail $rc" > "$log.status"; fi
}
export -f compile_one
rm -rf "$work/air" "$work/logs" "$work/src" "$work/all.metalar" && mkdir -p "$work/air" "$work/logs"
started=$(date +%s)
# xargs appends one "<path>\t<name>" entry after the flags (no -I: BSD xargs caps its replacement
# string at 255 bytes). macOS ships bash 3.2, so only 3.2 features are used here.
# shellcheck disable=SC2016  # the single-quoted script is expanded by the worker bash
tr '\n' '\0' < "$list" | xargs -0 -n 1 -P "$jobs" bash -c 'entry=${!#}; IFS="	" read -r src name <<< "$entry"; compile_one "$src" "$name" "${@:1:$#-1}"' _ "${flags[@]}"
elapsed=$(( $(date +%s) - started ))

# ---- report -----------------------------------------------------------------------------------
tsv="$work/report.tsv"
printf 'status\terrors\twarnings\tinput\tfirst_diagnostic\n' > "$tsv"
ok=0; failed=0; warned=0
while IFS="	" read -r src name; do
    log="$work/logs/$name.log"
    status=$(cat "$log.status" 2>/dev/null || echo "fail missing-status")
    errors=$(grep -c ': error: ' "$log" 2>/dev/null); errors=${errors:-0}
    warnings=$(grep -c ': warning: ' "$log" 2>/dev/null); warnings=${warnings:-0}
    first=$(grep -m1 -E ': (fatal error|error): ' "$log" 2>/dev/null || true)
    [ -n "$first" ] || first=$(grep -m1 -E ': warning: ' "$log" 2>/dev/null || true)
    first=${first//	/ }
    if [ "$status" = ok ]; then ok=$((ok + 1)); s=ok; else failed=$((failed + 1)); s=FAIL; [ -n "$first" ] || first="compiler exited ${status#fail } without a diagnostic (see logs/$name.log)"; fi
    [ "$warnings" -gt 0 ] && warned=$((warned + 1))
    printf '%s\t%s\t%s\t%s\t%s\n' "$s" "$errors" "$warnings" "$name" "$first" >> "$tsv"
done < "$list"

link_status="not linked"
link_rc=0
if [ "$compile_only" -eq 0 ] && { [ "$failed" -eq 0 ] || [ "$partial" -eq 1 ]; } && [ "$ok" -gt 0 ]; then
    airlist="$work/air.list"
    find "$work/air" -type f -name '*.air' | LC_ALL=C sort > "$airlist"
    mkdir -p "$(dirname "$output")"
    # metallib takes the .air files as arguments; very large batches go through xargs-safe chunks
    # archived with metal-ar first, which metallib accepts as input.
    if [ "$(wc -l < "$airlist" | tr -d ' ')" -le "${METALLIB_DIRECT_LINK_MAX:-2000}" ]; then
        tr '\n' '\0' < "$airlist" | xargs -0 "$xcrun_bin" -sdk "$sdk" metallib -o "$output" > "$work/logs/_link.log" 2>&1
        link_rc=$?
    else
        archive="$work/all.metalar"
        rm -f "$archive"
        tr '\n' '\0' < "$airlist" | xargs -0 -n 500 "$xcrun_bin" -sdk "$sdk" metal-ar q "$archive" > "$work/logs/_link.log" 2>&1 &&
            "$xcrun_bin" -sdk "$sdk" metallib -o "$output" "$archive" >> "$work/logs/_link.log" 2>&1
        link_rc=$?
    fi
    if [ "$link_rc" -eq 0 ] && [ -s "$output" ]; then
        link_status="linked $output"
    else
        link_status="LINK FAILED (logs/_link.log)"
        [ "$link_rc" -ne 0 ] || link_rc=1
    fi
fi
if [ "$per_file" -eq 1 ]; then
    find "$work/air" -type f -name '*.air' | while IFS= read -r air; do
        "$xcrun_bin" -sdk "$sdk" metallib -o "${air%.air}.metallib" "$air" >> "$work/logs/_per_file.log" 2>&1 || echo "per-file link failed: $air" >> "$work/logs/_per_file.log"
    done
fi

md="$work/report.md"
{
    echo "# metallib build report"
    echo
    echo "- metal: $metal_path ($("$xcrun_bin" -sdk "$sdk" metal --version 2>/dev/null | head -n 1))"
    echo "- flags: ${flags[*]}"
    echo "- inputs: $count file(s), $jobs job(s), ${elapsed}s"
    echo "- compiled: $ok ok, $failed failed, $warned with warnings"
    echo "- metallib: $link_status"
    if [ "$failed" -gt 0 ]; then
        echo
        echo "## Failed files"
        echo
        echo "| file | errors | first error |"
        echo "|---|---|---|"
        awk -F'\t' 'NR > 1 && $1 == "FAIL" { gsub(/\|/, "\\|", $5); printf "| %s | %s | %s |\n", $4, $2, $5 }' "$tsv"
        echo
        echo "## Most frequent error messages"
        echo
        find "$work/logs" -type f -name '*.metal.log' -exec cat {} + 2>/dev/null | grep -E ': (fatal error|error): ' | sed -E 's/^.*: (fatal error|error): //' |
            sed -E "s/'[^']*'/'…'/g" | sort | uniq -c | sort -rn | head -n 20 | sed 's/^/    /'
    fi
} > "$md"

echo "$ok/$count compiled, $failed failed; $link_status"
echo "report: $md"
if [ "$failed" -gt 0 ]; then
    awk -F'\t' 'NR > 1 && $1 == "FAIL" { printf "  FAIL %s: %s\n", $4, $5 }' "$tsv" | head -n 20
    [ "$failed" -le 20 ] || echo "  ... $((failed - 20)) more in $tsv"
    exit 1
fi
[ "$link_rc" -eq 0 ] || exit 3
exit 0
