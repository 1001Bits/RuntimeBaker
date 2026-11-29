// Faster Objects FO4: the injection state machine. Game independent: it talks to the engine through IEngine (the game side is
// src/plugin/InjectEngine.cpp, the self test's side a fake), so everything here runs without the game.
// Lessons: vr-lightdata-crash (every scene change at the safe point on the main thread), gloomreach-ctd (engine callbacks only
// queue plain data: form ids, never pointers or shared pointers), main-thread hitches (bounded work items in the WorkQueue),
// tailor-hold-fix (flags only through the Ownership registry), save-load-crash (a reset touches nothing in the engine).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Counters.h"
#include "core/Exclusions.h"
#include "core/Ownership.h"
#include "core/WorkQueue.h"
#include "inject/Plan.h"

#include <cstdint>
#include <functional>
#include <compare>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fobj::inject {

// What the safe point sees of a cell.
struct CellFacts {
    bool exists{false};
    bool hasLoadedData{false};
    bool attached{false};      // TESObjectCELL state 7 or 8 (attaching, attached)
    bool hasExtra{false};      // ExtraCombinedRefs (0xC5)
    bool artRequested{false};  // loadedData->combinedGeometry is set
    bool artAttached{false};   // loadedData->combinedObjectsAttached, with a request behind it
    std::uint32_t artNodes{0};  // loadedData->preCombined: _OC roots + chunk fade nodes + physics
    std::uint32_t sideSet{0};
    std::uint32_t mapCount{0};  // form -> key rows in the 0xC5 data
    std::uint16_t visCalcDate{0};
};

struct RefFacts {
    bool exists{false};   // the form exists and is a plain REFR
    bool inCell{false};   // parentCell is this cell
    bool disabled{false};
    bool deleted{false};
    float position[3]{};
    float rotation[3]{};
    // Its extra data: the material swap (ExtraMaterialSwap's form, 0 = none) and whether it carries object mods (an object
    // instance or instance data extra). Only with swapRead: false where this game version's layout is not verified.
    bool swapRead{false};
    std::uint32_t materialSwap{0};
    bool objectMods{false};
};

struct DrawnShape {
    std::uintptr_t node{0};
    bool ownsCollision{false};
    // A shape the bake puts in a chunk (baker Baker.cpp `add`: a BSTriShape, BSMeshLODTriShape or BSSubIndexTriShape, not skinned, no
    // controller on it or on a node above it in the reference's model, no billboard node above it). Only those hide: any other keeps
    // drawing from the object's own 3D, since no chunk holds it. False also when the engine cannot tell.
    bool chunkable{true};
};

struct DropOutcome {
    std::uint32_t refsReAdded{0};
};

class IEngine {
public:
    virtual ~IEngine() = default;
    // Reads: true when the question could be asked (addresses usable).
    virtual bool ReadCell(std::uint32_t cell, CellFacts& out) noexcept = 0;
    virtual bool ReadRef(std::uint32_t form, std::uint32_t cell, RefFacts& out) noexcept = 0;
    virtual bool ReadKeys(std::uint32_t cell, std::vector<std::uint32_t>& out) noexcept = 0;
    // The keys whose mesh file the engine attached, from its own table of the cell's request. False when that cannot be told (no request, not attached yet, a layout
    // that does not check out): the caller then knows no more than the node count.
    virtual bool ReadLoadedKeys(std::uint32_t cell, std::vector<std::uint32_t>& out) noexcept = 0;
    // A side-set ref that is disabled or deleted (a saved scrap, or a change before this session's hooks).
    virtual bool HasChangedCombinedRef(std::uint32_t cell) noexcept = 0;
    // Changes (main thread, at the safe point). All refuse off the main thread (AssertSceneThread).
    virtual bool CreateCombinedExtra(std::uint32_t cell, std::span<const std::uint32_t> keys, std::span<const PlanRef> refs) noexcept = 0;
    virtual bool QueueArt(std::uint32_t cell) noexcept = 0;
    virtual bool UnloadLooseRef(std::uint32_t form) noexcept = 0;
    virtual bool DropCell(std::uint32_t cell, DropOutcome& out) noexcept = 0;
    virtual bool WriteVisCalcDate(std::uint32_t cell, std::uint16_t date) noexcept = 0;
    // Two-tier: the drawn leaves of a reference's current 3D (live nodes only). Empty when it has none.
    virtual bool CollectDrawnShapes(std::uint32_t form, std::vector<DrawnShape>& out) noexcept = 0;
    virtual FlagRegistry* Flags() noexcept = 0;
    // Main thread: hides (or shows again) the attached art of these keys of the cell, the root node of each key's file. False
    // when any key's node cannot be found and checked: then nothing may rely on it being hidden.
    virtual bool SetKeyArtHidden(std::uint32_t cell, std::span<const std::uint32_t> keys, bool hidden) noexcept {
        (void)cell;
        (void)keys;
        (void)hidden;
        return false;
    }
    // True when the engine asked for this key's _OC file of the cell this load and got ours (not its cached art).
    virtual bool KeyFileServed(std::uint32_t cell, std::uint32_t key) noexcept {
        (void)cell;
        (void)key;
        return false;
    }
    // True when the engine has asked for the tome of this cell's block and got ours: only then does previs know chunks a row added.
    virtual bool TomeServed(std::uint32_t cell) noexcept {
        (void)cell;
        return false;
    }
    // Main thread: TESObjectCELL::HasPrecomputedVisibilityData, the cell's own tome handle is loaded and holds data (its request was
    // answered, and AttachToWorld joined it to the collection under its id). False when that cannot be told.
    virtual bool PrevisDataIn(std::uint32_t cell) noexcept {
        (void)cell;
        return false;
    }
    // An exterior cell's place: its worldspace's form id and grid (TESObjectCELL::GetDataX/Y). False for an interior, or when it
    // cannot be read.
    virtual bool CellPlace(std::uint32_t cell, std::uint32_t& world, std::int32_t& x, std::int32_t& y) noexcept {
        (void)cell;
        (void)world;
        (void)x;
        (void)y;
        return false;
    }
    // Main thread: the cells attached now (the plugin's record of attach and detach events, the load's included).
    virtual void AttachedCells(std::vector<std::uint32_t>& out) noexcept { out.clear(); }
};

