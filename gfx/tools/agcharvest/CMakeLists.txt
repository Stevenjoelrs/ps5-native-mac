# anyps5-agc-harvest: offline AGC shader -> SPIR-V (AnyPS5 recompiler, Metal SpirvTarget). Built on the Mac
# against Homebrew glslang/SPIRV-Tools/SPIRV-Headers and an AnyPS5 checkout at the pinned revision.
cmake_minimum_required(VERSION 3.20)
project(anyps5_agc_harvest CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(ANYPS5_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../AnyPS5" CACHE PATH "AnyPS5 source tree (rev 7181fe9)")
set(ANYPS5_GFX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "gfx tree")
set(ANYPS5_RUNTIME_ROOT "" CACHE PATH "runtime tree (for SceShaders.hpp); empty: AnyPS5's own")
set(REC ${ANYPS5_ROOT}/core/shader/recompiler)

find_package(PkgConfig QUIET)
find_path(SPIRV_HEADERS_INCLUDE spirv/unified1/spirv.hpp REQUIRED)
find_package(SPIRV-Tools CONFIG REQUIRED)
find_package(SPIRV-Tools-opt CONFIG REQUIRED)
find_package(glslang CONFIG REQUIRED)

file(GLOB_RECURSE REC_SOURCES CONFIGURE_DEPENDS ${REC}/*.cpp)
list(FILTER REC_SOURCES EXCLUDE REGEX "/tests/")
list(FILTER REC_SOURCES EXCLUDE REGEX "/Deserialize\\.cpp$")

set(GEN ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${GEN})
# The disk cache is never used (useCache = false); the version only has to be a constant.
file(WRITE ${GEN}/ShaderCacheVersion.hpp "#pragma once\n#include <cstdint>\n#include <string_view>\nnamespace ShaderRecompiler::ShaderDiskCache::Generated {\ninline constexpr std::uint64_t SourceVersion = 0x0ull;\ninline constexpr std::string_view RecompilerSwitches[] = {\"\"};\n}\n")

add_library(anyps5_recompiler STATIC ${REC_SOURCES})
target_include_directories(anyps5_recompiler PUBLIC
    ${ANYPS5_ROOT}/core/libs ${REC} ${REC}/RdnaDecoder/include ${REC}/ControlFlow/include
    ${REC}/IntermediateRepresentation/include ${REC}/Translation/include ${REC}/Optimization/include
    ${REC}/SpirvBackend/include ${SPIRV_HEADERS_INCLUDE} ${GEN})
target_compile_definitions(anyps5_recompiler PUBLIC ANYPS5_ENABLE_SPIRV_TOOLS=1)
target_link_libraries(anyps5_recompiler PUBLIC glslang::glslang glslang::SPIRV SPIRV-Tools-opt SPIRV-Tools-shared)

set(DRV ${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver)
add_library(agcharvest_core STATIC
    src/AgcPayload.cpp
    src/Harvest.cpp
    src/OfflineDriverSupport.cpp
    ${DRV}/Graphics/src/ShaderInputState.cpp
    ${ANYPS5_GFX_DIR}/metal/core/MetalSpirvTarget.cpp)
target_include_directories(agcharvest_core PUBLIC src ${ANYPS5_GFX_DIR}/metal/core ${ANYPS5_ROOT}/core/libs/prx/common/include ${ANYPS5_ROOT}/core)
target_link_libraries(agcharvest_core PUBLIC anyps5_recompiler)

add_executable(anyps5-agc-harvest src/main.cpp)
target_link_libraries(anyps5-agc-harvest PRIVATE agcharvest_core)

enable_testing()
add_executable(agcharvest_tests tests/test_payload.cpp)
target_link_libraries(agcharvest_tests PRIVATE agcharvest_core)
add_test(NAME agcharvest_payload COMMAND agcharvest_tests)
