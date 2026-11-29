# Faster Objects FO4 load-order scanner and bake planner: reads the active plugins with a streaming reader, classifies
# every cell with engine model E (intact / wiped / stale / augmented / missing) and writes fobj_bake plans.
# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#
# Game independent: nothing here touches an engine object, so the runtime can call it from a worker thread.
# Reuses read only: runtime/src/core (Hash, Paths, Cache), baker/src (Ba2, Nif, Json, plan loader for the self test) and
# zlib from the Memory map BA2 vcpkg tree. Nothing here rebuilds or deletes another build.
# Configure: cmake -S scan -B build/scan -G "Visual Studio 17 2022" -A x64
# Build:     cmake --build build/scan --config Release --parallel 2 -- /m:2
# Test:      build/scan/Release/ScanSelfTest.exe   (exit code 0 = pass)
cmake_minimum_required(VERSION 3.25)
project(FasterObjectsScan VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")

# fobj_baker_core (Ba2, Nif, Json, LoadPlan) and fobj_zlib; only what the targets below use gets built.
add_subdirectory(../baker baker EXCLUDE_FROM_ALL)

set(FOBJ_SCAN_FLAGS /EHsc /utf-8 /permissive- /Zc:preprocessor /W4 /WX /wd4324 /Zi /O2)
set(FOBJ_RUNTIME_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../runtime/src")

# The few game-independent runtime core files the scanner uses. The runtime itself links fobj_scan_core against its own
# fobj4_core, which holds the same objects, and must not link this target.
add_library(fobj_scan_corebits STATIC
    "${FOBJ_RUNTIME_SRC}/core/Cache.cpp" "${FOBJ_RUNTIME_SRC}/core/Hash.cpp" "${FOBJ_RUNTIME_SRC}/core/Paths.cpp"
    "${FOBJ_RUNTIME_SRC}/core/Runtime.cpp")
target_include_directories(fobj_scan_corebits PUBLIC "${FOBJ_RUNTIME_SRC}")
# _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR (here and on fobj_scan_core): these libraries also run inside the game process, where an
# older msvcp140.dll may already be loaded; std::mutex must then use its old, non-constexpr constructor. PUBLIC, so the tools
# and tests are built the same way; the runtime, which adds this folder and defines it too, only names it twice.
target_compile_definitions(fobj_scan_corebits PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
    _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
target_compile_options(fobj_scan_corebits PRIVATE ${FOBJ_SCAN_FLAGS})
target_link_libraries(fobj_scan_corebits PUBLIC bcrypt version shell32 ole32)

# Plugin reader, world index, model E, key model, plan writer, scan cache. Depends on zlib and the core headers only.
add_library(fobj_scan_core STATIC
    src/PluginReader.cpp src/LoadOrder.cpp src/World.cpp src/Classify.cpp src/KeyModel.cpp src/PlanWriter.cpp
    src/ScanCache.cpp src/Scan.cpp src/ReportJson.cpp src/AssetDrift.cpp)
target_include_directories(fobj_scan_core PUBLIC src "${FOBJ_RUNTIME_SRC}")
target_compile_definitions(fobj_scan_core PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
    _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
target_compile_options(fobj_scan_core PRIVATE ${FOBJ_SCAN_FLAGS})
target_link_libraries(fobj_scan_core PUBLIC fobj_zlib)

# NIF bounds for the key model, read from the same archives the baker uses.
add_library(fobj_scan_nif STATIC src/NifBounds.cpp)
target_compile_options(fobj_scan_nif PRIVATE ${FOBJ_SCAN_FLAGS})
target_link_libraries(fobj_scan_nif PUBLIC fobj_scan_core fobj_baker_core)

add_executable(fobj_scan src/ScanMain.cpp src/ModelCheck.cpp)
target_compile_options(fobj_scan PRIVATE ${FOBJ_SCAN_FLAGS})
target_link_options(fobj_scan PRIVATE /DEBUG)
target_link_libraries(fobj_scan PRIVATE fobj_scan_nif fobj_scan_corebits psapi)

# Self test with synthetic plugins; no game data needed. Links the baker core to check plans with its own loader, and the NIF
# bounds reader for its depth limit (a loose synthetic model, no archive).
add_executable(ScanSelfTest tests/ScanSelfTest.cpp)
target_compile_options(ScanSelfTest PRIVATE ${FOBJ_SCAN_FLAGS})
target_link_options(ScanSelfTest PRIVATE /INCREMENTAL:NO)
target_link_libraries(ScanSelfTest PRIVATE fobj_scan_nif fobj_scan_core fobj_baker_core fobj_scan_corebits)

enable_testing()
add_test(NAME ScanSelfTest COMMAND ScanSelfTest)
