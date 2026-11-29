// Faster Objects FO4: the pipeline's options for one game, from the INI's settings. The plugin (PipelineHost) and the offline tool
// (tools/OfflineBake.cpp, FasterObjectsFO4Bake.exe) both build them here, so one load order gives one session key and a session the
// tool baked is the one the game finds ("nothing new").
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Runtime.h"
#include "core/Settings.h"
#include "pipeline/Pipeline.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace fobj::pipeline {

struct GameSetup {
    Runtime runtime{Runtime::Unsupported};
    std::filesystem::path dataRoot;      // <game>\Data, as the game sees it (a mod manager's virtual Data is the same path)
    std::filesystem::path localAppData;  // %LOCALAPPDATA%: plugins.txt is under its Fallout4 or Fallout4VR folder
    bool tomesServable{false};           // the game version maps both previs file hooks (BSVisDB Request and Demand by name)
    bool guardian{false};                // PrecombineAndPrevisGuardian is installed: the scan reads the wipe rules as it changes them
};
struct GameOptions {
    Options options;
    std::string error;  // the cache folder cannot be used: no options
};
GameOptions OptionsForGame(const Settings& settings, const GameSetup& game);

// The runtime's address table maps our previs file hooks (what the offline tool takes as the game's tomesServable; the plugin also
// needs them to verify and go in, or it bakes another session).
bool TomesMapped(Runtime runtime) noexcept;

// The game whose Data folder this is: --game's word (og, ng, ae, ae191, ae221, ae240, vr), else the version of the executable next to
// Data (Fallout4VR.exe when Data holds Fallout4_VR.esm, else Fallout4.exe). "ae" alone takes the exact build from the executable,
// 1.11.240 when it cannot be read. Unsupported: neither said which.
Runtime GameOf(std::string_view word, const std::filesystem::path& dataRoot);
// A word of --game, or nothing for a word it does not know.
std::optional<Runtime> RuntimeWord(std::string_view word) noexcept;

}  // namespace fobj::pipeline
