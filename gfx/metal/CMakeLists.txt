# AnyPS5 native Metal backend (replacement for AnyPS5's Vulkan backend). See README.md.
cmake_minimum_required(VERSION 3.20)
project(anyps5_metal CXX)

# C++20: the AnyPS5 headers this backend includes unchanged (Recompiler.hpp, TextureTiling.hpp,
# GuestAllocations.hpp, BdaAbi.hpp) use std::span and <bit>. metal-cpp needs C++17 or later.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

get_filename_component(ANYPS5_METAL_GFX_DIR ${CMAKE_CURRENT_SOURCE_DIR}/.. ABSOLUTE)
set(ANYPS5_ROOT "${ANYPS5_METAL_GFX_DIR}/../AnyPS5" CACHE PATH "AnyPS5 source tree (fork error9098x/AnyPS5)")
# The runtime tree (prx-port): gfx compiles against its Vulkan-free Presentation.hpp (item GX-VIDEOOUT-FLIP).
set(ANYPS5_RUNTIME_ROOT "${ANYPS5_METAL_GFX_DIR}/../runtime" CACHE PATH "native runtime tree (runtime/prx/libSceAgcDriver/Execution/include/Presentation.hpp)")
set(ANYPS5_RUNTIME_PRESENTATION "${ANYPS5_RUNTIME_ROOT}/prx/libSceAgcDriver/Execution/include/Presentation.hpp")
if(NOT EXISTS ${ANYPS5_RUNTIME_PRESENTATION})
    message(FATAL_ERROR "runtime Presentation.hpp not found at ${ANYPS5_RUNTIME_PRESENTATION} (set ANYPS5_RUNTIME_ROOT)")
endif()
set(ANYPS5_SHADERC "${ANYPS5_METAL_GFX_DIR}/build/shaderc/anyps5-shaderc" CACHE FILEPATH "gfx/shaderc tool used for the MSL syntax check")
set(ANYPS5_ZIG "${ANYPS5_METAL_GFX_DIR}/../tools/pydeps/ziglang/zig" CACHE FILEPATH "zig, for the aarch64-macos syntax check of the Metal-touching files")
option(ANYPS5_METAL_SANITIZE "Build the unit tests with ASan+UBSan" ON)

# Both the Metal target description and AnyPS5's ShaderDeviceProfile include the generated
# SPIR-V enum headers directly.  Keep this an explicit dependency instead of relying on a
# caller's global CXXFLAGS (the latter made the real AppleClang build fail before any Metal TU).
set(ANYPS5_SPIRV_HEADERS_INCLUDE "" CACHE PATH "SPIRV-Headers include directory (contains spirv/unified1/spirv.hpp)")
if(NOT ANYPS5_SPIRV_HEADERS_INCLUDE)
    find_path(_ANYPS5_SPIRV_HEADERS_INCLUDE
        NAMES spirv/unified1/spirv.hpp
        HINTS /opt/homebrew/opt/spirv-headers/include /opt/homebrew/include /usr/local/include /usr/include)
    if(_ANYPS5_SPIRV_HEADERS_INCLUDE)
        set(ANYPS5_SPIRV_HEADERS_INCLUDE "${_ANYPS5_SPIRV_HEADERS_INCLUDE}" CACHE PATH
            "SPIRV-Headers include directory (contains spirv/unified1/spirv.hpp)" FORCE)
    endif()
endif()
if(NOT ANYPS5_SPIRV_HEADERS_INCLUDE OR NOT EXISTS "${ANYPS5_SPIRV_HEADERS_INCLUDE}/spirv/unified1/spirv.hpp")
    message(FATAL_ERROR
        "SPIRV-Headers not found; set ANYPS5_SPIRV_HEADERS_INCLUDE to the directory containing spirv/unified1/spirv.hpp")
endif()

# AnyPS5's recompiler uses module-relative includes (for example
# Optimization/ShaderStageInputInfo.hpp).  The driver helper already added these for
# AnyPS5 TUs, but MetalDevice.cpp includes the same public recompiler headers, so the
# Metal archive must see the identical include roots.
set(ANYPS5_RECOMP_INCLUDE_DIRS ${ANYPS5_ROOT}/core/shader/recompiler)
foreach(m IntermediateRepresentation Optimization ControlFlow Translation RdnaDecoder SpirvBackend)
    list(APPEND ANYPS5_RECOMP_INCLUDE_DIRS ${ANYPS5_ROOT}/core/shader/recompiler/${m}/include)
endforeach()

set(ANYPS5_METAL_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/core
    ${ANYPS5_ROOT}/core/libs
    ${ANYPS5_ROOT}/core/shader/recompiler
    ${ANYPS5_METAL_GFX_DIR}/shaderc/src)

# Platform-independent core: no Metal, no Vulkan; unit-tested in the sandbox.
add_library(anyps5_metal_core STATIC
    core/AccessTracker.cpp
    core/ArgumentBuffers.cpp
    core/BindCache.cpp
    core/ColorMetadata.cpp
    core/DepthFastClear.cpp
    core/Detile.cpp
    core/DrawDispatch.cpp
    core/DrawPrep.cpp
    core/DrawState.cpp
    core/EarlyRetire.cpp
    core/EncoderPolicy.cpp
    core/FixedFunction.cpp
    core/Formats.cpp
    core/GuestImage.cpp
    core/GuestMemoryMap.cpp
    core/HostTargets.cpp
    core/Json.cpp
    core/LabelTable.cpp
    core/MemoryBudget.cpp
    core/MetalSpirvTarget.cpp
    core/MipStats.cpp
    core/OcclusionQueries.cpp
    core/PipelineKeys.cpp
    core/PresentPacing.cpp
    core/PresentWindow.cpp
    core/RenderTargets.cpp
    core/ResidentTargets.cpp
    core/Scanout.cpp
    core/Telemetry.cpp
    core/TextureCache.cpp
    core/VariantManifest.cpp)
