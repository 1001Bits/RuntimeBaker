// Faster Objects FO4: the injection state machine.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "inject/Injector.h"

#include "core/Fault.h"
#include "core/Log.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace fobj::inject {
namespace {
constexpr float kPositionTolerance = 0.01f;  // game units: what a float round trip through a plugin file can move
constexpr float kRotationTolerance = 0.001f;  // radians

bool Near(const float* a, const float* b, float tolerance) noexcept {
    for (int i = 0; i < 3; ++i)
        if (std::fabs(a[i] - b[i]) > tolerance) return false;
    return true;
}
// Radians. A plugin's -1.57 and the same angle as 4.71 are one rotation: only the turn counts.
bool NearAngles(const float* a, const float* b, float tolerance) noexcept {
    constexpr float kTurn = 6.283185307f;
    for (int i = 0; i < 3; ++i) {
        const float d = std::fmod(std::fabs(a[i] - b[i]), kTurn);
        if (std::min(d, kTurn - d) > tolerance) return false;
    }
    return true;
}
constexpr std::uint32_t kAppCulled = 1;  // NiAVObject::flags bit 0
}  // namespace

static bool IsAddedKey(const CellPlan& plan, std::uint32_t key) noexcept;
static std::vector<std::uint32_t> AddedKeys(const CellPlan& plan);

// A settlement row of the earlier design, which rebuilt an engine key with player-built objects in it: our art then sits under the
// engine's file name, so failing it takes the cell back to its originals. Rows now put such objects in keys beside the engine's.
static bool HasRebuiltKeys(const CellPlan& plan) noexcept {
    for (const auto& ref : plan.refs) {
        if (!ref.keep3d) continue;
        const auto at = std::find(plan.keys.begin(), plan.keys.end(), ref.key);
        if (at != plan.keys.end() && static_cast<std::size_t>(at - plan.keys.begin()) < plan.addedFrom) return true;
    }
    return false;
}

std::string_view Name(CellState state) noexcept {
    switch (state) {
    case CellState::Idle: return "idle";
    case CellState::Verifying: return "verifying";
    case CellState::Inject: return "inject";
    case CellState::WaitingArt: return "waitingArt";
    case CellState::HidingLoose: return "hidingLoose";
    case CellState::Active: return "active";
    case CellState::Dropped: return "dropped";
    case CellState::Refused: return "refused";
    default: return "?";
    }
}

std::uint16_t RestoreDateOf(const CellPlan& plan, const VisPlan* tome) noexcept {
    if (plan.visCalcDate != 0) return plan.visCalcDate;
    if (!tome) return 0;
    if (tome->root == plan.cell) return kOwnVisDate;
    // A member (a cell we built that asks for the tome under its own id): PlayerCharacter::UpdateCamera wants the camera cell's date
    // as well as its id in the joined collection. Only a row that needs our tome, which EnterActive lets this far only once TomeServed
    // says our tome of the block is in the game; ApplyPrevis then also wants the cell's own previs data in (PrevisDataIn).
    return plan.needsOwnTome && tome->HasMember(plan.cell) ? kOwnVisDate : std::uint16_t{0};
}

PrevisAction DecidePrevis(const CellPlan& plan, int mode, std::uint16_t currentDate, const VisPlan* tome, bool suspended) noexcept {
    if (mode <= 0) return PrevisAction::Leave;
    if (mode >= 2 || suspended) return currentDate != 0 ? PrevisAction::ForceOff : PrevisAction::Leave;
    if (plan.BakedArt() && !plan.previsIdsMatch && !tome) return currentDate != 0 ? PrevisAction::ForceOff : PrevisAction::Leave;
    if (currentDate == 0 && RestoreDateOf(plan, tome) != 0) return PrevisAction::RestoreDate;
    return PrevisAction::Leave;
}

namespace {
std::int32_t FloorDiv3(std::int32_t v) noexcept { return v >= 0 ? v / 3 : -((-v + 2) / 3); }
std::int32_t CeilDiv3(std::int32_t v) noexcept { return -FloorDiv3(-v); }
}  // namespace

PrevisBlock PrevisBlockOf(std::uint32_t world, std::int32_t x, std::int32_t y) noexcept {
    return {world, 3 * FloorDiv3(x + 1), 3 * FloorDiv3(y + 1)};
}

std::vector<PrevisBlock> PrevisBlocksAround(std::uint32_t world, std::int32_t x, std::int32_t y) {
    // The roots 3k with |3k - x| <= kPrevisSceneRadius: k from ceil((x - R) / 3) to floor((x + R) / 3), and the same in y.
    std::vector<PrevisBlock> out;
    for (std::int32_t kx = CeilDiv3(x - kPrevisSceneRadius); kx <= FloorDiv3(x + kPrevisSceneRadius); ++kx)
        for (std::int32_t ky = CeilDiv3(y - kPrevisSceneRadius); ky <= FloorDiv3(y + kPrevisSceneRadius); ++ky) out.push_back({world, 3 * kx, 3 * ky});
    return out;
}

Refusal CheckRef(const PlanRef& plan, const RefFacts& live, bool swaps) noexcept {
    if (!live.exists) return Refusal::RefMissing;
    if (!live.inCell) return Refusal::RefNotInCell;
    if (live.disabled || live.deleted) return Refusal::RefStale;
    if (plan.hasPlacement && (!Near(plan.position, live.position, kPositionTolerance) || !NearAngles(plan.rotation, live.rotation, kRotationTolerance)))
        return Refusal::RefMoved;
    return swaps ? CheckSwap(plan, live) : Refusal::Count;
}

Refusal CheckSwap(const PlanRef& plan, const RefFacts& live) noexcept {
    if (!live.swapRead || !plan.swapKnown) return Refusal::RefSwapUnknown;
    if (live.objectMods) return Refusal::RefObjectMods;
    if (live.materialSwap != plan.materialSwap) return Refusal::RefMaterialChanged;
    return Refusal::Count;
}

