#!/bin/sh
# Layout/helper test for guest_state.h as C11 and C++20 (any clang/gcc; pass CC/CXX to override).
set -eu
cd "$(dirname "$0")"
CC="${CC:-cc}"; CXX="${CXX:-c++}"; OUT="${TMPDIR:-/tmp}"
EXTRA=""; [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = aarch64 ] && EXTRA="-mcpu=generic"
$CC -std=c11 -Wall -Wextra -Wpedantic -Werror $EXTRA test_guest_state.c -o "$OUT/test_guest_state_c" && "$OUT/test_guest_state_c"
$CXX -std=c++20 -Wall -Wextra -Wpedantic -Werror $EXTRA -x c++ test_guest_state.c -o "$OUT/test_guest_state_cxx" && "$OUT/test_guest_state_cxx"
