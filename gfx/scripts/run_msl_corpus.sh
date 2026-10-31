#!/usr/bin/env bash
# Runs the anyps5-shaderc MSL syntax check over the SPIRV-Cross reference MSL corpus, in batches.
#
# Corpus: every file under SPIRV-Cross/reference/shaders-msl and reference/shaders-ue4 at the pinned
# commit except the tessellation stages (*.tesc, *.tese), flattened to <dir>_<subdir>_<name>.metal
# (453 files at 300681bb). Sorted by name, batch 1 = files 1-150, batch 2 = 151-300, batch 3 = 301-.
# Every file is valid MSL as SPIRV-Cross's own test suite accepts it, so each rejection is a shim
# false positive (or MSL the shim deliberately does not model).
#
# usage: run_msl_corpus.sh [--prepare SPIRV_CROSS_DIR] [--jobs N] BATCH... | all
#   env: SHADERC (default build/shaderc/anyps5-shaderc), CORPUS (default build/corpus),
#        LOGDIR (default build)
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
SHADERC=${SHADERC:-$here/build/shaderc/anyps5-shaderc}
CORPUS=${CORPUS:-$here/build/corpus}
LOGDIR=${LOGDIR:-$here/build}
jobs=4
batches=()
while [ $# -gt 0 ]; do
    case "$1" in
        --prepare)
            src=$2; shift 2
            mkdir -p "$CORPUS"
            (cd "$src/reference" && find shaders-msl shaders-ue4 -type f ! -name '*.tesc' ! -name '*.tese') |
                while read -r f; do cp "$src/reference/$f" "$CORPUS/$(echo "$f" | tr / _).metal"; done
            ;;
        --jobs) jobs=$2; shift 2 ;;
        all) batches+=(1 2 3); shift ;;
        [0-9]*) batches+=("$1"); shift ;;
        *) echo "unknown argument $1" >&2; exit 2 ;;
    esac
done
[ ${#batches[@]} -gt 0 ] || { echo "no batch given" >&2; exit 2; }
mapfile -t files < <(cd "$CORPUS" && ls -1 | grep '\.metal$' | LC_ALL=C sort)
status=0
for b in "${batches[@]}"; do
    start=$(( (b - 1) * 150 ))
    if [ "$b" -ge 3 ]; then count=$(( ${#files[@]} - start )); else count=150; fi
    tmp=$(mktemp -d)
    printf '%s\n' "${files[@]:start:count}" | split -l 10 - "$tmp/chunk."
    ( cd "$CORPUS" && ls "$tmp"/chunk.* | xargs -P "$jobs" -I{} sh -c 'xargs "$0" --check-msl < "$1" > "$1.log" 2>&1 || true' "$SHADERC" {} )
    log="$LOGDIR/corpus$b.log"
    cat "$tmp"/chunk.*.log | grep -v '^[0-9]* file(s), [0-9]* failure(s)$' > "$log"
    pass=$(grep -c '^PASS' "$log" || true); fail=$(grep -c '^FAIL' "$log" || true)
    echo "$((pass + fail)) file(s), $fail failure(s)" >> "$log"
    echo "batch $b: $pass/$((pass + fail)) accepted ($log)"
    rm -rf "$tmp"
    [ "$fail" -eq 0 ] || status=1
done
exit $status
