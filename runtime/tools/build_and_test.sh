#!/bin/sh
# Build and test the runtime platform layer in the Linux sandbox, and cross-compile the macOS
# arm64 implementation + test binary (not run here: it runs only on the Mac).
#
#   tools/build_and_test.sh            all steps
#   tools/build_and_test.sh linux      Linux ASan/UBSan + TSan test runs only
#   tools/build_and_test.sh macos      macOS cross-compile/link only
#
# Compilers: g++ (sanitizers), zig's clang (`python3 -m ziglang c++`) for -Weverything-style warning
# builds and for the aarch64-macos cross build.
set -eu
cd "$(dirname "$0")/.."
OUT=build
mkdir -p "$OUT"
what="${1:-all}"

COMMON_SRCS="platform/common/status.cpp platform/common/locks.cpp platform/common/shared_memory.cpp"
LINUX_SRCS="platform/linux/memory_linux.cpp platform/linux/sync_linux.cpp platform/linux/thread_linux.cpp platform/linux/time_linux.cpp"
MACOS_SRCS="platform/macos/memory_macos.cpp platform/macos/sync_macos.cpp platform/macos/thread_macos.cpp platform/macos/time_macos.cpp"
TEST_SRCS="tests/main.cpp tests/test_memory.cpp tests/test_shared_memory.cpp tests/test_sync.cpp tests/test_thread_time.cpp"
INC="-Iplatform/include -Ibridge/include -I../shared"
WARN="-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror"
ZIGCXX="python3 -m ziglang c++"

if [ "$what" = all ] || [ "$what" = linux ]; then
    echo "== guest_context layout (C11 + C++20)"
    gcc -std=c11 $WARN $INC tests/test_guest_context.c -o "$OUT/test_guest_context_c" && "$OUT/test_guest_context_c"
    g++ -std=c++20 $WARN $INC -x c++ tests/test_guest_context.c -o "$OUT/test_guest_context_cxx" && "$OUT/test_guest_context_cxx"

    echo "== SysV x86-64 ABI probes for the PS5 target (ABI_BRIDGE.md §3/§5 rules)"
    if command -v clang >/dev/null 2>&1; then python3 tests/abi/check_sysv_ps5.py clang
    else python3 tests/abi/check_sysv_ps5.py "$PWD/../recomp/tools/zigcc"; fi

    echo "== clang (zig) warning build, Linux"
    $ZIGCXX -std=c++20 -O2 -mcpu=generic $WARN -Wno-unused-command-line-argument $INC $COMMON_SRCS $LINUX_SRCS $TEST_SRCS \
        -o "$OUT/platform_tests_clang" -lpthread
    echo "== g++ ASan+UBSan build, Linux"
    g++ -std=c++20 -O1 -g $WARN $INC -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
        $COMMON_SRCS $LINUX_SRCS $TEST_SRCS -o "$OUT/platform_tests_asan" -lpthread
    echo "== g++ TSan build, Linux"
    g++ -std=c++20 -O1 -g $WARN $INC -fsanitize=thread $COMMON_SRCS $LINUX_SRCS $TEST_SRCS \
        -o "$OUT/platform_tests_tsan" -lpthread

    echo "== run: clang build"
    "$OUT/platform_tests_clang"
    echo "== run: ASan+UBSan"
    ASAN_OPTIONS=detect_leaks=1 "$OUT/platform_tests_asan"
    echo "== run: TSan (sync and thread tests; fork-based memory tests excluded under TSan)"
    TSAN_OPTIONS=halt_on_error=1 "$OUT/platform_tests_tsan" futex
    TSAN_OPTIONS=halt_on_error=1 "$OUT/platform_tests_tsan" lock
    TSAN_OPTIONS=halt_on_error=1 "$OUT/platform_tests_tsan" semaphore
    TSAN_OPTIONS=halt_on_error=1 "$OUT/platform_tests_tsan" thread
fi

if [ "$what" = all ] || [ "$what" = macos ]; then
    echo "== macOS arm64 cross build (objects + linked Mach-O test binary, not executed here)"
    mkdir -p "$OUT/macos"
    for f in $COMMON_SRCS $MACOS_SRCS $TEST_SRCS; do
        o="$OUT/macos/$(basename "$f" .cpp).o"
        $ZIGCXX -target aarch64-macos -mcpu=apple_m1 -std=c++20 -O2 $WARN -Wno-unused-command-line-argument $INC -c "$f" -o "$o"
    done
    $ZIGCXX -target aarch64-macos -O2 "$OUT"/macos/*.o -o "$OUT/macos/platform_tests"
    python3 - "$OUT/macos/platform_tests" <<'EOF'
import struct, sys
data = open(sys.argv[1], 'rb').read(8)
magic, cputype = struct.unpack('<II', data)
assert magic == 0xfeedfacf, hex(magic)          # MH_MAGIC_64
assert cputype == 0x0100000c, hex(cputype)      # CPU_TYPE_ARM64
print("macOS test binary: Mach-O 64-bit arm64 OK:", sys.argv[1])
EOF
fi
echo "== done"
