// Faster Objects FO4 scanner: engine model E. For a load order, what happens to each cell's precombines:
//   INTACT     the precombine data the game ends up with still matches the plugins
//   AUGMENTED  intact, but plugins added drawable refs the precombines do not hold
//   STALE      still used by the engine, but a plugin changed combined refs or bases afterwards (or a later copy put an
//              older build back over a rebuild)
//   WIPED      the engine drops the data at load (refs go to 3D)
//   MISSING    no precombines, and eligible statics exist
// Ghidra-verified sequence (OG 1.10.163, ClearPreCalcedData 0x1403BCFC0, wipe lambda 0x14011EDC0, InvalidatesPreCalcDataForCell
// 0x140401940, TESWorldSpace::LoadCell): every full CELL copy resets both dates and reloads PCMB/VISI/XCRI, recreating the
// combined-refs extra (a copy without XCRI leaves the extra as it is); the wipe check runs per plugin record against the
// current state; exteriors reload every copy at LoadCell, so a later copy can undo a wipe; interior master temp refs are
// checked once against the final state and never undone; a winning CELL from a non-master with preCombineDate 0 wipes at
// the final check.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "World.h"

#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fobj::scan {

enum class CellClass : u8 { None, Intact, Augmented, Stale, Wiped, Missing, Count };
std::string_view Name(CellClass c) noexcept;  // "WIPED", the census spelling

enum class WipeRule : u8 { Ref, Land, EspCell, Drop };
std::string_view Name(WipeRule r) noexcept;
enum class WipeStage : u8 { Startup, Load, Final };
std::string_view Name(WipeStage s) noexcept;

struct WipeEvent {
    WipeRule rule{};
    WipeStage stage{};
    u16 file = 0;
    u16 date = 0;
    u32 ref = 0;
};
struct UndoneWipe {
    WipeRule rule{};
    WipeStage stage{};
    u16 file = 0;
    u16 byFile = 0;
};

// RefSwapEdit: a later plugin gave a combined ref another material swap (XMSP). SwapEdit: a later plugin changed what a material
// swap the build used substitutes (the MSWP record). Both leave shapes and collision as they were.
enum class StaleKind : u8 {
    CellMoved, BaseSwapped, Position, Rotation, DataPresence, Scale, Deleted, InitiallyDisabled, EnableParent,
    BaseModelEdit, BaseMaterialEdit, OverwrittenRebuild, RefSwapEdit, SwapEdit, Count
};
std::string_view Name(StaleKind k) noexcept;
using StaleMask = u32;
inline constexpr StaleMask Bit(StaleKind k) noexcept { return StaleMask{1} << static_cast<int>(k); }

struct FileCount {
    u16 file = 0;
    u32 count = 0;
};
struct SigCount {
    u32 sig = 0;
    u32 count = 0;
};
struct StaleExample {
    u32 ref = 0;
    u16 who = 0;
    StaleMask kinds = 0;
};
struct OverwriteInfo {
    u16 rebuiltBy = 0, restoredBy = 0, restoredBuildOf = 0;
    u16 rebuiltPcmb = 0, restoredPcmb = 0;
    u32 rebuildMeshes = 0, rebuildRefs = 0, restoredMeshes = 0, restoredRefs = 0, meshKeysShared = 0;
    u32 rebuilderRefOverrides = 0, rebuilderVisibleRefChanges = 0;
};

