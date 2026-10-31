#!/usr/bin/env bash
# Run difftest's corpus (difftest) through recompc + this backend and compare with
# its corrected goldens.   run_dtcorpus.sh <recompc> <recomp src> <difftest dir> <work> [compare args]
set -euo pipefail
recompc=$1 src=$2 dt=$3 work=$4; shift 4
mkdir -p "$work"; cd "$work"
exit_addr=0x$(nm "$dt/corpus/snippets.elf" | awk '$3 == "dt_exit" {print $1}')
"$recompc" "$dt/corpus/snippets.elf" -o dt.c --seed "$exit_addr" --allow-unsupported 2> recompc.err || true
grep -c "^error" recompc.err > unsupported.count || true
# --allow-unsupported output may branch to blocks of refused code (e.g. call-to-next idioms);
# turn such gotos into traps so the rest of the corpus still runs (those tests fail, loudly).
python3 - <<'PY'
import re
s = open("dt.c").read()
defined = set(re.findall(r"^ (L_[0-9a-f]+): ;", s, re.M))
s = re.sub(r"goto (L_[0-9a-f]+);", lambda m: m.group(0) if m.group(1) in defined else 'recomp_trap(c, 0, "refused block");', s)
open("dt.c", "w").write(s)
PY
clang -O1 -fno-inline -I"$src/runtime" -I"$src/../shared" "$src/runtime/recomp_rt.c" -c -o recomp_rt.o
objcopy --weaken-symbol=recomp_trap recomp_rt.o   # the backend's recomp_trap (exit / fault capture) wins
clang -O1 -I"$src/runtime" -I"$src/../shared" -I"$dt/abi" -I"$dt/runner" dt.c "$src/tests/dtbackend/dt_backend_recomp.c" \
  "$src/runtime/recomp_simd.c" "$src/runtime/recomp_x87.c" "$dt/runner/dt_driver.c" "$dt/runner/dt_corpus.c" recomp_rt.o -lm -o dt_recomp
DT_EXIT_ADDR=$exit_addr DT_SNIPPETS_ELF="$dt/corpus/snippets.elf" ./dt_recomp "$dt/corpus/corpus.dtbin" cand.dtres
python3 "$dt/tools/dt_compare.py" cand.dtres "$@"
