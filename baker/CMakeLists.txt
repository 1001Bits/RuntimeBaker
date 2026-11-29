# Faster Objects baker: an offline Fallout 4 precombine (_OC.nif) baker. Reads source meshes from GNRL BA2 archives,
# groups the shapes of the planned refs into chunks with the Creation Kit rules, and writes one _OC.nif per key with
# non-shared packed geometry (BSPackedCombinedGeomDataExtra, vertex and triangle data inline).
# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#
# Reuses zlib from the Memory map BA2 vcpkg tree read only (nothing here rebuilds or deletes it).
# Configure: cmake -S baker -B build/baker -G "Visual Studio 17 2022" -A x64
# Build:     cmake --build build/baker --config Release --parallel 1 -- /m:1
cmake_minimum_required(VERSION 3.25)
project(FasterObjectsBaker VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

set(FOBJ_ZLIB_ROOT "C:/Development/Memory map BA2/build/vcpkg_installed/x64-windows-static-md" CACHE PATH
    "vcpkg tree with zlib (read only)")
foreach(input "${FOBJ_ZLIB_ROOT}/include/zlib.h" "${FOBJ_ZLIB_ROOT}/lib/zlib.lib")
    if(NOT EXISTS "${input}")
        message(FATAL_ERROR "Missing reused build input: ${input}")
    endif()
endforeach()

add_library(fobj_zlib INTERFACE)
target_include_directories(fobj_zlib INTERFACE "${FOBJ_ZLIB_ROOT}/include")
target_link_libraries(fobj_zlib INTERFACE "${FOBJ_ZLIB_ROOT}/lib/zlib.lib")

set(FOBJ_MSVC_FLAGS /EHsc /utf-8 /permissive- /Zc:preprocessor /W4 /Zi)

add_library(fobj_baker_core STATIC src/Ba2.cpp src/Json.cpp src/Nif.cpp src/NifWriter.cpp src/Baker.cpp src/Geometry.cpp
    src/Material.cpp src/Havok.cpp)
target_include_directories(fobj_baker_core PUBLIC src)
# _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR: this library also runs inside the game process, where an older msvcp140.dll may already
# be loaded; std::mutex must then use its old, non-constexpr constructor. PUBLIC, so everything that links the library is built
# the same way; a project that adds this folder and defines it too (the runtime) only names it twice.
target_compile_definitions(fobj_baker_core PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
    _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
target_compile_options(fobj_baker_core PRIVATE ${FOBJ_MSVC_FLAGS} /O2)
target_link_libraries(fobj_baker_core PUBLIC fobj_zlib)

add_executable(fobj_bake src/BakeMain.cpp)
target_compile_options(fobj_bake PRIVATE ${FOBJ_MSVC_FLAGS} /O2)
target_link_options(fobj_bake PRIVATE /DEBUG)
target_link_libraries(fobj_bake PRIVATE fobj_baker_core)

# Self test: pure logic (JSON, vertex descs, transforms) and a synthetic write -> read round trip; no game data needed.
add_executable(BakerSelfTest tests/BakerSelfTest.cpp)
target_compile_options(BakerSelfTest PRIVATE ${FOBJ_MSVC_FLAGS})
target_link_libraries(BakerSelfTest PRIVATE fobj_baker_core)

enable_testing()
add_test(NAME BakerSelfTest COMMAND BakerSelfTest)
