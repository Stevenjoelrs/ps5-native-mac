find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(ANYPS5_SPIRV_AS spirv-as REQUIRED)
# The MSL syntax check runs in every test (it is never switched off); this is the clang it uses.
find_program(ANYPS5_SHADERC_TEST_CLANG NAMES clang++ clang++-19 clang++-18 clang++-17 REQUIRED)

add_test(NAME shaderc_spvasm
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_spvasm_tests.py
        --tool $<TARGET_FILE:anyps5-shaderc>
        --spirv-as ${ANYPS5_SPIRV_AS}
        --clang ${ANYPS5_SHADERC_TEST_CLANG}
        --tests ${CMAKE_CURRENT_SOURCE_DIR}/spvasm
        --work ${CMAKE_CURRENT_BINARY_DIR}/spvasm-out)
set_tests_properties(shaderc_spvasm PROPERTIES LABELS "shaderc;spirv" TIMEOUT 600)

add_executable(shaderc_unit_tests unit_tests.cpp)
target_link_libraries(shaderc_unit_tests PRIVATE anyps5_shaderc_core)
target_compile_definitions(shaderc_unit_tests PRIVATE
    ANYPS5_SHADERC_SHIM_DIR="${ANYPS5_SHADERC_SHIM_DIR}"
    ANYPS5_SHADERC_TEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    ANYPS5_SHADERC_TEST_CLANG="${ANYPS5_SHADERC_TEST_CLANG}"
    ANYPS5_SHADERC_TEST_WORK="${CMAKE_CURRENT_BINARY_DIR}/unit-out")
target_compile_options(shaderc_unit_tests PRIVATE -Wall -Wextra -Werror)
add_test(NAME shaderc_unit COMMAND shaderc_unit_tests)
set_tests_properties(shaderc_unit PROPERTIES LABELS "shaderc;unit" TIMEOUT 300)

# scripts/build_metallib.sh control flow, with a stand-in xcrun (the real Metal compiler only runs on
# the Mac; see item GFX-MAC-XCRUN).
find_program(ANYPS5_BASH bash REQUIRED)
add_test(NAME gfx_build_metallib_script
    COMMAND ${ANYPS5_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/tests/test_build_metallib.sh $<TARGET_FILE:anyps5-shaderc>)
set_tests_properties(gfx_build_metallib_script PROPERTIES LABELS "scripts" TIMEOUT 300
    ENVIRONMENT "ANYPS5_CLANG=${ANYPS5_SHADERC_TEST_CLANG}")

# Soft-f64 library vs host IEEE double, bit for bit. No fast-math and no contraction, so the host
# reference is plain IEEE binary64.
add_executable(shaderc_softf64_tests softf64_tests.cpp)
target_include_directories(shaderc_softf64_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_options(shaderc_softf64_tests PRIVATE -Wall -Wextra -Werror -ffp-contract=off -fno-fast-math)
add_test(NAME shaderc_softf64 COMMAND shaderc_softf64_tests)
set_tests_properties(shaderc_softf64 PROPERTIES LABELS "shaderc;unit;softf64" TIMEOUT 900)

# anyps5_sf64_interp_f16 (the f32 replacement for the binary64 emulation of v_fma_mix_f16 / v_interp_p2_f16) against a host
# binary64 port of that emulation, bit for bit.
add_executable(shaderc_f64_fast_tests f64_fast_tests.cpp)
target_include_directories(shaderc_f64_fast_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_options(shaderc_f64_fast_tests PRIVATE -Wall -Wextra -Werror -ffp-contract=off -fno-fast-math)
add_test(NAME shaderc_f64_fast COMMAND shaderc_f64_fast_tests)
set_tests_properties(shaderc_f64_fast PROPERTIES LABELS "shaderc;unit;softf64" TIMEOUT 300)

# Float64 lowering end to end: shaderc's MSL for a float64 module is compiled for the host with a
# minimal MSL stand-in and run against host IEEE double (tests/f64_exec/run_f64_exec.py).
add_test(NAME shaderc_f64_exec
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/f64_exec/run_f64_exec.py
        --tool $<TARGET_FILE:anyps5-shaderc>
        --spirv-as ${ANYPS5_SPIRV_AS}
        --cxx ${ANYPS5_SHADERC_TEST_CLANG}
        --tests ${CMAKE_CURRENT_SOURCE_DIR}
        --work ${CMAKE_CURRENT_BINARY_DIR}/f64-exec-out)
set_tests_properties(shaderc_f64_exec PROPERTIES LABELS "shaderc;softf64" TIMEOUT 600)