KeyAppend PlanKeyAppend(const CellPlan* plan, std::span<const std::uint32_t> have, std::optional<std::uint32_t> knownEngine) {
    KeyAppend out;
    const auto count = static_cast<std::uint32_t>(have.size());
    const bool known = knownEngine && *knownEngine <= count;
    out.engine = known ? *knownEngine : count;
    out.keep = out.engine;  // with no row for the cell any more our old tail goes as well
    // The engine's keys must be the row's first ones, in order: anything else is another build, and appending would misplace ids.
    bool fits = plan && !plan->keys.empty() && out.engine <= plan->keys.size();
    for (std::uint32_t i = 0; fits && i < out.engine; ++i)
        if (have[i] != plan->keys[i]) fits = false;
    if (!fits) return out;
    out.rememberEngine = !known;
    // Already there (the attach after the queue, or LoadTask::TryFinish's attach): nothing is written, so a reader on another thread never
    // sees the array cut back for a moment.
    if (count == plan->keys.size() && std::equal(have.begin() + out.engine, have.end(), plan->keys.begin() + out.engine)) {
        out.keep = count;
        return out;
    }
    out.append.assign(plan->keys.begin() + out.engine, plan->keys.end());
    return out;
}

namespace {
bool IsSwapRefusal(Refusal r) noexcept { return r == Refusal::RefMaterialChanged || r == Refusal::RefObjectMods || r == Refusal::RefSwapUnknown; }

// For the log: what the ref has against what the bake applied.
std::string SwapDetail(const PlanRef& ref, const RefFacts& live) {
    if (!live.swapRead) return std::format("reference {:08X}: its material swap cannot be read on this game version", ref.form);
    if (!ref.swapKnown) return std::format("reference {:08X}: the plan does not say which material swap the bake used", ref.form);
    return std::format("reference {:08X}{}: swap {:08X}{}, the bake's {:08X}", ref.form, ref.own3dInGame ? " (own 3D in the game)" : " (3D-less)",
                       live.materialSwap, live.objectMods ? " and object mods" : "", ref.materialSwap);
}
}  // namespace

Injector::Injector(IEngine& engine, InjectOptions options, Schedule schedule) : engine_(engine), options_(options), schedule_(std::move(schedule)) {}

void Injector::SetPlans(std::shared_ptr<const PlanTable> plans) { plans_ = std::move(plans); }

Injector::Run& Injector::RunFor(std::uint32_t cell) {
    auto& run = runs_[cell];
    run.cell = cell;
    return run;
}

void Injector::Enqueue(Run& run) {
    run.ticket = nextTicket_++;
    schedule_(run.cell, run.ticket);
}

void Injector::Start(Run& run) {
    run.state = CellState::Verifying;
    run.ourArt = false;
    run.hidePending = false;
    run.cursor = 0;
    run.frames = 0;
    run.refusal = Refusal::Count;
    Enqueue(run);
}

CellState Injector::StateOf(std::uint32_t cell) const {
    const auto it = runs_.find(cell);
    return it == runs_.end() ? CellState::Idle : it->second.state;
}

Refusal Injector::RefusalOf(std::uint32_t cell) const {
    const auto it = runs_.find(cell);
    return it == runs_.end() ? Refusal::Count : it->second.refusal;
}

void Injector::Fail(Run& run, Refusal reason, std::string_view detail) noexcept {
    Stats().Refuse(reason);
    Log().Once(LogLevel::Warn, Name(reason), run.cell, "cell {:08X}: {} ({}); the engine's state stays", run.cell, Name(reason), detail);
    run.refusal = reason;
    run.state = CellState::Refused;
    run.ticket = 0;
    run.ourArt = false;
    const CellPlan* plan = plans_ ? plans_->Find(run.cell) : nullptr;
    if (plan && plan->addedFrom && !HasRebuiltKeys(*plan)) {
        // A settlement row (Recipe::Added): the engine's own keys, files and map are untouched and every object of the row keeps its
        // own 3D, so the engine's precombines stay. Only our added keys' art goes, now or once it is in. A drop would take vanilla's
        // precombines away for the rest of the session (lab u7e-edit12: keyMismatch and refMissing after a scrap, 2281 -> 2461 draws).
        HideOrDrop(run, *plan, true);
        // Our tome of the block counted the added chunks as walls, and an object of theirs may be gone (a scrap): previs goes off around.
        if (engine_.TomeServed(run.cell)) SuspendPrevisAround(run.cell);
        return;
    }
    // We stopped a wipe, built the data ourselves, or serve our own files for data the engine kept, and the cell does not fit: back to its loose originals. With our
    // files "the engine's state" is our art (a missing file leaves its references without 3D), so that case drops as well.
    if (run.lateInjected || (plans_ && plans_->WasKept(run.cell)) || (plan && plan->BakedArt())) {
        try {
            refusedCells_.insert(run.cell);
        } catch (...) {
        }
        QueueDrop(run.cell, false);
    }
    // Our tomes around were baked with this row's chunks as walls, and this session the cell stands as its originals, dropped or never
    // built (a refusal at verify: lab p1-suspend, six mod exteriors refused for refNotInCell beside our served tome, nothing to drop).
    // After TomeNotServed the cell's own block has the engine's tome, which is baked from the originals: only the blocks around go off.
    if (plan && plan->BakedArt()) SuspendPrevisAround(run.cell, reason == Refusal::TomeNotServed);
}

