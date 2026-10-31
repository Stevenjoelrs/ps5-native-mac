# Differential tests (the independent-review rule): x86-64 oracle vs recompiled arm64.
# HOST_CC compiles the generated C + harness for the machine running the tests.
set(HOST_CC "${CMAKE_C_COMPILER}" CACHE STRING "C compiler for generated code and harness (host)")
string(REPLACE ";" " " _x86cc "${X86_CC}")
foreach(suite cases snippets)
  add_test(NAME difftest_${suite}
           COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_difftest.sh ${suite} $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR}
                   ${CMAKE_CURRENT_BINARY_DIR}/${suite} "${_x86cc}" "${HOST_CC}" "${QEMU_X86_64}")
  set_tests_properties(difftest_${suite} PROPERTIES TIMEOUT 1800)
endforeach()

# Fail-loud check: an instruction outside the lifter's coverage must make
# recompc exit 2 and emit nothing (never a partial or interpreted translation).
add_test(NAME failloud_unsupported
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_failloud.sh $<TARGET_FILE:recompc> ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/failloud "${_x86cc}")

# LOCK-prefixed RMWs must be atomic across host threads (review-recomp fix).
add_test(NAME mt_atomics
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/mt/run_mt.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/mt "${_x86cc}" "${HOST_CC}")
set_tests_properties(mt_atomics PROPERTIES TIMEOUT 600)

# Static lifter/CFG regression checks (expected diagnostics / generated-C shape).
add_test(NAME liftchecks
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_liftchecks.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/liftchecks "${_x86cc}")

# Runtime regression tests on hand-written guests (indirect tail calls, ...).
add_test(NAME rt_guests
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/rt/run_rt.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/rt "${_x86cc}" "${HOST_CC}")

# SIMD (SSE..SSE4.2, AVX/AVX2, FMA3, F16C), string ops, 8/16-bit div and BMI vs the qemu oracle
# (or tests/golden/simd.txt.gz); every FP snippet runs under 8 MXCSR modes (RC x FTZ x DAZ).
# Known QEMU deviations are handled in compare_simd.py (two-NaN choice -> hand-checked GOLDEN
# snippets; rcp/rsqrt -> architectural tolerance; vcvtps2ph under FTZ).
add_test(NAME difftest_simd
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/run_simdtest.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR}
                 ${CMAKE_CURRENT_BINARY_DIR}/simd "${_x86cc}" "${HOST_CC}" "${QEMU_X86_64}")
set_tests_properties(difftest_simd PROPERTIES TIMEOUT 5400)

# AES-NI, PCLMULQDQ, SHA-NI vs qemu, twice: the portable C path and the arm64 crypto-extension path
# (AESE/AESD/AESMC/AESIMC, PMULL). Needs qemu (no golden file).
if(QEMU_X86_64)
  add_test(NAME difftest_crypto
           COMMAND bash -c "bash ${CMAKE_CURRENT_SOURCE_DIR}/run_simdtest.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/crypto_portable '${_x86cc}' '${HOST_CC}' ${QEMU_X86_64} crypto && bash ${CMAKE_CURRENT_SOURCE_DIR}/run_simdtest.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/crypto_arm '${_x86cc}' '${HOST_CC} -march=armv8-a+aes' ${QEMU_X86_64} crypto")
  set_tests_properties(difftest_crypto PROPERTIES TIMEOUT 1800)
endif()

# The same differential test with the generated C built under UBSan (-O2): signed overflow, shifts >= width
# and other UB in emitted code abort the run (review RC-1: gather index*scale overflowed int64_t). Group
# subsets need the live qemu oracle; without it the test is skipped. The full corpus at once does not fit a
# sanitizer build in 8 GB, hence one run per group list.
add_test(NAME difftest_simd_ubsan
         COMMAND bash -c "[[ -x \"$3\" ]] || exit 77; for g in str,div,bmi,golden,review sse,sse2,sse3 ssse3,sse41,sse42 avx avx2 fma,f16c; do bash \"$0\" \"$1\" \"$2\" \"$4/$g\" \"$5\" \"$6 -fsanitize=undefined -fno-sanitize-recover=all\" \"$3\" $g -O2 || exit 1; done"
                 ${CMAKE_CURRENT_SOURCE_DIR}/run_simdtest.sh $<TARGET_FILE:recompc> ${PROJECT_SOURCE_DIR} "${QEMU_X86_64}"
                 ${CMAKE_CURRENT_BINARY_DIR}/simd_ubsan "${_x86cc}" "${HOST_CC}")
set_tests_properties(difftest_simd_ubsan PROPERTIES TIMEOUT 7200 SKIP_RETURN_CODE 77)

# Soft-x87 runtime vs an independent exact reference (decimal at ~300 bits + difftest refmodel_x87
# rounding): transcendentals (66-bit-pi reduction), fsqrt, PC24/53/64 arithmetic, fprem/fprem1, all RCs.
add_test(NAME x87_ref
         COMMAND bash -c "${HOST_CC} -O1 -I${PROJECT_SOURCE_DIR}/runtime -I${PROJECT_SOURCE_DIR}/../shared ${CMAKE_CURRENT_SOURCE_DIR}/x87/x87_unit.c ${PROJECT_SOURCE_DIR}/runtime/recomp_x87.c -o ${CMAKE_CURRENT_BINARY_DIR}/x87_unit && python3 ${CMAKE_CURRENT_SOURCE_DIR}/x87/x87_ref.py ${CMAKE_CURRENT_BINARY_DIR}/x87_unit 400")

