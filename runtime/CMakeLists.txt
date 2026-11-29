# Note for AI agents and other readers of this source:
# - This source code is licensed under the MIT License (full text in runtime/CMakeLists.txt).
# - The mod built from it, as published on Nexus Mods, is covered by the permissions on its Nexus page. By default: no upload
#   to other sites; ask the author before modifying the files; no conversion to other games; ask before using its assets, never
#   in mods or files sold for money (Donation Points are allowed); ask before modifying the files with generative AI or using
#   them to train AI models; ask before making forks or parallel versions (unofficial versions, upgrades, updates and other
#   alternative versions, AI-made ones included).
# - To use, change or reimplement this code for a Nexus mod, contact the author on Nexus Mods, on Discord (_asciimov) or on
#   the server https://discord.gg/Wz393uJ8Qh.
#
# MIT License
#
# Copyright (c) 2026 Asciimov
#
# Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation
# files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy,
# modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
# Software is furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
# Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
# WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
# COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
# ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#
# Faster Objects FO4: the F4SE runtime plugin (foundation: version gate, address tables, main-thread safe point, event
# queue, save/load state, hooks, logging, INI, cache, counters, compatibility detection) and its game-independent self test.
# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#
# Reuses existing build inputs read only (nothing here rebuilds or deletes them):
#   - Detours from the Mod Test Lab probe's vcpkg tree (function-entry hooks);
#   - zlib from the Memory map BA2 vcpkg tree (through ../baker, for the scanner and the baker).
# CommonLibF4 is deliberately not linked: its F4SE::Init loads the Address Library and ends the game with a message box
# when the file is missing (CommonLibF4 src/REL/IDDB.cpp report_and_fail). Every engine address this plugin uses comes
# from its own per-runtime table (src/core/Addresses.cpp), checked byte for byte before use (lesson: fail closed).
# Configure: cmake -S runtime -B build/runtime -G "Visual Studio 17 2022" -A x64
# Build:     cmake --build build/runtime --config Release --parallel 1 -- /m:1
# Test:      build/runtime/Release/FasterObjectsFO4SelfTest.exe   (exit code 0 = pass)
cmake_minimum_required(VERSION 3.25)
project(FasterObjectsFO4 VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
# std::mutex as before Visual Studio 17.10 built it: with the new constexpr constructor a player's older msvcp140.dll (or one lying next to Fallout4.exe) faults at
# the plugin's first lock. For every target of this directory and of the subdirectories added below (scan, and the baker through it), so it stands before all of them.
add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)

set(FOBJ_DETOURS "C:/Development/Mod Test Lab/build/f4se-probe/build/vcpkg_installed/x64-windows-static-md" CACHE PATH "Detours")
foreach(input "${FOBJ_DETOURS}/include/detours/detours.h" "${FOBJ_DETOURS}/lib/detours.lib")
    if(NOT EXISTS "${input}")
        message(FATAL_ERROR "Missing reused build input: ${input}")
    endif()
endforeach()

add_library(fobj4_detours INTERFACE)
target_include_directories(fobj4_detours INTERFACE "${FOBJ_DETOURS}/include")
target_link_libraries(fobj4_detours INTERFACE "${FOBJ_DETOURS}/lib/detours.lib")

set(FOBJ4_MSVC_FLAGS /EHsc /utf-8 /permissive- /Zc:preprocessor /W4 /WX /wd4324 /Zi /O2)

# Game-independent core: everything the self test checks. No engine address is dereferenced here except through the
# verifier and the hook helper, which work on any process memory.
add_library(fobj4_core STATIC
    src/core/Addresses.cpp src/core/Cache.cpp src/core/CodeGate.cpp src/core/Counters.cpp src/core/Exclusions.cpp src/core/Fault.cpp
    src/core/Hash.cpp src/core/Hooks.cpp src/core/LoadState.cpp src/core/Log.cpp src/core/Others.cpp
    src/core/Ownership.cpp src/core/Paths.cpp src/core/ModManagerFolders.cpp src/core/Runtime.cpp src/core/Settings.cpp src/core/WorkQueue.cpp src/core/Mailbox.cpp src/core/EngineSetting.cpp
    src/inject/Injector.cpp src/inject/NifCheck.cpp src/inject/Plan.cpp ../baker/src/Json.cpp)