void Injector::OnCellEvent(EventKind kind, std::uint32_t cell) noexcept {
    try {
        const bool planned = plans_ && plans_->Find(cell);
        if (kind == EventKind::CellPostAttach) {
            ZeroSuspendedDate(cell);  // previs stays off in a block around a drop, also for a cell that loads again or for the first time
            if (refusedCells_.contains(cell)) {
                QueueDrop(cell, false);  // refused earlier and back with its data: it stays with the originals until the next load
                return;
            }
            if (options_.changes && droppedCells_.contains(cell)) {
                QueueDrop(cell, false);  // it came back with its data (a reload); this session it stays with the originals
                return;
            }
            if (options_.changes && !planned && engine_.HasChangedCombinedRef(cell)) {
                Stats().Add(Counter::ChangesSeen);
                QueueDrop(cell, true);
                return;
            }
            if (!planned) return;
            auto& run = RunFor(cell);
            if (run.state == CellState::Refused && plans_->Find(cell)->addedFrom) {
                // A refused settlement row that attaches again: its art may load fresh, with our added keys showing.
                run.hidePending = true;
                run.frames = 0;
                return;
            }
            if (run.state == CellState::Refused || run.state == CellState::Dropped) return;
            Start(run);
        } else if (kind == EventKind::CellPreDetach || kind == EventKind::CellPostDetach) {
            const auto it = runs_.find(cell);
            if (it == runs_.end()) return;
            auto& run = it->second;
            if (planned && options_.twoTier && run.state == CellState::Active) Uncull(*plans_->Find(cell));
            run.ticket = 0;  // queued steps of this attach are void
            run.ourArt = false;
            if (run.state != CellState::Refused && run.state != CellState::Dropped) run.state = CellState::Idle;
        }
    } catch (...) {
        Faults().Fault(Feature::RepairWiped, "injector: exception in a cell event");
    }
}

void Injector::OnInjectionOpened() noexcept {
    try {
        if (!plans_) return;
        for (const auto& plan : plans_->Plans()) {
            CellFacts facts;
            if (!engine_.ReadCell(plan.cell, facts) || !facts.attached) continue;
            auto& run = RunFor(plan.cell);
            if (run.state == CellState::Idle) Start(run);
        }
    } catch (...) {
        Faults().Fault(Feature::RepairWiped, "injector: exception when injection opened");
    }
}

void Injector::OnRefChange(EventKind kind, std::uint32_t form, std::uint32_t cell) noexcept {
    try {
        Stats().Add(Counter::ChangesSeen);
        if (!options_.changes) return;
        if (plans_ && plans_->IsPlanRef(form)) Stats().Add(Counter::ChangesOnPlanRefs);
        Log().Debug("reference {:08X} in cell {:08X}: {}", form, cell, fobj::Name(kind));
        if (const auto* plan = plans_ ? plans_->Find(cell) : nullptr) {
            const auto it = std::find_if(plan->refs.begin(), plan->refs.end(), [&](const PlanRef& r) { return r.form == form; });
            if (it != plan->refs.end() && it->keep3d) {
                // Our art is not in (the engine kept its own art or tome, the added keys wait for a fresh load, or the cell is not
                // attached): the object draws with its own 3D only, as in vanilla, so there is nothing to undo. A drop here would take
                // vanilla's precombines away for the rest of the session (lab u7e-edit11: 3 cells after a scrap, 2252 -> 2486 draws).
                // While this attach is still on its way to Active our art may yet come with the old copy: that keeps the drop.
                const auto own = runs_.find(cell);
                const auto state = own == runs_.end() ? CellState::Idle : own->second.state;
                const bool artNotOurs = state == CellState::Idle || state == CellState::Refused || state == CellState::Dropped ||
                                        (state == CellState::Active && !own->second.ourArt);
                if (artNotOurs) {
                    Stats().Add(Counter::ChangesOwn3D);
                    Log().Once(LogLevel::Info, "inject:changeOwn3D", cell, "cell {:08X}: object {:08X} changed; our art is not in, it draws with its own 3D: nothing to undo",
                               cell, form);
                    return;
                }
                // The two-tier ref has its own 3D, and it just changed: show it. The chunk still holds the old copy: drop too.
                Uncull(*plan);
                Stats().Add(Counter::TwoTierUncullEvents);
                // An object of a key this row added (a settlement's, scrapped or moved): the engine's own precombines never held it,
                // so only the added art goes. Dropping the whole cell would undo vanilla's precombines (lab u7e-edit9: 2283 -> 2465
                // draws after a scrap). The next attach takes a new snapshot and bakes the settlement again.
                if (IsAddedKey(*plan, it->key)) {
                    auto& run = RunFor(cell);
                    run.ticket = 0;
                    run.ourArt = false;
                    run.state = CellState::Refused;
                    // Every key of ours that is in hides; one that cannot yet is tried again at each frame. A drop only when the art is
                    // in and cannot be hidden: the engine's keys and files are its own.
                    HideOrDrop(run, *plan, true);
                    Log().Info("cell {:08X}: object {:08X} of an added key changed: our added keys hide{}, the engine's precombines stay", cell, form,
                               run.hidePending ? " once they can" : "");
                    if (engine_.TomeServed(cell)) SuspendPrevisAround(cell);  // our tome counted the changed object's chunk as a wall
                    return;
                }
            }
        }
        if (cell == 0) return;
        // A combined reference changed (a scrap, a move, or a script that disables or moves it): its old copy would stay in the chunk,
        // so the cell goes back to its originals, also where vanilla would show the stale copy (owner, 16 Nov: a disabled object must
        // not show). The cost is the whole cell for the session (lab u7e-edit14: Vault 81's V81Projector script at cell attach, 2326
        // refs); a drop of only the key that holds the reference is the planned way to make it small.
        Log().Once(LogLevel::Info, "inject:changeDrop", cell, "cell {:08X}: combined reference {:08X} {}: back to its originals", cell, form, fobj::Name(kind));
        QueueDrop(cell, true);
    } catch (...) {
        Faults().Fault(Feature::RuntimeChanges, "injector: exception in a reference change");
    }
}

void Injector::QueueDrop(std::uint32_t cell, bool rebake) {
    for (auto& row : dropQueue_) {
        if (row.first == cell) {
            row.second = row.second || rebake;
            return;
        }
    }
    dropQueue_.emplace_back(cell, rebake);
}

