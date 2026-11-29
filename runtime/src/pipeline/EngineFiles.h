// Faster Objects FO4: the engine's load order, as plain data. Reads memory and calls nothing, so the self test can run it on a fake.
// The engine's own walk (TESDataHandler::ForEachCompiledFileInLoadOrder, Ghidra OG 0x140120C80): the file list at +0xFB0, {value,
// next} nodes, filtered to compiled files; the arrays at +0xFC0 (full, count at +0xFD0) and +0xFD8 (light, count at +0xFE8) fix the
// slots (TESDataHandler::GetCompiledFileForFormID 0x14011AE30). TESFile: name +0x70, index +0x370 and +0x372 (AddCompiledFile
// 0x1401158C0). NG 1.10.984 and AE 1.11.191 show the same offsets in AddCompiledFile and CompileFiles, and so do AE 1.11.221 and
// 1.11.240 in AddCompiledFile and TESFile::SetCompileIndex (+0x370; dumps build\notes-backup-20261115\versions-port\ghidra a221-p3,
// a240-p2/p3, 18 Nov). VR 1.2.72 differs (a count at +0xFC0, an inline array at +0xFC8, no light files): its table leaves the data
// handler's site unmapped, so VR always takes plugins.txt. And it is all checked here:
// the list and the arrays must agree, the first file is Fallout4.esm, every index is its position. Anything off: empty, and the
// worker builds the order from plugins.txt.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "LoadOrder.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace fobj::pipeline {

struct EngineFile {
    std::string name;
    std::uint8_t compileIndex{0};
    std::uint16_t lightIndex{0};
    bool light{false};
};

inline constexpr std::ptrdiff_t kHandlerFiles = 0xFB0, kHandlerFull = 0xFC0, kHandlerFullCount = 0xFD0, kHandlerLight = 0xFD8, kHandlerLightCount = 0xFE8;
inline constexpr std::size_t kHandlerSize = 0x1020;
inline constexpr std::ptrdiff_t kFileName = 0x70, kFileCompileIndex = 0x370, kFileLightIndex = 0x372;
inline constexpr std::size_t kFileSize = 0x3C0;

// The files in load order, read at `handler`. Empty with `why` when anything does not fit. Any thread; the data must be loaded.
std::vector<EngineFile> ReadEngineFiles(std::uintptr_t handler, std::string* why) noexcept;

// The agreement check on plain data. False with `why`.
bool CheckFileOrder(std::span<const EngineFile> walk, std::span<const std::string> full, std::span<const std::string> light, std::string* why);

}  // namespace fobj::pipeline
