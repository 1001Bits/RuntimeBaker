// Faster Objects FO4 scanner: the scan cache. One extract file per plugin, keyed by name, size, modification time and a
// head + tail CRC, so a changed load order reparses only the plugins that changed; one result file per load order, so a
// second launch of the same load order reads a small file and parses nothing (lesson: stable keys, no rework per launch).
// Every file is written through a temp file and a rename, carries a schema version and a CRC, and is simply ignored and
// rebuilt when anything is off. Nothing is written under the game's Data folder (lesson usvfs-copy-crash).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "Classify.h"
#include "Records.h"
#include "Scan.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace fobj::scan {

// Bump when a record layout or what the reader keeps changes. 2: a compressed record whose stream ends before its declared size
// is a bad record (it used to be read, with the bytes an earlier record left behind as its tail). 3: refbits::kXactOpen. 4: WorldRec::dataFlags.
// 5: a collection's placements enter BaseRec::geom in canonical form (PluginReader CanonicalPlacement): a plugin that saves a SCOL
// again with the same placements no longer makes the builds that use it stale.
inline constexpr u32 kExtractSchema = 5;
// Bump when the classification rules or the result layout change. 2: a ref's XMSP and an edited MSWP record make a build stale.
inline constexpr u32 kResultSchema = 2;
// A rule change that leaves both layouts alone: kRuleVersion in Scan.h, which is part of the extract name and the result key.

std::filesystem::path ExtractPath(const std::filesystem::path& folder, const PluginIdentity& id);
std::filesystem::path ResultPath(const std::filesystem::path& folder, const std::string& key);

bool SaveExtract(const std::filesystem::path& file, const PluginIdentity& id, const PluginExtract& extract,
                 std::span<const RefRec> refs, std::string* error) noexcept;
// Appends the references to `refs`. False (with a reason) when the file is missing, stale or damaged.
bool LoadExtract(const std::filesystem::path& file, const PluginIdentity& id, PluginExtract& extract, std::vector<RefRec>& refs,
                 std::string* why) noexcept;
// Removes older extracts of this plugin name; never touches anything else.
void RemoveOtherExtracts(const std::filesystem::path& folder, const std::filesystem::path& keep, const PluginIdentity& id) noexcept;

bool SaveResult(const std::filesystem::path& file, const ScanResult& result, std::string* error) noexcept;
bool LoadResult(const std::filesystem::path& file, const std::string& key, ScanResult& result, std::string* why) noexcept;
// Keeps the newest `keep` result files.
void SweepResults(const std::filesystem::path& folder, std::size_t keep) noexcept;

}  // namespace fobj::scan