void Injector::DropNow(std::uint32_t cell, bool rebake) {
    auto& run = RunFor(cell);
    CellFacts facts;
    if (!engine_.ReadCell(cell, facts) || !facts.exists) return;
    if (rebake) droppedCells_.insert(cell);
    run.ticket = 0;
    if (run.state != CellState::Refused) run.state = CellState::Dropped;
    if (!facts.hasExtra) return;  // nothing combined here (any more)
    if (const auto* plan = plans_ ? plans_->Find(cell) : nullptr; plan && options_.twoTier) Uncull(*plan);
    DropOutcome outcome;
    if (!engine_.DropCell(cell, outcome)) {
        Stats().Refuse(Refusal::EngineCallFailed);
        Log().Once(LogLevel::Error, "inject:dropFailed", cell, "cell {:08X}: the drop could not run", cell);
        return;
    }
    run.lateInjected = false;
    run.ourArt = false;
    Stats().Add(Counter::Drops);
    Stats().Add(Counter::RefsReAdded, outcome.refsReAdded);
    Log().Info("cell {:08X}: back to its originals ({} references re-added){}", cell, outcome.refsReAdded, rebake ? "; rebake due" : "");
    if (rebake) Stats().Add(Counter::CacheRebakesNeeded);  // the rebake itself is a later milestone
    // The tomes around counted the chunks as walls. The originals draw them again, but a changed object (disabled, scrapped, moved, or
    // not where the plan had it) is not where its chunk was, and previs would hide what stands behind it. After TomeNotServed the cell's
    // own block has the engine's tome, which never knew our chunks: only the blocks around go off.
    SuspendPrevisAround(cell, run.refusal == Refusal::TomeNotServed);
}

bool Injector::PlaceOf(std::uint32_t cell, std::uint32_t& world, std::int32_t& x, std::int32_t& y) {
    if (engine_.CellPlace(cell, world, x, y)) return true;
    const auto* plan = plans_ ? plans_->Find(cell) : nullptr;
    if (!plan || !plan->gridKnown) return false;
    world = plan->worldId;
    x = plan->gridX;
    y = plan->gridY;
    return true;
}

void Injector::SuspendPrevisAround(std::uint32_t cell, bool keepOwnBlock) noexcept {
    try {
        if (options_.previsMode <= 0) return;  // iPrevisMode 0: previs is the engine's alone
        std::uint32_t world = 0;
        std::int32_t x = 0, y = 0;
        std::uint32_t added = 0;
        const bool exterior = PlaceOf(cell, world, x, y);
        if (exterior) {
            const PrevisBlock own = PrevisBlockOf(world, x, y);
            for (const auto& block : PrevisBlocksAround(world, x, y))
                if (!(keepOwnBlock && block == own)) added += suspendedBlocks_.insert(block).second ? 1u : 0u;
        } else if (!keepOwnBlock) {
            added += suspendedCells_.insert(cell).second ? 1u : 0u;  // an interior: its previs is its own
        }
        if (!added) return;
        Stats().Add(Counter::PrevisSuspendedBlocks, added);
        std::vector<std::uint32_t> attached;
        engine_.AttachedCells(attached);
        if (std::find(attached.begin(), attached.end(), cell) == attached.end()) attached.push_back(cell);
        std::uint32_t zeroed = 0, inside = 0;
        for (const auto c : attached) {
            if (!PrevisSuspended(c)) continue;
            ++inside;
            zeroed += ZeroSuspendedDate(c) ? 1u : 0u;
        }
        if (exterior)
            Log().Info("cell {:08X} ({},{}): the chunks our tomes around counted are not there this session, so previs is off in {} more block{} around it "
                       "({} attached cells, {} in the suspended blocks, {} lost their date now)",
                       cell, x, y, added, added == 1 ? "" : "s", attached.size(), inside, zeroed);
        else
            Log().Info("cell {:08X}: the chunks its tome counted are not there this session, so previs is off in it (an interior, or its place could not be read)", cell);
    } catch (...) {
        Faults().Fault(Feature::RepairWiped, "injector: exception while turning previs off around a cell");
    }
}

bool Injector::PrevisSuspended(std::uint32_t cell) {
    if (suspendedCells_.contains(cell)) return true;
    if (suspendedBlocks_.empty()) return false;
    std::uint32_t world = 0;
    std::int32_t x = 0, y = 0;
    return PlaceOf(cell, world, x, y) && suspendedBlocks_.contains(PrevisBlockOf(world, x, y));
}

bool Injector::ZeroSuspendedDate(std::uint32_t cell) {
    if (!PrevisSuspended(cell)) return false;
    CellFacts facts;
    if (!engine_.ReadCell(cell, facts) || !facts.exists || facts.visCalcDate == 0) return false;
    if (!engine_.WriteVisCalcDate(cell, 0)) return false;
    Stats().Add(Counter::PrevisSuspendedCells);
    return true;
}

void Injector::OnFrame() noexcept {
    try {
        // Drops first and in this frame: a scrapped object must not stay in the chunk (checklist 12).
        const auto count = std::min<std::size_t>(dropQueue_.size(), static_cast<std::size_t>(options_.maxDropsPerFrame));
        if (count) {
            std::vector<std::pair<std::uint32_t, bool>> now(dropQueue_.begin(), dropQueue_.begin() + static_cast<std::ptrdiff_t>(count));
            dropQueue_.erase(dropQueue_.begin(), dropQueue_.begin() + static_cast<std::ptrdiff_t>(count));
            for (const auto& [cell, rebake] : now) DropNow(cell, rebake);
        }
        if (!plans_) return;
        for (auto& [cell, run] : runs_) {
            if (run.hidePending) {
                // No time limit: art that comes in late must hide too, or it would show an object scrapped or moved since. Only a
                // detach ends the wait (the next attach arms it again).
                const auto* plan = plans_->Find(cell);
                if (run.state != CellState::Refused || !plan) run.hidePending = false;
                else HideOrDrop(run, *plan, false);
                continue;
            }
            if (run.state != CellState::WaitingArt) continue;
            if (const auto* plan = plans_->Find(cell)) PollArt(run, *plan);
        }
        PollSwaps();
    } catch (...) {
        Faults().Fault(Feature::RepairWiped, "injector: exception at the safe point");
    }
}

