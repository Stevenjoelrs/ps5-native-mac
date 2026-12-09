#!/bin/bash
# sos-boot.sh <label> <dur_s> [ENV=val ...]  -- watchdogged boot of God of War: Sons of Sparta (PPSA28997) on the native
# pipeline. Does not set the Silent Hill-only gfx workarounds (APS5_FFT_BLOOM_*: SH shader hashes; APS5_RHI_*: hooks at
# SH eboot addresses -- never set them here).
#  Paths: PS5_REPO (this checkout, default: parent of scripts/), PS5_WORK (default $HOME/ps5-native; the extracted
#  game is expected at $PS5_WORK/SonsOfSparta/app0 unless APP0= is set), run output under $HOME/ps5-run.
#  Logs: $RUN/bench/<label>-<ts>/{run.log,meta.txt,telemetry.jsonl,screens/,tmp/(missing-variant SPIR-V)}
#  PRESS_AT=<t> (one Cross press, default 85), PAD_SCRIPT="t=word,word t=..." (held pad words from t on: cross circle
#  up down ...), NOAUTOCROSS=1 (no t10-40 Cross pulses), MANUAL=1 (no scripted input), SHOTS=0 (no 15 s window
#  screenshots; sos-arrancar.sh jugar sets it), DUMP_AT=<t>, SAMPLE_AT=<t> [SAMPLE_S=10],
#  STALL_S=<s> (no new flip for s seconds after t60 -> stop, default 120), BIN=, MOD=, SHADERS=.
#  Safety: kills the game on a GPU hang line, a flip stall, or the duration.
set -u
L=$1; DUR=$2; shift 2
PS5_WORK="${PS5_WORK:-$HOME/ps5-native}"
W="${PS5_REPO:-$(cd "$(dirname "$0")/.." && pwd)}"
RUN="$HOME/ps5-run"
BIN=${BIN:-$W/build/sos-launcher/shtsm-native}; MOD=${MOD:-$W/build/sos-mod/launch}
CFG=${CFG:-$RUN/runtime.cfg}
O=$RUN/bench/$L-$(date +%Y%m%d-%H%M%S); mkdir -p $O/screens $O/tmp
for d in download0 savedata temp; do mkdir -p $RUN/$d; done
[ -f "$CFG" ] || printf 'app0 = %s\nsavedata = savedata\ntemp = temp\ndownload0 = download0\n' "${APP0:-$PS5_WORK/SonsOfSparta/app0}" > "$CFG"
STOP=/tmp/sos-cross.stop; touch $STOP
WID=$W/build/automation/window-id   # window lookup for screenshots (tools/window_id.swift); built on first use
if [ ! -x "$WID" ]; then mkdir -p "$(dirname "$WID")"; swiftc "$W/tools/window_id.swift" -o "$WID" > /dev/null 2>&1 || true; fi
# Shaders: per-title AOT manifest. The seed manifest has no variants (one placeholder metallib): every draw/dispatch
# is skipped and its SPIR-V dumped to $O/tmp/anyps5-missing-<key>.spv for scripts/sos-harvest.sh (see docs/notes/sons-of-sparta-bringup.md).
export APS5_METAL_SHADERS=${SHADERS:-$W/build/shaders-sos/variants.json}
export APS5_SKIP_MISSING_VARIANTS=1 APS5_DROPLOG=1 APS5_TRACE_FLIP=1
# GX-LIVE-SHADERS: a variant missing from the AOT set is compiled in the background (~0.25 s) instead of staying skipped.
# The old build/ location is stale; find the CMake output under gfx/build so a direct sos-boot.sh keeps live shaders on.
LIVE_SHADERC=${APS5_LIVE_SHADERC:-$W/build/shaderc-build/anyps5-shaderc}
if [ ! -x "$LIVE_SHADERC" ]; then
  for candidate in "$W/gfx/build/shaderc/anyps5-shaderc" "$W"/gfx/build/*/anyps5-shaderc "$W"/build/*/anyps5-shaderc; do
    [ -x "$candidate" ] && { LIVE_SHADERC=$candidate; break; }
  done