// The class of one cell, why, and which plugins did it. Plain data.
struct CellReport {
    u32 cell = 0;           // engine form id
    CellClass cls = CellClass::None;
    bool interior = false;
    bool hasGrid = false;
    i32 gridX = 0, gridY = 0;
    u32 world = 0;
    std::string edid, region, location;
    bool vanillaOrigin = false;
    u16 origin = 0, winner = 0;
    std::vector<u16> overriddenBy, partialOverrides;
    std::vector<UndoneWipe> undoneWipes;  // the first 4
    u32 undoneCount = 0;
    u16 finalPcmb = 0, finalVisi = 0, visi = 0, pcmb = 0;
    bool unguarded = false;         // precombined with preCombineDate 0: immune to every wipe
    bool previsOffByCopy = false;   // a copy without VISI turned previs off for this cell
    bool unreliable = false;        // a record of this cell could not be read: never planned
    u32 guardianBlocked = 0;
    // Wiped
    u8 rules = 0;                   // bit per WipeRule
    std::vector<u16> by;            // sorted by name
    std::array<u32, 4> eventCounts{};
    u32 refs3d = 0, meshesLost = 0;
    bool previsLost = false;
    std::vector<WipeEvent> events;  // the first 5
    i32 lostFile = -1;              // the file whose XCRI copy was lost: what a restore plan reads
    // Intact, augmented, stale
    u32 combinedRefs = 0, meshes = 0;
    i32 xcriFile = -1, builtBy = -1;
    std::vector<std::pair<StaleKind, u32>> staleKinds;
    u32 staleRefs = 0, orphanRefs = 0;
    std::vector<FileCount> staleBy;
    std::vector<StaleExample> staleExamples;
    std::vector<SigCount> added;
    u32 addedTotal = 0;
    std::vector<FileCount> addedBy;
    std::optional<OverwriteInfo> overwrite;
    // Missing
    u32 eligibleRefs = 0;
    std::vector<FileCount> eligibleBy;
};

struct ClassifyOptions {
    bool guardian = false;          // PrecombineAndPrevisGuardian present: the reference branch of the wipe is blocked
    bool allStaleExamples = false;  // keep every stale ref in staleExamples, not only 4
};

struct ClassifyResult {
    std::vector<CellReport> cells;  // every class except None, sorted by cell id
    std::array<u32, static_cast<std::size_t>(CellClass::Count)> totals{};
    u64 refs3d = 0;
};

ClassifyResult ClassifyWorld(const World& world, const ClassifyOptions& options);

// What the XCRI builder could see: the file and its masters, transitively. Indexed by file.
std::vector<u8> BuilderSet(const World& world, u32 file);
// The earliest copy's file that carries the same precombine build as `file`'s last copy.
u32 BuildOrigin(const World& world, std::span<const u32> copies, u32 file);
// What changed between two versions of a ref that a build could notice; position 5 cm, rotation 0.03 degrees, scale 1e-4.
StaleMask RefDiff(const RefRec& a, const RefRec& b) noexcept;
// A material swap the ref's chain uses (as the plan writer picks it: its XMSP, else its base's MODS; a static collection's part
// bases' MODS too) whose winning MSWP record substitutes other materials than the version the builder (`bset`) could see.
// `who`: the plugin of that record.
bool SwapEditedSince(const World& world, const RefRec& ref, const std::vector<u8>& bset, i32* who) noexcept;
// Does one copy's build still fit the plugins? The test Intactish runs for a live build, for any copy (a wiped cell's lost
// one): every ref of the copy against what its builder could see, plus each ref's base. Plain data, needs the whole world.
struct XcriDrift {
    bool found = false;    // `file` has a copy of the cell with XCRI
    u32 refs = 0;          // distinct refs of the copy
    u32 changed = 0;       // refs a later plugin changed
    u32 orphans = 0;       // refs no plugin holds a record of
    StaleMask kinds = 0;
    u32 firstRef = 0;      // the first changed ref, for the log
    i32 firstBy = -1;      // the plugin that changed it
    u16 pcmb = 0, visi = 0;  // the last PCMB and VISI up to this copy
    // Refs of the copy that `workshopRefs` holds: the workshop rule leaves them out now (a later plugin's recipe made them scrappable
    // near a workshop), so the Creation Kit would bake the cell without them.
    u32 workshop = 0;
};
// `workshopRefs` (sorted form ids, umbra WorkshopRuleRefs; nullptr: not counted) fills XcriDrift::workshop.
XcriDrift CheckXcriDrift(const World& world, u32 cell, u32 file, const std::vector<u32>* workshopRefs = nullptr);
// A short text for logs: "WIPED by UltraExteriorLighting.esp (ESPCELL): 573 refs to 3D".
std::string ReasonText(const CellReport& report, const std::vector<std::string>& fileNames);
// "2023-08-22" from a PCMB / VISI / VCI1 date (bits 0-4 day, 5-8 month, 9-15 year since 2000); "0" for 0.
std::string DateText(u16 date);

}  // namespace fobj::scan
