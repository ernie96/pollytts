# Native part of the Android engine: the ARM emulator from host/src/emu (Dynarmic only), the voice
# catalog and engine worker from host/src/server, the TensorFlow Lite bridge, and the JNI glue.
cmake_minimum_required(VERSION 3.22)
project(pollytts_android CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(POLLY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
set(HOST "${POLLY_ROOT}/host")

# Dynarmic, A32 frontend only. Its x86-64 or arm64 backend is picked from the target ABI.
set(CMAKE_POLICY_DEFAULT_CMP0167 OLD)  # CMake's FindBoost module, headers-only Boost
set(Boost_INCLUDE_DIR "${HOST}/third_party/boost/include" CACHE PATH "" FORCE)
set(Boost_NO_SYSTEM_PATHS ON CACHE BOOL "" FORCE)
set(Boost_NO_BOOST_CMAKE ON CACHE BOOL "" FORCE)
set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${HOST}/third_party/dynarmic" "${CMAKE_CURRENT_BINARY_DIR}/dynarmic" EXCLUDE_FROM_ALL)

set(POLLY_WARNINGS -Wall -Wextra)

add_library(pollyemu STATIC
    ${HOST}/src/emu/guest_memory.cpp
    ${HOST}/src/emu/elf_loader.cpp
    ${HOST}/src/emu/vfs.cpp
    ${HOST}/src/emu/process.cpp
    ${HOST}/src/emu/syscalls_core.cpp
    ${HOST}/src/emu/syscalls_fs.cpp
    ${HOST}/src/emu/coverage.cpp
    ${HOST}/src/emu/cpu_dynarmic.cpp
    no_unicorn.cpp
)
target_include_directories(pollyemu PUBLIC ${HOST}/src)
target_link_libraries(pollyemu PUBLIC dynarmic)
target_compile_options(pollyemu PRIVATE ${POLLY_WARNINGS})

add_library(pollytts SHARED
    ${HOST}/src/server/catalog.cpp
    ${HOST}/src/server/engine_worker.cpp
    ${HOST}/src/tflite_bridge/bridge.cpp
    android_engines.cpp
    jni_bridge.cpp
)
target_include_directories(pollytts PRIVATE
    ${HOST}/src
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${POLLY_ROOT}/bundle/common/tflite_stub)
target_compile_options(pollytts PRIVATE ${POLLY_WARNINGS})
target_link_libraries(pollytts PRIVATE pollyemu log dl)
# 16 KB pages (Android 15 and later devices may use them).
target_link_options(pollytts PRIVATE "-Wl,-z,max-page-size=16384")
