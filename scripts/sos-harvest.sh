#!/bin/bash
# sos-harvest.sh [round-name] -- SoS shader harvest from boot misses (the Silent Hill harvest-game2 flow, per title).
# A boot with APS5_SKIP_MISSING_VARIANTS=1 (sos-boot.sh) skips every draw/dispatch whose SPIR-V variant is not in the
# AOT manifest and dumps it to <bench>/tmp/anyps5-missing-<key>.spv. This collects every such dump under
# ~/ps5-run/bench/*/tmp whose key the current build/shaders-sos/variants.json lacks, converts SPIR-V -> MSL
# (anyps5-shaderc), compiles one new metallib (gfx/scripts/build_metallib.sh) and appends it as a new library
# to the manifest (keys are FNV-1a over the SPIR-V words: title-agnostic content hashes). Re-boot, re-harvest
# until the miss count stops growing.
#  PS5_REPO = this checkout (default: parent of scripts/); SC = path to a built anyps5-shaderc (gfx/shaderc).
set -u
PS5_WORK="${PS5_WORK:-$HOME/ps5-native}"
W="${PS5_REPO:-$(cd "$(dirname "$0")/.." && pwd)}"; B=$W/build
R=${1:-r$(date +%Y%m%d-%H%M%S)}; H=$B/harvest-sos/$R; OUT=$B/shaders-sos
SC=${SC:-$B/shaderc-build/anyps5-shaderc}
case "$SC" in /*) ;; *) SC="$PWD/$SC" ;; esac
[ -x "$SC" ] || { echo "shaderc is not executable: $SC" >&2; exit 1; }
mkdir -p $H/spv $H/msl $H/log; cd $H; date; echo "COLLECT -> $H"
python3 -I - $OUT/variants.json $H/spv <<'PY'
import json, glob, os, shutil, sys
have = {v['key'] for v in json.load(open(sys.argv[1]))['variants']}
best = {}
for f in glob.glob(os.path.expanduser('~/ps5-run/bench/*/tmp/anyps5-missing-*.spv')):
    k = f.split('anyps5-missing-')[1][:-4]
    if k in have: continue
    m = os.path.getmtime(f)
    if k not in best or m > best[k][0]: best[k] = (m, f)
for k, (m, f) in best.items(): shutil.copy2(f, os.path.join(sys.argv[2], 'miss_%s.spv' % k))
print('new keys', len(best))
PY
n=$(ls $H/spv | wc -l | tr -d ' '); [ "$n" = 0 ] && { echo "nothing to harvest"; exit 0; }
date; echo "SHADERC ($n)"
# -n 1 with the path as $1 (BSD xargs -I caps the substituted command at 255 bytes: "command line cannot be assembled").
ls $H/spv/*.spv | xargs -P 4 -n 1 bash -c 'b=$(basename "$1" .spv); nice -n 10 "$0" --no-syntax-check -o msl "$1" > log/$b.log 2>&1; echo "$b $?"' "$SC" > shaderc.tsv
echo "shaderc ok $(grep -c ' 0$' shaderc.tsv) failed $(grep -vc ' 0$' shaderc.tsv)"
if grep -qv ' 0$' shaderc.tsv; then echo "shaderc failed; refusing stale MSL outputs" >&2; exit 1; fi
date; echo METAL
LIB=sos-$R.metallib
nice -n 10 bash $W/gfx/scripts/build_metallib.sh -o $OUT/$LIB --work $H/air.d --partial -j 4 $H/msl > metallib.log 2>&1; echo "metallib exit $?"; tail -3 metallib.log
cd $B && python3 -I $W/gfx/tools/write_variant_manifest.py --set $H/msl $LIB $H/air.d/report.tsv -o $H/new.json > $H/manifest.log 2>&1; echo "manifest exit $?"; cat $H/manifest.log
python3 -I - $OUT/variants.json $H/new.json <<'PY'
import json, sys
base = json.load(open(sys.argv[1])); new = json.load(open(sys.argv[2]))
have = {v['key'] for v in base['variants']}; library = new['libraries'][0]
if library not in base['libraries']: base['libraries'].append(library)
idx = base['libraries'].index(library); add = 0
for v in new['variants']:
    if v['key'] in have: continue
    v['library'] = idx; base['variants'].append(v); add += 1
json.dump(base, open(sys.argv[1] + '.tmp', 'w')); print('merged: had', len(have), 'added', add, 'libraries', base['libraries'])
PY
cp $OUT/variants.json $H/variants.before.json && mv $OUT/variants.json.tmp $OUT/variants.json; date; echo DONE
