cmake_minimum_required(VERSION 3.20)
project(ldr LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(APPLE)
  # The native launcher owns the AppKit main thread and uses the Cocoa display
  # host (.mm).  Keep the loader itself C/C++-only; only the opt-in launcher
  # target enables Objective-C++.
  enable_language(OBJCXX)
endif()

# Layout of the sibling workstreams (*): the shared guest state header and the runtime
# platform layer (memory reservation) are used as-is.
set(NATIVE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/.. CACHE PATH "native monorepo root")
set(SHARED_DIR ${NATIVE_ROOT}/shared)
set(RUNTIME_DIR ${NATIVE_ROOT}/runtime)
# The parser used by the cross-check lives in mac/ in the historical checkout and
# in evidence/tools/ in the monorepo. Keep the path explicit so both layouts use
# the same synthetic test rather than silently skipping it.
set(MAC_DIR ${NATIVE_ROOT}/mac CACHE PATH "directory containing ps5elf.py and optional imports.json")
if(NOT EXISTS ${MAC_DIR}/ps5elf.py AND EXISTS ${NATIVE_ROOT}/evidence/tools/ps5elf.py)
  set(MAC_DIR ${NATIVE_ROOT}/evidence/tools CACHE PATH "directory containing ps5elf.py and optional imports.json" FORCE)
endif()

set(LDR_WARN -Wall -Wextra -Werror -Wno-unused-parameter)

# ---- build-time tools (host) ------------------------------------------------------------------
add_library(ldr_ps5elf STATIC src/ps5elf/Ps5Elf.cpp src/link/Manifest.cpp src/link/Imports.cpp)
target_include_directories(ldr_ps5elf PUBLIC src)
target_compile_options(ldr_ps5elf PRIVATE ${LDR_WARN})

add_executable(ldr-import-report src/report/import_report.cpp)
target_link_libraries(ldr-import-report PRIVATE ldr_ps5elf)
target_compile_options(ldr-import-report PRIVATE ${LDR_WARN})

# ---- runtime (host process that hosts recompiled modules) --------------------------------------------
set(RT_PLATFORM_SRC ${RUNTIME_DIR}/platform/common/status.cpp)
if(APPLE)
  list(APPEND RT_PLATFORM_SRC ${RUNTIME_DIR}/platform/macos/memory_macos.cpp)
else()
  list(APPEND RT_PLATFORM_SRC ${RUNTIME_DIR}/platform/linux/memory_linux.cpp)
endif()
# The process's single recomp runtime (DESIGN.md §2): recomp_rt.c + recomp_simd.c + recomp_x87.c, linked once into
# whatever hosts recompiled images (test_loader, shtsm-native) and exported to them. An OBJECT library so every
# object is in the executable even when the host itself references none of its symbols (module images do).
set(LDR_RECOMP_RUNTIME "${NATIVE_ROOT}/recomp/runtime" CACHE PATH "recomp/runtime dir matching LDR_RECOMPC (needs recomp_lookup_hook)")
set(LDR_RECOMPC "${NATIVE_ROOT}/recomp/build/orchestrator/recompc" CACHE FILEPATH "recompc binary built from the same recomp commit as LDR_RECOMP_RUNTIME")
if(NOT EXISTS "${LDR_RECOMPC}")
  message(FATAL_ERROR
    "LDR_RECOMPC does not exist: ${LDR_RECOMPC}\n"
    "Build recompc from the matching recomp checkout or pass -DLDR_RECOMPC=/path/to/recompc.")
endif()
add_library(ldr_recomp_rt OBJECT ${LDR_RECOMP_RUNTIME}/recomp_rt.c ${LDR_RECOMP_RUNTIME}/recomp_simd.c ${LDR_RECOMP_RUNTIME}/recomp_x87.c)
target_include_directories(ldr_recomp_rt PUBLIC ${LDR_RECOMP_RUNTIME} ${SHARED_DIR})
target_compile_options(ldr_recomp_rt PRIVATE -O2 -fPIC)
set_target_properties(ldr_recomp_rt PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
add_library(ldr_rt STATIC src/rt/Runtime.cpp src/rt/Loader.cpp src/rt/Tls.cpp src/rt/PrxBridge.cpp ${RT_PLATFORM_SRC})
target_include_directories(ldr_rt PUBLIC include ${SHARED_DIR} ${LDR_RECOMP_RUNTIME} ${RUNTIME_DIR}/platform/include ${RUNTIME_DIR}/prx/common/include PRIVATE src)
target_compile_options(ldr_rt PRIVATE $<$<COMPILE_LANGUAGE:CXX>:${LDR_WARN}>)
find_package(Threads REQUIRED)
target_link_libraries(ldr_rt PUBLIC Threads::Threads ${CMAKE_DL_LIBS} m)
if(APPLE)
  # Loader.cpp weak-references the runtime GuestAllocations registry (absent in loader-only executables); ld64 needs
  # each weak undefined symbol named with -U or the link fails.
  foreach(_ga Begin End RegisterImage UnregisterImage)
    target_link_options(ldr_rt INTERFACE "LINKER:-U,_GuestAllocations${_ga}_nid_postfix")
  endforeach()
endif()
if(NOT APPLE)
  include(CheckCSourceCompiles)
  target_link_libraries(ldr_rt PUBLIC atomic)  # 16-byte __atomic in recomp_atomic.h (gcc/clang on aarch64 Linux)
endif()

add_executable(ps5link src/link/ps5link.cpp src/link/Normalize.cpp)
target_link_libraries(ps5link PRIVATE ldr_ps5elf)
target_include_directories(ps5link PRIVATE include)
target_compile_options(ps5link PRIVATE ${LDR_WARN})

# ---- tests ----------------------------------------------------------------------------------------------
# An executable that hosts module images links the recomp runtime objects itself (all of them, exported) and the loader.
function(ldr_host_executable target)
  target_sources(${target} PRIVATE $<TARGET_OBJECTS:ldr_recomp_rt>)
  target_link_libraries(${target} PRIVATE ldr_rt)
  set_target_properties(${target} PROPERTIES ENABLE_EXPORTS ON)
endfunction()

# Loader-owned preflight for the eventual shtsm-native launcher. It loads descriptors and
# applies bindings/relocations, but never starts guest code or calls an entry point.
add_executable(ldr-dry-run tools/ldr_dry_run.cpp)
ldr_host_executable(ldr-dry-run)
target_compile_options(ldr-dry-run PRIVATE ${LDR_WARN})
add_executable(test_loader tests/unit/test_loader.cpp)
ldr_host_executable(test_loader)
target_link_libraries(test_loader PRIVATE ldr_rt)
target_compile_options(test_loader PRIVATE ${LDR_WARN})
set_target_properties(test_loader PROPERTIES ENABLE_EXPORTS ON)
add_executable(test_bridge_abi tests/unit/test_bridge_abi.cpp)
ldr_host_executable(test_bridge_abi)
target_compile_options(test_bridge_abi PRIVATE ${LDR_WARN})

enable_testing()
add_test(NAME bridge_abi COMMAND test_bridge_abi)
add_test(NAME bridge_reject COMMAND ${CMAKE_SOURCE_DIR}/tests/unit/run_bridge_reject.sh ${CMAKE_CXX_COMPILER} ${CMAKE_SOURCE_DIR}/include ${SHARED_DIR})
add_test(NAME e2e COMMAND ${CMAKE_COMMAND} -E env SHTSM_NATIVE_ROOT=${NATIVE_ROOT}
         ${CMAKE_SOURCE_DIR}/tests/run_e2e.sh ${CMAKE_BINARY_DIR} ${LDR_RECOMPC} ${LDR_RECOMP_RUNTIME} macos)
add_executable(test_ps5elf tests/unit/test_ps5elf.cpp src/link/Normalize.cpp)
target_link_libraries(test_ps5elf PRIVATE ldr_ps5elf)
target_compile_options(test_ps5elf PRIVATE ${LDR_WARN})
add_test(NAME ps5elf COMMAND test_ps5elf ${CMAKE_BINARY_DIR}/fx)
set_tests_properties(ps5elf PROPERTIES DEPENDS e2e)
# the C++ reader against mac/ps5elf.py (the parser behind mac/imports.json) on the PS5-layout fixtures
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Generate the native PRX export table consumed by a real launcher.  The
# manifest is still the source of truth; this target only emits declarations
# and LDR_EXPORT_* rows, so it never loads a guest image or executes code.
set(LDR_PRX_MANIFEST "${CMAKE_BINARY_DIR}/prx_manifest.tsv" CACHE FILEPATH
    "PRX manifest consumed by the generated launcher host-export table")
set(LDR_HOST_EXPORTS "${CMAKE_BINARY_DIR}/generated_host_exports.cpp")
if(APPLE)
  set(LDR_HOST_EXPORT_TARGET darwin)
else()
  set(LDR_HOST_EXPORT_TARGET elf)
endif()
if(LDR_PRX_MANIFEST STREQUAL "${CMAKE_BINARY_DIR}/prx_manifest.tsv")
  set(_LDR_MANIFEST_DEP prx_manifest)
elseif(NOT EXISTS "${LDR_PRX_MANIFEST}")
  message(FATAL_ERROR "LDR_PRX_MANIFEST does not exist: ${LDR_PRX_MANIFEST}")
else()
  # A manifest generated by the sibling runtime workstream can be supplied
  # directly.  This avoids rerunning the expensive libclang scan when linking
  # the launcher in a separate build tree.
  set(_LDR_MANIFEST_DEP)
endif()
add_custom_command(
  OUTPUT "${LDR_HOST_EXPORTS}"
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/ldr/gen_host_exports.py
          "${LDR_PRX_MANIFEST}" --target ${LDR_HOST_EXPORT_TARGET} -o "${LDR_HOST_EXPORTS}"
  DEPENDS ${_LDR_MANIFEST_DEP} "${LDR_PRX_MANIFEST}" ${CMAKE_SOURCE_DIR}/tools/ldr/gen_host_exports.py
  COMMENT "Generating the loader host-export table"
  VERBATIM)
add_custom_target(host_exports DEPENDS "${LDR_HOST_EXPORTS}")
# Compile the generated table as an object as well.  A future shtsm-native
# executable can add `$<TARGET_OBJECTS:ldr_host_exports>` without duplicating
# manifest parsing or hand-written declarations; this target intentionally does
# not link or run anything by itself.
add_library(ldr_host_exports OBJECT EXCLUDE_FROM_ALL "${LDR_HOST_EXPORTS}")
add_dependencies(ldr_host_exports host_exports)
target_include_directories(ldr_host_exports PRIVATE include ${SHARED_DIR} ${LDR_RECOMP_RUNTIME} ${RUNTIME_DIR}/prx/common/include)
target_compile_options(ldr_host_exports PRIVATE ${LDR_WARN})
add_test(NAME host_export_generator
         COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/unit/test_gen_host_exports.py)

# ---- native launcher -----------------------------------------------------------------------------
#
# The PRX archive and Metal driver are intentionally supplied by the sibling
# workstreams (runtime/prx/tools/gen_ninja.py and gfx/metal).  Keeping those
# paths explicit prevents CMake from silently building a launcher with an
# incomplete host-export registry.  The launcher source is still compiled as
# an OBJECT target on every arm64 macOS configure, so syntax/ABI regressions
# are caught before the final archives are available.
if(APPLE)
  # The launcher's libScePad host side; the Sons of Sparta launcher uses the copy in runtime/prx/libScePad (rumble via CoreHaptics, scripted pad file).
  set(LDR_PAD_INPUT_SOURCE "${RUNTIME_DIR}/prx/libScePad/PadInput.mm" CACHE FILEPATH "PadInput.mm compiled into shtsm-native")
  add_library(shtsm_native_main OBJECT
    tools/shtsm_native.mm
    tools/shtsm_rhi_trace.cpp
    # The runtime archive contains the cross-platform DisplayHost interface;
    # CocoaDisplayHost is launcher-owned because it must be built with ARC and
    # linked into the AppKit process on the main thread.
    ${RUNTIME_DIR}/prx/libSceVideoOut/src/mac/CocoaDisplayHost.mm
    # Host input for libScePad (GameController); overrides the weak PollHost (and ApplyVibration) in the archive.
    ${LDR_PAD_INPUT_SOURCE})
  target_include_directories(shtsm_native_main PRIVATE
    include ${SHARED_DIR} ${RUNTIME_DIR} ${RUNTIME_DIR}/platform/include ${RUNTIME_DIR}/prx/common/include
    ${RUNTIME_DIR}/prx/libSceVideoOut/include ${RUNTIME_DIR}/prx/libScePad)
  target_compile_options(shtsm_native_main PRIVATE ${LDR_WARN} -fobjc-arc)
  # God of War Sons of Sparta tier-A host stubs (tools/sos_stubs.cpp; build/notes/sos-phase1.md). Off by default
  # so the plain launcher stays identical; build/sos-launcher-stubs turns it on for A/B.
  option(LDR_SOS_STUBS "register the SoS launcher-side stub exports (tools/sos_stubs.cpp)" OFF)
  if(LDR_SOS_STUBS)
    target_sources(shtsm_native_main PRIVATE tools/sos_stubs.cpp)
    target_compile_definitions(shtsm_native_main PRIVATE SHTSM_SOS_STUBS=1)
  endif()
  set_target_properties(shtsm_native_main PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON)

  set(LDR_PRX_ARCHIVE "" CACHE FILEPATH
      "macOS arm64 runtime PRX archive (runtime/build/prx/macos/libruntime_prx.a)")
  set(LDR_GFX_ARCHIVES "" CACHE STRING
      "Semicolon-separated macOS arm64 Metal/graphics archives for shtsm-native")
  if(LDR_PRX_ARCHIVE AND EXISTS "${LDR_PRX_ARCHIVE}")
    find_package(ZLIB REQUIRED)
    add_executable(shtsm-native
      $<TARGET_OBJECTS:shtsm_native_main>
      $<TARGET_OBJECTS:ldr_host_exports>)
    add_dependencies(shtsm-native host_exports)
    ldr_host_executable(shtsm-native)
    target_include_directories(shtsm-native PRIVATE
      include ${SHARED_DIR} ${RUNTIME_DIR} ${RUNTIME_DIR}/prx/common/include
      ${RUNTIME_DIR}/prx/libSceVideoOut/include)
    target_link_libraries(shtsm-native PRIVATE
      "${LDR_PRX_ARCHIVE}" ${LDR_GFX_ARCHIVES}
      ZLIB::ZLIB
      "-framework AppKit" "-framework QuartzCore" "-framework Metal" "-framework Foundation" "-framework GameController" "-framework CoreHaptics")
    set_target_properties(shtsm-native PROPERTIES ENABLE_EXPORTS ON)
  else()
    message(STATUS
      "shtsm-native launcher staged (set -DLDR_PRX_ARCHIVE=/path/to/libruntime_prx.a to link it)")
  endif()
endif()

add_test(NAME ps5elf_vs_py COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/unit/check_ps5elf_py.py $<TARGET_FILE:ldr-import-report>
         ${MAC_DIR} ${CMAKE_BINARY_DIR}/fx/eboot.bin ${CMAKE_BINARY_DIR}/fx/eboot.fself ${CMAKE_BINARY_DIR}/fx/eboot.ps4.bin
         ${CMAKE_BINARY_DIR}/fx/libLdrTestMod.prx ${CMAKE_BINARY_DIR}/fx/libLdrTestDyn.prx ${CMAKE_BINARY_DIR}/fx/libc.prx)
set_tests_properties(ps5elf_vs_py PROPERTIES DEPENDS e2e)
add_test(NAME import_report_json COMMAND ${CMAKE_SOURCE_DIR}/tests/unit/run_import_report_json.sh $<TARGET_FILE:ldr-import-report>
         ${CMAKE_BINARY_DIR}/fx ${CMAKE_SOURCE_DIR}/tests/data ${MAC_DIR})
set_tests_properties(import_report_json PROPERTIES DEPENDS e2e)

# runtime/prx export registry -> ${CMAKE_BINARY_DIR}/prx_manifest.tsv (libclang; ~1 min), and the game coverage report
add_custom_target(prx_manifest
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/ldr/prx_manifest.py ${RUNTIME_DIR} -o ${CMAKE_BINARY_DIR}/prx_manifest.tsv --jobs 2
  COMMENT "prx_manifest.tsv from runtime/prx" VERBATIM)
if(EXISTS "${MAC_DIR}/imports.json")
  add_custom_target(game_import_coverage
    COMMAND $<TARGET_FILE:ldr-import-report> --imports-json ${MAC_DIR}/imports.json --manifest ${CMAKE_BINARY_DIR}/prx_manifest.tsv
            --format md > ${CMAKE_BINARY_DIR}/GAME_IMPORT_COVERAGE.md
    DEPENDS ldr-import-report prx_manifest COMMENT "coverage of mac/imports.json against runtime/prx" VERBATIM)
else()
  add_custom_target(game_import_coverage
    COMMAND ${CMAKE_COMMAND} -E echo "game_import_coverage unavailable: missing ${MAC_DIR}/imports.json (set -DMAC_DIR=... to the dump directory)"
    COMMAND ${CMAKE_COMMAND} -E false
    COMMENT "game_import_coverage requires imports.json" VERBATIM)
endif()