struct InjectOptions {
    bool lateInject{false};    // bRebuildMissingCells: build the 0xC5 data after attach when the cell has none
    bool changes{false};       // bRuntimeChanges
    bool twoTier{false};       // bMoreObjectTypes
    int previsMode{0};         // iPrevisMode
    int artTimeoutFrames{900};
    int maxDropsPerFrame{4};
    int verifyBatch{256};
    // bCheckMaterialSwaps: a plan ref's material swap and object mods are compared at verify (and, with `changes`, polled while the
    // cell is active). A ref whose swap cannot be read refuses its cell.
    bool checkSwaps{true};
    CellOwners* owners{nullptr};  // one owner per cell (checklist 15)
};

enum class CellState : std::uint8_t {
    Idle,        // no run, or the cell is not attached
    Verifying,   // form ids, flags, placement, keys
    Inject,      // build the data and queue the art
    WaitingArt,  // the engine loads and attaches
    HidingLoose,  // late injection: the loose copies go once the art draws
    Active,
    Dropped,     // back to the originals this session (a change); a rebake is due
    Refused,     // the engine's state stays; never retried this session
};
std::string_view Name(CellState state) noexcept;

// Previs (Q4 in the report): the id of a chunk is its position among the fade nodes in loadedData->preCombined, which follows
// the key order of the 0xC5 data and the child order inside each _OC root. So a tome only fits art with the same chunks in the
// same order. Unproven baked art: previs off while the camera is in the cell. `tome`: the published table holds a tome of ours
// for this cell's block (or interior), baked from its art as it is now: proven. Pure.
enum class PrevisAction : std::uint8_t { Leave, RestoreDate, ForceOff };
// The date RestoreDate writes: the plan's, or ours when it had none for the cell our tome is named after and for a member that needs
// our tome (VisPlan::members) (0: nothing to write).
std::uint16_t RestoreDateOf(const CellPlan& plan, const VisPlan* tome) noexcept;

// `suspended`: a cell whose chunks a tome around it counted as occluders went back to its originals this session
// (Injector::SuspendPrevisAround): previs is off there whatever the tome, as at iPrevisMode 2.
PrevisAction DecidePrevis(const CellPlan& plan, int mode, std::uint16_t currentDate, const VisPlan* tome = nullptr, bool suspended = false) noexcept;

// An exterior previs block, named by its root's grid (the multiples of 3; the block is the root and its 8 neighbours).
struct PrevisBlock {
    std::uint32_t world{0};
    std::int32_t x{0}, y{0};
    auto operator<=>(const PrevisBlock&) const = default;
};
// The Creation Kit builds a block's scene from the loaded grid around its root (umbra::BuildOptions::gridRadius): a chunk of a cell
// this far from a root, in x and in y, can be an occluder in that block's tome.
inline constexpr std::int32_t kPrevisSceneRadius = 2;
// The block that holds this cell (umbra::BlockOf). Pure.
PrevisBlock PrevisBlockOf(std::uint32_t world, std::int32_t x, std::int32_t y) noexcept;
// Every block whose scene reads this cell: the roots within kPrevisSceneRadius of it, 1 to 4. Pure.
std::vector<PrevisBlock> PrevisBlocksAround(std::uint32_t world, std::int32_t x, std::int32_t y);

