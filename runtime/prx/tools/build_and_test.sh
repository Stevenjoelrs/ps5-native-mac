#!/bin/sh
# Build and test the ported prx libraries (incremental ninja build; rerun to resume after a timeout).
#   prx/tools/build_and_test.sh [asan|tsan|clang|macos|all] [test-filter]   (all = asan tsan macos)
# asan/clang run the unit tests in the Linux sandbox on runtime/platform's Linux implementation;
# macos cross-compiles everything with -Werror against the macOS platform implementation and links a
# Mach-O arm64 test binary that is not executed here (it runs on the Mac, open item R-3).
# -fsigned-char on Linux: Apple arm64 and PS5 x86-64 have signed char, Linux aarch64 does not.
set -eu
cd "$(dirname "$0")/../.."
what="${1:-all}"; filter="${2:-}"
python3 prx/tools/gen_ninja.py >/dev/null
if [ "$what" = all ]; then targets="asan tsan macos"; else targets="$what"; fi
ninja -f build/prx/build.ninja $targets
for t in $targets; do
    case "$t" in
    asan) ASAN_OPTIONS=detect_leaks=1 build/prx/asan/prx_tests $filter ;;
    tsan) TSAN_OPTIONS=halt_on_error=1 setarch "$(uname -m)" -R build/prx/tsan/prx_tests $filter ;;
    clang) build/prx/clang/prx_tests $filter ;;
    macos) python3 - build/prx/macos/prx_tests <<'PY'
import struct, sys
magic, cputype = struct.unpack('<II', open(sys.argv[1], 'rb').read(8))
assert magic == 0xfeedfacf and cputype == 0x0100000c, (hex(magic), hex(cputype))
print("macOS prx test binary: Mach-O 64-bit arm64 OK:", sys.argv[1])
PY
    ;;
    esac
done
