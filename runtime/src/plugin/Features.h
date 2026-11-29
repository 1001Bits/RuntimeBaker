// Faster Objects FO4: the cell features: repair wiped cells, rebuild missing ones, runtime changes, more object types (all off
// by default). Settlements stay a stub. The logic lives in src/inject (game independent); this file wires it to the safe point.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Ownership.h"
#include "core/Settings.h"
#include "core/WorkQueue.h"
#include "inject/Plan.h"

#include <memory>
#include <vector>

namespace fobj::features {

// kPostLoad: which features were asked for, and whether another combiner owns precombines. Reads the plans of sInjectCells.
void Configure(const Settings& settings, bool otherOwnsPrecombines, std::string_view otherOwner);
// kPostPostLoad: the engine hooks of the features that are on (before the game loads any plugin file).
void InstallHooks();
// kGameDataReady (main thread): the baked files become known to the engine's file directory.
void OnDataReady();
// The interface for whoever classifies cells (the load-order scanner): replaces the plans for the rest of the session. Main
// thread. Cells already handled keep their state; new rows act from their next attach. Ignored while another combiner owns cells.
void PublishPlans(std::vector<inject::CellPlan> plans);
// The same for a table the worker already built, with its files already registered: nothing but pointers changes hands here.
void PublishTable(std::shared_ptr<const inject::PlanTable> table);

// Main thread, at the safe point: one engine event (plain data).
void OnEvent(const EngineEvent& event) noexcept;
// Main thread, when injection opens after a load (LoadState Active).
void OnInjectionOpened() noexcept;
// Main thread, in the session reset: the cells whose attach events the reset swallowed (a load that started off the main thread).
// When injection opens, those still attached are handed to the pipeline host as attached.
void NoteLoadAttached(std::vector<std::uint32_t> cells) noexcept;
// Main thread, once per safe point, before the work queue drains.
void OnFrame() noexcept;
// Main thread, at load start: forget every session record without touching engine objects.
void Reset() noexcept;
// F4SE's load-start message: the background worker holds from here, even when the reset waits for a safe point.
void OnLoadStarting() noexcept;
// True when a cell feature may touch `cell` now (feature on, not faulted, injection open, cell owned by us).
bool MayTouchCell(std::uint32_t cell) noexcept;
// bSettlements is on and everything it needs is (Configure checked it).
bool SettlementsOn() noexcept;

CellOwners& Owners();

}  // namespace fobj::features