// One plan ref against the live ref. Refusal::Count: fits. With `swaps` also CheckSwap. Pure.
Refusal CheckRef(const PlanRef& plan, const RefFacts& live, bool swaps = true) noexcept;
// The ref's material against the bake's: a swap that cannot be read or that the plan does not know (RefSwapUnknown), object mods
// (RefObjectMods), another swap (RefMaterialChanged). Count: the same. Pure.
Refusal CheckSwap(const PlanRef& plan, const RefFacts& live) noexcept;

// A settlement row's keys go on the cell's ExtraCombinedRefs key array (+0x48) before the engine copies that array into its load
// request (BGSCombinedCellGeometryDB::UpdateRequest, from QueueCombinedObjectArt and from AttachCombinedObjectArt; InjectEngine.cpp
// AppendPlanKeys). `have`: the array now; `knownEngine`: how many keys at its front were the engine's when we first saw it (a cell
// record that stays in memory keeps our tail of an earlier append). Pure.
struct KeyAppend {
    std::uint32_t keep{0};               // cut the array to this many first (our old tail goes)
    std::uint32_t engine{0};             // how many keys at the front are the engine's (to remember when it was not known)
    bool rememberEngine{false};
    std::vector<std::uint32_t> append;   // then add these, in order
};
KeyAppend PlanKeyAppend(const CellPlan* plan, std::span<const std::uint32_t> have, std::optional<std::uint32_t> knownEngine);
// A row with keys beyond the engine's (Recipe::Added: a settlement's player-built objects): its cell must skip the engine's index
// preload (InjectEngine's RequestPreload hook), whose LoadTask takes the index's keys, never the cell's array our keys are appended to.
bool AddsKeys(const CellPlan& plan) noexcept;

// Settlement rows stay, for the whole game session, as the session's first table served them (the plans before the data load). The
// engine keeps a detached cell's combined art (BGSCombinedCellGeometryDB entry) and a block's tome after a trip away, and the chunk
// ids its previs reads count the attached art in key order (RegisterCombinedObjectVisibility): a settlement row or its block's tome
// that changed within the session drew cells with missing walls or exploded triangles after a trip (SS2 city lab, 29 Nov 2026,
// ss6-rb2, ss7-rb4, ss8). Pinned: each first-table settlement row whose block's tome is in that table, every first-table row of the
// cells of those blocks, and those tomes. Pure.
struct SettlementPins {
    std::vector<CellPlan> rows;
    std::vector<VisPlan> tomes;
    std::unordered_set<std::uint32_t> cells;  // every cell of a pinned block
    std::unordered_set<std::uint32_t> roots;  // the pinned tomes' roots
};
SettlementPins PinSettlements(const PlanTable& first);
// A later table under the pins: the pinned cells keep their first rows and the pinned blocks their first tomes; every other row that
// adds keys waits for the next start (its bake is in the session file the worker saves). `held`: those rows. Pure.
std::shared_ptr<const PlanTable> WithPinnedSettlements(const PlanTable& next, const SettlementPins& pins, std::size_t* held = nullptr);

class Injector {
public:
    // Puts a bounded step in the WorkQueue; the queue calls Step(cell, ticket) later at the safe point.
    using Schedule = std::function<void(std::uint32_t cell, std::uint64_t ticket)>;

    Injector(IEngine& engine, InjectOptions options, Schedule schedule);

    void SetPlans(std::shared_ptr<const PlanTable> plans);
    const PlanTable* Plans() const noexcept { return plans_.get(); }

    // Main thread, at the safe point, in event order.
    void OnCellEvent(EventKind kind, std::uint32_t cell) noexcept;
    // A hook or workshop event saw a precombined (or plan) reference change. `cell` 0: the workshop sink did not know it.
    void OnRefChange(EventKind kind, std::uint32_t form, std::uint32_t cell) noexcept;
    // Load finished and settled: runs for plan cells that are already attached.
    void OnInjectionOpened() noexcept;
    // Once per safe point, before the WorkQueue drains: drops (this frame), art polls.
    void OnFrame() noexcept;
    // One bounded piece of work; stale tickets (cell detached, load started) do nothing.
    void Step(std::uint32_t cell, std::uint64_t ticket) noexcept;
    // Load start: forget every run. Touches nothing in the engine.
    void Reset() noexcept;