fi
export APS5_LIVE_SHADERS=${APS5_LIVE_SHADERS:-1} APS5_LIVE_SHADERC=$LIVE_SHADERC
# GX-FP-NATIVE-AH0: native ARM FP with FPCR.AH clear. AH=1 breaks clang host code (the `movi #-1; fneg` constant in
# recomp_pcmpstr and 135 SoS lifted sites: docs/notes/sons-of-sparta-bringup.md section 11), but AH=0 does not.
# AH0 also removes the exact-FP helpers that turned every guest float op into a call: on 2026-12-07 the FMOD mixer went
# from ~55% of its samples in xf_* (65-71 ms push gaps) to none (52 ms max) with zero underruns, and the forest/combat
# sections held 40-58 fps. APS5_FP_EXACT=1 restores the exact software path; APS5_FP_AH overrides the AH bit.
export APS5_FP_EXACT=${APS5_FP_EXACT:-0}
export APS5_FP_AH=${APS5_FP_AH:-0}
export APS5_MIPTAIL_RT=${APS5_MIPTAIL_RT:-1}
export APS5_TRANSIENT_BUDGET_MB=1024 APS5_MESH_GPU_INDIRECT=1 APS5_BATCH_CAP=${BATCH_CAP:-32} APS5_BATCH_CAP_MAX=${BATCH_CAP_MAX:-128} APS5_PROFILE_GPU=1
# Native SoS HDR bloom currently produces the blinding title-screen overlay and burns the
# expensive multi-resolution blur passes. Keep the scene composite enabled while bypassing
# those three unstable fragment variants; set APS5_SOS_BLOOM_BYPASS=0 for an A/B run.
export APS5_SOS_BLOOM_BYPASS=${APS5_SOS_BLOOM_BYPASS:-1}
export APS5_AUTO_CROSS_MS=1500 APS5_AUTO_CROSS_STOP_FILE=$STOP APS5_TELEMETRY_FILE=$O/telemetry.jsonl
unset APS5_RHI_TRACE APS5_RHI_SHADOW APS5_RHI_NATIVE APS5_RHI_NATIVE_BASE APS5_FFT_BLOOM_BYPASS APS5_FFT_BLOOM_SHADERS
if [ -n "${DUMP_AT:-}" ]; then export APS5_DUMP_PASSES_FILE=/tmp/sos-dump.trigger APS5_DUMP_PASSES_FRAMES=1 APS5_DUMP_DIR=$O/dump; mkdir -p $O/dump; rm -f /tmp/sos-dump.trigger; fi
PADF=$O/pad.txt; rm -f $PADF; export APS5_AUTO_PAD_FILE=$PADF  # PAD_SCRIPT="t=word,word t=" holds pad words from t on
if [ -n "${NOAUTOCROSS:-}" ]; then unset APS5_AUTO_CROSS_MS APS5_AUTO_CROSS_STOP_FILE; fi
if [ -n "${MANUAL:-}" ]; then unset APS5_AUTO_CROSS_MS APS5_AUTO_CROSS_STOP_FILE APS5_AUTO_PAD_FILE; PRESS_AT=999999; PAD_SCRIPT=; fi
# SOS_SCALE=<f>: render scale of Unity's scene targets (Screen.SetResolution scaled in the launcher, sos_stubs.cpp;
# APS5_SOS_RENDER_SCALE, launcher default 0.5 = 3840x2160 -> 1920x1080; 0.33 ~ 1280x720, 0.25 ~ 960x540; 1 = native 4K).
[ -n "${SOS_SCALE:-}" ] && export APS5_SOS_RENDER_SCALE=$SOS_SCALE
for kv in "$@"; do export "$kv"; done
export TMPDIR=$O/tmp  # missing-variant SPIR-V dumps land here (anyps5-missing-*.spv)
{ echo "label=$L dur=$DUR title=PPSA28997 bin=$BIN mod=$MOD cfg=$CFG"; env | grep -E '^(APS5|ANYPS5|SHTSM)_' | sort; } > $O/meta.txt
"$BIN" --module-dir "$MOD" --input eboot.bin --diagnostic-missing --verbose --runtime-config "$CFG" -- /app0/eboot.bin > $O/run.log 2>&1 < /dev/null &
P=$!; echo "pid=$P" >> $O/meta.txt; caffeinate -d -i -w $P &
st=$SECONDS; last=-1; still=0; next=15; why=dur; f1=0; f2=0; f3=0; f4=0; f5=0
while kill -0 $P 2>/dev/null; do
  e=$((SECONDS-st)); (( e >= DUR )) && break
  (( e >= 10 && f1 == 0 )) && { rm -f $STOP; f1=1; }; (( e >= 40 && f2 == 0 )) && { touch $STOP; f2=1; }
  if (( e >= ${PRESS_AT:-85} && f3 == 0 )); then f3=1; rm -f $STOP; sleep ${PRESS_HOLD:-1.2}; touch $STOP; echo "press t$e" >> $O/meta.txt; fi
  if [ -n "${DUMP_AT:-}" ] && (( e >= DUMP_AT && f4 == 0 )); then f4=1; touch /tmp/sos-dump.trigger; echo "dump t$e" >> $O/meta.txt; fi
  if [ -n "${SAMPLE_AT:-}" ] && (( e >= SAMPLE_AT && f5 == 0 )); then f5=1; (sample $P ${SAMPLE_S:-10} -mayDie -file $O/sample.txt >/dev/null 2>&1 &); echo "sample t$e" >> $O/meta.txt; fi
  for step in ${PAD_SCRIPT:-}; do t=${step%%=*}; w=${step#*=}; if (( e >= t )) && ! grep -qx "$step" $O/pad.done 2>/dev/null; then echo "$w" | tr ',' ' ' > $PADF; echo "$step" >> $O/pad.done; echo "pad t$e $w" >> $O/meta.txt; fi; done
  if grep -q 'CallbackErrorHang\|GPU Hang' $O/run.log; then why=gpu-hang; break; fi
  n=$(grep -c '^\[flip\]' $O/run.log); if [ "$n" = "$last" ]; then still=$((still+1)); else still=0; fi; last=$n
  if (( e > 60 && still >= ${STALL_S:-120} )); then why=stall; sample $P 3 -mayDie -file $O/stall.txt >/dev/null 2>&1; break; fi
  if [ "${SHOTS:-1}" != "0" ] && (( e >= next )); then next=$((next+15)); wid=$($WID $P 2>/dev/null | head -1)
    [[ "$wid" =~ ^[0-9]+$ ]] && screencapture -x -o -l $wid $O/screens/t.png 2>/dev/null && sips -Z 960 -s format jpeg $O/screens/t.png --out $O/screens/t$(printf %03d $e).jpg >/dev/null 2>&1; rm -f $O/screens/t.png; fi
  sleep 1
done
kill -0 $P 2>/dev/null || { wait $P; echo "exit status $?" >> $O/meta.txt; why=${why/dur/exited}; }
kill -TERM $P 2>/dev/null; sleep 3; kill -KILL $P 2>/dev/null; rm -f $STOP
{ echo "end t$((SECONDS-st)) reason=$why flips=$(grep -c '^\[flip\]' $O/run.log)"
  echo "unresolved-import calls: $(grep -c 'call to unresolved import' $O/run.log)  fatal: $(grep -c 'FATAL' $O/run.log)  shader misses: $(ls $O/tmp 2>/dev/null | grep -c '^anyps5-missing-')"
  grep -m3 'call to unresolved import\|FATAL' $O/run.log; } >> $O/meta.txt
echo "$O"