// A material swap or object mods put on a ref during play (a script, a save loaded in place) raise no event: the plan refs of the
// active cells are read again, iVerifyBatch a safe point, round robin. A change goes the way of a hooked change (OnRefChange): the
// cell drops, or a settlement row's added keys hide. The same read catches a removal or a move no hook saw (a path to SetPosition,
// Disable or Delete we do not hook): with our chunk drawing it, the object would show where it no longer is.
void Injector::PollSwaps() {
    if (!options_.changes || !plans_) return;
    std::size_t budget = static_cast<std::size_t>(std::max(1, options_.verifyBatch));
    bool refilled = false;
    while (budget) {
        if (pollCell_ >= pollCells_.size()) {
            if (refilled) return;  // every active cell was read this call
            refilled = true;
            pollCells_.clear();
            pollCell_ = pollRef_ = 0;
            for (const auto& [cell, run] : runs_)
                if (run.state == CellState::Active) pollCells_.push_back(cell);
            if (pollCells_.empty()) return;
            std::sort(pollCells_.begin(), pollCells_.end());
        }
        const auto cell = pollCells_[pollCell_];
        const auto it = runs_.find(cell);
        const auto* plan = plans_->Find(cell);
        if (it == runs_.end() || it->second.state != CellState::Active || !plan || pollRef_ >= plan->refs.size()) {
            ++pollCell_;
            pollRef_ = 0;
            continue;
        }
        const auto& ref = plan->refs[pollRef_++];
        --budget;
        RefFacts live;
        if (!engine_.ReadRef(ref.form, cell, live)) continue;
        // Gone, disabled, deleted or moved since verify, and no hook saw it: the poll does. (Not in the cell is no change: verify lets a
        // persistent reference the cell's data lists draw from the chunk wherever its form sits.)
        if (const auto placed = CheckRef(ref, live, false); placed != Refusal::Count && placed != Refusal::RefNotInCell) {
            Log().Info("cell {:08X}: reference {:08X}: {} with no hooked change: the poll caught it", cell, ref.form, Name(placed));
            ++pollCell_;
            pollRef_ = 0;
            OnRefChange(placed == Refusal::RefMoved ? EventKind::RefMoved : EventKind::RefDisabled, ref.form, cell);
            continue;
        }
        if (!options_.checkSwaps) continue;
        Stats().Add(Counter::SwapsPolled);
        if (CheckSwap(ref, live) == Refusal::Count) continue;
        Stats().Add(Counter::SwapChanges);
        Log().Info("cell {:08X}: {}", cell, SwapDetail(ref, live));
        ++pollCell_;
        pollRef_ = 0;
        OnRefChange(EventKind::RefMaterialChanged, ref.form, cell);
    }
}

void Injector::Step(std::uint32_t cell, std::uint64_t ticket) noexcept {
    try {
        const auto it = runs_.find(cell);
        if (it == runs_.end() || it->second.ticket != ticket || !plans_) return;
        auto& run = it->second;
        const auto* plan = plans_->Find(cell);
        if (!plan) return;
        switch (run.state) {
        case CellState::Verifying: StepVerify(run, *plan); break;
        case CellState::Inject: StepInject(run, *plan); break;
        case CellState::HidingLoose: StepHide(run, *plan); break;
        default: break;
        }
    } catch (...) {
        Faults().Fault(Feature::RepairWiped, "injector: exception in a work item");
    }
}

void Injector::StepVerify(Run& run, const CellPlan& plan) {
    CellFacts facts;
    if (!engine_.ReadCell(run.cell, facts) || !facts.exists) {
        Fail(run, Refusal::EngineCallFailed, "the cell could not be read");
        return;
    }
    if (!facts.attached || !facts.hasLoadedData) {
        Stats().Refuse(Refusal::CellNotAttached);
        run.state = CellState::Idle;  // the next attach event starts over
        run.ticket = 0;
        return;
    }
    if (run.cursor == 0) {
        if (options_.owners && !options_.owners->Claim(run.cell)) {
            Fail(run, Refusal::OtherCombinerOwnsCell, options_.owners->OwnerOf(run.cell));
            return;
        }
        if (facts.hasExtra) {
            std::vector<std::uint32_t> keys;
            if (!engine_.ReadKeys(run.cell, keys)) {
                Fail(run, Refusal::EngineCallFailed, "the keys could not be read");
                return;
            }
            const ExtraFacts extra{true, keys, facts.mapCount};
            if (const auto verdict = DecideKeep(&plan, extra); !verdict.keep) {
                Fail(run, verdict.refusal, std::format("{} keys in the cell, {} planned", keys.size(), plan.keys.size()));
                return;
            }
        } else if (!options_.lateInject) {
            Fail(run, Refusal::NoExtraData, "the cell has no precombine data and bRebuildMissingCells is off");
            return;
        } else if (plan.refs.empty() || plan.keys.empty()) {
            Fail(run, Refusal::NoExtraData, "the plan has no refs or keys to build the data from");
            return;
        }
    }
    const auto end = std::min(plan.refs.size(), run.cursor + static_cast<std::size_t>(options_.verifyBatch));
    for (; run.cursor < end; ++run.cursor) {
        const auto& ref = plan.refs[run.cursor];
        RefFacts live;
        if (!engine_.ReadRef(ref.form, run.cell, live)) {
            Fail(run, Refusal::EngineCallFailed, "a reference could not be read");
            return;
        }
        auto reason = CheckRef(ref, live, options_.checkSwaps);
        if (reason == Refusal::RefNotInCell && facts.hasExtra) {
            // The cell's own data lists it, so the engine draws it from the chunk wherever its form sits now (a persistent ref
            // still in the world's persistent cell, for one). Counted, not fatal: only a build of our own needs it here. Its
            // material still has to be the bake's.
            Stats().Refuse(reason);
            if (!options_.checkSwaps || !live.exists || live.disabled || live.deleted) continue;
            reason = CheckSwap(ref, live);
            if (reason == Refusal::Count) {
                Stats().Add(Counter::SwapsChecked);
                continue;
            }
        }
        if (reason == Refusal::Count && options_.checkSwaps) Stats().Add(Counter::SwapsChecked);
        if (reason != Refusal::Count) {
            // A swap, object mods or an unreadable swap refuse own-3D and 3D-less refs alike: a chunk must not show the old
            // material, even where a vanilla build would (owner rule, 18 Nov).
            Fail(run, reason, IsSwapRefusal(reason) ? SwapDetail(ref, live) : std::format("reference {:08X}", ref.form));
            return;
        }
    }
    if (run.cursor < plan.refs.size()) {
        Enqueue(run);
        return;
    }
    Stats().Add(Counter::CellsVerified);
    run.cursor = 0;
    run.frames = 0;
    run.state = facts.hasExtra ? CellState::WaitingArt : CellState::Inject;
    if (run.state == CellState::Inject) Enqueue(run);
}

