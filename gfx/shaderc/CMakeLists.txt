cmake_minimum_required(VERSION 3.20)
project(anyps5_shaderc CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# SPIRV-Cross decides the exact MSL text and argument-buffer layout, so it is pinned to one commit
# for the sandbox and the Mac alike. The Debian 1.4.304 package, for example, emits mesh shaders
# that use gl_WorkGroupSize without declaring it (fixed upstream). Point
# ANYPS5_SPIRV_CROSS_SOURCE_DIR at a checkout of the pinned commit to build offline.
set(ANYPS5_SPIRV_CROSS_COMMIT "300681bbcb8365a8d1eacdacdbdd0249bbf1d6b1" CACHE STRING "Pinned SPIRV-Cross commit (2026-10-14 main)")
set(ANYPS5_SPIRV_CROSS_SOURCE_DIR "" CACHE PATH "Local SPIRV-Cross checkout of the pinned commit (empty: download it)")
option(ANYPS5_USE_SYSTEM_SPIRV_CROSS "Use an installed SPIRV-Cross instead of the pinned one (output not reproducible)" OFF)
option(ANYPS5_SHADERC_FETCH_SPIRV_TOOLS "Fetch SPIRV-Headers/SPIRV-Tools instead of using installed packages" OFF)
set(ANYPS5_SPIRV_SDK_TAG "vulkan-sdk-1.4.309.0" CACHE STRING "Tag used for fetched SPIRV-Headers/SPIRV-Tools")

include(FetchContent)
if(ANYPS5_SHADERC_FETCH_SPIRV_TOOLS)
    FetchContent_Declare(spirv_headers GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Headers.git GIT_TAG ${ANYPS5_SPIRV_SDK_TAG} GIT_SHALLOW TRUE)
    FetchContent_Declare(spirv_tools GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Tools.git GIT_TAG ${ANYPS5_SPIRV_SDK_TAG} GIT_SHALLOW TRUE)
    set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
    set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
    set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(spirv_headers spirv_tools)
    set(ANYPS5_SPIRV_TOOLS_TARGET SPIRV-Tools-static)
    set(ANYPS5_SPIRV_HEADERS_INCLUDE ${spirv_headers_SOURCE_DIR}/include)
else()
    find_package(SPIRV-Tools CONFIG REQUIRED)
    if(TARGET SPIRV-Tools-static)
        set(ANYPS5_SPIRV_TOOLS_TARGET SPIRV-Tools-static)
    else()
        set(ANYPS5_SPIRV_TOOLS_TARGET SPIRV-Tools)
    endif()
    find_path(ANYPS5_SPIRV_HEADERS_INCLUDE spirv/unified1/spirv.hpp REQUIRED)
endif()

if(ANYPS5_USE_SYSTEM_SPIRV_CROSS)
    message(WARNING "anyps5-shaderc: using an installed SPIRV-Cross; MSL output is not reproducible against the pinned ${ANYPS5_SPIRV_CROSS_COMMIT}")
    find_package(spirv_cross_c_shared CONFIG REQUIRED)
    set(ANYPS5_SPIRV_CROSS_TARGETS spirv-cross-c-shared)
    find_path(ANYPS5_SPIRV_CROSS_INCLUDE spirv_cross/spirv_cross_c.h REQUIRED)
    set(ANYPS5_SPIRV_CROSS_PINNED 0)
else()
    set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_SHARED OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_STATIC ON CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_C_API ON CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_ENABLE_UTIL OFF CACHE BOOL "" FORCE)
    set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
    if(ANYPS5_SPIRV_CROSS_SOURCE_DIR)
        add_subdirectory(${ANYPS5_SPIRV_CROSS_SOURCE_DIR} ${CMAKE_BINARY_DIR}/spirv-cross EXCLUDE_FROM_ALL)
        set(ANYPS5_SPIRV_CROSS_INCLUDE_ROOT ${ANYPS5_SPIRV_CROSS_SOURCE_DIR})
    else()
        FetchContent_Declare(spirv_cross URL https://github.com/KhronosGroup/SPIRV-Cross/archive/${ANYPS5_SPIRV_CROSS_COMMIT}.tar.gz
            PATCH_COMMAND ${CMAKE_COMMAND} -DSPIRV_MSL_FILE=<SOURCE_DIR>/spirv_msl.cpp -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/patch_spirv_cross.cmake)
        FetchContent_MakeAvailable(spirv_cross)
        set(ANYPS5_SPIRV_CROSS_INCLUDE_ROOT ${spirv_cross_SOURCE_DIR})
    endif()
    # The sources include "spirv_cross_c.h"; expose them as <spirv_cross/...> like an install does.
    set(ANYPS5_SPIRV_CROSS_INCLUDE ${CMAKE_BINARY_DIR}/spirv-cross-include)
    file(MAKE_DIRECTORY ${ANYPS5_SPIRV_CROSS_INCLUDE})
    file(CREATE_LINK ${ANYPS5_SPIRV_CROSS_INCLUDE_ROOT} ${ANYPS5_SPIRV_CROSS_INCLUDE}/spirv_cross SYMBOLIC)
    set(ANYPS5_SPIRV_CROSS_TARGETS spirv-cross-c spirv-cross-msl spirv-cross-glsl spirv-cross-core)
    set(ANYPS5_SPIRV_CROSS_PINNED 1)
