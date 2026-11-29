// Faster Objects FO4 scanner: the streaming plugin reader. Walks one plugin with a small read buffer, seeks over every
// group and record the rules do not need, inflates only what it reads, and never loads a whole file. Paths are wide
// (lesson: one accented letter broke all cells), errors are text, nothing throws past these functions.
// Layouts follow xEdit wbDefinitionsFO4.pas: record header 24 bytes (sig, data size, flags, form id, VCI1 u32, form
// version u16, VCI2 u16), GRUP header 24 bytes (sig, group size with header, label, type, stamp, unknown), compressed
// record = u32 decompressed size + zlib stream, XXXX = u32 size of the next subrecord.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "Records.h"

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace fobj::scan {

// The plugin's TES4 record only. False (with a reason) when the file is missing or not a plugin.
bool ReadPluginHeader(const std::filesystem::path& path, PluginHeader& out, std::string* error) noexcept;

// Size, modification time and the CRC of the first and last 64 KiB. Nothing when the file cannot be read.
std::optional<PluginIdentity> ReadPluginIdentity(const std::filesystem::path& path, std::string_view name) noexcept;

// Reads the plugin into `out`, appending its references to `refs` (ids stay plugin-local, RefRec::file stays 0). False
// with a reason on a structural problem (truncated file, a group that leaves its parent), which fails the scan. A single
// unreadable record only marks its cell (PluginExtract::badCells). `cancel` is polled.
bool ExtractPlugin(const std::filesystem::path& path, PluginExtract& out, std::vector<RefRec>& refs, std::string* error,
                   const std::atomic<bool>* cancel = nullptr) noexcept;

// The census' string rule: everything after the first NUL dropped.
std::string_view ZString(const u8* p, std::size_t n) noexcept;
// Python's str.lower() for Latin-1 text: A-Z and the Latin-1 capitals (plugin strings are read as Latin-1).
std::string Latin1Lower(std::string_view s);
// The text as UTF-8 (each byte is one Latin-1 character).
std::string Latin1ToUtf8(std::string_view s);
// A master name from a TES4 record as a lower-case UTF-8 key: load order names are UTF-8, but the record holds whatever the
// authoring tool's code page wrote.
std::string MasterKey(std::string_view raw);

}  // namespace fobj::scan