void Injector::StepInject(Run& run, const CellPlan& plan) {
    if (!engine_.CreateCombinedExtra(run.cell, plan.keys, plan.refs)) {
        Fail(run, Refusal::EngineCallFailed, "the precombine data could not be built");
        return;
    }
    run.lateInjected = true;
    Stats().Add(Counter::ExtrasCreated);
    Stats().Add(Counter::KeysInjected, plan.keys.size());
    if (!engine_.QueueArt(run.cell)) {
        Fail(run, Refusal::EngineCallFailed, "the art could not be queued");
        return;
    }
    run.state = CellState::WaitingArt;
    run.frames = 0;
}

// A key a row added beyond the engine's: every reference of it keeps its own 3D (Recipe::Added), so its chunk missing hides nothing.
static bool IsAddedKey(const CellPlan& plan, std::uint32_t key) noexcept {
    if (plan.addedFrom) {
        const auto at = std::find(plan.keys.begin(), plan.keys.end(), key);
        return at != plan.keys.end() && static_cast<std::size_t>(at - plan.keys.begin()) >= plan.addedFrom;
    }
    bool any = false;
    for (const auto& ref : plan.refs) {
        if (ref.key != key) continue;
        if (!ref.keep3d) return false;
        any = true;
    }
    return any;
}

bool AddsKeys(const CellPlan& plan) noexcept {
    return std::any_of(plan.keys.begin(), plan.keys.end(), [&](std::uint32_t key) { return IsAddedKey(plan, key); });
}

SettlementPins PinSettlements(const PlanTable& first) {
    SettlementPins pins;
    for (const auto& plan : first.Plans()) {
        if (!AddsKeys(plan)) continue;
        const VisPlan* tome = first.FindVis(plan.cell);
        if (!tome || pins.roots.contains(tome->root)) continue;  // no tome: the row is not served this session at all
        pins.roots.insert(tome->root);
        pins.tomes.push_back(*tome);
        for (const auto cell : tome->cells) pins.cells.insert(cell);
        pins.cells.insert(plan.cell);
    }
    for (const auto& plan : first.Plans())
        if (pins.cells.contains(plan.cell)) pins.rows.push_back(plan);
    return pins;
}

std::shared_ptr<const PlanTable> WithPinnedSettlements(const PlanTable& next, const SettlementPins& pins, std::size_t* held) {
    std::vector<CellPlan> plans;
    plans.reserve(next.Plans().size() + pins.rows.size());
    std::size_t waiting = 0;
    for (const auto& plan : next.Plans()) {
        if (pins.cells.contains(plan.cell)) continue;  // the session's first row of a pinned block stands
        if (AddsKeys(plan)) {
            ++waiting;  // a settlement row this session did not start with: from the next start
            continue;
        }
        plans.push_back(plan);
    }
    plans.insert(plans.end(), pins.rows.begin(), pins.rows.end());
    std::vector<VisPlan> tomes;
    tomes.reserve(next.VisPlans().size() + pins.tomes.size());
    for (const auto& tome : next.VisPlans())
        if (!pins.roots.contains(tome.root)) tomes.push_back(tome);
    tomes.insert(tomes.end(), pins.tomes.begin(), pins.tomes.end());
    if (held) *held = waiting;
    return std::make_shared<const PlanTable>(std::move(plans), std::move(tomes));
}

// The keys a row added beyond the engine's, in row order.
// Every attached key that is not one of the engine's own (the row's first addedFrom keys) is ours: hide it. Those of an earlier row
// too (an in-place load keeps the cell's cached art). False while the art is not in yet; true once nothing of ours shows.
Injector::Hide Injector::HideAddedArt(Run& run, const CellPlan& plan) {
    CellFacts facts;
    if (!engine_.ReadCell(run.cell, facts)) return Hide::Failed;
    if (!facts.attached) return Hide::Detached;
    if (!facts.artAttached) return Hide::NotYet;
    std::vector<std::uint32_t> loaded;
    if (!engine_.ReadLoadedKeys(run.cell, loaded)) return Hide::Failed;
    const auto engineEnd = plan.keys.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(plan.addedFrom, plan.keys.size()));
    std::vector<std::uint32_t> ours;
    for (const auto key : loaded)
        if (std::find(plan.keys.begin(), engineEnd, key) == engineEnd) ours.push_back(key);
    if (!ours.empty()) {
        if (!engine_.SetKeyArtHidden(run.cell, ours, true)) return Hide::Failed;
        Stats().Add(Counter::AddedKeysHeld);
        Log().Once(LogLevel::Info, "inject:refusedHide", run.cell, "cell {:08X}: the row did not go through: its {} added keys hide, the engine's precombines stay",
                   run.cell, ours.size());
    }
    return Hide::Hidden;
}

void Injector::HideOrDrop(Run& run, const CellPlan& plan, bool first) {
    if (first) run.frames = 0;
    switch (HideAddedArt(run, plan)) {
    case Hide::Hidden:
    case Hide::Detached: run.hidePending = false; break;  // detached: nothing of ours shows; the next attach arms it again
    case Hide::NotYet: run.hidePending = true; break;      // art not in yet: wait as long as the cell stays attached
    case Hide::Failed:
        // Our added art is in (or cannot be told) and cannot be hidden: tried again at each frame (a node may not be in its table yet),
        // then, after iArtTimeoutFrames, back to the originals: its chunks may hold an object scrapped or moved since. That costs the
        // cell's own precombines this session (visual correctness first).
        if (++run.frames <= options_.artTimeoutFrames) {
            run.hidePending = true;
            break;
        }
        run.hidePending = false;
        Stats().Refuse(Refusal::EngineCallFailed);
        Log().Once(LogLevel::Warn, "inject:hideFailed", run.cell, "cell {:08X}: the added keys' art cannot be hidden: back to its originals", run.cell);
        try {
            refusedCells_.insert(run.cell);
        } catch (...) {
        }
        QueueDrop(run.cell, false);
        break;
    }
}

