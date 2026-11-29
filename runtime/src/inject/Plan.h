// Faster Objects FO4: what the injection acts on. The interface to whoever classifies cells: the load-order scanner (or the
// lab's explicit list) fills CellPlan rows and hands them to features::PublishPlans; the injection reads them, never the
// other way round. A published table never changes and is never freed in the session, so the hooks on engine threads read
// it without a lock. Everything here is plain data: form ids as the running game sees them (after load order), no pointers.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Counters.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fobj::inject {

// The scanner's verdict (design component 1, model E). The injection only logs and counts it; what it does follows from the
// plan's content and the cell's state when it attaches.
enum class CellClass : std::uint8_t { Unknown, Intact, Wiped, Stale, Augmented, Missing };
std::string_view Name(CellClass value) noexcept;

struct PlanRef {
    std::uint32_t form{0};
    std::uint32_t key{0};
    bool keep3d{false};        // non-STAT tier: keeps its 3D and collision; only its drawn shapes are hidden (bMoreObjectTypes)
    bool hasPlacement{false};  // the plan knows where the bake put it: moved refs are found at verify
    float position[3]{};
    float rotation[3]{};
    // The material swap the bake applied as the ref's own (the winning REFR's XMSP, or the one a settlement snapshot read); 0: none.
    // Verify and the poll compare it with the live ref's. `swapKnown` false: the plan cannot say (rows read from bake manifests).
    std::uint32_t materialSwap{0};
    bool swapKnown{false};
    // Without us the ref would draw its own 3D (a build, an added or keep3d ref, a wiped cell): a swap it gets then shows in the
    // game. The others are 3D-less in a vanilla build as well. Both refuse on a change (owner rule: correct before vanilla).
    bool own3dInGame{false};
};

struct PlanFile {
    std::string name;  // lower case, as on disk: 0000e12e_01b8656e_oc.nif, 0000e12e_physics.nif
    std::uint32_t key{0};
    bool physics{false};
    std::uint64_t size{0};
    std::string disk;  // the file's name in the plan's folder when it is not `name` (pipeline entries name files by position, so a
                       // room key's runtime id never reaches the disk); empty: `name`
    const std::string& DiskName() const noexcept { return disk.empty() ? name : disk; }
};

struct CellPlan {
    std::uint32_t cell{0};
    CellClass cls{CellClass::Unknown};
    std::string plugin;               // TESFile name when the cell is not in Fallout4.esm (the engine's PreCombined\<plugin>\ folder)
    std::string folder;               // meshes\precombined\fobj\<folder>: <cell> or <cell>-<content id>; empty = the engine's art
    std::vector<std::uint32_t> keys;  // XCRI order: the previs id of a chunk follows this order (Previs in Injector.h)
    std::vector<PlanRef> refs;
    std::vector<PlanFile> files;
    std::uint16_t precombineDate{0};  // written when the wipe test would fire on a dateless copy; 0 = any non-zero value
    std::uint16_t visCalcDate{0};     // the last copy with previs data (0 = unknown)
    bool previsIdsMatch{false};       // the bake proved chunk count and order per key equal vanilla's (fobj_bake does not yet)
    // Recipe::Added (a settlement): keys[0, addedFrom) are the engine's own, in its order (some rebuilt with player-built objects
    // added), keys[addedFrom, ...) the new ones. 0: not such a row.
    std::uint32_t addedFrom{0};
    // An exterior row whose keys are all new (Recipe::Build: a mod's cell, or a listed one, without precombines): the engine's own tome of
    // its block knows none of its chunk ids, so the row is used only once our tome of the block is in the game (Injector::EnterActive).
    bool needsOwnTome{false};
    // An exterior cell's place, from its plugin record (worldspace form id, XCLC grid): the engine's index preloads ask by these, before
    // the cell's form can be read at a save load (InjectEngine's preload hooks, d4-settle-diag). Set for settlement rows.
    bool gridKnown{false};
    std::uint32_t worldId{0};
    std::int32_t gridX{0}, gridY{0};
    bool BakedArt() const noexcept { return !files.empty(); }
};

// A tome of ours: the previs of one exterior block (named by its root cell) or one interior, baked from the cells as the pipeline
// left them. The engine asks for Data\Vis\<plugin>\<root & 0xFFFFFF>.uvd (TESObjectCELL::QueueVisibilityData; plugin = the root's
// own file) through BSVisDB::Request / Demand (char const*); our hooks hand those our copy under vis\fobj\<folder>\ instead, so it
// never shadows an archive entry and needs no file in Data.
// The previs date given to a covered cell that had none (VC date: year since 2000 << 9 | month << 5 | day; 14 Nov 2026).
inline constexpr std::uint16_t kOwnVisDate = (26u << 9) | (11u << 5) | 14u;

// A cell of the block that asks for previs under its own id: one we built from nothing (MissingExterior), not the root, not a
// vanilla master's, and without RVIS in any copy of its record (Pipeline's TomeMembers). Without RVIS the engine names the request
// after the cell itself (QueueVisibilityData: +0xE8 stays -1), finds nothing and zeroes its date. Our hooks hand it the root's tome
// under that name, so BSVisDB keeps one copy and AddCellVisibilityData joins the cell under its own id, as vanilla does through RVIS.
struct VisMember {
    std::uint32_t cell{0};
    std::string plugin;  // the cell's own file: the engine's vis\<plugin>\ folder for its request
    bool operator==(const VisMember&) const = default;
};

