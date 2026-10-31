cmake_minimum_required(VERSION 3.20)
project(recomp LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- capstone -----------------------------------------------------------------
# CAPSTONE_ROOT: prefix with include/capstone/capstone.h and lib/libcapstone.*
# (e.g. the pip "capstone" wheel, or Homebrew /opt/homebrew/opt/capstone).
# Otherwise capstone 5.0.6 is fetched and built statically with only x86.
set(CAPSTONE_ROOT "" CACHE PATH "Prebuilt capstone prefix")
if(CAPSTONE_ROOT)
  find_library(CAPSTONE_LIB NAMES capstone PATHS ${CAPSTONE_ROOT}/lib NO_DEFAULT_PATH REQUIRED)
  add_library(capstone_dep INTERFACE)
  target_include_directories(capstone_dep INTERFACE ${CAPSTONE_ROOT}/include)
  target_link_libraries(capstone_dep INTERFACE ${CAPSTONE_LIB})
  # Wheels ship libcapstone.so without its SONAME alias (libcapstone.so.5);
  # stage a private copy carrying both names and point the build rpath at it.
  set(_capdir ${CMAKE_BINARY_DIR}/capstone-lib)
  file(MAKE_DIRECTORY ${_capdir})
  get_filename_component(_capname ${CAPSTONE_LIB} NAME)
  file(COPY_FILE ${CAPSTONE_LIB} ${_capdir}/${_capname} ONLY_IF_DIFFERENT)
  if(NOT APPLE)
    file(COPY_FILE ${CAPSTONE_LIB} ${_capdir}/libcapstone.so.5 ONLY_IF_DIFFERENT)
  endif()
  set(CMAKE_BUILD_RPATH ${_capdir})
else()
  include(FetchContent)
  set(CAPSTONE_ARCHITECTURE_DEFAULT OFF CACHE BOOL "" FORCE)
  set(CAPSTONE_X86_SUPPORT ON CACHE BOOL "" FORCE)
  set(CAPSTONE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(CAPSTONE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(CAPSTONE_BUILD_CSTOOL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(capstone URL https://github.com/capstone-engine/capstone/archive/refs/tags/5.0.6.tar.gz)
  FetchContent_MakeAvailable(capstone)
  add_library(capstone_dep INTERFACE)
  # capstone 5.0.x: "capstone" is an OBJECT library; link the static archive target.
  target_link_libraries(capstone_dep INTERFACE capstone_static)
  target_include_directories(capstone_dep INTERFACE ${capstone_SOURCE_DIR}/include)
endif()

add_library(recomp_core STATIC src/Elf.cpp src/ImportResolver.cpp src/ImageLoader.cpp src/Launcher.cpp src/Disasm.cpp src/Cfg.cpp src/LiftC.cpp src/LiftSimd.cpp src/LiftString.cpp src/LiftX87.cpp src/LiftSys.cpp)
target_include_directories(recomp_core PUBLIC src runtime ${PROJECT_SOURCE_DIR}/../shared)
target_link_libraries(recomp_core PUBLIC capstone_dep)
target_compile_options(recomp_core PRIVATE -Wall -Wextra)

add_executable(recompc src/main.cpp)
target_link_libraries(recompc PRIVATE recomp_core)

# Real-package launch staging inspector. It intentionally reports unresolved
# imports and stops before any original x86-64 bytes could execute.
add_executable(recomp_launch_inspect tools/launch_inspect.cpp)
target_link_libraries(recomp_launch_inspect PRIVATE recomp_core recomp_rt)

add_library(recomp_rt STATIC runtime/recomp_rt.c runtime/recomp_simd.c runtime/recomp_x87.c)
target_include_directories(recomp_rt PUBLIC runtime ${PROJECT_SOURCE_DIR}/../shared)
# 16-byte __atomic_compare_exchange_n (RC-MEM-SPLITLOCK CAS path): gcc calls __atomic_compare_exchange_16
# from libatomic; clang/AppleClang inline it. Link libatomic only when the probe needs it.
include(CheckCSourceCompiles)
set(_cas16_src "int main(void){ static __uint128_t v; __uint128_t e = 0; return !__atomic_compare_exchange_n(&v, &e, (__uint128_t)1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }")
check_c_source_compiles("${_cas16_src}" RECOMP_CAS16_NATIVE)
if(NOT RECOMP_CAS16_NATIVE)
  set(CMAKE_REQUIRED_LIBRARIES atomic)
  check_c_source_compiles("${_cas16_src}" RECOMP_CAS16_LIBATOMIC)
  unset(CMAKE_REQUIRED_LIBRARIES)
  if(RECOMP_CAS16_LIBATOMIC)
    target_link_libraries(recomp_rt PUBLIC atomic)
  endif()
endif()

# Native PRX -> AOT guest crossing.  The bridge intentionally lives in its own target: applications
# that already provide runtime/prx/common/src/support.cpp can link it without pulling the whole PRX
# tree into the recompiler runtime.  The final executable supplies rt::guest::SetBridge.
add_library(recomp_guest_bridge STATIC runtime/recomp_guest_bridge.cpp)
target_include_directories(recomp_guest_bridge PUBLIC
  runtime ${PROJECT_SOURCE_DIR}/../shared
  ${PROJECT_SOURCE_DIR}/../runtime/prx/common/include)
target_link_libraries(recomp_guest_bridge PUBLIC recomp_rt)

# Launcher bootstrap: recomp_launch_install_runtime_hooks() = guest bridge + recomp_exception_hook =
# rt::kernel::exceptions::Hook(). libkernel's GuestExceptions.cpp comes from the runtime/prx build of
# the final executable (not compiled here, so it is never linked twice).
add_library(recomp_launch STATIC runtime/recomp_launch.cpp)
target_include_directories(recomp_launch PUBLIC ${PROJECT_SOURCE_DIR}/../runtime
  ${PROJECT_SOURCE_DIR}/../runtime/prx/libc/include)
target_link_libraries(recomp_launch PUBLIC recomp_guest_bridge)

# --- tests ----------------------------------------------------------------------
# Differential tests: the x86-64 guest is built with a cross compiler
# (X86_CC, default "zig cc -target x86_64-linux-musl"), the oracle runs on
# QEMU_X86_64 when available, else golden outputs in tests/golden are used.
enable_testing()
set(X86_CC "${CMAKE_CURRENT_SOURCE_DIR}/tools/zigcc;-target;x86_64-linux-musl" CACHE STRING "x86-64 cross C compiler command")
set(QEMU_X86_64 "" CACHE FILEPATH "qemu-x86_64 for the oracle (optional)")
add_subdirectory(tests)
