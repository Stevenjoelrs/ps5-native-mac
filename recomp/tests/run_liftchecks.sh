#!/usr/bin/env bash
# Static lifter/CFG regression checks (review-recomp). Each tests/liftchecks/*.S
# starts with "# EXPECT: exit <n>, \"<stderr substring>\"" and optional lines
# "# EXPECT-C: <regex>" / "# EXPECT-NOT-C: <regex>" checked against the generated C,
# and "# EXPECT-NOT-ERR: <substring>".
#   run_liftchecks.sh <recompc> <src_dir> <work_dir> "<x86 cc>"
set -uo pipefail
recompc=$1 src=$2 work=$3 x86cc=$4
mkdir -p "$work" && cd "$work"
fail=0
for s in "$src"/tests/liftchecks/*.S; do
  n=$(basename "$s" .S)
  exp=$(sed -n 's/^# EXPECT: exit \([0-9]*\), "\(.*\)"$/\1|\2/p' "$s" | head -1)
  want_rc=${exp%%|*} want_msg=${exp#*|}
  $x86cc -ffreestanding -nostdlib -Wl,-e,0 -Wl,--no-gc-sections -fPIE -pie "$s" -o "$n.elf" || { echo "FAIL $n: assemble"; fail=1; continue; }
  rm -f "$n.c"
  "$recompc" "$n.elf" -o "$n.c" 2> "$n.err"; rc=$?
  ok=1
  [[ $rc == "$want_rc" ]] || { echo "FAIL $n: exit $rc, want $want_rc"; ok=0; }
  [[ -z $want_msg ]] || grep -qF -- "$want_msg" "$n.err" || { echo "FAIL $n: stderr lacks '$want_msg'"; ok=0; }
  while IFS= read -r re; do grep -qE -- "$re" "$n.c" 2>/dev/null || { echo "FAIL $n: C lacks /$re/"; ok=0; }; done < <(sed -n 's/^# EXPECT-C: //p' "$s")
  while IFS= read -r re; do ! grep -qE -- "$re" "$n.c" 2>/dev/null || { echo "FAIL $n: C has /$re/"; ok=0; }; done < <(sed -n 's/^# EXPECT-NOT-C: //p' "$s")
  while IFS= read -r m; do ! grep -qF -- "$m" "$n.err" || { echo "FAIL $n: stderr has '$m'"; ok=0; }; done < <(sed -n 's/^# EXPECT-NOT-ERR: //p' "$s")
  if [[ $ok == 1 ]]; then echo "PASS $n"; else cat "$n.err"; fail=1; fi
done
exit $fail
