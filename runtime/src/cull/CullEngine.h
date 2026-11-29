// Faster Objects FO4: the culler's game side: the hooks, the seat, the two cullers of this build, previs off everywhere, and the previs feed (iFeedMode: the
// chunk table's answer handed to previs's own lists, with previs on). All off by default:
// with iCullMode=0 and bForcePrevisOff=0 no hook is installed and nothing here runs beyond two checks per safe point. OG 1.10.163 only: the
// addresses are mapped for no other runtime, so there the settings are logged and have no effect.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Settings.h"
#include "core/WorkQueue.h"
#include "cull/Culler.h"

#include <string_view>

namespace fobj::cull {

// Plugs a culler in for an iCullMode (1 and 2 are this build's own; 3 is the baked tables' when sVisTableFolder is set and nothing else took it). Before kPostPostLoad;
// the culler is never destroyed.
void RegisterCuller(int mode, ICuller* culler) noexcept;

// kPostLoad: which of it was asked for. otherCuller: a plugin that owns visibility, by name, empty for none.
void Configure(const Settings& settings, std::string_view otherCuller);
// kPostLoad: size culling ([SizeCull], SizeCullEngine.h), which shares the culler's hooks. otherSizeCuller: a plugin that culls grass or culls by size, empty for none.
void ConfigureSizeCull(const Settings& settings, std::string_view otherSizeCuller);
// kPostPostLoad: the hooks of what is on (the culler's, then size culling's).
void InstallHooks();
// Main thread, at the safe point: one engine event (plain data).
void OnEvent(const EngineEvent& event) noexcept;
// Main thread, once per safe point: previs off, the chunk table.
void OnFrame() noexcept;
// Main thread, at load start: forget the session.
void Reset() noexcept;

}  // namespace fobj::cull
