// Faster Objects FO4 scanner: bake plans for fobj_bake. A policy selects cells (wiped, stale, missing, augmented, or an
// explicit list); each cell's keys come from its own XCRI when restoring, or from eligibility + the key model when there
// is nothing to restore. Plan format: baker/src/Baker.cpp LoadPlan (format "fobj-bake-plan", version 1).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "Classify.h"
#include "KeyModel.h"
#include "World.h"

#include <filesystem>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace fobj::scan {

struct PlanPolicy {
    bool wiped = false, stale = false, missing = false, augmented = false;
    std::vector<u32> cells;  // explicit cell ids (engine ids), whatever their class
    enum class Keys { Auto, Xcri, Computed } keys = Keys::Auto;  // Auto: own XCRI when the cell has one, else computed
    std::size_t maxCellsPerPlan = 64;
};

struct PlanSetup {
    std::vector<std::string> archives;  // load order, later wins
    std::string dataRoot;               // loose Data folder (UTF-8); empty writes null
    std::filesystem::path outFolder;
    std::string filePrefix = "plan";
};

struct PlannedCell {
    u32 cell = 0;
    CellClass cls = CellClass::None;
    bool computed = false;     // keys from the model, not from XCRI
    bool augmentOnly = false;  // only the keys that gain refs
    u32 keys = 0, refs = 0, parts = 0;
    u32 droppedRefs = 0;       // in the XCRI, but a later plugin deleted, disabled, parented or moved them away
    u32 workshopRefs = 0;      // in the XCRI, but the workshop rule leaves them out now (KeyModel::SetWorkshopRefs): own 3D
    u32 emptyKeys = 0;         // keys of the XCRI left without a ref, not written (a key with a file of ours or none)
    u32 skippedRefs = 0;       // no winner, not a REFR, bad placement, or a material swap that is not in the plugins
    std::string skipReasons;   // the skipped refs per reason ("NoDrawableShape 120, key taken 40"), for the log
    u32 unknownSwaps = 0;      // refs left out for a material swap that is not in the plugins (they keep their own 3D)
    std::string refused;       // non-empty: not planned, and why
    int planFile = -1;
};

struct PlanOutcome {
    bool ok = false;
    std::string error;
    std::vector<std::filesystem::path> files;
    std::vector<PlannedCell> cells;
};

// Writes the plans. `reports` sorted by cell id. Never throws.
PlanOutcome WritePlans(const World& world, const std::vector<CellReport>& reports, KeyModel& model, const PlanPolicy& policy,
                       const PlanSetup& setup) noexcept;

// One cell's plan entry as JSON text, without writing anything (the self test and the runtime's single-cell path). Empty
// with out.refused set when the cell is not planned. Never throws.
// A ref whose material swap (its XMSP, or a MODS of its base or of a collection's part) is no MSWP the plugins hold cannot be
// baked as the engine shows it: a ref of the cell's own build (the engine's data names it, so it has no 3D of its own) refuses
// the cell; a ref the plan adds (computed keys) is left out and keeps its own 3D.
std::string PlanCellJson(const World& world, const CellReport* report, u32 cell, KeyModel& model, const PlanPolicy& policy,
                         PlannedCell& out) noexcept;

// A plan entry for references that are not in the plugins: a settlement's player-built objects, as records the caller made
// (fid, cell, base, flags, pos, rot in radians, scale, file, bits with the REFR signature). The eligible ones are grouped under
// computed keys of `cell`; a key in `takenKeys` (the cell's own engine data) is left out, since its file would replace the
// engine's. `forcedKeys` (ref -> key) puts an eligible ref under the key the caller chose, in place of its computed one (a
// settlement's object whose key is taken goes into a key of its own beside it). The caller marks the refs keep3d / noCollision
// (they keep their own 3D). A ref whose material swap is not in the plugins is left out (it keeps its own 3D). Empty with
// out.refused when nothing qualifies. Never throws.
std::string ExtraRefsPlanJson(const World& world, u32 cell, std::span<const RefRec> refs, KeyModel& model, std::span<const u32> takenKeys,
                              PlannedCell& out, const std::unordered_map<u32, u32>* forcedKeys = nullptr) noexcept;

// The parity tools' material path: lower case, forward slashes, anything before "materials\" dropped, "materials/" in front.
std::string MaterialPath(std::string_view raw);
// Escapes for a JSON string literal; input is UTF-8.
std::string JsonText(std::string_view utf8);
// Shortest text that reads back to the same double; "null" for a non-finite value.
std::string JsonNumber(double value);

}  // namespace fobj::scan
