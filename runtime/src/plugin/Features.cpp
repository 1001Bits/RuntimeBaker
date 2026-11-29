// Faster Objects FO4: wires the injection (src/inject) to the safe point, the event queue and the settings.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/Features.h"

#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "inject/Injector.h"
#include "plugin/Engine.h"
#include "plugin/GameSettings.h"
#include "plugin/InjectEngine.h"
#include "plugin/PipelineHost.h"

#include <chrono>
#include <format>
#include <memory>
#include <unordered_set>

namespace fobj::features {
namespace {
bool g_anyEnabled = false;
// Main thread. The cells attached now, as the attach and detach events tell: a save load in the same place refreshes the cells
// it keeps attached (their art is queued again) and sends no attach event (only TESObjectCELL::AttachToWorld and ::Detach send
// one, OG og88), so the set outlives the session reset.
std::unordered_set<std::uint32_t>* g_attachedCells = new std::unordered_set<std::uint32_t>();

bool g_heldForOther = false;
Settings g_settings;
std::shared_ptr<const inject::PlanTable> g_plans;
inject::Injector* g_injector = nullptr;  // never freed: engine threads may still read the plan table it shares at exit

void ScheduleStep(std::uint32_t cell, std::uint64_t ticket) {
    const auto pushed = engine::Work().Push("inject step", [cell, ticket]() noexcept {
        if (g_injector) g_injector->Step(cell, ticket);
    });
    if (!pushed) Log().Once(LogLevel::Warn, "inject:queueFull", cell, "work queue full: cell {:08X} waits for its next attach", cell);
}

std::shared_ptr<const inject::PlanTable> LoadListedPlans(const Settings& s) {
    std::vector<std::string> bad;
    const auto cells = inject::ParseCellList(s.injectCells, &bad);
    for (const auto& item : bad) Log().Warn("sInjectCells: '{}' is not a form id (ignored)", item);
    if (cells.empty()) return nullptr;
    const auto root = ResolveCacheRoot(s.cacheLocation, Wide(s.cacheFolder));
    if (root.error) {
        Stats().Refuse(Refusal::PlanPathUnusable);
        Log().Warn("no cache folder ({}): the listed cells stay with the engine", root.detail);
        return nullptr;
    }
    const auto begin = std::chrono::steady_clock::now();
    std::vector<inject::CellPlan> plans;
    for (const auto cell : cells) {
        auto load = inject::LoadCellPlan(root.path, cell, s.serveBakedFiles);
        if (!load.plan) {
            Stats().Add(Counter::PlansRefused);
            Stats().Refuse(load.refusal);
            Log().Warn("cell {:08X}: plan refused, {}: {}", cell, Name(load.refusal), load.detail);
            continue;
        }
        Stats().Add(Counter::PlansLoaded);
        Log().Info("cell {:08X}: plan with {} keys, {} refs, {} files{}", cell, load.plan->keys.size(), load.plan->refs.size(), load.plan->files.size(),
                   load.plan->folder.empty() ? "" : " in " + load.plan->folder);
        plans.push_back(std::move(*load.plan));
    }
    Log().Info("plans read in {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count());
    return plans.empty() ? nullptr : std::make_shared<const inject::PlanTable>(std::move(plans));
}
}  // namespace

bool SettlementsOn() noexcept { return g_anyEnabled && g_settings.settlements; }

CellOwners& Owners() {
    static CellOwners* instance = new CellOwners();
    return *instance;
}

void Configure(const Settings& s, bool otherOwnsPrecombines, std::string_view otherOwner) {
    g_settings = s;
    // Settlements need the whole chain: the worker (bPipeline), its files (bServeBakedFiles), a tome for the new chunks (bBakePrevis)
    // and the hiding of the objects' drawn shapes (bMoreObjectTypes).
    // And the runtime must be able to hide the added keys' art (ReadLoadedKeys / SetKeyArtHidden, where the attached-art layout was
    // read: inject_engine::AttachedArtReadable): without it a row that does not go through leaves its added chunks attached beside
    // the objects' own 3D (versions research, 17 Nov). Off elsewhere.
    const bool hideReady = inject_engine::AttachedArtReadable();
    const bool settlementsReady = s.settlements && s.pipeline && s.serveBakedFiles && s.bakePrevis && s.moreObjectTypes && hideReady;
    if (s.settlements && !settlementsReady) {
        if (hideReady) Log().Warn("bSettlements=1 needs bPipeline, bServeBakedFiles, bBakePrevis and bMoreObjectTypes: the feature stays off");
        else Log().Warn("bSettlements=1: this game version cannot hide a settlement's added art yet: the feature stays off");
    }
    g_settings.settlements = settlementsReady;
    Stats().SetFeatureEnabled(Feature::Settlements, settlementsReady);
    Stats().SetFeatureActivity(Feature::RepairWiped, {Counter::CellsRepaired, Counter::WipesPrevented});
    Stats().SetFeatureActivity(Feature::RebuildMissing, {Counter::CellsRebuilt, Counter::KeysInjected});
    Stats().SetFeatureActivity(Feature::RuntimeChanges, {Counter::Drops, Counter::ChangesSeen});
    Stats().SetFeatureActivity(Feature::MoreObjectTypes, {Counter::TwoTierCulled, Counter::RefsMerged});
    Stats().SetFeatureActivity(Feature::Settlements, {Counter::RefsMerged});
    Stats().SetFeatureActivity(Feature::Pipeline, {Counter::PipelineRuns});
    g_heldForOther = otherOwnsPrecombines && s.yieldToOtherCombiners;
    if (g_heldForOther) {
        Owners().SetGlobalOwner(otherOwner);
        Log().Warn("{} builds precombines in this game: every cell feature of Runtime Baker holds (one owner per cell)", otherOwner);
    } else if (otherOwnsPrecombines) {
        Log().Warn("{} builds precombines, and bYieldToOtherCombiners=0: cells it owns are still never touched twice", otherOwner);
    }
    const bool asked = s.repairWipedCells || s.rebuildMissingCells || s.runtimeChanges || s.moreObjectTypes || s.pipeline;
    if (!asked || g_heldForOther) {
        if (s.pipeline && g_heldForOther) {
            Stats().Add(Counter::CellsHeldForOtherOwner);
            Log().Warn("pipeline: no scan and no bake this session: {} owns precombines", otherOwner);
        }
        g_anyEnabled = false;
        return;
    }
    g_anyEnabled = true;
    Stats().SetFeatureEnabled(Feature::RepairWiped, s.repairWipedCells);
    Stats().SetFeatureEnabled(Feature::RebuildMissing, s.rebuildMissingCells);
    Stats().SetFeatureEnabled(Feature::RuntimeChanges, s.runtimeChanges);
    Stats().SetFeatureEnabled(Feature::MoreObjectTypes, s.moreObjectTypes);
    Stats().SetFeatureEnabled(Feature::Pipeline, s.pipeline);
    inject::InjectOptions options;
    options.lateInject = s.rebuildMissingCells;
    options.changes = s.runtimeChanges;
    options.twoTier = s.moreObjectTypes;
    options.previsMode = s.previsMode;
    options.artTimeoutFrames = s.artTimeoutFrames;
    options.maxDropsPerFrame = s.maxDropsPerFrame;
    options.verifyBatch = s.verifyBatch;
    options.checkSwaps = s.checkMaterialSwaps;
    options.owners = &Owners();
    inject_engine::SetAttachedCells(g_attachedCells);
    g_injector = new inject::Injector(inject_engine::Engine(), options, &ScheduleStep);
    if (s.pipeline) {
        // sInjectCells is the pipeline's list now. What the last launch learned, for wipes before the worker can run.
        g_plans = pipeline_host::EarlyPlans(s);
    } else {
        g_plans = LoadListedPlans(s);
    }
    if (g_plans) g_injector->SetPlans(g_plans);
    inject_engine::SetPlans(g_plans.get());
}

void InstallHooks() {
    if (!g_anyEnabled) return;
    if (!engine::SafePointInstalled()) {
        Log().Warn("no safe point: the cell features stay off");
        g_anyEnabled = false;
        return;
    }
    inject_engine::InstallHooks(g_settings);
    // The early table's tomes prove previs for their cells only while they can be served: without both hooks, the same rows
    // without tomes (their baked art then has previs forced off, as before tomes existed).
    if (g_plans && !g_plans->VisPlans().empty() && !inject_engine::TomesServable()) {
        std::vector<inject::CellPlan> plans(g_plans->Plans().begin(), g_plans->Plans().end());
        PublishTable(std::make_shared<const inject::PlanTable>(std::move(plans)));
    }
}

void OnDataReady() {
    if (!g_anyEnabled) return;
    // Every INI is in by now, each plugin's own included (Scrap Everything's and Spring Cleaning's INI options). With precombines off
    // the engine attaches no combined art at all (bUseCombinedObjects gates TESObjectCELL::QueueCombinedObjectArt, AttachCombinedObjectArt,
    // IsCombinedObjectRef and the geometry loader, OG Ghidra og-inioff2): every row would fail its art check and switch previs off
    // around itself, and every bake would be wasted. With bReenableGamePrecombines (and bRuntimeChanges, which shows a cell's separate
    // objects once one of its precombined objects is scrapped) both settings are turned back on here instead: every engine reader of
    // either value reads it as a cell or object loads or draws (OG Ghidra og-inioff2/og-inioff4: TESObjectCELL::InitItem, AddReference,
    // the geometry load tasks, BSPreCulledObjects), none at startup, and no cell has loaded before the main menu.
    if (const auto combined = game_settings::Bool("bUseCombinedObjects:General"); combined && !*combined) {
        if (g_settings.reenableGamePrecombines && g_settings.runtimeChanges && game_settings::SetBool("bUseCombinedObjects:General", true)) {
            Log().Info("an INI turned precombines off (bUseCombinedObjects=0 in Fallout4.ini, Fallout4Prefs.ini, Fallout4Custom.ini or a mod's own "
                       "INI): turned back on (bReenableGamePrecombines=1). An object scrapped out of a precombine still disappears: its cell "
                       "shows its separate objects from then on");
        } else {
            Stats().Add(Counter::PrecombinesOffByIni);
        Log().Warn("the game's INI turns precombines off (bUseCombinedObjects=0; Scrap Everything's and Spring Cleaning's INI options set it): every cell "
                   "feature of Runtime Baker stays off this session. Without that line the game uses precombines again, and Runtime Baker keeps the "
                   "objects a scrap mod makes scrappable out of the cells it rebuilds, so they can still be scrapped");
            PublishTable(std::make_shared<const inject::PlanTable>(std::vector<inject::CellPlan>{}));
            g_anyEnabled = false;
            return;
        }
    }
    // Previs off for the whole game (bUsePreCulledObjects=0, Scrap Everything's "preculling" INI option): BSPreCulledObjects shows
    // everything, so a tome of ours would never be read. Turned back on like precombines; otherwise the precombine repairs still pay.
    bool previsOff = false;
    if (const auto previs = game_settings::Bool("bUsePreCulledObjects:Display"); previs && !*previs) {
        if (g_settings.reenableGamePrecombines && game_settings::SetBool("bUsePreCulledObjects:Display", true))
            Log().Info("an INI turned previs off (bUsePreCulledObjects=0): turned back on (bReenableGamePrecombines=1)");
        else
            previsOff = true;
    }
    if (g_settings.serveBakedFiles && g_plans) inject_engine::RegisterPlanFiles(*g_plans, g_settings);
    // The early table's tome ids: engine code, so not before the data load (InjectEngine.cpp, g_visIdsReady).
    inject_engine::ReadyVisIds();
    if (!g_settings.pipeline) return;
    Settings settings = g_settings;
    if (previsOff && settings.bakePrevis) {
        settings.bakePrevis = false;
        Log().Info("the game's INI turns previs off (bUsePreCulledObjects=0): no previs is baked this session");
    }
    pipeline_host::Start(settings);
}

void PublishPlans(std::vector<inject::CellPlan> plans) {
    if (!g_anyEnabled || !g_injector) return;
    auto table = std::make_shared<const inject::PlanTable>(std::move(plans));
    if (g_settings.serveBakedFiles) inject_engine::RegisterPlanFiles(*table, g_settings);
    PublishTable(std::move(table));
}

void PublishTable(std::shared_ptr<const inject::PlanTable> table) {
    if (!g_anyEnabled || !g_injector || !table) return;
    // The first table too (the plans read at kPostLoad): hooks may still be reading any of them.
    static auto* old = new std::vector<std::shared_ptr<const inject::PlanTable>>();
    if (g_plans) old->push_back(g_plans);
    g_plans = std::move(table);
    old->push_back(g_plans);
    g_injector->SetPlans(g_plans);
    inject_engine::SetPlans(g_plans.get());
}

void OnEvent(const EngineEvent& event) noexcept {
    if (!g_anyEnabled || !g_injector) return;
    try {
        if (event.kind == EventKind::CellPostAttach) g_attachedCells->insert(event.formId);
        if (event.kind == EventKind::CellPostDetach) g_attachedCells->erase(event.formId);
    } catch (...) {
    }
    // Where the player is, for the worker's order of work: also during a load (that is when the cells around the player attach).
    if (event.kind == EventKind::CellPostAttach && g_settings.pipeline) pipeline_host::OnCellAttached(event.formId);
    if (g_settings.pipeline && (event.kind == EventKind::WorkshopPlaced || event.kind == EventKind::WorkshopDestroyed || event.kind == EventKind::WorkshopMoved))
        pipeline_host::OnWorkshopEdit(event.formId, event.otherFormId);
    // During a load nothing starts: when injection opens, OnInjectionOpened picks up what is attached by then.
    if (!engine::Load().InjectionAllowed()) return;
    switch (event.kind) {
    case EventKind::CellPostAttach:
    case EventKind::CellPreDetach:
    case EventKind::CellPostDetach: g_injector->OnCellEvent(event.kind, event.formId); break;
    case EventKind::RefDisabled:
    case EventKind::RefEnabled:
    case EventKind::RefMoved:
    case EventKind::RefRotated:
    case EventKind::RefChangedSpace: g_injector->OnRefChange(event.kind, event.formId, event.otherFormId); break;
    case EventKind::WorkshopDestroyed:
    case EventKind::WorkshopMoved: {
        // The sink only knows the item; a workshop item that is a precombined ref is what matters here.
        const auto cell = inject_engine::CombinedCellOf(event.formId);
        if (cell) g_injector->OnRefChange(event.kind, event.formId, cell);
        break;
    }
    default: break;
    }
}

void NoteLoadAttached(std::vector<std::uint32_t> cells) noexcept {
    try {
        for (const auto cell : cells) g_attachedCells->insert(cell);
    } catch (...) {
    }
}

void OnInjectionOpened() noexcept {
    if (!g_anyEnabled || !g_injector) return;
    inject_engine::SetChangeHooksOpen(true);
    g_injector->OnInjectionOpened();
    if (g_settings.pipeline && !g_attachedCells->empty()) {
        try {
            const std::vector<std::uint32_t> cells(g_attachedCells->begin(), g_attachedCells->end());
            std::uint32_t attached = 0;
            for (const auto cell : cells) {
                inject::CellFacts facts;
                if (!inject_engine::Engine().ReadCell(cell, facts) || !facts.attached) {
                    g_attachedCells->erase(cell);
                    continue;
                }
                pipeline_host::OnCellAttached(cell);
                ++attached;
            }
            Log().Info("load: {} attached cells handed to the pipeline ({} known)", attached, cells.size());
        } catch (...) {
        }
    }
}

void OnFrame() noexcept {
    if (g_anyEnabled && g_settings.pipeline) pipeline_host::Tick();
    if (!g_anyEnabled || !g_injector || !engine::Load().InjectionAllowed()) return;
    g_injector->OnFrame();
}

void OnLoadStarting() noexcept {
    // Here, on whatever thread the load starts on, and not in Reset: a load that starts off the main thread resets at the safe
    // point after it, when the engine has already asked for this load's tomes and files (lab u7e-edit11: our tome served by id,
    // then forgotten, so the cell took it for the engine's own). Plain data under their own locks.
    inject_engine::ForgetServedTomes();
    if (g_anyEnabled && g_settings.pipeline) pipeline_host::OnLoadStarting();
}

void Reset() noexcept {
    try {
        Owners().Reset();
    } catch (...) {
    }
    if (g_settings.pipeline) pipeline_host::OnQueueCleared();
    if (!g_anyEnabled || !g_injector) return;
    inject_engine::SetChangeHooksOpen(false);
    g_injector->Reset();
    if (g_plans) g_plans->ClearKept();
}

bool MayTouchCell(std::uint32_t cell) noexcept {
    if (!g_anyEnabled || !engine::Load().InjectionAllowed()) return false;
    try {
        return Owners().Claim(cell);
    } catch (...) {
        return false;
    }
}

}  // namespace fobj::features