struct VisPlan {
    std::uint32_t root{0};
    std::string plugin;                // the root cell's own file: the engine's vis\<plugin>\ folder
    std::string folder;                // vis\fobj\<folder> under the cache root: <root>-<content id>
    std::string disk;                  // the tome's name in it
    std::uint64_t size{0};
    std::uint32_t crc{0};
    std::vector<std::uint32_t> cells;  // the cells whose previs it is: the block's cells, or the interior
    std::vector<VisMember> members;    // cells of `cells` served this tome under their own name (never the root)
    bool HasMember(std::uint32_t cell) const noexcept;
};

class PlanTable {
public:
    explicit PlanTable(std::vector<CellPlan> plans, std::vector<VisPlan> vis = {});

    const CellPlan* Find(std::uint32_t cell) const noexcept;
    std::span<const CellPlan> Plans() const noexcept { return plans_; }
    // The path the engine should ask for instead of `enginePath` ("PreCombined\0000E12E_01B8656E_OC.NIF"), or nullptr. Any thread.
    const char* Rewrite(std::string_view enginePath) const noexcept;
    // The same for a tome ("Data\Vis\Fallout4.esm\0002A728.uvd", any case and slashes), or nullptr. `asker`: the cell whose name
    // it is (the root, or a member asking under its own id). Any thread.
    const char* RewriteVis(std::string_view enginePath, std::uint32_t* asker = nullptr) const noexcept;
    std::span<const VisPlan> VisPlans() const noexcept { return vis_; }
    // The tome that holds this cell's previs, or nullptr.
    const VisPlan* FindVis(std::uint32_t cell) const noexcept;
    bool IsPlanRef(std::uint32_t form) const noexcept { return planRefs_.contains(form); }

    // A hook kept this cell's data this session (the engine would have wiped it): a failed verify must then drop it.
    void NoteKept(std::uint32_t cell) const noexcept;
    bool WasKept(std::uint32_t cell) const noexcept;
    void ClearKept() const noexcept;

private:
    std::vector<CellPlan> plans_;
    std::unordered_map<std::uint32_t, std::size_t> byCell_;
    std::unordered_map<std::string, std::string> rewrites_;
    std::vector<VisPlan> vis_;
    struct VisRewrite {
        std::string path;
        std::uint32_t asker{0};
    };
    std::unordered_map<std::string, VisRewrite> visRewrites_;
    std::unordered_map<std::uint32_t, std::size_t> visByCell_;
    std::unordered_set<std::uint32_t> planRefs_;
    std::unique_ptr<std::atomic<bool>[]> kept_;
};

// Names the plan's files go by. The engine asks for EnginePath; the rewrite and the directory registration use a folder of
// our own under meshes\precombined, so nothing of ours shadows a vanilla entry (content-addressed names, section 6 item 22).
std::string EnginePath(const CellPlan& plan, std::string_view file);      // precombined\[<plugin>\]<file>, lower case
std::string RewrittenPath(const CellPlan& plan, std::string_view file);   // PreCombined\FObj\<folder>\<file>
std::string RegisteredName(const CellPlan& plan, std::string_view file);  // meshes\precombined\fobj\<folder>\<file>, lower case
std::filesystem::path PlanFolderPath(const std::filesystem::path& cacheRoot, std::string_view folder);
// A tome's names: what the engine asks for (vis\<plugin>\<root & 0xFFFFFF, %08x>.uvd, lower case, as BSResource::PrepareName
// leaves it), what the hooks hand it (Vis\FObj\<folder>\<disk>), the name registered in the directory (lower case) and the folder.
std::string VisEnginePath(std::string_view plugin, std::uint32_t root);
std::string VisRewrittenPath(const VisPlan& vis);
std::string VisRegisteredName(const VisPlan& vis);
std::filesystem::path VisFolderPath(const std::filesystem::path& cacheRoot, std::string_view folder);

// "0000E12E, 0x1F2A3" -> form ids; bad entries go to `bad`.
std::vector<std::uint32_t> ParseCellList(std::string_view text, std::vector<std::string>* bad);

struct PlanLoad {
    std::optional<CellPlan> plan;
    Refusal refusal{Refusal::Count};  // Count: loaded
    std::string detail;
};
// Reads <cacheRoot>\meshes\precombined\fobj\<cell>[-id]: every *_oc.nif and *_physics.nif is checked (CheckOcNif); manifest\**\*.json
// gives the refs and fobj-plan.json the dates and key order. With serveBakedFiles off, a plan without files (the engine's own
// art is kept). Any file that fails refuses the whole cell. Plain file reads only: any thread, no engine call.
PlanLoad LoadCellPlan(const std::filesystem::path& cacheRoot, std::uint32_t cell, bool serveBakedFiles) noexcept;

// Should a wipe of this cell be stopped? The hooks call this on the thread the engine loads on: plain data only.
struct ExtraFacts {
    bool present{false};
    std::span<const std::uint32_t> keys;
    std::uint32_t mapCount{0};
};
struct KeepVerdict {
    bool keep{false};
    Refusal refusal{Refusal::Count};  // Count: nothing to report (no plan for this cell)
};
KeepVerdict DecideKeep(const CellPlan* plan, const ExtraFacts& extra) noexcept;

}  // namespace fobj::inject
