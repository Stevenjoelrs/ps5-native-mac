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

# The shader recompiler and Metal target are native arm64 code. On Darwin,
# reject a host-default or universal configure that would silently produce an
# x86_64 harvester. Non-Darwin hosts remain usable for synthetic build/tests.
if(APPLE)
    if(CMAKE_OSX_ARCHITECTURES)
        list(LENGTH CMAKE_OSX_ARCHITECTURES _agc_arch_count)
        list(FIND CMAKE_OSX_ARCHITECTURES arm64 _agc_arm64_index)
        if(NOT _agc_arch_count EQUAL 1 OR _agc_arm64_index EQUAL -1)
            message(FATAL_ERROR "anyps5-agc-harvest requires CMAKE_OSX_ARCHITECTURES=arm64 (not a universal build)")
        endif()
    else()
        string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _agc_host_processor)
        if(NOT _agc_host_processor MATCHES "^(arm64|aarch64)$")
            message(FATAL_ERROR "anyps5-agc-harvest requires a native arm64 host; set CMAKE_OSX_ARCHITECTURES=arm64 when cross-configuring")
        endif()
    endif()
    message(STATUS "anyps5-agc-harvest: native arm64 Darwin build")
endif()

find_package(PkgConfig QUIET)
# The Vulkan SDK and SPIRV-Headers are commonly installed outside CMake's
# default search path. Keep cache overrides and probe deterministic prefixes in
# order: Vulkan SDK, Homebrew, then /usr/local. No headers are fetched here.
get_filename_component(_agc_gfx_root "${ANYPS5_GFX_DIR}" REALPATH)
set(_agc_header_hints)
if(DEFINED ENV{VULKAN_SDK})
    list(APPEND _agc_header_hints "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include")
endif()
list(APPEND _agc_header_hints /opt/homebrew/include /usr/local/include
    "${_agc_gfx_root}/third_party/vulkan-headers/include"
    "${_agc_gfx_root}/third_party/vulkan-headers/types-only")

set(ANYPS5_VULKAN_HEADERS_INCLUDE "" CACHE PATH "Vulkan headers include directory (contains vulkan/vulkan.h)")
if(NOT ANYPS5_VULKAN_HEADERS_INCLUDE)
    find_path(_agc_vulkan_headers_include
        NAMES vulkan/vulkan.h
        HINTS ${_agc_header_hints})
    if(_agc_vulkan_headers_include)
        set(ANYPS5_VULKAN_HEADERS_INCLUDE "${_agc_vulkan_headers_include}" CACHE PATH
            "Vulkan headers include directory (contains vulkan/vulkan.h)" FORCE)
    endif()
endif()
if(NOT ANYPS5_VULKAN_HEADERS_INCLUDE OR
   NOT EXISTS "${ANYPS5_VULKAN_HEADERS_INCLUDE}/vulkan/vulkan.h")
    message(FATAL_ERROR
        "Vulkan headers not found; set ANYPS5_VULKAN_HEADERS_INCLUDE to the directory containing vulkan/vulkan.h")
endif()
message(STATUS "anyps5-agc-harvest: Vulkan headers ${ANYPS5_VULKAN_HEADERS_INCLUDE}")

set(ANYPS5_SPIRV_HEADERS_INCLUDE "" CACHE PATH "SPIRV-Headers include directory (contains spirv/unified1/spirv.hpp)")
if(NOT ANYPS5_SPIRV_HEADERS_INCLUDE)
    find_path(_agc_spirv_headers_include
        NAMES spirv/unified1/spirv.hpp
        HINTS ${_agc_header_hints})
    if(_agc_spirv_headers_include)
        set(ANYPS5_SPIRV_HEADERS_INCLUDE "${_agc_spirv_headers_include}" CACHE PATH
            "SPIRV-Headers include directory (contains spirv/unified1/spirv.hpp)" FORCE)
    endif()
endif()
if(NOT ANYPS5_SPIRV_HEADERS_INCLUDE OR
   NOT EXISTS "${ANYPS5_SPIRV_HEADERS_INCLUDE}/spirv/unified1/spirv.hpp")
    message(FATAL_ERROR
        "SPIRV-Headers not found; set ANYPS5_SPIRV_HEADERS_INCLUDE to the directory containing spirv/unified1/spirv.hpp")
endif()
message(STATUS "anyps5-agc-harvest: SPIRV-Headers ${ANYPS5_SPIRV_HEADERS_INCLUDE}")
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
    ${REC}/SpirvBackend/include ${ANYPS5_SPIRV_HEADERS_INCLUDE}
    ${ANYPS5_VULKAN_HEADERS_INCLUDE} ${GEN})
target_compile_definitions(anyps5_recompiler PUBLIC ANYPS5_ENABLE_SPIRV_TOOLS=1)
target_link_libraries(anyps5_recompiler PUBLIC glslang::glslang glslang::SPIRV SPIRV-Tools-opt SPIRV-Tools-shared)

set(DRV ${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver)
add_library(agcharvest_core STATIC
    src/AgcPayload.cpp
    src/Harvest.cpp
    src/OfflineDriverSupport.cpp
    ${DRV}/Graphics/src/ShaderInputState.cpp
    ${ANYPS5_GFX_DIR}/metal/core/MetalSpirvTarget.cpp)
target_include_directories(agcharvest_core PUBLIC src ${ANYPS5_GFX_DIR}/metal/core
    ${ANYPS5_ROOT}/core/libs/prx/common/include ${ANYPS5_ROOT}/core
    ${ANYPS5_SPIRV_HEADERS_INCLUDE} ${ANYPS5_VULKAN_HEADERS_INCLUDE})
target_link_libraries(agcharvest_core PUBLIC anyps5_recompiler)

add_executable(anyps5-agc-harvest src/main.cpp)
target_link_libraries(anyps5-agc-harvest PRIVATE agcharvest_core)

enable_testing()
add_executable(agcharvest_tests tests/test_payload.cpp)
target_link_libraries(agcharvest_tests PRIVATE agcharvest_core)
add_test(NAME agcharvest_payload COMMAND agcharvest_tests)
