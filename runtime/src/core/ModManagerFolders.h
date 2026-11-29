// Runtime Baker: the variables sCacheFolder may hold, so one INI line fits every player of a collection: %MO2% (the base folder of the
// Mod Organizer 2 instance that runs the game, which holds its mods, profiles and overwrite folders), %VORTEX% (Vortex's staging folder
// for this game) and any environment variable (%LOCALAPPDATA%, %USERPROFILE%). MO2's instance is found as Faster Archives finds it: the
// ModOrganizer.exe among this process's parents (directly, or through f4se_loader, which may have exited), else every running one, whose
// ModOrganizer.ini manages this game folder. A variable that cannot be resolved makes the folder unusable; the caller then uses local
// app data, never Data.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace fobj::mod_folders {

// A variable's folder, or none with the reason; `how` says where it came from, for the log.
struct Found {
    std::filesystem::path folder;
    std::string how;
};

// Replaces each %NAME% in text: MO2 and VORTEX (any case) through `special`, any other name through `environment` (empty: not set).
// `problem` names the first variable that could not be replaced (the text is then not usable); `how` lists what each one was. A '%'
// without a closing one is kept. Pure: the two lookups are given.
struct Expanded {
    std::wstring text;
    std::string problem;
    std::vector<std::string> how;
};
Expanded Expand(std::wstring_view text, const std::function<Found(std::wstring_view)>& special,
                const std::function<std::wstring(std::wstring_view)>& environment);

// The process's own lookups: %MO2% for the game in gameDir, %VORTEX% from the manifests in dataDir, the environment.
Expanded ExpandHere(std::wstring_view text, const std::filesystem::path& gameDir, const std::filesystem::path& dataDir);

// "stagingPath" of a Vortex deployment manifest (vortex.deployment*.json), JSON string escapes decoded; empty when there is none. Pure.
std::wstring VortexStagingPath(std::string_view json);

// The value of [section] key in a ModOrganizer.ini text, as MO2 writes paths (@ByteArray(...), doubled backslashes) made plain. Pure.
std::wstring Mo2IniPath(std::string_view iniText, std::string_view section, std::string_view key);

}  // namespace fobj::mod_folders