static std::vector<std::uint32_t> AddedKeys(const CellPlan& plan) {
    std::vector<std::uint32_t> out;
    for (const auto key : plan.keys)
        if (IsAddedKey(plan, key)) out.push_back(key);
    return out;
}

void Injector::PollArt(Run& run, const CellPlan& plan) {
    CellFacts facts;
    if (!engine_.ReadCell(run.cell, facts) || !facts.attached) return;  // the detach event ends this attach
    if (!facts.artRequested && facts.artAttached) {
        // The engine had nothing to request: the cell lost its data between verify and here.
        Fail(run, Refusal::NoExtraData, "no art request behind the data");
        return;
    }
    if (!facts.artAttached) {
        if (++run.frames > options_.artTimeoutFrames) Fail(run, Refusal::ArtTimeout, std::format("not attached after {} frames", run.frames));
        return;
    }
    if (facts.artNodes < plan.keys.size()) {  // one root per key at least: fewer means a file did not load and refs have no 3D
        Fail(run, Refusal::ArtIncomplete, std::format("{} nodes for {} keys", facts.artNodes, plan.keys.size()));
        return;
    }
    // The node count holds every chunk as well, so it cannot show one missing file. The engine skips a key whose file did not load and marks the cell attached all
    // the same (AttachCombinedObjectArt): ask its own table which keys have a model.
    std::vector<std::uint32_t> loaded;
    if (engine_.ReadLoadedKeys(run.cell, loaded)) {
        std::uint32_t missing = 0, missingAdded = 0, first = 0;
        for (const auto key : plan.keys) {
            if (std::find(loaded.begin(), loaded.end(), key) != loaded.end()) continue;
            if (!missing++) first = key;
            if (IsAddedKey(plan, key)) ++missingAdded;
        }
        if (missing && missing == missingAdded) {
            // Only keys a row added (a settlement's objects, which keep their own 3D) have no model: the engine reused its cached
            // art of the cell (BGSCombinedCellGeometryDB::UpdateRequest loads only when no entry is cached, OG og88), which an
            // in-place save load does. Nothing is hidden yet, so the engine's art and the objects stay as they are: no drop. The
            // added keys act at the next fresh load of the cell's art.
            Stats().Refuse(Refusal::ArtIncomplete);
            Log().Once(LogLevel::Info, "inject:addedKeysWait", run.cell,
                       "cell {:08X}: the {} added keys have no model yet (first {:08X}): the engine reused its cached art; the cell keeps it, "
                       "the added keys act at its next fresh load", run.cell, missing, first);
            run.refusal = Refusal::ArtIncomplete;
            run.state = CellState::Refused;
            run.ticket = 0;
            // The cached art can be an earlier row's, with some of our keys in it (lab u7e-edit13: 32 of 34 keys after a rebake):
            // their chunks would draw beside the objects' own 3D, and an object scrapped since would stay in them. Hide them.
            HideOrDrop(run, plan, true);
            return;
        }
        if (missing) {
            Fail(run, Refusal::ArtIncomplete, std::format("key {:08X} has no model ({} of {} keys attached)", first, loaded.size(), plan.keys.size()));
            return;
        }
    }
    Stats().Add(Counter::ArtAttached);
    if (run.lateInjected) {
        run.cursor = 0;
        run.state = CellState::HidingLoose;
        Enqueue(run);
        return;
    }
    EnterActive(run, plan);
}

void Injector::StepHide(Run& run, const CellPlan& plan) {
    // The refs stay in the cell's list: their keys are in the map, so CheckRefWants3D says no 3D from now on, as for vanilla's
    // persistent combined refs. Only their 3D goes.
    const auto end = std::min(plan.refs.size(), run.cursor + static_cast<std::size_t>(options_.verifyBatch));
    for (; run.cursor < end; ++run.cursor) {
        const auto& ref = plan.refs[run.cursor];
        if (ref.keep3d) continue;
        if (!engine_.UnloadLooseRef(ref.form)) {
            Fail(run, Refusal::EngineCallFailed, std::format("reference {:08X} could not be unloaded", ref.form));
            return;
        }
        Stats().Add(Counter::RefsHidden);
    }
    if (run.cursor < plan.refs.size()) {
        Enqueue(run);
        return;
    }
    EnterActive(run, plan);
}

void Injector::ApplyPrevis(Run& run, const CellPlan& plan, const CellFacts& facts) {
    const VisPlan* tome = plans_ ? plans_->FindVis(run.cell) : nullptr;
    switch (DecidePrevis(plan, options_.previsMode, facts.visCalcDate, tome, PrevisSuspended(run.cell))) {
    case PrevisAction::RestoreDate:
        // Our own date (the root's, a member's) only on a cell whose previs data is in. Without it UpdateCamera asks the cell for that
        // data (GetPrecomputedVisibilityData) and finds none, and Papyrus IsTeleportAreaLoaded, the other reader of the date (a
        // ForEachCell over the loaded grid, OG 0x14141CFE0), takes a dated cell without data as never ready and queues its art again
        // at every call (Ghidra rv4, rv5). Its request was not answered with ours or the tome did not load: the date stays as the
        // engine left it.
        if (plan.visCalcDate == 0 && !engine_.PrevisDataIn(run.cell)) {
            Log().Once(LogLevel::Info, "inject:dateNoPrevisData", run.cell, "cell {:08X}: its previs data is not in, so it gets no date of ours: previs stays off with the camera in it",
                       run.cell);
            break;
        }
        if (engine_.WriteVisCalcDate(run.cell, RestoreDateOf(plan, tome))) Stats().Add(Counter::PrevisRestored);
        break;
    case PrevisAction::ForceOff:
        if (engine_.WriteVisCalcDate(run.cell, 0)) Stats().Add(Counter::PrevisForcedOff);
        break;
    default: break;
    }
}

