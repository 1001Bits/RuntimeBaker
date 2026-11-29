// Faster Objects FO4: the engine side of the foundation: address checks, the main-thread safe point, event sinks and
// the save/load phases.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Addresses.h"
#include "core/LoadState.h"
#include "core/Runtime.h"
#include "core/Settings.h"
#include "core/WorkQueue.h"

#include <cstdint>

namespace fobj::engine {

struct Context {
    Runtime runtime{Runtime::Unsupported};
    std::uintptr_t base{0};
    Settings settings{};
    // The game's folder under Documents\My Games (saves, INI files): F4SE's GetSaveFolderName on NG/AE, Fallout4 on OG, Fallout4VR.
    std::wstring myGamesFolder;
};

// Plugin load: checks every table entry against the running game and logs each result. False when the safe point's
// entries do not match (then nothing is installed; every feature needs the safe point).
bool Init(const Context& context);
// kPostPostLoad (every plugin has loaded and installed its load-time hooks): the safe point hook, chained if needed.
bool InstallSafePoint();
// kGameDataReady: cell attach/detach and workshop placed/destroyed/moved sinks (each only if its entry matched).
void RegisterSinks();
// F4SE messages (main thread).
void OnPreLoadGame();
void OnPostLoadGame(bool success);
void OnNewGame();

LoadState& Load();
WorkQueue& Work();
EventQueue& Events();
bool SafePointInstalled() noexcept;
// The address table as checked at load (feature code asks before it hooks or calls anything).
bool AddressOk(Addr addr) noexcept;
std::uintptr_t AddressOf(Addr addr) noexcept;
const Context& CurrentContext() noexcept;

}  // namespace fobj::engine
