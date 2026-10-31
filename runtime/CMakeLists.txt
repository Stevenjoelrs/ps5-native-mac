# Runtime platform layer + unit tests. On the Mac: cmake -S . -B build-mac -G Ninja && ninja -C build-mac && ctest --test-dir build-mac
# In the Linux sandbox use tools/build_and_test.sh (sanitizer builds + macOS cross build).
cmake_minimum_required(VERSION 3.20)
project(ps5_native_runtime CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

add_library(rt_platform STATIC
    platform/common/status.cpp
    platform/common/locks.cpp
    platform/common/shared_memory.cpp
    platform/common/audio_stream.cpp)
if(APPLE)
    if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64" AND NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
        message(FATAL_ERROR "The runtime targets macOS arm64 only (no Rosetta, the no-run-time-translation rule)")
    endif()
    target_sources(rt_platform PRIVATE
        platform/macos/memory_macos.cpp
        platform/macos/sync_macos.cpp
        platform/macos/thread_macos.cpp
        platform/macos/time_macos.cpp
        platform/macos/audio_macos.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(rt_platform PRIVATE
        platform/linux/memory_linux.cpp
        platform/linux/sync_linux.cpp
        platform/linux/thread_linux.cpp
        platform/linux/time_linux.cpp
        platform/linux/audio_linux.cpp)
else()
    message(FATAL_ERROR "Unsupported host: ${CMAKE_SYSTEM_NAME}")
endif()
target_include_directories(rt_platform PUBLIC platform/include bridge/include ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
target_compile_options(rt_platform PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror)
find_package(Threads REQUIRED)
target_link_libraries(rt_platform PUBLIC Threads::Threads)

include(CTest)
if(BUILD_TESTING)
    add_executable(platform_tests
        tests/main.cpp tests/test_memory.cpp tests/test_shared_memory.cpp tests/test_sync.cpp tests/test_thread_time.cpp)
    target_link_libraries(platform_tests PRIVATE rt_platform)
    target_compile_options(platform_tests PRIVATE -Wall -Wextra -Werror)
    add_test(NAME platform_tests COMMAND platform_tests)
    set_tests_properties(platform_tests PROPERTIES TIMEOUT 120)

    add_executable(guest_context_layout_c tests/test_guest_context.c)
    target_include_directories(guest_context_layout_c PRIVATE bridge/include ${CMAKE_CURRENT_SOURCE_DIR}/../shared)
    add_test(NAME guest_context_layout_c COMMAND guest_context_layout_c)

    # ABI_BRIDGE.md §3/§5 calling-convention rules, checked against the compiler for x86_64-sie-ps5.
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME sysv_ps5_abi_probes
                 COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/abi/check_sysv_ps5.py ${CMAKE_C_COMPILER})
    endif()
endif()