void Injector::EnterActive(Run& run, const CellPlan& plan) {
    run.state = CellState::Active;
    run.ticket = 0;
    if (plan.needsOwnTome && plan.BakedArt() && !engine_.TomeServed(run.cell)) {
        // Every chunk of this exterior row is new, and the block's previs in the game is the engine's own, which knows none of them:
        // under it they would hide where they should show. Back to the cell as the mod made it until our tome of the block is in;
        // its previs date is left as the engine set it (a date without a tome would cull everything previs feeds).
        Fail(run, Refusal::TomeNotServed, "an exterior built from nothing needs our tome of its block, and the game has the engine's own");
        return;
    }
    CellFacts facts;
    if (engine_.ReadCell(run.cell, facts)) ApplyPrevis(run, plan, facts);
    const auto added = AddedKeys(plan);
    // The engine's keys this row rebuilt (player-built objects added): ours only when the engine asked for our file this load.
    std::uint32_t rebuilt = 0, rebuiltServed = 0;
    if (plan.addedFrom) {
        for (std::size_t i = 0; i < plan.addedFrom && i < plan.keys.size(); ++i) {
            const auto key = plan.keys[i];
            if (!std::any_of(plan.refs.begin(), plan.refs.end(), [&](const PlanRef& r) { return r.key == key && r.keep3d; })) continue;
            ++rebuilt;
            if (engine_.KeyFileServed(run.cell, key)) ++rebuiltServed;
        }
    }
    const bool tome = engine_.TomeServed(run.cell);
    if (rebuilt && (rebuiltServed != rebuilt || !tome)) {
        if (rebuiltServed == 0 && !tome) {
            // All of it is the engine's cached art and tome (an in-place load): the cell is vanilla; the added keys hide.
            if (added.empty() || engine_.SetKeyArtHidden(run.cell, added, true)) {
                Stats().Add(Counter::AddedKeysHeld);
                Log().Once(LogLevel::Info, "inject:rebuiltCached", run.cell,
                           "cell {:08X}: the engine kept its own art and tome: {} rebuilt and {} added keys wait, the objects keep their own 3D", run.cell, rebuilt,
                           added.size());
                return;
            }
        }
        // Our art with the engine's tome, or the other way round: chunk ids would not match the previs. Back to the originals.
        Fail(run, Refusal::ArtIncomplete, std::format("{} of {} rebuilt keys from our files, our tome {}", rebuiltServed, rebuilt, tome ? "in" : "not in"));
        return;
    }
    if (!added.empty() && !tome) {
        // The block's previs is the engine's own (it kept the vanilla tome loaded, lab u7e-edit9: 6 tomes registered, none asked
        // for), which knows nothing of the chunks this row added. Their objects keep their own 3D and the added art hides: the
        // cell looks and culls as vanilla. Without the hide both would draw, so a failed hide drops the cell.
        if (engine_.SetKeyArtHidden(run.cell, added, true)) {
            Stats().Add(Counter::AddedKeysHeld);
            Log().Once(LogLevel::Info, "inject:addedNoTome", run.cell,
                       "cell {:08X}: our tome of its block is not in the engine yet: its {} added keys stay hidden, their objects keep their own 3D",
                       run.cell, added.size());
        } else {
            Fail(run, Refusal::EngineCallFailed, "the added keys' art could not be hidden");
        }
        return;
    }
    run.ourArt = true;
    if (options_.twoTier) Cull(run, plan);
    if (!run.counted) {
        run.counted = true;
        Stats().Add(run.lateInjected ? Counter::CellsRebuilt : Counter::CellsRepaired);
        Log().Info("cell {:08X} ({}): {} keys, {} refs, {}, {}", run.cell, Name(plan.cls), plan.keys.size(), plan.refs.size(),
                   plan.BakedArt() ? "baked art" : "engine art", run.lateInjected ? "built at the safe point" : "kept at load");
    }
}

void Injector::Cull(Run& run, const CellPlan& plan) {
    auto* flags = engine_.Flags();
    if (!flags) return;
    std::vector<DrawnShape> shapes;
    for (const auto& ref : plan.refs) {
        if (!ref.keep3d) continue;
        shapes.clear();
        if (!engine_.CollectDrawnShapes(ref.form, shapes)) continue;
        for (const auto& shape : shapes) {
            // A mesh no chunk holds (skinned, animated, a billboard, particles) keeps drawing and casting from the object's own 3D.
            if (!shape.chunkable) {
                Stats().Add(Counter::TwoTierKeptUnbaked);
                continue;
            }
            MergeCandidate candidate;
            candidate.kind = ObjectKind::Activator;
            candidate.ownsCollision = shape.ownsCollision;
            if (const auto decision = Record(CanHide(candidate)); !decision) continue;
            if (flags->Set(shape.node, kAppCulled, true, run.cell, kAppCulled) == FlagRegistry::SetResult::Set) Stats().Add(Counter::TwoTierCulled);
        }
    }
}

void Injector::Uncull(const CellPlan& plan) {
    auto* flags = engine_.Flags();
    if (!flags) return;
    std::vector<DrawnShape> shapes;
    for (const auto& ref : plan.refs) {
        if (!ref.keep3d) continue;
        shapes.clear();
        if (!engine_.CollectDrawnShapes(ref.form, shapes)) continue;
        for (const auto& shape : shapes) flags->UndoNode(shape.node, kAppCulled);
    }
    flags->ForgetCell(plan.cell);  // nodes no longer in the 3D are gone: forget them without touching them
}

void Injector::Reset() noexcept {
    try {
        runs_.clear();
        dropQueue_.clear();
        droppedCells_.clear();
        refusedCells_.clear();
        suspendedBlocks_.clear();  // every cell's date comes from its record again; drops of the new load suspend anew
        suspendedCells_.clear();
        pollCells_.clear();
        pollCell_ = pollRef_ = 0;
        if (auto* flags = engine_.Flags()) flags->ForgetAll();
    } catch (...) {
    }
}

}  // namespace fobj::inject