    CellState StateOf(std::uint32_t cell) const;
    Refusal RefusalOf(std::uint32_t cell) const;

private:
    struct Run {
        std::uint32_t cell{0};
        CellState state{CellState::Idle};
        Refusal refusal{Refusal::Count};
        std::uint64_t ticket{0};
        std::size_t cursor{0};
        int frames{0};
        bool lateInjected{false};
        bool counted{false};  // repaired/rebuilt counted once per session
        // Our chunks draw the row's keep3d objects this attach (EnterActive reached Cull). Otherwise each of those objects draws
        // with its own 3D only, and a change to it needs nothing undone.
        bool ourArt{false};
        // A settlement row that did not go through: our added keys' art hides once it is in (HideAddedArt at each frame), for as long
        // as the cell stays attached (art that loads late must not show a scrapped or moved object).
        bool hidePending{false};
    };
    // What hiding a refused settlement row's added art came to. Failed: the art is in and cannot be hidden, so the cell drops (its
    // chunks would show objects scrapped or moved since).
    enum class Hide : std::uint8_t { Hidden, NotYet, Detached, Failed };

    Run& RunFor(std::uint32_t cell);
    void Start(Run& run);
    void Enqueue(Run& run);
    void Fail(Run& run, Refusal reason, std::string_view detail) noexcept;
    void StepVerify(Run& run, const CellPlan& plan);
    void StepInject(Run& run, const CellPlan& plan);
    void StepHide(Run& run, const CellPlan& plan);
    void PollArt(Run& run, const CellPlan& plan);
    void EnterActive(Run& run, const CellPlan& plan);
    void ApplyPrevis(Run& run, const CellPlan& plan, const CellFacts& facts);
    void Cull(Run& run, const CellPlan& plan);
    Hide HideAddedArt(Run& run, const CellPlan& plan);
    // Hides the added art now or keeps trying (hidePending); a hide that still cannot be done after iArtTimeoutFrames drops the cell
    // (fail closed). `first`: a new attempt (the frame count starts over).
    void HideOrDrop(Run& run, const CellPlan& plan, bool first);
    void PollSwaps();
    void Uncull(const CellPlan& plan);
    void QueueDrop(std::uint32_t cell, bool rebake);
    void DropNow(std::uint32_t cell, bool rebake);
    // The chunks of this cell that the tomes around were baked with do not stand this session (a drop, a refused row with baked art,
    // a settlement's added art hidden after a change): every tome whose scene read them (the blocks around an exterior, an interior's
    // own) may count a wall that is not there and hide what stands behind it. Previs goes off there until the next load: the attached
    // cells' dates now, a cell that attaches later at its attach. `keepOwnBlock`: the cell's own block has the engine's tome.
    void SuspendPrevisAround(std::uint32_t cell, bool keepOwnBlock = false) noexcept;
    bool PrevisSuspended(std::uint32_t cell);
    // The cell's worldspace and grid: the engine's, else the plan's (from its plugin record). False: an interior, or not known.
    bool PlaceOf(std::uint32_t cell, std::uint32_t& world, std::int32_t& x, std::int32_t& y);
    // Date 0 for a cell in a suspended block that still has one. True when it was written.
    bool ZeroSuspendedDate(std::uint32_t cell);

    IEngine& engine_;
    InjectOptions options_;
    Schedule schedule_;
    std::shared_ptr<const PlanTable> plans_;
    std::unordered_map<std::uint32_t, Run> runs_;
    std::vector<std::pair<std::uint32_t, bool>> dropQueue_;
    std::unordered_set<std::uint32_t> droppedCells_;  // dropped this session: stays dropped when it re-attaches
    // Refused while it showed our art or data we kept or built: dropped, and dropped again whenever it re-attaches until the next load. The engine's entry cache can
    // hand the same art back without asking for a file, and the wipe hooks keep the cell again, so nothing else brings it back to its originals.
    std::unordered_set<std::uint32_t> refusedCells_;
    // Previs off until the next load (SuspendPrevisAround): exterior blocks, and interiors (or cells whose place could not be read).
    std::set<PrevisBlock> suspendedBlocks_;
    std::unordered_set<std::uint32_t> suspendedCells_;
    std::uint64_t nextTicket_{1};
    // The swap poll's place: the active cells of this round (sorted), the cell and the ref it reads next.
    std::vector<std::uint32_t> pollCells_;
    std::size_t pollCell_{0}, pollRef_{0};
};

}  // namespace fobj::inject
