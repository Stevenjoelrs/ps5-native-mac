#!/bin/bash
# sos-arrancar.sh — prepara lo que falta y arranca God of War: Sons of Sparta con ps5-native-mac (scripts/sos-boot.sh).
#
# Uso (desde ~/Projects/ps5-native-mac, con los 13 .dylib ya en build/sos-mod/launch):
#   ./sos-arrancar.sh           prueba de 5 minutos con pulsaciones automáticas de X (el flujo del autor)
#   ./sos-arrancar.sh jugar     sin entradas automáticas, hasta 4 horas: juegas tú con el mando o el teclado
# Variables: GAME=<carpeta del juego>  SOS_SCALE=0.5 (escala de render: 0.5 = 1080p, 0.33 ~ 720p)
set -uo pipefail

REPO="$(pwd)"
if [ ! -f "$REPO/scripts/sos-boot.sh" ]; then echo "Ejecútalo desde la carpeta ps5-native-mac"; exit 1; fi
GAME="${GAME:-$HOME/Games/God.of.War.Sons.of.Sparta-PPSA28997-USA-Game}"
BIN="$REPO/loader/build/native/shtsm-native"
MOD="$REPO/build/sos-mod/launch"
SHADERS_DIR="$REPO/build/shaders-sos"
ok=1

# 1. Juego y launcher
if [ ! -f "$GAME/eboot.bin" ] || [ ! -d "$GAME/sce_sys" ]; then
  echo "✗ No encuentro el juego en $GAME (debe tener eboot.bin y sce_sys/). Usa GAME=/ruta ./sos-arrancar.sh"; exit 1
fi
if [ ! -x "$BIN" ]; then echo "✗ Falta el launcher $BIN"; exit 1; fi
if ! grep -a "sos-stub" "$BIN" >/dev/null; then
  echo "✗ El launcher se compiló sin los stubs de Sons of Sparta. Recompílalo con:"
  echo "    cmake -S loader -B loader/build/native -DLDR_SOS_STUBS=ON && ninja -C loader/build/native shtsm-native"
  exit 1
fi

# 2. Los 13 módulos
for m in eboot.bin Il2cppUserAssemblies.prx libc.prx libSceNpCppWebApi.prx libfmod.prx libfmodstudio.prx \
         libresonanceaudio.prx PSN.prx lib_burst_generated.prx CommonDialog.prx SaveData.prx VoiceInputPlugin.prx PS5Util.prx; do
  if ! ls "$MOD" 2>/dev/null | grep -i -x "$m.dylib" >/dev/null; then echo "✗ Falta $MOD/$m.dylib"; ok=0; fi
done
[ "$ok" = 1 ] || { echo "Primero termina de compilar los módulos (./sos-compilar-grandes.sh)."; exit 1; }
echo "✓ 13 módulos .dylib"

# 3. Biblioteca de kernels de Metal: el launcher la busca junto al ejecutable y sin ella no arranca
KERNELS="$(dirname "$BIN")/anyps5_metal_kernels.metallib"
if [ ! -f "$KERNELS" ]; then
  echo "… compilando anyps5_metal_kernels.metallib"
  bash "$REPO/gfx/scripts/build_metallib.sh" -o "$KERNELS" "$REPO/gfx/metal/kernels" || { echo "✗ falló la compilación de los kernels de Metal"; exit 1; }
fi
echo "✓ kernels de Metal"

# 4. Manifiesto semilla de shaders. Formato que exige gfx/metal/core/VariantManifest.cpp:
#    abi_version 1 y "variants" como lista. Si ya cosechaste shaders (sos-harvest.sh), no se toca.
mkdir -p "$SHADERS_DIR"
if ! grep -q '"abi_version"' "$SHADERS_DIR/variants.json" 2>/dev/null; then
  if [ ! -f "$SHADERS_DIR/seed.metallib" ]; then
    printf '#include <metal_stdlib>\nusing namespace metal;\nkernel void sos_seed_placeholder(device uint* o [[buffer(0)]]) { o[0] = 0; }\n' > "$SHADERS_DIR/seed.metal"
    xcrun -sdk macosx metal -c "$SHADERS_DIR/seed.metal" -o "$SHADERS_DIR/seed.air" &&
    xcrun -sdk macosx metallib "$SHADERS_DIR/seed.air" -o "$SHADERS_DIR/seed.metallib" || { echo "✗ falló seed.metallib"; exit 1; }
  fi
  printf '{"abi_version":1,"libraries":["seed.metallib"],"variants":[]}\n' > "$SHADERS_DIR/variants.json"
fi
echo "✓ manifiesto de shaders"

# 5. Compilador de shaders en vivo (los que faltan se compilan en ~0.25 s en segundo plano)
SHADERC="$REPO/gfx/build/shaderc/anyps5-shaderc"
[ -x "$SHADERC" ] || SHADERC="$(find "$REPO/gfx/build" "$REPO/build" -name anyps5-shaderc -type f -perm -u+x 2>/dev/null | head -n 1)"
if [ -n "$SHADERC" ] && [ -x "$SHADERC" ]; then
  export APS5_LIVE_SHADERC="$SHADERC"; echo "✓ anyps5-shaderc"
else
  export APS5_LIVE_SHADERS=0; echo "! No encontré anyps5-shaderc: sin shaders en vivo, casi todo se verá negro"
fi

# 6. runtime.cfg apuntando a tu juego (sos-boot.sh solo lo crea si no existe, con otra ruta por defecto)
CFG="$HOME/ps5-run/runtime.cfg"
mkdir -p "$HOME/ps5-run"
if ! grep -q -x "app0 = $GAME" "$CFG" 2>/dev/null; then
  printf 'app0 = %s\nsavedata = savedata\ntemp = temp\ndownload0 = download0\n' "$GAME" > "$CFG"
fi
echo "✓ runtime.cfg"

# 7. Arranque
export BIN MOD APP0="$GAME" SHADERS="$SHADERS_DIR/variants.json"
if [ "${1:-}" = "jugar" ]; then
  echo "Arrancando (modo jugar: sin entradas automáticas, se cierra solo si se cuelga)..."
  # SHOTS=0: the 15 s diagnostic screenshots make macOS show the screen-recording indicator; use SHOTS=1 to keep them.
  O="$(MANUAL=1 SHOTS=${SHOTS:-0} "$REPO/scripts/sos-boot.sh" jugar 14400 | tail -n 1)"
else
  echo "Arrancando prueba de 5 minutos (pulsa X automáticamente; no toques nada)..."
  O="$("$REPO/scripts/sos-boot.sh" prueba 300 | tail -n 1)"
fi
echo
echo "Registro: $O"
[ -f "$O/meta.txt" ] && grep -E '^(end |unresolved|exit status|press)|FATAL|call to unresolved' "$O/meta.txt"
echo "Capturas: $O/screens/   Log completo: $O/run.log"
