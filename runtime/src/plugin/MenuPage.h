// Faster Objects FO4: the Runtime Baker page in F4SE Menu Framework's menu (optional, Nexus 105090; OG, NG and AE, no VR build).
// At kPostLoad the page Runtime Baker/Settings is added when F4SEMenuFramework.dll is loaded and exports every function the page
// uses; otherwise nothing happens (one log line). It shows the settings the MCM menu shows (package-data/MCM/Config/RuntimeBaker)
// and keeps the player's choices in the same file, Data\MCM\Settings\RuntimeBaker.ini, so either menu sees the other's. They apply
// at the next launch (Settings.h, the menus' file).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Settings.h"

#include <string>

namespace fobj::menu_page {

// kPostLoad, main thread, once. inEffect: this session's settings (RuntimeBaker.ini with the menus' file over it).
void Register(const Settings& inEffect) noexcept;

}  // namespace fobj::menu_page
