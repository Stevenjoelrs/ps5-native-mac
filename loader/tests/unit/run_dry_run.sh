#!/usr/bin/env bash
# Synthetic launcher preflight: the strict dry-run must report every unresolved import,
# produce stable text/JSON, and return a nonzero status without starting guest code.
set -euo pipefail
tool=$1
module_dir=$2
work=$(mktemp -d "${TMPDIR:-/tmp}/ldr-dry-run.XXXXXX")
trap 'rm -rf "$work"' EXIT

set +e
"$tool" --module-dir "$module_dir" --input eboot.bin --format text >"$work/text.1" 2>"$work/text.1.err"
rc1=$?
"$tool" --module-dir "$module_dir" --input eboot.bin --format text >"$work/text.2" 2>"$work/text.2.err"
rc2=$?
"$tool" --module-dir "$module_dir" --input eboot.bin --format json >"$work/json.1" 2>"$work/json.1.err"
rc3=$?
"$tool" --module-dir "$module_dir" --input eboot.bin --format json >"$work/json.2" 2>"$work/json.2.err"
rc4=$?
"$tool" --module-dir "$module_dir" --input libc.prx --format json >"$work/success.json" 2>"$work/success.err"
rc5=$?
"$tool" --module-dir "$module_dir" --input libLdrDryGuard.prx --format text >"$work/guard.txt" 2>"$work/guard.err"
rc6=$?
"$tool" --module-dir "$module_dir" --input dry-tls.prx --format json >"$work/tls.json" 2>"$work/tls.err"
rc7=$?
"$tool" --module-dir "$module_dir" --input dry-reloc.prx --format json >"$work/reloc.json" 2>"$work/reloc.err"
rc8=$?
LDR_DRY_RUN_MARKER="$work/guest-executed" "$tool" --module-dir "$module_dir" --input dry-exec.bin --format json >"$work/exec.json" 2>"$work/exec.err"
rc9=$?
set -e

[ "$rc1" -eq 3 ] || { echo "dry-run text returned $rc1, expected 3" >&2; exit 1; }
[ "$rc2" -eq 3 ] || { echo "dry-run text repeat returned $rc2, expected 3" >&2; exit 1; }
[ "$rc3" -eq 3 ] || { echo "dry-run JSON returned $rc3, expected 3" >&2; exit 1; }
[ "$rc4" -eq 3 ] || { echo "dry-run JSON repeat returned $rc4, expected 3" >&2; exit 1; }
[ "$rc5" -eq 0 ] || { echo "dry-run clean module returned $rc5, expected 0" >&2; exit 1; }
[ "$rc6" -eq 0 ] || { echo "dry-run lifecycle guard returned $rc6; guest init may have executed" >&2; cat "$work/guard.err" >&2; exit 1; }
[ "$rc7" -eq 3 ] || { echo "dry-run TLS failure returned $rc7, expected 3" >&2; cat "$work/tls.err" >&2; exit 1; }
[ "$rc8" -eq 4 ] || { echo "dry-run relocation failure returned $rc8, expected 4" >&2; cat "$work/reloc.err" >&2; exit 1; }
[ "$rc9" -eq 0 ] || { echo "dry-run executable guard returned $rc9; guest entry/init may have executed" >&2; cat "$work/exec.err" >&2; exit 1; }
[ ! -e "$work/guest-executed" ] || { echo "dry-run executed the executable entry/init" >&2; exit 1; }
[ ! -s "$work/exec.err" ] || { echo "dry-run executable guard wrote an error" >&2; cat "$work/exec.err" >&2; exit 1; }
[ ! -s "$work/success.err" ] || { echo "dry-run clean module wrote an error" >&2; cat "$work/success.err" >&2; exit 1; }
[ ! -s "$work/guard.err" ] || { echo "dry-run lifecycle guard wrote an error" >&2; cat "$work/guard.err" >&2; exit 1; }
cmp -s "$work/text.1" "$work/text.2" || { echo "dry-run text is not deterministic" >&2; diff -u "$work/text.1" "$work/text.2" >&2 || true; exit 1; }
cmp -s "$work/json.1" "$work/json.2" || { echo "dry-run JSON is not deterministic" >&2; diff -u "$work/json.1" "$work/json.2" >&2 || true; exit 1; }
grep -q '^status: failed$' "$work/text.1"
grep -q 'kind=missing' "$work/text.1"
grep -q 'nid=4wCutLrnCVQ' "$work/text.1"
grep -q 'nothing is stubbed' "$work/text.1.err"
python3 - "$work/json.1" "$work/success.json" "$work/guard.txt" "$work/tls.json" "$work/reloc.json" "$work/exec.json" <<'PY'
import json
import sys
report = json.load(open(sys.argv[1], encoding="utf-8"))
assert report["status"] == "failed"
assert len(report["bindings"]) == 4
assert sum(b["kind"] == "missing" for b in report["bindings"]) == 2
assert sum(b["kind"] == "host" for b in report["bindings"]) == 1
assert sum(b["kind"] == "weak-zero" for b in report["bindings"]) == 1
assert all(b["module"] == "libLdrTestMod.prx" for b in report["bindings"])
assert any(b["kind"] == "missing" and b["nid"] == "4wCutLrnCVQ" for b in report["bindings"])
assert "nothing is stubbed" in report["error"]
clean = json.load(open(sys.argv[2], encoding="utf-8"))
assert clean["status"] == "ok"
assert clean["bindings"] == []
guard = open(sys.argv[3], encoding="utf-8").read()
assert "status: ok" in guard
assert "bindings: 0" in guard
tls = json.load(open(sys.argv[4], encoding="utf-8"))
assert tls["status"] == "failed"
assert len(tls["bindings"]) == 1
assert tls["bindings"][0]["kind"] == "missing"
assert tls["bindings"][0]["nid"] == "TLS_MISSING_NID"
assert tls["bindings"][0]["type"] == 6
assert tls["bindings"][0]["module"] == "dry-tls.prx"
assert "1 import(s)" in tls["error"]
reloc = json.load(open(sys.argv[5], encoding="utf-8"))
assert reloc["status"] == "failed"
assert reloc["bindings"] == []
assert "relocation 0 target 0x5000 outside the image" in reloc["error"]
executable = json.load(open(sys.argv[6], encoding="utf-8"))
assert executable == {"input": "dry-exec.bin", "status": "ok", "bindings": []}
PY
printf '%s\n' 'dry-run synthetic: stable text/JSON, no PRX/executable lifecycle execution or marker effect, missing TLS and relocation failures reported'