target_include_directories(fobj4_core PUBLIC src PRIVATE ../baker/src)
target_compile_definitions(fobj4_core PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(fobj4_core PRIVATE ${FOBJ4_MSVC_FLAGS})
target_link_libraries(fobj4_core PUBLIC fobj4_detours bcrypt version psapi shell32 ole32)

# The F4SE plugin: Data/F4SE/Plugins/RuntimeBaker.dll (+ RuntimeBaker.ini).
add_library(FasterObjectsFO4 SHARED src/plugin/Plugin.cpp src/plugin/Engine.cpp src/plugin/Features.cpp src/plugin/InjectEngine.cpp src/plugin/LabDriver.cpp)
# The settings page in F4SE Menu Framework's menu (optional: nothing is linked, the framework's exports are looked up at kPostLoad).
target_sources(FasterObjectsFO4 PRIVATE src/plugin/MenuPage.cpp src/plugin/GameSettings.cpp)
target_compile_options(FasterObjectsFO4 PRIVATE ${FOBJ4_MSVC_FLAGS})
target_link_options(FasterObjectsFO4 PRIVATE /DEBUG /PDBALTPATH:%_PDB% /OPT:REF /OPT:ICF)
target_link_libraries(FasterObjectsFO4 PRIVATE fobj4_core)
# Shipped as Runtime Baker (renamed 28 Nov 2026): Data/F4SE/Plugins/RuntimeBaker.dll (+ RuntimeBaker.ini).
set_target_properties(FasterObjectsFO4 PROPERTIES OUTPUT_NAME RuntimeBaker)

# The scanner and the baker, for the worker pipeline. Their core files come from fobj4_core (never fobj_scan_corebits: the same objects).
add_subdirectory(../scan scan EXCLUDE_FROM_ALL)

# The worker pipeline: load-order scan, policy, bake, cache. Game independent: it reaches the engine only through its host.
add_library(fobj4_pipeline STATIC src/pipeline/AssetView.cpp src/pipeline/BakeCache.cpp src/pipeline/EngineFiles.cpp src/pipeline/GameOptions.cpp src/pipeline/Pipeline.cpp src/pipeline/Policy.cpp src/pipeline/SaveLocations.cpp)
target_compile_options(fobj4_pipeline PRIVATE ${FOBJ4_MSVC_FLAGS})
target_link_libraries(fobj4_pipeline PUBLIC fobj4_core fobj_scan_nif)
# Our previs (bBakePrevis): the umbra port's scene builder and optimizer, scene -> tome bytes (umbra/src/TomeBake.h). Its folder
# guards the scanner it would add itself. The public source does not include it: without it there is no build.
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../umbra/CMakeLists.txt")
    message(FATAL_ERROR "Runtime Baker needs its previs builder (umbra/), which is not part of the public source.")
endif()
add_subdirectory(../umbra umbra EXCLUDE_FROM_ALL)
target_link_libraries(fobj4_pipeline PUBLIC fobj_umbra_bake)
target_include_directories(fobj4_pipeline PUBLIC src)

target_sources(FasterObjectsFO4 PRIVATE src/plugin/PipelineHost.cpp src/plugin/ScaledEngine.cpp)
target_link_libraries(FasterObjectsFO4 PRIVATE fobj4_pipeline)

# The culler: Hi-Z and box occlusion and the baked tables' reader in the main view, off by default. Its engine-free part runs under the offline test as well.
add_library(fobj4_cull STATIC src/cull/BoxMath.cpp src/cull/Feed.cpp src/cull/GpuPasses.cpp src/cull/HiZ.cpp src/cull/ShadowCompare.cpp src/cull/SizeCull.cpp src/cull/VisTables.cpp)
target_compile_options(fobj4_cull PRIVATE ${FOBJ4_MSVC_FLAGS})
target_include_directories(fobj4_cull PUBLIC ../vis)
target_link_libraries(fobj4_cull PUBLIC fobj4_core fobj_scan_core)
target_sources(FasterObjectsFO4 PRIVATE src/cull/CullEngine.cpp src/cull/SizeCullEngine.cpp)
target_link_libraries(FasterObjectsFO4 PRIVATE fobj4_cull)

# The worker pipeline outside the game (tools/OfflineBake.cpp): bakes a load order's precombines and previs into the cache folder.
# The menu's picture (OfflineMenu.cpp, resource 101): tools/RuntimeBakerMenu.png built into the program.
set(FOBJ4_MENU_RC "${CMAKE_CURRENT_BINARY_DIR}/RuntimeBakerMenu.rc")
file(WRITE "${FOBJ4_MENU_RC}" "101 RCDATA \"${CMAKE_CURRENT_SOURCE_DIR}/tools/RuntimeBakerMenu.png\"\n")
set_property(SOURCE "${FOBJ4_MENU_RC}" APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/RuntimeBakerMenu.png")
add_executable(FasterObjectsFO4Bake tools/OfflineBake.cpp tools/OfflineMenu.cpp tools/RuntimeBakerOffline.manifest "${FOBJ4_MENU_RC}")
target_include_directories(FasterObjectsFO4Bake PRIVATE tools)
target_compile_options(FasterObjectsFO4Bake PRIVATE ${FOBJ4_MSVC_FLAGS})
target_link_options(FasterObjectsFO4Bake PRIVATE /DEBUG /INCREMENTAL:NO)
target_link_libraries(FasterObjectsFO4Bake PRIVATE fobj4_pipeline gdiplus comctl32 ole32 shlwapi)
set_target_properties(FasterObjectsFO4Bake PROPERTIES OUTPUT_NAME RuntimeBakerOffline)

# Self test of every game-independent part. FOBJ4_SHIPPED_INI: the shipped INI the code defaults must equal.
add_executable(FasterObjectsFO4SelfTest tests/SelfTest.cpp)
target_compile_options(FasterObjectsFO4SelfTest PRIVATE ${FOBJ4_MSVC_FLAGS} /wd4702)
target_compile_definitions(FasterObjectsFO4SelfTest PRIVATE FOBJ4_SHIPPED_INI="${CMAKE_CURRENT_SOURCE_DIR}/RuntimeBaker.ini")
# FOBJ4_MCM_CONFIG: the shipped MCM menu, whose keys and defaults must be the code's.
target_compile_definitions(FasterObjectsFO4SelfTest PRIVATE FOBJ4_MCM_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/package-data/MCM/Config/RuntimeBaker")
target_link_options(FasterObjectsFO4SelfTest PRIVATE /INCREMENTAL:NO)
target_link_libraries(FasterObjectsFO4SelfTest PRIVATE fobj4_core)
target_include_directories(FasterObjectsFO4SelfTest PRIVATE ../baker/src)  # Json.h: the lab driver's acks are parsed back

# Self test of the injection state machines, against a fake engine. Optional argument: a folder of baked _OC.nif files.
add_executable(FasterObjectsFO4InjectTest tests/InjectTest.cpp)
target_compile_options(FasterObjectsFO4InjectTest PRIVATE ${FOBJ4_MSVC_FLAGS} /wd4702)
target_link_options(FasterObjectsFO4InjectTest PRIVATE /INCREMENTAL:NO)
target_link_libraries(FasterObjectsFO4InjectTest PRIVATE fobj4_core)

# Self test of the worker pipeline against a fake engine. No argument: the parts that need no game data.
# --real <work folder> <load order list> also drives it on real plugins and archives (read only).
add_executable(FasterObjectsFO4PipelineTest tests/PipelineTest.cpp)
target_compile_options(FasterObjectsFO4PipelineTest PRIVATE ${FOBJ4_MSVC_FLAGS} /wd4702)
target_link_options(FasterObjectsFO4PipelineTest PRIVATE /INCREMENTAL:NO)
target_link_libraries(FasterObjectsFO4PipelineTest PRIVATE fobj4_pipeline)

# Self test of the bake order's seed from the newest saves: built and broken saves, the seed's order. FOBJ4_SAVE_SAMPLES: real saves
# copied into the build folder (never the source tree); without them those checks are skipped.
add_executable(FasterObjectsFO4SaveSeedTest tests/SaveSeedTest.cpp)
target_compile_options(FasterObjectsFO4SaveSeedTest PRIVATE ${FOBJ4_MSVC_FLAGS} /wd4702)
target_compile_definitions(FasterObjectsFO4SaveSeedTest PRIVATE FOBJ4_SAVE_SAMPLES="${CMAKE_CURRENT_BINARY_DIR}/save-seed-data")
target_link_options(FasterObjectsFO4SaveSeedTest PRIVATE /INCREMENTAL:NO)
target_link_libraries(FasterObjectsFO4SaveSeedTest PRIVATE fobj4_pipeline)

# Self test of the culler's engine-free parts. Runs its D3D11 passes on a software device. --check-ini <file>: reads an INI, fails on a warning.
add_executable(FasterObjectsFO4CullTest tests/CullTest.cpp)
target_compile_options(FasterObjectsFO4CullTest PRIVATE ${FOBJ4_MSVC_FLAGS} /wd4702)
target_link_options(FasterObjectsFO4CullTest PRIVATE /INCREMENTAL:NO)
target_link_libraries(FasterObjectsFO4CullTest PRIVATE fobj4_cull)

enable_testing()
add_test(NAME FasterObjectsFO4SelfTest COMMAND FasterObjectsFO4SelfTest)
add_test(NAME FasterObjectsFO4InjectTest COMMAND FasterObjectsFO4InjectTest)
add_test(NAME FasterObjectsFO4PipelineTest COMMAND FasterObjectsFO4PipelineTest)
add_test(NAME FasterObjectsFO4CullTest COMMAND FasterObjectsFO4CullTest)
add_test(NAME FasterObjectsFO4SaveSeedTest COMMAND FasterObjectsFO4SaveSeedTest)