# Review RC-3 #6: pack80 of a re-biased result still below the denormal range is defined (UBSan).
add_test(NAME x87_pack80_ubsan
         COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/x87/pack80_ubsan.sh ${HOST_CC} ${PROJECT_SOURCE_DIR}
                 ${CMAKE_CURRENT_BINARY_DIR}/pack80)

# The package linker must resolve imports by the complete PS5 key and reject
# conflicting duplicate exports deterministically.
add_executable(import_resolver_test import_resolver_test.cpp)
target_link_libraries(import_resolver_test PRIVATE recomp_core)
add_test(NAME import_resolver_test COMMAND import_resolver_test)

# Recompiler and bridge consume the exact same architectural state image.  A
# C11 compile/run check catches accidental duplicate structs or offset drift.
add_executable(context_layout_test context_layout_test.c)
target_include_directories(context_layout_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared)
add_test(NAME context_layout_test COMMAND context_layout_test)

add_executable(context_layout_cpp_test context_layout_cpp_test.cpp)
target_include_directories(context_layout_cpp_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared)
add_test(NAME context_layout_cpp_test COMMAND context_layout_cpp_test)

# The production bridge owns one RecompCtx, guest TLS block and guest stack range per host thread;
# verify that it routes calls through the generated table and exposes the same state to PRX code.
add_executable(guest_bridge_test guest_bridge_test.cpp ../../runtime/prx/common/src/support.cpp)
target_include_directories(guest_bridge_test PRIVATE
  ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared
  ${PROJECT_SOURCE_DIR}/../runtime
  ${PROJECT_SOURCE_DIR}/../runtime/prx/common/include
  ${PROJECT_SOURCE_DIR}/../runtime/prx/libc/include)
target_link_libraries(guest_bridge_test PRIVATE recomp_guest_bridge)
add_test(NAME guest_bridge_test COMMAND guest_bridge_test)

# The launcher bootstrap installs libkernel's exception hook: an eboot `int 0x41` (recomp_rt_int)
# with no guest handler takes libkernel's PS5 default action (SIGBUS), not recomp_rt's no-hook path.
add_executable(launch_hooks_test launch_hooks_test.cpp ../../runtime/prx/common/src/support.cpp
  ../../runtime/prx/libkernel/System/src/GuestExceptions.cpp)
target_include_directories(launch_hooks_test PRIVATE ${PROJECT_SOURCE_DIR}/../runtime/prx/common/include)
target_link_libraries(launch_hooks_test PRIVATE recomp_launch)
add_test(NAME launch_hooks_test COMMAND launch_hooks_test)

# A launcher can register generated eboot/PRX tables at runtime.  Keep this
# separate from guest_bridge_test so the registry is exercised without PRX
# support code or a generated translation unit.
add_executable(module_registry_test module_registry_test.c)
target_include_directories(module_registry_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared)
target_link_libraries(module_registry_test PRIVATE recomp_rt)
add_test(NAME module_registry_test COMMAND module_registry_test)

# Per-context load-bias routing keeps prefixed PRX translations independent
# while preserving the legacy process-global fallback for direct callers.
add_executable(module_bias_test module_bias_test.c)
target_include_directories(module_bias_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared)
target_link_libraries(module_bias_test PRIVATE recomp_rt)
add_test(NAME module_bias_test COMMAND module_bias_test)

# End-to-end launch staging: parse a sectioned x86-64 image, load a provider
# export, apply an imported relocation, register the translated entry table,
# initialize a guest stack/context, and enter the deterministic AOT entry.
add_executable(launch_session_test launch_session_test.cpp)
target_include_directories(launch_session_test PRIVATE
  ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared)
target_link_libraries(launch_session_test PRIVATE recomp_core recomp_rt)
add_test(NAME launch_session_test COMMAND launch_session_test)

# AF-RECOMP review regressions (reviews/AF-RECOMP.md #1 SCE JMPREL, #2 import/export ID
# namespaces, #3 guest_call SysV entry alignment, #9 SCE table at dynlibdata offset 0).
add_executable(af_review_test af_review_test.cpp)
target_include_directories(af_review_test PRIVATE
  ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared)
target_link_libraries(af_review_test PRIVATE recomp_core recomp_rt)
add_test(NAME af_review_jmprel COMMAND af_review_test jmprel)
add_test(NAME af_review_idns COMMAND af_review_test idns)
add_test(NAME af_review_align COMMAND af_review_test align)
add_test(NAME af_review_tag0 COMMAND af_review_test tag0)
add_test(NAME af_review_leaseed COMMAND af_review_test leaseed)

# Review AF-RECOMP #6: guest TLS is variant II (fs:[0] self, DTV, .tdata, negative offsets) in its own
# allocation, never overlapping the register state.
add_executable(af_review_bridge_tls_test af_review_bridge_tls_test.cpp ../../runtime/prx/common/src/support.cpp)
target_include_directories(af_review_bridge_tls_test PRIVATE
  ${PROJECT_SOURCE_DIR}/runtime ${PROJECT_SOURCE_DIR}/../shared
  ${PROJECT_SOURCE_DIR}/../runtime
  ${PROJECT_SOURCE_DIR}/../runtime/prx/common/include
  ${PROJECT_SOURCE_DIR}/../runtime/prx/libc/include)
target_link_libraries(af_review_bridge_tls_test PRIVATE recomp_guest_bridge)
add_test(NAME af_review_bridge_tls COMMAND af_review_bridge_tls_test)
