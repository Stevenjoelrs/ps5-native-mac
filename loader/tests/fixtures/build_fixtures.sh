#!/usr/bin/env bash
# Build the synthetic PS5-style x86-64 fixtures (never game code):
#   libLdrTestMod.prx  guest module: exports func/data/TLS, DT_INIT=module_start, DT_FINI=module_stop, ctor/dtor
#   libLdrDryGuard.prx guest module: DT_INIT faults if dry-run accidentally starts guest lifecycle code
#   libLdrTestDyn.prx  guest module loaded at run time (dynamic TLS, module_start/stop, FINI_ARRAY order)
#   libc.prx           the game-shipped libc stand-in: two export libraries, no TLS, shadows a host export
#   eboot.bin          executable: host imports (scalar/float/mixed/narrow/stack args, callbacks), guest imports
#                      (func, data, initial-exec TLS), local-exec TLS, a RELATIVE function-pointer table,
#                      one import nobody provides
#   test_manifest.tsv  PRX manifest listing the host exports the unit test registers
#   hostnames.txt      NID -> name list for the fixtures' imports
# usage: build_fixtures.sh <out dir>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$1
mkdir -p "$out"
native=${SHTSM_NATIVE_ROOT:-$(cd "$here/../../.." && pwd)}
if [ -d "$native/tools/pydeps" ]; then
  pydeps="$native/tools/pydeps"
elif [ -d "$native/../tools/pydeps" ]; then
  pydeps="$native/../tools/pydeps"
else
  pydeps=
fi
if [ -n "$pydeps" ]; then
  lld() { PYTHONPATH="$pydeps" python3 -m ziglang ld.lld "$@"; }
else
  lld() { python3 -m ziglang ld.lld "$@"; }
fi
cf=(-target x86_64-sie-ps5 -O1 -fPIC -fno-builtin -ffreestanding -fno-stack-protector -fno-asynchronous-unwind-tables -fvisibility=default)
clang "${cf[@]}" -c "$here/src/hoststub.c" -o "$out/hoststub.o"
lld -shared -soname libkernel.prx "$out/hoststub.o" -o "$out/libkernel_stub.so"

# guest module (general-dynamic TLS within the module, as a PIC .prx would use)
clang "${cf[@]}" -c "$here/src/dry_guard.c" -o "$out/dry_guard.o"
lld -shared -soname libLdrDryGuard.prx -z now --hash-style=sysv -init=module_start "$out/dry_guard.o" -o "$out/dry_guard.so"
python3 "$here/mkps5.py" "$out/dry_guard.so" "$out/libLdrDryGuard.prx" --kind prx --module libLdrDryGuard

clang "${cf[@]}" -ftls-model=global-dynamic -c "$here/src/mod.c" -o "$out/mod.o"
lld -shared -soname libLdrTestMod.prx -z now --hash-style=sysv -init=module_start -fini=module_stop \
    "$out/mod.o" "$out/libkernel_stub.so" -o "$out/mod.so"
python3 "$here/mkps5.py" "$out/mod.so" "$out/libLdrTestMod.prx" --kind prx --module libLdrTestMod --default-import libkernel

clang "${cf[@]}" -ftls-model=global-dynamic -c "$here/src/dyn.c" -o "$out/dyn.o"
lld -shared -soname libLdrTestDyn.prx -z now --hash-style=sysv -init=module_start -fini=module_stop \
    "$out/dyn.o" "$out/libkernel_stub.so" -o "$out/dyn.so"
python3 "$here/mkps5.py" "$out/dyn.so" "$out/libLdrTestDyn.prx" --kind prx --module libLdrTestDyn --default-import libkernel

# the game ships its own libc.prx (sce_module/): module "libc", libraries libc + libc_setjmp, no PT_TLS of its own
clang "${cf[@]}" -c "$here/src/libc.c" -o "$out/libc.o"
lld -shared -soname libc.prx -z now --hash-style=sysv "$out/libc.o" -o "$out/libc.so"
python3 "$here/mkps5.py" "$out/libc.so" "$out/libc.prx" --kind prx --module libc --library libc --export ldr_test_jmp=libc_setjmp

# Loader-only contract fixtures: native descriptor dylibs that exercise strict TLS and relocation errors.
# The executable guard has faulting guest entry/init functions; dry-run must only load it.
# These native descriptors need no recompc and are never passed through ps5link.
clang -shared -fPIC -I"$here/../../include" "$here/src/dry_exec.c" -o "$out/dry-exec.bin.dylib"
clang -shared -fPIC -I"$here/../../include" -DDRY_TLS "$here/src/dry_contract.c" -o "$out/dry-tls.prx.dylib"
clang -shared -fPIC -I"$here/../../include" "$here/src/dry_contract.c" -o "$out/dry-reloc.prx.dylib"

# executable (initial-exec for the module's TLS -> R_X86_64_TPOFF64; local-exec for its own)
clang "${cf[@]}" -ftls-model=initial-exec -c "$here/src/eboot.c" -o "$out/eboot.o"
clang "${cf[@]/-fno-stack-protector/-fstack-protector-all}" -c "$here/src/eboot_sp.c" -o "$out/eboot_sp.o"
lld -pie -z now --hash-style=sysv -e _start --export-dynamic "$out/eboot.o" "$out/eboot_sp.o" "$out/libkernel_stub.so" "$out/mod.so" "$out/libc.so" -o "$out/eboot.so"
imports=()
for s in mod_add3 mod_counter mod_tls mod_tls_get; do imports+=(--import "$s=libLdrTestMod"); done
imports+=(--import ldr_test_shadowed=libc --import ldr_test_jmp=libc_setjmp:libc --import ldr_test_internal=libSceLibcInternal --import ldr_test_internal2=libSceLibcInternal)
python3 "$here/mkps5.py" "$out/eboot.so" "$out/eboot.bin" --kind exec --module eboot --default-import libkernel "${imports[@]}"

# container variants: fake-signed plaintext SELF (as the game ships; accepted), encrypted and unknown-magic (refused),
# and the PS4 PT_SCE_DYNLIBDATA layout of the same executable
python3 "$here/mkps5.py" "$out/eboot.so" "$out/eboot.fself" --kind exec --module eboot --default-import libkernel "${imports[@]}" --self fake
python3 "$here/mkps5.py" "$out/eboot.so" "$out/eboot.eself" --kind exec --module eboot --default-import libkernel "${imports[@]}" --self encrypted
python3 "$here/mkps5.py" "$out/eboot.so" "$out/eboot.self" --kind exec --module eboot --self ps5magic
python3 "$here/mkps5.py" "$out/eboot.so" "$out/eboot.ps4.bin" --kind exec --module eboot --default-import libkernel "${imports[@]}" --layout ps4

# manifest + names
python3 "$here/gen_test_manifest.py" "$out/test_manifest.tsv" "$out/hostnames.txt"
echo "fixtures in $out"