endif()

set(ANYPS5_SHADERC_SHIM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shim)

# The soft-f64 library is spliced into lowered MSL as text: embed the header verbatim.
set(ANYPS5_SOFTF64_HEADER ${CMAKE_CURRENT_SOURCE_DIR}/src/softf64/anyps5_softf64.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${ANYPS5_SOFTF64_HEADER} ${CMAKE_CURRENT_SOURCE_DIR}/src/SoftF64Library.cpp.in)
file(READ ${ANYPS5_SOFTF64_HEADER} ANYPS5_SOFTF64_TEXT)
string(FIND "${ANYPS5_SOFTF64_TEXT}" ")ANYPS5SOFTF64" ANYPS5_SOFTF64_DELIM)
if(NOT ANYPS5_SOFTF64_DELIM EQUAL -1)
    message(FATAL_ERROR "anyps5_softf64.h contains the raw-string delimiter used to embed it")
endif()
configure_file(src/SoftF64Library.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/SoftF64Library.cpp @ONLY)

add_library(anyps5_shaderc_core STATIC
    src/SpirvScan.cpp
    src/ShaderPipeline.cpp
    src/SyntaxCheck.cpp
    src/LowerFloat64.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/SoftF64Library.cpp)
target_include_directories(anyps5_shaderc_core PUBLIC src ${ANYPS5_SPIRV_HEADERS_INCLUDE} ${ANYPS5_SPIRV_CROSS_INCLUDE})
target_link_libraries(anyps5_shaderc_core PUBLIC ${ANYPS5_SPIRV_TOOLS_TARGET} ${ANYPS5_SPIRV_CROSS_TARGETS})
target_compile_options(anyps5_shaderc_core PRIVATE -Wall -Wextra -Werror)
target_compile_definitions(anyps5_shaderc_core PRIVATE ANYPS5_SPIRV_CROSS_COMMIT="${ANYPS5_SPIRV_CROSS_COMMIT}" ANYPS5_SPIRV_CROSS_PINNED=${ANYPS5_SPIRV_CROSS_PINNED})

add_executable(anyps5-shaderc src/main.cpp)
target_link_libraries(anyps5-shaderc PRIVATE anyps5_shaderc_core)
target_compile_definitions(anyps5-shaderc PRIVATE ANYPS5_SHADERC_SHIM_DIR="${ANYPS5_SHADERC_SHIM_DIR}")
target_compile_options(anyps5-shaderc PRIVATE -Wall -Wextra -Werror)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
