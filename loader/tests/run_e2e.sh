#!/usr/bin/env bash
# End-to-end: fixtures -> ps5link (recompc + glue + compile) -> load and run with libldr_rt.
#   run_e2e.sh <build dir> <recompc> <recomp runtime dir> [macos]
# With "macos", also links every module as an arm64 Mach-O dylib with zig cc (link check only; nothing runs).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
# Component checkouts historically lived beside shared/runtime; the monorepo keeps those
# directories at its root. Allow either layout explicitly so generated C sees the same
# guest_state.h that the host loader was built against.
native_root=${SHTSM_NATIVE_ROOT:-$(cd "$root/.." && pwd)}
if [ ! -d "$native_root/shared" ]; then
  echo "SHTSM_NATIVE_ROOT has no shared/: $native_root" >&2
  exit 2
fi
export SHTSM_NATIVE_ROOT="$native_root"
if [ -d "$native_root/tools/pydeps" ]; then
  pydeps="$native_root/tools/pydeps"
elif [ -d "$native_root/../tools/pydeps" ]; then
  pydeps="$native_root/../tools/pydeps"
else
  pydeps=
fi
bld=$1; recompc=$2; rtdir=$3; mode=${4:-}
fx=$bld/fx
bash "$here/fixtures/build_fixtures.sh" "$fx" > /dev/null
# the fixtures as a title tree: eboot.bin + sce_module/ (the game-shipped prx), linked by tools/ldr/link_game.py
app=$fx/app
rm -rf "$app"; mkdir -p "$app/sce_module"
ln -s ../eboot.bin "$app/eboot.bin"
for f in libc.prx libLdrTestMod.prx libLdrTestDyn.prx; do ln -s "../../$f" "$app/sce_module/$f"; done
link() {  # $1 = out dir, $2 = cc
  python3 "$root/tools/ldr/link_game.py" "$app" --out-dir "$1" --ps5link "$bld/ps5link" --import-report "$bld/ldr-import-report" --jobs 2 -- \
    --manifest "$fx/test_manifest.tsv" --nid-names "$fx/hostnames.txt" --recompc "$recompc" --runtime-dir "$rtdir" \
    --shim "$root/src/rt" --shared-dir "$native_root/shared" --cc "$2" ${3:+--link-flag "$3"} > "$1.link.log" || { cat "$1.link.log"; cat "$1"/*.ps5link.log; exit 1; }
}
mkdir -p "$fx/out"
first_link_flag=
if [ "$(uname -s)" = Darwin ]; then first_link_flag="-Wl,-undefined,dynamic_lookup"; fi
link "$fx/out" clang "$first_link_flag"
grep -q "libkernel/y6725xCd6ls  ldr_test_missing" "$fx/out/eboot.bin.report.txt"
# guest module first, by library: libc.prx serves libc (over the host export) and libc_setjmp; libSceLibcInternal stays host
r="$fx/out/eboot.bin.report.txt"
grep -qE "^  guest[[:space:]]+libc[[:space:]]+[^[:space:]]+[[:space:]]+ldr_test_shadowed[[:space:]]+libc([[:space:]]|$)" "$r" || { echo "ldr_test_shadowed not bound to guest libc"; grep ldr_test_shadowed "$r"; exit 1; }
grep -qE "^  guest[[:space:]]+libc_setjmp[[:space:]]+[^[:space:]]+[[:space:]]+ldr_test_jmp[[:space:]]+libc([[:space:]]|$)" "$r" || { echo "ldr_test_jmp not bound to guest libc"; grep ldr_test_jmp "$r"; exit 1; }
grep -qE "^  host[[:space:]]+libSceLibcInternal[[:space:]]+[^[:space:]]+[[:space:]]+ldr_test_internal[[:space:]]+libSceLibcInternal[[:space:]].*library differs" "$r" || { echo "ldr_test_internal must be host, not guest libc"; grep ldr_test_internal "$r"; exit 1; }
grep -qE "^  guest[[:space:]]+libSceLibcInternal[[:space:]]+[^[:space:]]+[[:space:]]+ldr_test_internal2[[:space:]]+libc[[:space:]].*fallback" "$r" || { echo "ldr_test_internal2 must fall back to guest libc"; grep ldr_test_internal2 "$r"; exit 1; }
# the stack-protector canary is a loader built-in data import, never an abort thunk
grep -qE "^  host[[:space:]]+libkernel[[:space:]]+f7uOxY9mM1U[[:space:]]+__stack_chk_guard[[:space:]]+ldr \\(loader built-in\\)" "$fx/out/eboot.bin.report.txt" \
  || { echo "__stack_chk_guard not bound to the loader built-in"; grep f7uOxY9mM1U "$fx/out/eboot.bin.report.txt"; exit 1; }
# dependency order: every guest module before its importers, the executable last
order=$(grep -v '^#' "$fx/out/load_order.txt" | cut -f1 | tr '\n' ' ')
case "$order" in
  *libc.prx*eboot.bin*) ;;
  *) echo "bad load order: $order"; exit 1;;
esac
case "$order" in *libLdrTestMod.prx*eboot.bin*) ;; *) echo "bad load order: $order"; exit 1;; esac
"$bld/test_loader" "$fx/out"
if [ "$mode" = macos ]; then
  native="$native_root"
  zcc="env python3 -m ziglang cc -target aarch64-macos"
  if [ -n "$pydeps" ]; then zcc="env PYTHONPATH=$pydeps python3 -m ziglang cc -target aarch64-macos"; fi
  mkdir -p "$fx/out-macos"
  # module images leave recomp_* to the host's single runtime (DESIGN.md §2); shtsm-native links them as bundles
  # against itself (-bundle_loader, checked by ld64); here dynamic_lookup plus the explicit set check below
  link "$fx/out-macos" "$zcc" "-Wl,-undefined,dynamic_lookup"
  pick_llvm_tool() {
    local override=$1; local label=$2; shift 2
    if [ -n "$override" ]; then
      [ -x "$override" ] || { echo "$label is not executable: $override" >&2; exit 2; }
      printf '%s\n' "$override"
      return
    fi
    local candidate
    for candidate in "$@"; do
      if command -v "$candidate" >/dev/null 2>&1; then
        command -v "$candidate"
        return
      fi
    done
    echo "missing $label; install LLVM or set ${label/LLVM_/LLVM_}" >&2
    exit 2
  }
  nmtool=$(pick_llvm_tool "${LLVM_NM:-}" LLVM_NM llvm-nm-19 llvm-nm)
  objtool=$(pick_llvm_tool "${LLVM_OBJDUMP:-}" LLVM_OBJDUMP llvm-objdump-19 llvm-objdump)
  # what the host runtime defines (the ldr_recomp_rt objects of this build), Mach-O spelling
  hostdefs=$(find "$bld/CMakeFiles/ldr_recomp_rt.dir" -name '*.o' -exec "$nmtool" -g --defined-only {} + | awk 'NF==3{print $3}' | sort -u)
  for f in libc.prx libLdrTestMod.prx libLdrTestDyn.prx eboot.bin; do
    d="$fx/out-macos/$f.dylib"
    file "$d" | grep -Eq "Mach-O 64-bit (arm64.*dynamically linked shared library|dynamically linked shared library.*arm64)" || { echo "not an arm64 Mach-O dylib: $d"; file "$d"; exit 1; }
    # the only module export is the descriptor (plus the two symbols ld64 always defines)
    exports=$("$nmtool" -gU "$d" | awk '{print $3}' | grep -vx -e ___dso_handle -e __mh_dylib_header)
    [ "$exports" = "_ldr_module_descriptor" ] || { echo "unexpected exports in $d: $exports"; exit 1; }
    # undefined symbols: libSystem only (recomp_simd.c uses fe*round; clang may lower fprintf to fwrite/fputs/fputc; no guest or loader symbol: those go through ldr_runtime)
    undef=$("$nmtool" -u "$d" | awk '{print $NF}' | grep -vx -e _abort -e _fprintf -e _fwrite -e _fputs -e _fputc -e ___stderrp -e _memcpy -e _memset -e _memmove -e _fegetround -e _fesetround -e dyld_stub_binder || true)
    # every other undefined symbol must be defined by the host's recomp runtime (no loader or guest symbol)
    bad=$(comm -23 <(printf '%s\n' $undef | sort -u | sed '/^$/d') <(printf '%s\n' $hostdefs) || true)
    [ -z "$bad" ] || { echo "undefined symbols in $d that the host runtime does not define: $bad"; exit 1; }
    # guest bytes live in a data segment, never in __TEXT
    "$objtool" --macho --section-headers "$d" | grep -q "__ldrguest.*DATA" || { echo "guest segment not in __DATA_CONST: $d"; exit 1; }
  done
  echo "macOS arm64 dylibs: OK"
fi
echo "e2e: OK"
