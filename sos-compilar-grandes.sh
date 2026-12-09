#!/bin/bash
# sos-compilar-grandes.sh — compila eboot.bin e Il2cppUserAssemblies.prx de God of War: Sons of Sparta
# para ps5-native-mac, dividiendo su C en fragmentos (shards) como hizo el autor (docs/notes/sons-of-sparta-bringup.md,
# sección 2). El repo no trae su script de shards; este lo reemplaza.
#
# Si falta el C de un módulo (o quedó incompleto), primero corre ps5link --no-compile para generarlo
# (recompc con --allow-unsupported). eboot.bin tarda ~2 min; Il2cppUserAssemblies.prx ~20-35 min y ~4 GB de RAM.
#
# Uso (desde ~/Projects/ps5-native-mac):
#   ./sos-compilar-grandes.sh check          revisa si el C de cada módulo ya está generado, sin hacer nada
#   ./sos-compilar-grandes.sh                compila los dos (eboot.bin primero)
#   ./sos-compilar-grandes.sh eboot.bin      compila solo uno
# Variables: GAME=<carpeta del juego> (por defecto ~/Games/God.of.War.Sons.of.Sparta-PPSA28997-USA-Game), JOBS=4 (compilaciones en paralelo; baja a 3 si macOS se queda sin memoria), SHARD_MB=16
# Se puede cortar con Ctrl+C y volver a lanzar: retoma desde el último fragmento compilado.
set -uo pipefail

if [ -z "${SOS_CAFF:-}" ] && command -v caffeinate >/dev/null 2>&1; then
  SOS_CAFF=1 exec caffeinate -i "$0" "$@"     # que el Mac no se duerma durante horas de compilación
fi

REPO="$(pwd)"
if [ ! -f "$REPO/scripts/sos-boot.sh" ] || [ ! -d "$REPO/recomp/runtime" ]; then
  echo "Ejecútalo desde la carpeta ps5-native-mac (cd ~/Projects/ps5-native-mac)"; exit 1
fi
GAME="${GAME:-$HOME/Games/God.of.War.Sons.of.Sparta-PPSA28997-USA-Game}"
OUT="${OUT:-build/sos-mod/launch}"          # relativo al repo: el glue usa .incbin con esta ruta relativa
SHARDS_ROOT="build/sos-mod/shards"
JOBS="${JOBS:-4}"
SHARD_MB="${SHARD_MB:-16}"
CC="${CC:-clang}"
# Mismas banderas e includes que ps5link usó con los otros 11 módulos (loader/src/link/ps5link.cpp).
CFLAGS="-O2 -fPIC -fvisibility=hidden -DRECOMP_TSO=1 -std=c11 -Wno-unused-command-line-argument"
INC="-I$REPO/recomp/runtime -I$REPO/shared -I$REPO/loader/include"
SHIM_SRC="$REPO/loader/src/rt/module_shim.c"
export CC CFLAGS INC

CHECK_ONLY=0
MODS=()
for a in "$@"; do
  if [ "$a" = "check" ]; then CHECK_ONLY=1; else MODS+=("$a"); fi