# AnyPS5's headers are third-party to this target: SYSTEM, as in the aarch64-macos syntax check
# (-isystem), so -Werror applies to our code only (clang flags AnyPS5's extern "C" functions returning
# C++ types, e.g. GuestAllocations.hpp, with -Wreturn-type-c-linkage).
target_include_directories(anyps5_metal_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core ${ANYPS5_METAL_GFX_DIR}/shaderc/src)
# runtime_abi/ ahead of AnyPS5: "prx/libSceAgcDriver/Execution/include/Presentation.hpp" is the runtime's
# Vulkan-free header in every TU of the gfx build (core, tests, the Mac driver build). PUBLIC: the AnyPS5
# driver sources linked with anyps5_metal see the same struct.
target_include_directories(anyps5_metal_core BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/runtime_abi)
# gfx command processor (item GX-CP-PM4): cp/include ahead of AnyPS5 so its Pm4.hpp / Pm4Opcodes.hpp /
# QueueState.hpp (+ CommandStream.hpp) are the ones every TU of the gfx build and the Mac driver build sees.
target_include_directories(anyps5_metal_core BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/cp/include)
set(ANYPS5_METAL_CP_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/cp/src/Pm4.cpp ${CMAKE_CURRENT_SOURCE_DIR}/cp/src/CommandStream.cpp)
target_compile_definitions(anyps5_metal_core PUBLIC "ANYPS5_RUNTIME_PRESENTATION_HPP=\"${ANYPS5_RUNTIME_PRESENTATION}\"")
target_include_directories(anyps5_metal_core SYSTEM PUBLIC
    ${ANYPS5_ROOT}/core/libs ${ANYPS5_RECOMP_INCLUDE_DIRS} ${ANYPS5_SPIRV_HEADERS_INCLUDE})
target_compile_options(anyps5_metal_core PRIVATE -Wall -Wextra -Werror)

