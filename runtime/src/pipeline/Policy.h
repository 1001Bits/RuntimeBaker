// Faster Objects FO4: which cells the pipeline repairs, and how. Pure: scanner reports and switches in, a verdict with its
// reason out. Everything is off by default and fails closed: a cell with an unreadable record is never planned, and a class
// whose engine path is off stays as the engine left it, with the reason in the log.
//
//   class                     recipe                                  needs
//   wiped, build unchanged    keep the engine's data and art          bRepairWipedCells
//   wiped, build changed      restore: bake the build as it wins now  bRepairWipedCells, bServeBakedFiles
//   wiped or stale, refs now  reshape without them: the CK's workshop bServeBakedFiles
//   workshop-scrappable       rule (a scrap mod's recipes); own 3D
//   stale, stale by overwrite restore                                 bServeBakedFiles
//   missing, mod interior     build: computed keys, our data          bRebuildMissingCells, bServeBakedFiles
//   missing, mod exterior     build, and our tome of its 3x3 block    bClassMissingExteriors, bRebuildMissingCells, bServeBakedFiles,
//                             (vanilla cells in the block included)   bBakePrevis (the game version serves tomes)
//   augmented                 touched: only the keys that gain refs   bMoreObjectTypes, bServeBakedFiles
//   listed in sInjectCells    the class's recipe; a wiped or intact cell is baked when bServeBakedFiles is on
//   replaced mesh             reshape                                 bClassReplacedMeshes, bServeBakedFiles
// Missing exterior: a cell a mod added (not a vanilla master's) with a grid position, eligible statics and no precombines. Its chunks
// are new previs ids, which the engine's own tome of the block does not know; so the row is served only with our tome of the block
// (CellPlan::needsOwnTome: the injector leaves the cell as the mod made it until that tome is in the game), and that tome is baked
// from all cells of the block as they stand, the vanilla ones with their own precombines, as the Creation Kit bakes a block.
// Replaced mesh (scan/AssetDrift.h): a build the engine keeps drawing (intact, augmented, or stale with bClassStale off) whose
// meshes a loose file or a later archive replaced. With bClassReplacedMeshes on, a keep, restore or touched recipe of a selected
// cell whose build uses such a mesh becomes reshape too: the vanilla _physics file holds the old mesh's collision, and a touched
// row would leave the engine's keys drawing the old shapes.
// A restore whose refs moved or changed shape also takes all collision into the _OC files and replaces the _physics file:
// the vanilla merged collision no longer fits (lesson camera-collision-fix: collision must match what is drawn).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "AssetDrift.h"
#include "Classify.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fobj::pipeline {

// Stored in sessions as a byte: a new class goes before Count, never between the others.
enum class RepairClass : std::uint8_t { Wiped, Stale, StaleOverwrite, MissingInterior, Augmented, Listed, Settlement, ReplacedMesh, MissingExterior, Count };
std::string_view Name(RepairClass value) noexcept;

enum class Recipe : std::uint8_t {
    None,      // not repaired; the reason says why
    Keep,      // the engine's data and art stay: no files
    Restore,   // the cell's own build baked from the refs as they win now; the vanilla _physics file still fits
    Reshape,   // Restore, and every ref's collision in the _OC files with an empty _physics file in place of the vanilla one
    Build,     // computed keys, every collision in the _OC files; there is no vanilla data to keep
    Touched,   // only the keys that gain refs are baked; the added refs keep their 3D and only their drawn shapes hide
    Added,     // new keys after the engine's own (a settlement's player-built objects): only they are baked, their refs keep their 3D
};
std::string_view Name(Recipe value) noexcept;

struct PolicyOptions {
    bool wiped{false}, stale{false}, staleOverwrite{false}, missingInteriors{false}, augmented{false};
    bool missingExteriors{false};  // bClassMissingExteriors (also needs `tomes`)
    std::vector<std::uint32_t> listed;  // sInjectCells
    // The engine paths that are on: a recipe that needs one that is off is refused with the switch's name.
    bool keepHooks{false};   // bRepairWipedCells
    bool serveFiles{false};  // bServeBakedFiles
    bool lateInject{false};  // bRebuildMissingCells
    bool twoTier{false};     // bMoreObjectTypes
    bool previsStale{false}; // bClassStalePrevis (with tomes): blocks whose previs-listed objects a plugin changed get a tome
    bool tomes{false};       // bBakePrevis, and the game version serves tomes: a different session (its rows prove previs through our tomes)
    bool replacedMeshes{false};  // bClassReplacedMeshes: builds whose meshes were replaced since are baked again (reshape)
};
// The switches as stable text: part of the session key, so changing one replans.
std::string PolicyText(const PolicyOptions& options);

struct Selection {
    bool selected{false};
    RepairClass cls{RepairClass::Listed};
    std::string reason;  // not selected: why
};
// `report` is the scanner's row of the cell. Never selected when the row is unreliable, listed or not.
Selection Select(const scan::CellReport& report, const PolicyOptions& options);
// A listed cell the scanner has no row for: class NONE, or it is not in this load order.
std::string ListedWithoutReport();

struct Choice {
    Recipe recipe{Recipe::None};
    std::string reason;
};
// `drift` compares the build the recipe would use with the plugins (scan::CheckXcriDrift); unused for computed recipes.
Choice ChooseRecipe(const scan::CellReport& report, RepairClass cls, const scan::XcriDrift& drift, const PolicyOptions& options);
// True when ChooseRecipe wants to see the drift of this report's build.
bool NeedsDrift(const scan::CellReport& report) noexcept;

// bClassReplacedMeshes. A cell Select left out whose build the engine keeps drawing: is it worth the asset check (the caller then
// selects it with SelectReplaced when a model of its build was replaced)? Wiped cells are not: their refs draw their own 3D.
bool DrawsOwnBuild(const scan::CellReport& report) noexcept;
Selection SelectReplaced(const scan::CellReport& report, const PolicyOptions& options);
// A selected cell's recipe that leaves the vanilla art or physics in place (keep, restore, touched) wants the asset check too.
bool KeepsVanillaArt(Recipe recipe) noexcept;
// The recipe once the build's assets are known: unchanged without a replaced model or without the switch; else reshape (a reason
// naming the first replaced model), or the old recipe with a reason when files are not served.
Choice WithReplacedModels(Choice choice, const scan::AssetDrift& assets, const PolicyOptions& options);

}  // namespace fobj::pipeline