done
[ ${#MODS[@]} -eq 0 ] && MODS=(eboot.bin Il2cppUserAssemblies.prx)

# Nombre real del módulo en $OUT (Il2cpp/Il2Cpp: el juego mezcla mayúsculas)
resolve() {
  local want="$1" f
  for f in "$OUT"/*.recomp.c "$OUT"/*.recomp.c.partial; do
    [ -e "$f" ] || continue
    local b; b="$(basename "$f")"; b="${b%.partial}"; b="${b%.recomp.c}"
    if [ "$(echo "$b" | tr '[:upper:]' '[:lower:]')" = "$(echo "$want" | tr '[:upper:]' '[:lower:]')" ]; then echo "$b"; return; fi
  done
  echo "$want"
}

check_module() {
  local m="$1" c="$OUT/$1.recomp.c" g="$OUT/$1.glue.c"
  if [ ! -f "$c" ]; then
    if [ -f "$c.partial" ]; then
      echo "✗ $m: recompc no terminó (existe $c.partial: se cortó o falló a la mitad)."
    else
      echo "✗ $m: falta $c. Primero hay que correr ps5link con --no-compile para este módulo."
    fi
    [ -f "$c.log" ] && { echo "  Últimas líneas de $c.log:"; tail -n 4 "$c.log" | sed 's/^/    /'; }
    return 1
  fi
  if ! tail -c 65536 "$c" | grep "recomp_table_count" >/dev/null; then
    echo "✗ $m: $c está incompleto (no termina con la tabla de funciones). Hay que regenerarlo."; return 1
  fi
  if [ ! -f "$g" ]; then
    echo "✗ $m: recompc terminó pero falta $g (ps5link no llegó a escribir el glue). Vuelve a correr ps5link --no-compile."; return 1
  fi
  local summary=""
  [ -f "$c.log" ] && summary="$(grep -E '^recompc: [0-9]+ functions' "$c.log" | tail -n 1)"
  echo "✓ $m: listo para compilar ($(du -h "$c" | cut -f1) de C). ${summary}"
  return 0
}

gen_module() {   # ps5link --no-compile: escribe <m>.recomp.c (recompc) y <m>.glue.c
  local m="$1" src
  src="$(find "$GAME" -iname "$m" -type f 2>/dev/null | head -n 1)"
  [ -n "$src" ] || { echo "✗ No encuentro $m dentro de $GAME (usa GAME=/ruta)"; return 1; }
  [ -x loader/build/native/ps5link ] && [ -f loader/build/native/prx_manifest.tsv ] && [ -x recomp/build/recompc ] ||
    { echo "✗ Faltan ps5link, prx_manifest.tsv o recompc en loader/build/native y recomp/build"; return 1; }
  printf '#!/bin/sh\nexec "%s/recomp/build/recompc" "$@" --allow-unsupported\n' "$REPO" > /tmp/recompc-allow
  chmod +x /tmp/recompc-allow
  rm -f "$OUT/$m.recomp.c" "$OUT/$m.recomp.c.partial" "$OUT/$m.glue.c"
  echo "  generando el C de $m con recompc (inicio $(date +%H:%M); los miles de 'warning:' van al log, son normales)..."
  if ! loader/build/native/ps5link "$src" --out-dir "$OUT" --manifest loader/build/native/prx_manifest.tsv \
        --recompc /tmp/recompc-allow --guest-dir "$GAME/sce_module" --guest-dir "$GAME/Media/Plugins" \
        --guest-dir "$GAME/Media/Modules" --no-compile > "$OUT/$m.ps5link.log" 2>&1; then
    echo "✗ ps5link falló con $m. Últimas líneas de $OUT/$m.ps5link.log:"; tail -n 8 "$OUT/$m.ps5link.log" | sed 's/^/    /'
    return 1
  fi
  grep -E '^recompc: [0-9]+ functions' "$OUT/$m.ps5link.log" | tail -n 1 | sed 's/^/  /'
}

split_module() {   # $1 = recomp.c, $2 = carpeta de shards
  python3 - "$1" "$2" "$SHARD_MB" <<'PY'
import os, re, sys
src, outdir, shard_mb = sys.argv[1], sys.argv[2], int(sys.argv[3])
limit = shard_mb * 1024 * 1024
os.makedirs(outdir, exist_ok=True)
proto_re = re.compile(rb'^void \w+\(RecompCtx\* c\);\s*$')
lbl_re = re.compile(rb'^\s*(L_[0-9a-f]+):', re.M)
goto_re = re.compile(rb'goto (L_[0-9a-f]+);')

header, protos = [], []
state = 0
shard, shard_size, nshard, nfun, patched = None, 0, 0, 0, 0
fn, ndef = [], 0
table = None
total = os.path.getsize(src); seen = 0; next_report = 0

def die(msg):
    sys.stderr.write("sos-split: " + msg + "\n"); sys.exit(1)

def open_shard():
    global shard, shard_size, nshard
    shard = open(os.path.join(outdir, "s_%04d.c" % nshard), "wb", buffering=8 << 20)
    shard.write(b"".join(header)); shard.write(b'#include "protos.h"\n\n')
    shard_size = 0; nshard += 1

def close_shard():
    global shard
    if shard is not None:
        shard.close(); shard = None

with open(src, "rb", buffering=16 << 20) as f:
    for line in f:
        seen += len(line)
        if seen >= next_report:
            sys.stderr.write("\r  dividiendo: %3d%%" % (100 * seen // max(total, 1))); sys.stderr.flush()
            next_report += total // 100 + 1
        if state == 0:
            if proto_re.match(line):
                state = 1; protos.append(line)
            else:
                header.append(line)
            continue
        if state == 1:
            if proto_re.match(line):
                protos.append(line); continue
            if not line.strip():
                continue
            with open(os.path.join(outdir, "protos.h"), "wb") as p:
                p.write(b"#pragma once\n"); p.write(b"".join(protos))
            protos = []
            state = 2
        if state == 2:
            if line.startswith(b"const RecompEntry "):
                if any(l.strip() for l in fn):
                    die("contenido inesperado antes de la tabla")
                close_shard()
                table = open(os.path.join(outdir, "s_table.c"), "wb")
                table.write(b"".join(header)); table.write(b'#include "protos.h"\n\n'); table.write(line)
                state = 3; continue
            fn.append(line)
            if line.startswith(b"void ") and line.rstrip().endswith(b"{"):
                ndef += 1
            if line.rstrip(b"\r\n") == b"}":
                if ndef != 1:
                    die("no pude delimitar una función (definiciones en el bloque: %d)" % ndef)
                text = b"".join(fn)
                gotos = set(goto_re.findall(text))
                if gotos:
                    missing = gotos - set(lbl_re.findall(text))
                    # Sitios de error de recompc (tablas de salto no probadas): goto a etiquetas que no existen.
                    # Igual que undef_labels.py del autor: se convierten en recomp_trap (aborta solo si se llega ahí).
                    for m in sorted(missing):
                        addr = m[2:].decode()
                        text = text.replace(b"goto " + m + b";",
                            ('recomp_trap(c, 0x%sull, "recompc error site: undefined label %s");' % (addr, m.decode())).encode())
                        patched += 1
                        sys.stderr.write("\n  parcheado goto a etiqueta inexistente %s\n" % m.decode())
                if shard is None:
                    open_shard()
                shard.write(text); shard_size += len(text); nfun += 1
                fn, ndef = [], 0
                if shard_size >= limit:
                    close_shard()
            continue
        table.write(line)

close_shard()
if table is None:
    die("no encontré la tabla de funciones al final del archivo (¿recomp.c truncado?)")
table.close()
sys.stderr.write("\r  dividiendo: 100%%\n  %d funciones en %d fragmentos + s_table.c; %d gotos parcheados\n" % (nfun, nshard, patched))
PY
}

compile_one() {   # $1 = archivo .c de un shard
  local c="$1" o="${1%.c}.o" log="${1%.c}.log"
  if [ -f "$o" ] && [ "$o" -nt "$c" ]; then return 0; fi
  if nice -n 10 $CC $CFLAGS $INC -c "$c" -o "$o.tmp" 2> "$log"; then
    mv "$o.tmp" "$o"
    local dir; dir="$(dirname "$c")"
    local done_n tot_n
    done_n=$(ls "$dir"/*.o 2>/dev/null | wc -l | tr -d ' ')
    tot_n=$(ls "$dir"/*.c 2>/dev/null | wc -l | tr -d ' ')
    echo "  [$done_n/$tot_n] $(basename "$c") ($(date +%H:%M))"
  else
    rm -f "$o.tmp"
    echo "  ERROR compilando $(basename "$c") — ver $log"
    return 1
  fi
}
export -f compile_one

build_module() {
  local m="$1" c="$OUT/$1.recomp.c" sh="$SHARDS_ROOT/$1"
  echo
  echo "=== $m ==="
  if ! check_module "$m" >/dev/null 2>&1; then
    gen_module "$m" || return 1
  fi
  check_module "$m" || return 1

  local stamp; stamp="$(ls -l "$c" | awk '{print $5, $6, $7, $8}')"
  if [ -f "$sh/split.ok" ] && [ "$(cat "$sh/split.ok")" = "$stamp" ]; then
    echo "  ya estaba dividido ($(ls "$sh"/s_*.c | wc -l | tr -d ' ') archivos)"
  else
    rm -rf "$sh"; mkdir -p "$sh"
    split_module "$c" "$sh" || { echo "✗ falló la división de $m"; return 1; }
    echo "$stamp" > "$sh/split.ok"
  fi

  local total; total=$(ls "$sh"/*.c | wc -l | tr -d ' ')
  echo "  compilando $total archivos con $JOBS en paralelo (inicio $(date +%H:%M))..."
  ls "$sh"/*.c | xargs -P "$JOBS" -n 1 "$BASH" -c 'compile_one "$0"'
  local failed=0 f
  for f in "$sh"/*.c; do [ -f "${f%.c}.o" ] || failed=$((failed+1)); done
  if [ "$failed" -gt 0 ]; then
    echo "✗ $m: $failed archivos no compilaron. Pega aquí las primeras líneas del .log que aparece arriba."
    echo "  (Vuelve a correr el script después: solo recompila lo que falta.)"
    return 1
  fi

  echo "  compilando glue y shim..."
  $CC $CFLAGS $INC -c "$OUT/$m.glue.c" -o "$OUT/$m.glue.c.o" || { echo "✗ falló el glue de $m"; return 1; }
  $CC $CFLAGS $INC -c "$SHIM_SRC" -o "$OUT/$m.shim.o" || { echo "✗ falló el shim de $m"; return 1; }

  echo "  enlazando $OUT/$m.dylib..."
  ls "$sh"/*.o > "$sh/objs.txt"
  $CC -shared -o "$OUT/$m.dylib" -Wl,-filelist,"$sh/objs.txt" "$OUT/$m.glue.c.o" "$OUT/$m.shim.o" \
      -Wl,-undefined,dynamic_lookup || { echo "✗ falló el enlace de $m"; return 1; }

  # Con -undefined dynamic_lookup un fragmento faltante no daría error al enlazar: se comprueba aquí.
  local undef; undef=$(nm -u "$OUT/$m.dylib" | grep -c -E '^_f_[0-9a-f]+$' || true)
  if [ "$undef" != "0" ]; then
    echo "✗ $m.dylib tiene $undef funciones sin definir (falta algún fragmento)."; return 1
  fi
  echo "✓ $m.dylib listo ($(du -h "$OUT/$m.dylib" | cut -f1)) — $(date +%H:%M)"
}

RES=0
RESOLVED=()
for m in "${MODS[@]}"; do RESOLVED+=("$(resolve "$m")"); done

if [ "$CHECK_ONLY" = 1 ]; then
  for m in "${RESOLVED[@]}"; do check_module "$m" || RES=1; done
  exit $RES
fi

for m in "${RESOLVED[@]}"; do build_module "$m" || RES=1; done
echo
if [ "$RES" = 0 ]; then
  echo "Listo. Módulos en $OUT:"; ls "$OUT"/*.dylib | wc -l | sed 's/^ */  /;s/$/ .dylib (deberían ser 13)/'
  echo "Si quieres liberar espacio: rm -rf $SHARDS_ROOT  (y los .recomp.c grandes de $OUT)."
fi
exit $RES
