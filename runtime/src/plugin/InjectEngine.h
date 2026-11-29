// Faster Objects FO4: the game side of the injection: the hooks that stop a wipe, serve our files and see reference changes,
// and the engine calls behind inject::IEngine. Every address comes from the verified table; whatever is unmapped or differs
// turns off what needs it (fail closed). Ghidra evidence: session notes inject-notes\ghidra (og1-og6, ng, ae191, ae221, ae240).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Settings.h"
#include "inject/Injector.h"

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace fobj::inject_engine {

inject::IEngine& Engine();
// Session reset: no tome counts as handed to the engine until it is asked for again (a cached vanilla tome then never passes for ours).
void ForgetServedTomes() noexcept;
// The table the hooks read. Published tables are never freed.
void SetPlans(const inject::PlanTable* table) noexcept;
// Features' record of the attached cells (attach and detach events, the load's included; main thread), for IEngine::AttachedCells.
void SetAttachedCells(const std::unordered_set<std::uint32_t>* cells) noexcept;
// kGameDataReady: from here the tome ids of the table (engine code) are made, for this table and every later one. Never earlier: at
// kPostLoad and kPostPostLoad the game has not started.
void ReadyVisIds() noexcept;
// kPostPostLoad: hooks of the features that are on.
void InstallHooks(const Settings& settings);
// Main thread, data loaded: our files enter the engine's file directory, served by a loose location on the cache folder.
void RegisterPlanFiles(const inject::PlanTable& table, const Settings& settings);
// The same in pieces, for a table that arrives during play: registers from where the cursor stands until the budget is spent. True
// when nothing is left (or registering failed, which turns serving off and leaves the engine's files in place). A name the
// directory already holds from an earlier table is skipped.
struct RegisterCursor {
    std::size_t plan{0}, file{0}, vis{0};
};
// Both tome hooks are in (bBakePrevis, bServeBakedFiles, the game version maps them): tomes of ours can be served.
bool TomesServable() noexcept;
// This game version's attached-art data layout was read (IEngine::ReadLoadedKeys / SetKeyArtHidden work): a settlement's added keys
// can be hidden again when their row does not go through.
bool AttachedArtReadable() noexcept;
// Main thread, safe point: a cell's runtime-created references (form id FFxxxxxx: a settlement's player-built objects), as plain
// data. False when the cell is not there, its reference lock stays taken, or this game version's layout is not checked.
// materialSwap / objectMods: its ExtraMaterialSwap's form (0 = none) and whether it carries object mods, both only with swapRead
// (false where this game version's extra-data layout is not verified: such an object must not be baked).
struct CreatedRef {
    std::uint32_t ref{0}, base{0};
    float position[3]{};
    float rotation[3]{};
    float scale{1.0f};
    bool disabled{false};
    std::uint32_t materialSwap{0};
    bool objectMods{false};
    bool swapRead{false};
};
bool CreatedRefsOf(std::uint32_t cell, std::vector<CreatedRef>& out) noexcept;
// A reference's material swap and object mods can be read on this game version (the layout is verified in Ghidra).
bool SwapsReadable() noexcept;
bool RegisterPlanFilesSome(const inject::PlanTable& table, const Settings& settings, RegisterCursor& cursor, double budgetMs);
// The change hooks only report while the game runs (closed during a load, when the engine itself moves and enables refs).
void SetChangeHooksOpen(bool open) noexcept;
// Main thread: the cell a reference stands in (its parentCell); 0 for no reference, or none.
std::uint32_t ParentCellOf(std::uint32_t form) noexcept;
// The cell of a reference that is combined there or named in a plan; 0 otherwise.
std::uint32_t CombinedCellOf(std::uint32_t form) noexcept;

}  // namespace fobj::inject_engine
