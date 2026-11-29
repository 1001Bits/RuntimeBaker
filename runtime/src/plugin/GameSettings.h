// Faster Objects FO4: the game's own INI settings that decide whether there is anything for us to do, read from the engine's Setting
// objects (core/EngineSetting.h) once every INI is in: Fallout4.ini, Fallout4Prefs.ini, Fallout4Custom.ini and each plugin's own INI,
// which is how Scrap Everything's and Spring Cleaning's INI options turn precombines (bUseCombinedObjects=0) and previs
// (bUsePreCulledObjects=0) off for the whole game. Main thread, at kGameDataReady or later.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <optional>
#include <string_view>

namespace fobj::game_settings {

// The value of a bool setting by its full key ("bUseCombinedObjects:General"), or nothing when it cannot be found in the executable.
std::optional<bool> Bool(std::string_view name) noexcept;
// Sets a bool setting by its full key, as the INI line would have; true when it now holds the value. Main thread, before any cell loads.
bool SetBool(std::string_view name, bool value) noexcept;

}  // namespace fobj::game_settings
