// Faster Objects FO4: paths. Every path is a std::filesystem::path built from wide strings and shown as UTF-8; nothing
// goes through the ANSI code page (lesson: Skyrim code review "one accented path letter broke all cells", report 1.13).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace fobj {

std::string Utf8(std::wstring_view text);
std::string Utf8(const std::filesystem::path& path);  // never path::string(), which throws outside the code page
std::wstring Wide(std::string_view utf8);
std::string Lower(std::string_view ascii);  // ASCII lower case (plugin and file names compare this way)
std::wstring Lower(std::wstring_view text);  // locale-independent (CharLowerBuffW on a copy)

// Known folders through SHGetKnownFolderPath (handles OneDrive-redirected Documents and non-ANSI user names).
std::filesystem::path DocumentsFolder();
std::filesystem::path LocalAppDataFolder();

// Documents\My Games\<saveFolder>\F4SE: where F4SE and its plugins keep logs. saveFolder: F4SE's GetSaveFolderName
// (0.7.1+) or "Fallout4".
std::filesystem::path F4seLogFolder(std::wstring_view saveFolder);

// The cache root, by [Cache] iCacheLocation (lesson usvfs-copy-crash: the cache never lives under Data, where MO2's usvfs crashed
// a copy and hid files written during play):
//   0 (the default) "Runtime Baker Cache" in the game's folder, next to Fallout4.exe or Fallout4VR.exe and outside Data: on the
//     archives' disk rather than a small system drive. When it cannot be created or written: %LOCALAPPDATA%\RuntimeBaker.
//   1 %LOCALAPPDATA%\RuntimeBaker, nothing else.
//   2 the absolute folder in sCacheFolder, nothing else (empty: as 0, a menu's "Custom folder" with no folder typed yet).
// In Fallout 4 VR (the host is Fallout4VR.exe 1.2.72) the local app data folder is RuntimeBakerVR: its Data, masters and sessions are a
// different game's, and one cache's session sweep must not evict the other game's. Its game folder is its own already.
enum class CacheLocation : int { BesideGame = 0, LocalAppData = 1, Custom = 2 };
inline constexpr std::wstring_view kBesideGameCacheFolder = L"Runtime Baker Cache";
struct CacheRootPlan {
    std::vector<std::filesystem::path> candidates;  // tried in this order: the first that can be created and written is the root
    std::error_code error;                          // set: nothing to try (a custom folder that is relative or under Data, no folders known)
    std::string detail;                             // why, when error is set
    std::string note;                               // a choice that was read another way (a custom location without a folder)
};
// Pure (no file is touched): the folders for one choice. dataFolder: the game's Data (its parent is the game's folder); localAppData:
// %LOCALAPPDATA%. Either may be empty when unknown.
CacheRootPlan PlanCacheRoot(int location, std::wstring_view customFolder, bool vr, const std::filesystem::path& dataFolder,
                            const std::filesystem::path& localAppData);
struct CacheRootResult {
    std::filesystem::path path;
    std::error_code error;    // set: no usable folder; cache features hold for the session
    std::string detail;
    std::string note;         // the plan's note, and the first folder's failure when a later one is used
};
// This process's cache root. The first folder found for a choice is the session's: later calls for the same choice only create and
// probe that folder again (the plugin resolves it in several places, and a passing failure must not split the cache between two).
CacheRootResult ResolveCacheRoot(int location, std::wstring_view customFolder);
// The same for a game that is not this process (the offline tool, and the plugin's pipeline options): its VR-ness picks the local app
// data folder's name, its Data folder's parent is the game's folder, and the cache may not lie under its Data.
CacheRootResult ResolveCacheRoot(int location, std::wstring_view customFolder, bool vr, const std::filesystem::path& dataFolder);
// The cache folder's name under %LOCALAPPDATA%: RuntimeBaker, or RuntimeBakerVR for the VR game.
std::wstring_view CacheFolderName(bool vr) noexcept;

// True when `path` lies under `folder` (both made absolute and compared case-insensitively, component by component).
bool IsUnder(const std::filesystem::path& path, const std::filesystem::path& folder);
// The game's Data folder next to the host executable (writes there are refused, lesson usvfs-copy-crash).
std::filesystem::path GameDataFolder();

// Proves a folder accepts a new file: creates, writes, renames and deletes a probe file (an unwritable Data folder threw
// at data load in Skyrim, code review report 1.13; here the answer is an error code).
std::error_code ProbeWritable(const std::filesystem::path& folder);

}  // namespace fobj
