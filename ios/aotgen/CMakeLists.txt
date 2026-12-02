# aotgen only (the ahead-of-time translator), for the macOS build machine in CI. It is the same
# program host/CMakeLists.txt builds, without Unicorn and the Windows programs, so CI needs only
# Dynarmic (with its bundled externals) and Boost headers:
#
#   cmake -S ios/aotgen -B build/aotgen -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/aotgen --target aotgen
cmake_minimum_required(VERSION 3.22)
project(pollytts_aotgen CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(POLLY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(HOST "${POLLY_ROOT}/host")
set(POLLY_DYNARMIC_DIR "${HOST}/third_party/dynarmic" CACHE PATH "Dynarmic source folder")
set(POLLY_BOOST_INCLUDE "${HOST}/third_party/boost/include" CACHE PATH "Folder containing boost/")

set(CMAKE_POLICY_DEFAULT_CMP0167 OLD)  # CMake's FindBoost module, headers-only Boost
set(Boost_INCLUDE_DIR "${POLLY_BOOST_INCLUDE}" CACHE PATH "" FORCE)
set(Boost_NO_SYSTEM_PATHS ON CACHE BOOL "" FORCE)
set(Boost_NO_BOOST_CMAKE ON CACHE BOOL "" FORCE)
set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory("${POLLY_DYNARMIC_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/dynarmic" EXCLUDE_FROM_ALL)

add_executable(aotgen
    ${HOST}/src/aot/aotgen.cpp
    ${HOST}/src/aot/block_ir.cpp
    ${HOST}/src/aot/elf_scan.cpp
    ${HOST}/src/aot/emit_c.cpp
    ${HOST}/src/aot/write_c.cpp
)
target_link_libraries(aotgen PRIVATE dynarmic merry::mcl fmt::fmt)
target_include_directories(aotgen PRIVATE ${HOST}/src)
target_include_directories(aotgen SYSTEM PRIVATE ${POLLY_DYNARMIC_DIR}/src ${POLLY_BOOST_INCLUDE})
if(MSVC)
    target_compile_options(aotgen PRIVATE /W4 /permissive- /utf-8 /external:W0 /bigobj)
    target_compile_definitions(aotgen PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()
