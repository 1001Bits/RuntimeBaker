// Faster Objects FO4: the engine side of the worker pipeline (src/pipeline). The plain copy of the load order on the main thread
// at kGameDataReady, the hand-over of finished tables at the safe point (through the WorkQueue, within the frame budget), the hold
// during a save load and while the main thread's clock stands still, and the engine's scaled collision at the main menu.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "LoadOrder.h"
#include "core/Settings.h"
#include "inject/Plan.h"

#include <string>
#include <vector>

namespace fobj::pipeline_host {

// Main thread, once the data is loaded: the plugins the engine loaded, in its order, as plain data. Empty with a reason when they cannot be read.
std::vector<scan::PluginEntry> EnginePlugins(std::string* why);

// kPostLoad, before the game reads any plugin: what the last launch learned, when nothing it depends on changed. A wipe at the
// startup stage cannot wait for the worker. Empty otherwise (the worker's table arrives after the data load).
std::shared_ptr<const inject::PlanTable> EarlyPlans(const Settings& settings);
// kGameDataReady, main thread: the plain copy of the load order, then the worker. Nothing of the engine reaches the worker.
void Start(const Settings& settings);
// Main thread, at load start: the worker holds from now on (the reset itself may wait for a safe point).
void OnLoadStarting() noexcept;
// Main thread, a cell attached: the worker bakes the tomes nearest the player first.
void OnCellAttached(std::uint32_t cell) noexcept;
// Main thread, a workshop item placed, moved or scrapped: its cell's settlement snapshot is taken again once the edits settle.
void OnWorkshopEdit(std::uint32_t item, std::uint32_t workshop) noexcept;
// Main thread, every safe point: the clock the worker watches, hold or release, a queued publish, scaled collision at the main menu.
void Tick() noexcept;
// Main thread, at load start: the work queue was emptied; a publish that was in it is queued again when loads are over.
void OnQueueCleared() noexcept;

}  // namespace fobj::pipeline_host