# --- The AnyPS5 driver on the gfx command processor and MetalDevice (item GX-CP-DRIVER-WIRE, driver/DRIVER_BUILD.md) ---
# AnyPS5's Execution/src/Driver (packet queues, draws, dispatches, labels, waits, shader registry, presentation) is the
# driver the runtime's libSceAgcDriver calls (AgcDriver::Submit, AgcDriverRegisterShader/Resolve*Abi/*ShaderPreparation,
# AgcDriverAttachWindow/Present*, AgcDriverWaitIdle/Shutdown...). It is compiled unchanged except for the two ported TUs
# in driver/src, against: driver/include (Submission override), cp/include (gfx command processor), device/override
# (VulkanDevice = MetalDevice), runtime_abi (Vulkan-free Presentation.hpp), then the runtime tree (its ported prx/libc
# headers are the ones the linked runtime implements), then AnyPS5. Only API-neutral AnyPS5 files are listed: no file
# that calls Vulkan (the no-run-time-translation rule); what they provided is either MetalDevice or an open link-closure item
# (driver/LINK_CLOSURE.txt, checked by the metal_driver_link_closure test).
set(ANYPS5_DRIVER_DIR ${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver)
file(GLOB_RECURSE ANYPS5_DRIVER_CORE_SOURCES CONFIGURE_DEPENDS ${ANYPS5_DRIVER_DIR}/Execution/src/Driver/*.cpp)
list(REMOVE_ITEM ANYPS5_DRIVER_CORE_SOURCES ${ANYPS5_DRIVER_DIR}/Execution/src/Driver/Queues/Submission.cpp ${ANYPS5_DRIVER_DIR}/Execution/src/Driver/Packets/PacketExecution.cpp
    ${ANYPS5_DRIVER_DIR}/Execution/src/Driver/Synchronization/DeferredLabels.cpp)
set(ANYPS5_METAL_DRIVER_PORTED_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Queues/Submission.cpp ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Packets/PacketExecution.cpp
    # Driver::completionsPending counts the Metal device completions (device/MetalCompletions.hpp).
    ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Synchronization/DeferredLabels.cpp
    # PAR-STEP1: speculative draw-translation cache warmer (APS5_DRAW_WARM=1; internal design notes (not included)).
    ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Draw/DrawWarm.cpp
    # PAR-STEP2..4: run-ahead draw slots consumed through the draw-entry cache's validation (APS5_DRAW_AHEAD=1).
    ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Draw/DrawAhead.cpp
    # GX-EARLY-RETIRE: no-effect draws retired before their translation (APS5_NO_EARLY_RETIRE=1 turns it off).
    ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Draw/EarlyRetireDraw.cpp
    # GX-DRIVER-GUESTMEMORY: AnyPS5 Execution/src/GuestMemory.cpp ported to arm64 (NEON write-back, page states from
    # the runtime platform layer's rt::platform::Query, macOS stack bounds).
    ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/GuestMemory.cpp)
foreach(f PacketFlush PacketMemory)
    list(REMOVE_ITEM ANYPS5_DRIVER_CORE_SOURCES ${ANYPS5_DRIVER_DIR}/Execution/src/Driver/Packets/${f}.cpp)
    list(APPEND ANYPS5_METAL_DRIVER_PORTED_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Packets/${f}.cpp)
endforeach()
set(ANYPS5_METAL_DRIVER_SOURCES ${ANYPS5_DRIVER_CORE_SOURCES} ${ANYPS5_METAL_DRIVER_PORTED_SOURCES})
# API-neutral Execution/src files (no Vulkan call). Not built: VulkanDevice.cpp (device/), Pm4.cpp (cp/),
# PresentationPass.cpp + PresentationScaler.cpp (Vulkan blit; MetalPresenter), GuestMemory.cpp (driver/src port),
# BdaFeatures.cpp (Vulkan feature query).
foreach(f AspectFit ComputePipelineCapture DisplayBuffer DisplayFormat PerformanceTrace ShaderDeviceProfile ShaderMemory SubgroupClock SubmissionCapture TraceFile WorkerSampler)
    list(APPEND ANYPS5_METAL_DRIVER_SOURCES ${ANYPS5_DRIVER_DIR}/Execution/src/${f}.cpp)
endforeach()
if(APPLE)
    # AnyPS5's Linux ThreadPriority.cpp uses RLIMIT_RTTIME/sched_* APIs that
    # do not exist on Darwin. The Metal port keeps the explicit off/high/rt
    # policy contract in a small platform stub below.
    list(APPEND ANYPS5_METAL_DRIVER_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/ThreadPriority.cpp)
else()
    list(APPEND ANYPS5_METAL_DRIVER_SOURCES ${ANYPS5_DRIVER_DIR}/Execution/src/ThreadPriority.cpp)
endif()
# API-neutral Graphics/src files (state decode, descriptor decode, tiling math, hazards, validation).
if(APPLE)
    foreach(f BdaResources BufferAddress BufferPool ColorTargetLayout ColorTargetTransfer DccMetadata Draw MultisampleTarget GuestBufferMemory GuestSamplerResource GuestTextureResource ParallelCompare PassHazards Pipeline PipelineCache PipelineLibrary PlaceholderImages Recorder Resources Sampler ShaderAddressResources ShaderInputState ShaderResources ShaderValidation State Texture TextureCache TextureDetiler TextureDetilerDescriptors TextureFormat TextureTiling UnitShadow)
        list(APPEND ANYPS5_METAL_DRIVER_SOURCES ${ANYPS5_DRIVER_DIR}/Graphics/src/${f}.cpp)
    endforeach()
    file(GLOB_RECURSE ANYPS5_RECOMP_SOURCES CONFIGURE_DEPENDS
        ${ANYPS5_ROOT}/core/shader/recompiler/*.cpp)
    list(FILTER ANYPS5_RECOMP_SOURCES EXCLUDE REGEX "/tests/")
    list(APPEND ANYPS5_METAL_DRIVER_SOURCES ${ANYPS5_RECOMP_SOURCES})
endif()
# PerformanceTrace.cpp names the build in its traces (AnyPS5 generates this header from git).
set(ANYPS5_METAL_DRIVER_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/driver-generated)
file(MAKE_DIRECTORY ${ANYPS5_METAL_DRIVER_GENERATED}/prx/libSceAgcDriver)
file(WRITE ${ANYPS5_METAL_DRIVER_GENERATED}/prx/libSceAgcDriver/TraceRevision.hpp.new "#pragma once\n#define APS5_TRACE_COMMIT \"gfx-metal\"\n#define APS5_TRACE_DIRTY -1\n")
file(COPY_FILE ${ANYPS5_METAL_DRIVER_GENERATED}/prx/libSceAgcDriver/TraceRevision.hpp.new ${ANYPS5_METAL_DRIVER_GENERATED}/prx/libSceAgcDriver/TraceRevision.hpp ONLY_IF_DIFFERENT)
file(WRITE ${ANYPS5_METAL_DRIVER_GENERATED}/ShaderCacheVersion.hpp
    "#pragma once\n#include <cstdint>\n#include <string_view>\nnamespace ShaderRecompiler::ShaderDiskCache::Generated {\ninline constexpr std::uint64_t SourceVersion = 0x0ull;\ninline constexpr std::string_view RecompilerSwitches[] = {\"\"};\n}\n")
if(APPLE)
    find_program(ANYPS5_GLSLANG_VALIDATOR glslangValidator REQUIRED)
    set(ANYPS5_SHADER_HEADERS)
    function(anyps5_embed_shader header_name source_name symbol)
        set(source ${ANYPS5_DRIVER_DIR}/Graphics/shaders/${source_name})
        set(spv ${ANYPS5_METAL_DRIVER_GENERATED}/${header_name}.spv)
        set(header ${ANYPS5_METAL_DRIVER_GENERATED}/prx/libSceAgcDriver/Graphics/shaders/${header_name}_spv.h)
        add_custom_command(
            OUTPUT ${header}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${ANYPS5_METAL_DRIVER_GENERATED}/prx/libSceAgcDriver/Graphics/shaders
            COMMAND ${ANYPS5_GLSLANG_VALIDATOR} -V --target-env vulkan1.1 ${ARGN} -o ${spv} ${source}
            COMMAND ${CMAKE_COMMAND} -DINPUT=${spv} -DOUTPUT=${header} -DSYMBOL=${symbol}
                    -P ${ANYPS5_DRIVER_DIR}/embed_spirv.cmake
            DEPENDS ${source} ${ANYPS5_DRIVER_DIR}/embed_spirv.cmake
            VERBATIM)
        set(ANYPS5_SHADER_HEADERS ${ANYPS5_SHADER_HEADERS} ${header} PARENT_SCOPE)
    endfunction()
    anyps5_embed_shader(MeshArguments MeshArguments.comp MESH_ARGUMENTS_SPV)
    anyps5_embed_shader(SampleCounter SampleCounter.comp SAMPLE_COUNTER_SPV)
    anyps5_embed_shader(SampleDumps SampleDumps.comp SAMPLE_DUMPS_SPV)
    anyps5_embed_shader(TextureDetile TextureDetile.comp TEXTURE_DETILE_SPV)
    anyps5_embed_shader(TextureDetileImage TextureDetile.comp TEXTURE_DETILE_IMAGE_SPV -DLINEAR_IMAGE=1)
    anyps5_embed_shader(CmaskClear CmaskClear.comp CMASK_CLEAR_SPV)
    add_custom_target(anyps5_metal_shader_headers DEPENDS ${ANYPS5_SHADER_HEADERS})
endif()
find_package(ZLIB REQUIRED)  # TraceFile.cpp (gzip traces); the macOS SDK ships libz
set(ANYPS5_METAL_ARM64 OFF)
# An explicit target architecture takes precedence over the host processor: this keeps an intentional
# arm64 cross-build valid while rejecting an x86_64 target even when configured on Apple Silicon.
if(CMAKE_OSX_ARCHITECTURES)
    if(CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
        set(ANYPS5_METAL_ARM64 ON)
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
    set(ANYPS5_METAL_ARM64 ON)
endif()
if(APPLE AND NOT ANYPS5_METAL_ARM64)
    message(FATAL_ERROR
        "anyps5_metal requires an arm64 Apple build (CMAKE_SYSTEM_PROCESSOR='${CMAKE_SYSTEM_PROCESSOR}', CMAKE_OSX_ARCHITECTURES='${CMAKE_OSX_ARCHITECTURES}'). "
        "For an intentional cross-build, configure with -DCMAKE_OSX_ARCHITECTURES=arm64.")
endif()
function(anyps5_metal_driver_options target)
    target_include_directories(${target} BEFORE PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/driver/include ${CMAKE_CURRENT_SOURCE_DIR}/driver/compat ${CMAKE_CURRENT_SOURCE_DIR}/cp/include ${CMAKE_CURRENT_SOURCE_DIR}/device/override
        ${CMAKE_CURRENT_SOURCE_DIR}/runtime_abi ${CMAKE_CURRENT_SOURCE_DIR}/core ${CMAKE_CURRENT_SOURCE_DIR}/device)
    if(ANYPS5_METAL_ARM64)
        target_include_directories(${target} BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/driver/compat/arm64)
    endif()
    target_include_directories(${target} PRIVATE ${ANYPS5_RUNTIME_ROOT} ${ANYPS5_RUNTIME_ROOT}/prx/common/include ${ANYPS5_RUNTIME_ROOT}/platform/include ${ANYPS5_METAL_DRIVER_GENERATED}
        ${ANYPS5_METAL_GFX_DIR}/third_party/vulkan-headers/types-only ${ANYPS5_METAL_GFX_DIR}/third_party/vulkan-headers/include ${ANYPS5_METAL_GFX_DIR}/shaderc/src)
    target_include_directories(${target} SYSTEM PRIVATE ${ANYPS5_ROOT}/core ${ANYPS5_ROOT}/core/libs ${ANYPS5_ROOT}/core/shader/recompiler ${ZLIB_INCLUDE_DIRS})
    target_include_directories(${target} SYSTEM PRIVATE ${ANYPS5_RECOMP_INCLUDE_DIRS} ${ANYPS5_SPIRV_HEADERS_INCLUDE})
    target_compile_definitions(${target} PRIVATE APS5_ENABLE_TIMING_LOG=0 "ANYPS5_RUNTIME_PRESENTATION_HPP=\"${ANYPS5_RUNTIME_PRESENTATION}\"")
    target_compile_options(${target} PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/driver/compat/atomic_shared_ptr.hpp)
    if(APPLE)
        target_compile_options(${target} PRIVATE "-include${CMAKE_CURRENT_SOURCE_DIR}/driver/compat/macos_pthread_stack.hpp")
    endif()
    # Our two TUs are held to -Wall -Wextra -Werror; AnyPS5's are third-party here.
    set_source_files_properties(${ANYPS5_METAL_DRIVER_PORTED_SOURCES} TARGET_DIRECTORY ${target} PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
endfunction()

if(NOT APPLE)
    # AnyPS5's own API-neutral TextureTiling.cpp, compiled unchanged against two test shims that stand in
    # for its Vulkan-including Context.hpp / TextureFormat.hpp (tests/anyps5_shim). Tests only.
    add_library(anyps5_reused_tiling_for_tests STATIC
        ${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver/Graphics/src/TextureTiling.cpp
        ${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver/Graphics/src/GuestTextureResource.cpp
        ${ANYPS5_ROOT}/core/libs/prx/libSceAgcDriver/Graphics/src/ColorTargetLayout.cpp
        tests/anyps5_shim/TextureFormatShim.cpp)
    target_include_directories(anyps5_reused_tiling_for_tests BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tests/anyps5_shim)
    target_include_directories(anyps5_reused_tiling_for_tests PUBLIC ${ANYPS5_ROOT}/core/libs ${ANYPS5_ROOT}/core/shader/recompiler)

    # The command processor against a test-only guest memory (tests/cp_guest_memory_fake.cpp); on the Mac it is
    # part of anyps5_metal and links against the driver's GuestMemory.
    add_library(anyps5_metal_cp_for_tests STATIC ${ANYPS5_METAL_CP_SOURCES} tests/cp_guest_memory_fake.cpp)
    target_include_directories(anyps5_metal_cp_for_tests BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cp/include ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/core)
    target_include_directories(anyps5_metal_cp_for_tests SYSTEM PRIVATE ${ANYPS5_ROOT}/core/libs ${ANYPS5_ROOT}/core)
    target_compile_options(anyps5_metal_cp_for_tests PRIVATE -Wall -Wextra -Werror)
    add_executable(anyps5_metal_tests
        tests/TestMain.cpp
        tests/test_access_tracker.cpp
        tests/test_argument_buffers.cpp
        tests/test_bind_cache.cpp
        tests/test_color_metadata.cpp
        tests/test_command_processor.cpp
        tests/test_depth_fast_clear.cpp
        tests/test_detile.cpp
        tests/test_detile_reference.cpp
        tests/msl_emulation/MslKernels.cpp
        tests/test_draw_dispatch.cpp
        tests/test_draw_state.cpp
        tests/test_early_retire.cpp
        tests/test_encoder_policy.cpp
        tests/test_fixed_function.cpp
        tests/test_formats.cpp
        tests/test_guest_image.cpp
        tests/test_guest_memory_map.cpp
        tests/test_host_targets.cpp
        tests/test_label_table.cpp
        tests/test_memory_budget.cpp
        tests/test_mip_stats.cpp
        tests/test_pipeline_keys.cpp
        tests/test_present_pacing.cpp
        tests/test_present_window.cpp
        tests/test_render_targets.cpp
        tests/test_scanout.cpp
        tests/test_spirv_target.cpp
        tests/test_telemetry.cpp
        tests/test_texture_cache.cpp
        tests/test_variant_manifest.cpp)
    target_include_directories(anyps5_metal_tests BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/anyps5_shim)
    target_link_libraries(anyps5_metal_tests PRIVATE anyps5_metal_core anyps5_reused_tiling_for_tests anyps5_metal_cp_for_tests)
    # Review G-2: kernels/*.metal compiled unchanged as C++ (tests/msl_emulation/metal_stdlib shim); MSL
    # attributes ([[buffer(n)]], [[function_constant(n)]]) are unknown to C++ and ignored.
    target_include_directories(anyps5_metal_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    set_source_files_properties(tests/msl_emulation/MslKernels.cpp PROPERTIES INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/tests/msl_emulation COMPILE_OPTIONS "-Wno-unknown-attributes;-Wno-attributes")
    target_compile_options(anyps5_metal_tests PRIVATE -Wall -Wextra)
    if(ANYPS5_METAL_SANITIZE)
        foreach(t anyps5_metal_tests anyps5_metal_core anyps5_reused_tiling_for_tests anyps5_metal_cp_for_tests)
            target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
        endforeach()
        target_link_options(anyps5_metal_tests PRIVATE -fsanitize=address,undefined)
    endif()

    # GX-CP-DRIVER-WIRE: every driver TU compiles here too (ASan+UBSan flags), and the link closure of the driver +
    # command processor + core is checked against driver/LINK_CLOSURE.txt (metal_driver_link_closure below).
    add_library(anyps5_metal_driver_objects OBJECT ${ANYPS5_METAL_DRIVER_SOURCES})
    anyps5_metal_driver_options(anyps5_metal_driver_objects)
    if(ANYPS5_METAL_SANITIZE)
        target_compile_options(anyps5_metal_driver_objects PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
    endif()

    # GX-DRIVER-GUESTMEMORY: the real driver GuestMemory.cpp (not the cp fake) over the real runtime platform layer
    # (rt::platform::Query on /proc/self/maps) and a test stand-in for the runtime libc entry points it calls (no
    # guest arena reserved, write watching unavailable: the runtime's own GuestWriteWatch answers).
    set(ANYPS5_RUNTIME_PLATFORM_FOR_TESTS ${ANYPS5_RUNTIME_ROOT}/platform/common/status.cpp
        ${ANYPS5_RUNTIME_ROOT}/platform/common/shared_memory.cpp ${ANYPS5_RUNTIME_ROOT}/platform/linux/memory_linux.cpp)
    add_executable(anyps5_metal_guestmemory_tests tests/TestMain.cpp tests/test_driver_guest_memory.cpp
        tests/driver_runtime_libc_fake.cpp ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/GuestMemory.cpp ${ANYPS5_RUNTIME_PLATFORM_FOR_TESTS})
    anyps5_metal_driver_options(anyps5_metal_guestmemory_tests)
    target_include_directories(anyps5_metal_guestmemory_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    set_source_files_properties(tests/test_driver_guest_memory.cpp tests/driver_runtime_libc_fake.cpp TARGET_DIRECTORY anyps5_metal_guestmemory_tests PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
    if(ANYPS5_METAL_SANITIZE)
        target_compile_options(anyps5_metal_guestmemory_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
        target_link_options(anyps5_metal_guestmemory_tests PRIVATE -fsanitize=address,undefined)
    endif()

    enable_testing()
    add_test(NAME metal_core_unit_tests COMMAND anyps5_metal_tests)
    add_test(NAME metal_driver_guest_memory_tests COMMAND anyps5_metal_guestmemory_tests)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME metal_vk_values COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_vk_values.py
        ${CMAKE_CURRENT_SOURCE_DIR}/core/ApiValues.hpp ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/vulkan_core.h)
    add_test(NAME metal_msl_kernels_syntax COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_kernels.py
        --shaderc ${ANYPS5_SHADERC} --work ${CMAKE_CURRENT_BINARY_DIR}/kernel-check)
    # aarch64-macos -fsyntax-only of the Metal-touching device layer, the core and the override probes
    # against metal-cpp (sandbox stand-in for the Mac build; syntax_stubs/README.md), plus the check that
    # MetalDevice.hpp's public section is AnyPS5's VulkanDevice public section verbatim.
    if(EXISTS ${ANYPS5_ZIG})
        add_test(NAME metal_macos_syntax COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/syntax_check_macos.py
            --zig ${ANYPS5_ZIG} --anyps5 ${ANYPS5_ROOT} --runtime ${ANYPS5_RUNTIME_ROOT})
        set_tests_properties(metal_macos_syntax PROPERTIES TIMEOUT 3600)
    else()
        message(WARNING "zig not found at ${ANYPS5_ZIG}: the metal_macos_syntax test is not registered")
    endif()
    # GX-VIDEOOUT-FLIP (6): VideoOut no longer takes AgcDriverLockVulkanLoader; nothing in the Metal backend
    # may depend on the Vulkan loader (or load one).
    add_test(NAME metal_no_vulkan_loader COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_no_vulkan_loader.py ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME metal_driver_link_closure COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/driver_link_closure.py
        --expected ${CMAKE_CURRENT_SOURCE_DIR}/driver/LINK_CLOSURE.txt --device-sources ${CMAKE_CURRENT_SOURCE_DIR}/device
        $<TARGET_OBJECTS:anyps5_metal_driver_objects> $<TARGET_FILE:anyps5_metal_cp_for_tests> $<TARGET_FILE:anyps5_metal_core>)
    set_tests_properties(metal_driver_link_closure PROPERTIES DEPENDS anyps5_metal_driver_objects)
    add_test(NAME metal_runtime_driver_contract COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_runtime_driver_contract.py
        --anyps5 ${ANYPS5_ROOT} --runtime ${ANYPS5_RUNTIME_ROOT})
    add_test(NAME metal_device_header_matches_anyps5 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_metal_device_header.py --anyps5 ${ANYPS5_ROOT})
else()
    # The Mac build: keep GuestMemory's synthetic test headless (no Metal device or game), but compile
    # it against the same macOS platform query used by the native driver.
    enable_testing()
    add_executable(anyps5_metal_guestmemory_tests tests/TestMain.cpp tests/test_driver_guest_memory.cpp
        tests/driver_runtime_libc_fake.cpp ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/GuestMemory.cpp
        ${ANYPS5_RUNTIME_ROOT}/platform/common/status.cpp ${ANYPS5_RUNTIME_ROOT}/platform/macos/memory_macos.cpp)
    anyps5_metal_driver_options(anyps5_metal_guestmemory_tests)
    target_include_directories(anyps5_metal_guestmemory_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    set_source_files_properties(tests/test_driver_guest_memory.cpp tests/driver_runtime_libc_fake.cpp TARGET_DIRECTORY anyps5_metal_guestmemory_tests PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
    enable_testing()
    add_test(NAME metal_driver_guest_memory_tests COMMAND anyps5_metal_guestmemory_tests)

    # The Mac build: the core plus the Metal-touching device layer, linked into the AnyPS5 driver.
    add_library(anyps5_metal STATIC
        device/MetalDepthSurface.cpp
        device/MetalDevice.cpp
        device/MetalEnumChecks.cpp
        device/MetalPresenter.cpp
        device/MetalPrivateImplementation.cpp
        device/MetalReadGuard.cpp
        device/MetalRuntime.cpp
        device/PassDump.cpp
        device/RhiShadow.cpp
        device/MetalTextures.cpp
        # GX-CP-PM4: replaces AnyPS5's Execution/src/Pm4.cpp in the driver build (drop that file there).
        ${ANYPS5_METAL_CP_SOURCES})
    # device/override first: AnyPS5's "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp" must resolve
    # to the Metal VulkanDevice in every TU of the driver build (see the override header).
    target_include_directories(anyps5_metal BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/device/override)
    target_include_directories(anyps5_metal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/device ${ANYPS5_METAL_GFX_DIR}/third_party/metal-cpp)
    target_include_directories(anyps5_metal SYSTEM BEFORE PRIVATE
        ${ANYPS5_METAL_GFX_DIR}/third_party/vulkan-headers/types-only
        ${ANYPS5_METAL_GFX_DIR}/third_party/vulkan-headers/include)
    target_include_directories(anyps5_metal SYSTEM PRIVATE ${ANYPS5_ROOT}/core ${ANYPS5_ROOT}/core/libs
        ${ANYPS5_RECOMP_INCLUDE_DIRS} ${ANYPS5_SPIRV_HEADERS_INCLUDE})
    target_link_libraries(anyps5_metal PUBLIC anyps5_metal_core "-framework Metal" "-framework QuartzCore" "-framework Foundation")
    target_compile_options(anyps5_metal PRIVATE -Wall -Wextra -Werror)
    # The driver itself (GX-CP-DRIVER-WIRE). The runtime links it into the libSceAgcDriver side of its dylib:
    # driver/DRIVER_BUILD.md. Its unresolved symbols are the runtime's (libc, libkernel, EOP delivery) plus the open
    # link-closure items in driver/LINK_CLOSURE.txt.
    add_library(anyps5_metal_driver STATIC ${ANYPS5_METAL_DRIVER_SOURCES})
    anyps5_metal_driver_options(anyps5_metal_driver)
    add_dependencies(anyps5_metal_driver anyps5_metal_shader_headers)
    find_library(ANYPS5_SPIRV_TOOLS_OPT NAMES SPIRV-Tools-opt PATHS /opt/homebrew/lib REQUIRED)
    find_library(ANYPS5_SPIRV_TOOLS_CORE NAMES SPIRV-Tools PATHS /opt/homebrew/lib REQUIRED)
    find_library(ANYPS5_SPIRV_TOOLS_LINK NAMES SPIRV-Tools-link PATHS /opt/homebrew/lib REQUIRED)
    target_link_libraries(anyps5_metal_driver PUBLIC anyps5_metal ZLIB::ZLIB
        ${ANYPS5_SPIRV_TOOLS_OPT} ${ANYPS5_SPIRV_TOOLS_CORE} ${ANYPS5_SPIRV_TOOLS_LINK})
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    # Darwin's nm emits one bare symbol per line for --undefined-only, unlike GNU nm's
    # `U symbol` form.  The closure script accepts both forms and compares the three
    # archives before the runtime/game link is attempted.
    add_test(NAME metal_driver_link_closure COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/driver_link_closure.py
        --expected ${CMAKE_CURRENT_SOURCE_DIR}/driver/LINK_CLOSURE.txt --device-sources ${CMAKE_CURRENT_SOURCE_DIR}/device
        $<TARGET_FILE:anyps5_metal_driver> $<TARGET_FILE:anyps5_metal> $<TARGET_FILE:anyps5_metal_core>
        ${ANYPS5_SPIRV_TOOLS_OPT} ${ANYPS5_SPIRV_TOOLS_CORE} ${ANYPS5_SPIRV_TOOLS_LINK})
    set_tests_properties(metal_driver_link_closure PROPERTIES DEPENDS anyps5_metal_driver)

    # MetalRuntime batch completions and the count the queue workers poll (device/MetalCompletions.hpp, boot b34).
    # Runs on the Metal device with the backend kernel library; skipped (77) when none is given.
    set(ANYPS5_METAL_KERNELS_METALLIB "" CACHE FILEPATH "anyps5_metal_kernels.metallib for the device tests")
    add_executable(anyps5_metal_device_tests tests/TestMain.cpp tests/test_completions.cpp tests/test_rt_resident_runtime.cpp tests/test_occlusion_runtime.cpp
        tests/test_label_kernel.cpp tests/test_gpu_pass_timing.cpp)
    target_include_directories(anyps5_metal_device_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_device_tests PRIVATE anyps5_metal)
    target_compile_options(anyps5_metal_device_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_device_completions COMMAND ${CMAKE_COMMAND} -E env APS5_METAL_KERNELS=${ANYPS5_METAL_KERNELS_METALLIB}
        sh -c "test -n \"$APS5_METAL_KERNELS\" || exit 77; exec $<TARGET_FILE:anyps5_metal_device_tests>")
    set_tests_properties(metal_device_completions PROPERTIES SKIP_RETURN_CODE 77)
    # GX-RT-REMARK: MetalTextures on the Metal device (needs the reused AnyPS5 tiling sources); skipped (77) without kernels.
    # Linked as anyps5_metal_validate_bench: the driver (AnyPS5 Graphics tiling) over the fake runtime.
    add_executable(anyps5_metal_rt_remark_tests tests/TestMain.cpp tests/test_rt_remark.cpp tests/driver_runtime_libc_fake.cpp tests/driver_runtime_bench_fake.cpp
        ${ANYPS5_RUNTIME_ROOT}/platform/common/status.cpp ${ANYPS5_RUNTIME_ROOT}/platform/macos/memory_macos.cpp)
    anyps5_metal_driver_options(anyps5_metal_rt_remark_tests)
    target_include_directories(anyps5_metal_rt_remark_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_rt_remark_tests PRIVATE anyps5_metal_driver)
    set_source_files_properties(tests/test_rt_remark.cpp TARGET_DIRECTORY anyps5_metal_rt_remark_tests PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
    add_test(NAME metal_rt_remark COMMAND ${CMAKE_COMMAND} -E env APS5_METAL_KERNELS=${ANYPS5_METAL_KERNELS_METALLIB}
        sh -c "test -n \"$APS5_METAL_KERNELS\" || exit 77; exec $<TARGET_FILE:anyps5_metal_rt_remark_tests>")
    set_tests_properties(metal_rt_remark PROPERTIES SKIP_RETURN_CODE 77)

    # GX-EARLY-RETIRE: the register filter, program store cache and verify classification (core/EarlyRetire.hpp),
    # headless (no Metal device or game).
    add_executable(anyps5_metal_early_retire_tests tests/TestMain.cpp tests/test_early_retire.cpp)
    target_include_directories(anyps5_metal_early_retire_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_early_retire_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_early_retire_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_early_retire_tests COMMAND anyps5_metal_early_retire_tests)

    # GX-OCCLUSION-REAL: query brackets, the visibility image ring and the query-block image (core/OcclusionQueries.hpp),
    # headless. The Metal half (visibility counters, the label-stream copy) is in anyps5_metal_device_tests.
    add_executable(anyps5_metal_occlusion_tests tests/TestMain.cpp tests/test_occlusion_queries.cpp)
    target_include_directories(anyps5_metal_occlusion_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_occlusion_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_occlusion_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_occlusion_tests COMMAND anyps5_metal_occlusion_tests)

    # RHI-P3d: the native binder's dword learner and the cross-frame pass-context keys (device/RhiNativeKeys.hpp), headless.
    add_executable(anyps5_metal_rhi_native_tests tests/TestMain.cpp tests/test_rhi_native.cpp)
    target_include_directories(anyps5_metal_rhi_native_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/device)
    target_link_libraries(anyps5_metal_rhi_native_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_rhi_native_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_rhi_native_tests COMMAND anyps5_metal_rhi_native_tests)

    # GX-MAP-RUN-INDEX: the guest mapping map (core/GuestMemoryMap.hpp) on the Mac too (the Linux build runs the same
    # file in anyps5_metal_tests); APS5_MAP_BENCH=1 adds the lookup micro-benchmark.
    add_executable(anyps5_metal_guest_map_tests tests/TestMain.cpp tests/test_guest_memory_map.cpp)
    target_include_directories(anyps5_metal_guest_map_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_guest_map_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_guest_map_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_guest_map_tests COMMAND anyps5_metal_guest_map_tests)

    # GX-RT-RESIDENT: the resident-target state machine and plans (core/ResidentTargets.hpp) and the texture cache's
    # discard / eviction bookkeeping, headless.
    add_executable(anyps5_metal_rt_resident_tests tests/TestMain.cpp tests/test_resident_targets.cpp tests/test_texture_cache.cpp)
    target_include_directories(anyps5_metal_rt_resident_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_rt_resident_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_rt_resident_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_rt_resident_tests COMMAND anyps5_metal_rt_resident_tests)
    # The page guard on this Mac: Mach exception server, read and store faults resolved by a resolver, fallbacks
    # (peek / break), invalidation by a mapping mutation, logical protection, NoCopy wraps over guarded pages, and the
    # recycled-memory ordering (a store after the guard never sees a later retile). No game, no device lock.
    enable_language(OBJCXX)
    add_executable(anyps5_metal_read_guard_tests tests/TestMain.cpp tests/test_read_guard.mm device/MetalReadGuard.cpp)
    target_include_directories(anyps5_metal_read_guard_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/device)
    target_compile_options(anyps5_metal_read_guard_tests PRIVATE -Wall -Wextra -Werror $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    target_link_libraries(anyps5_metal_read_guard_tests PRIVATE "-framework Metal" "-framework Foundation")
    add_test(NAME metal_read_guard_tests COMMAND anyps5_metal_read_guard_tests)

    # GX-BIND-CACHE: binding-signature key builder, bounded cache, verify comparison and stats line
    # (core/BindCache.hpp), headless.
    add_executable(anyps5_metal_bind_cache_tests tests/TestMain.cpp tests/test_bind_cache.cpp)
    target_include_directories(anyps5_metal_bind_cache_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(anyps5_metal_bind_cache_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_bind_cache_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_bind_cache_tests COMMAND anyps5_metal_bind_cache_tests)

    # PAR-STEP2..4: the run-ahead slot ring, the variant payload builder and the prep identity match, headless.
    add_executable(anyps5_metal_draw_ahead_tests tests/TestMain.cpp tests/test_draw_ahead.cpp)
    target_include_directories(anyps5_metal_draw_ahead_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Draw)
    target_link_libraries(anyps5_metal_draw_ahead_tests PRIVATE anyps5_metal_core)
    target_compile_options(anyps5_metal_draw_ahead_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME metal_draw_ahead_tests COMMAND anyps5_metal_draw_ahead_tests)
    # PAR-STEP2: consume-time validation cost (Driver::validateVariant on the warm path) and the slot hand-off, timed
    # with the linked driver over a fake runtime (tests/driver_runtime_*_fake.cpp). Prints a table; never loads the game.
    add_executable(anyps5_metal_validate_bench tests/bench_validate_variant.cpp tests/driver_runtime_libc_fake.cpp tests/driver_runtime_bench_fake.cpp
        ${ANYPS5_RUNTIME_ROOT}/platform/common/status.cpp ${ANYPS5_RUNTIME_ROOT}/platform/macos/memory_macos.cpp)
    anyps5_metal_driver_options(anyps5_metal_validate_bench)
    target_include_directories(anyps5_metal_validate_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/driver/src/Driver/Draw)
    target_link_libraries(anyps5_metal_validate_bench PRIVATE anyps5_metal_driver)
    set_source_files_properties(tests/bench_validate_variant.cpp tests/driver_runtime_bench_fake.cpp TARGET_DIRECTORY anyps5_metal_validate_bench PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
    add_test(NAME metal_validate_bench COMMAND anyps5_metal_validate_bench)
endif()

# Device probe (Apple): GuestMemoryMap wraps a run of back-to-back mappings (several host VM regions) with one
# NoCopy buffer (boot b31); this checks Metal accepts that and that GPU reads and writes reach every region.
if(APPLE)
    enable_language(OBJCXX)
    add_executable(anyps5_metal_probe_nocopy_multiregion tests/probe_nocopy_multiregion.mm)
    target_compile_options(anyps5_metal_probe_nocopy_multiregion PRIVATE -fobjc-arc -Wall -Wextra -Werror)
    target_link_libraries(anyps5_metal_probe_nocopy_multiregion PRIVATE "-framework Metal" "-framework Foundation")
    enable_testing()
    add_test(NAME metal_nocopy_multiregion COMMAND anyps5_metal_probe_nocopy_multiregion)
endif()
