// Faster Objects FO4: activity counters and their snapshot.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Counters.h"

#include "core/Cache.h"

#include <Windows.h>

#include <array>
#include <format>

namespace fobj {
namespace {
constexpr std::array<std::string_view, static_cast<std::size_t>(Counter::Count)> kCounterNames{
    "safePoint.frames", "safePoint.itemsRun", "safePoint.itemsDeferred", "safePoint.overBudgetFrames", "safePoint.threadViolations",
    "safety.exceptionsCaught",
    "events.queued", "events.dropped", "events.offMainThread", "events.cellAttached", "events.cellDetached", "events.workshopPlaced",
    "events.workshopDestroyed", "events.workshopMoved",
    "load.started", "load.finished", "load.injectionOpened", "load.stateResets",
    "cache.filesWritten", "cache.writeFailures", "cache.filesVerified", "cache.verifyFailures", "cache.orphansRemoved",
    "cache.rebakesNeeded",
    "cells.scanned", "inject.addedKeysHeld", "inject.changesOwn3D", "cells.repaired", "cells.rebuilt", "cells.keysInjected", "cells.refsMerged", "cells.drops", "cells.heldForOtherOwner",
    "cells.precombinesOffByIni",
    "flags.set", "flags.undone", "flags.leftToOthers", "flags.held",
    "inject.plansLoaded", "inject.plansRefused", "inject.filesRegistered", "inject.filesServed", "inject.wipesPrevented", "inject.datesWritten",
    "inject.cellsVerified", "inject.extrasCreated", "inject.artAttached", "inject.refsHidden", "inject.previsRestored", "inject.previsForcedOff", "inject.previsSuspendedBlocks", "inject.previsSuspendedCells",
    "changes.seen", "changes.onPlanRefs", "changes.refsReAdded", "twoTier.culled", "twoTier.uncullEvents",
    "twoTier.keptUnbaked",
    "inject.tomesRegistered", "inject.tomesServed", "inject.preloadsSkipped",
    "inject.swapsChecked", "inject.swapsPolled", "changes.materialSwap", "settlement.objectsSwapped", "settlement.objectsLeftOut",
    "pipeline.runs", "pipeline.sessionHits", "pipeline.pluginsParsed", "pipeline.holds", "pipeline.publishes", "pipeline.cellsNotSelected", "pipeline.cellsKept", "pipeline.cellsBaked",
    "pipeline.cellsReused", "pipeline.planned.wiped", "pipeline.planned.stale", "pipeline.planned.staleOverwrite", "pipeline.planned.missingInterior", "pipeline.planned.augmented",
    "pipeline.planned.listed", "pipeline.refused.wiped", "pipeline.refused.stale", "pipeline.refused.staleOverwrite", "pipeline.refused.missingInterior", "pipeline.refused.augmented",
    "pipeline.refused.listed", "bake.refusals", "bake.faults",
    "bake.diskLow",
    "pipeline.tomesBaked", "pipeline.tomesReused", "pipeline.tomesRefused",
    "pipeline.planned.replacedMesh", "pipeline.refused.replacedMesh",
    "pipeline.planned.missingExterior", "pipeline.refused.missingExterior",
    "scaled.hits", "scaled.unscaled", "scaled.requested", "scaled.produced", "scaled.wanted", "scaled.refused",
    "cull.frames", "cull.framesActive", "cull.framesPrevisOn", "cull.framesFast", "cull.framesLowYield", "cull.framesNoCalibration", "cull.framesNotReady",
    "cull.fadeTested", "cull.fadeHidden", "cull.meshTested", "cull.meshHidden", "cull.visibleSkipped", "cull.untested", "cull.moversNoted", "cull.excludedShader",
    "cull.captures", "cull.capturesSkipped", "cull.readbacks", "cull.gridBuilds", "cull.gridLate", "cull.gridStale", "cull.gridJump",
    "cull.boxesRegistered", "cull.boxesEdge", "cull.boxesNoModel", "cull.boxesWaiting", "cull.boxesInvalid", "cull.boxPasses", "cull.boxReadbacks", "cull.boxStale", "cull.boxShifted", "cull.boxMeshReads",
    "cull.auditFrames", "cull.auditChecked", "cull.falseCulls", "cull.falsePixels2", "cull.falsePixels4", "cull.falsePixels16", "cull.falsePixels64",
    "cull.chunkTables", "cull.chunksKnown", "cull.previsOffCalls",
    "cull.vis.tablesLoaded", "cull.vis.manifestsLoaded",
    "cull.vis.cellsWithoutTable", "cull.vis.refused.tableFormat", "cull.vis.refused.tableHash", "cull.vis.refused.wrongCell", "cull.vis.refused.loadOrder", "cull.vis.refused.noManifest", "cull.vis.refused.manifestFormat",
    "cull.vis.refused.manifestHash", "cull.vis.refused.chunkList", "cull.vis.refused.chunkCount", "cull.vis.refused.bound", "cull.vis.refused.changed", "cull.vis.refused.occluderCell",
    "cull.vis.cellsVerified", "cull.vis.tablesLive", "cull.vis.framesAnswered", "cull.vis.framesWaiting", "cull.vis.framesNoTable",
    "cull.vis.lookups", "cull.vis.chunksHidden", "cull.vis.boundKept", "cull.vis.nearKept", "cull.vis.loadMicros",
    "cull.exact.frames", "cull.exact.offFrames", "cull.exact.skippedMoved", "cull.exact.skippedOther", "cull.exact.overflowFrames",
    "cull.exact.objectsChecked", "cull.exact.allPixels", "cull.exact.wrongPixels", "cull.exact.wrongObjects", "cull.exact.wrongChunks", "cull.exact.distinctWrongObjects", "cull.exact.distinctWrongChunks",
    "cull.exact.controlFrames", "cull.exact.controlAllPixels", "cull.exact.controlWrongPixels", "cull.exact.controlWrongObjects",
    "cull.vis.cellsWiped", "cull.vis.chunksOutsideRule",
    "cull.box.drawn", "cull.box.passed", "cull.box.failed", "cull.box.boundChanged", "cull.box.plainDrawn", "cull.box.plainFailed",
    "cull.hiddenReused", "cull.framesRested", "cull.framesStill",
    "cull.feed.launchesSkipped", "cull.feed.framesReplaced", "cull.feed.framesUmbra", "cull.feed.framesNoAnswer", "cull.feed.framesFiltered", "cull.feed.framesFailed",
    "cull.feed.ids", "cull.feed.idsHidden", "cull.feed.idsOutside", "cull.feed.idsUnknown", "cull.feed.idsExpanded", "cull.feed.shadowIds", "cull.feed.rainIds",
    "cull.feed.dynamicTests", "cull.feed.dynamicVisible", "cull.feed.sets", "cull.feed.setsInFrame", "cull.feed.setIds", "cull.feed.logOverflows",
    "cull.feed.microsStatic", "cull.feed.microsDynamic", "cull.feed.microsShadow", "cull.feed.microsFilter", "cull.feed.microsSet",
    "cull.framesSeatOut", "cull.seatSwitches",
    "cull.feed.mainReused", "cull.feed.castersReused", "cull.feed.castersBuilt", "cull.feed.setNodesRead",
    "cull.feed.microsShadowDynamic", "cull.feed.microsCasters", "cull.feed.microsResolve", "cull.feed.castersWorstMicros",
    "cull.feed.setWorstMicros", "cull.feed.setsSame",
    "cull.framesSeatOutOfCode", "cull.seatNodesSettled",
    "cull.mainWorstMicros", "cull.mainFramesOverBudget", "cull.jobHookWorstMicros", "cull.seatSwitchWorstMicros", "cull.cellsWalked",
    "cull.feed.occluded", "cull.feed.occlusionCaptures", "cull.feed.occlusionNoGrid", "cull.feed.microsPyramid",
    "cull.feed.occlusionRebuilt", "cull.feed.moversMerged", "cull.feed.moversOverflow",
    "cull.feed.landRows", "cull.feed.landNotFed", "cull.feed.terrainBlocked",
    "cull.feed.callbackIds", "cull.feed.callbackIdsNoRow", "cull.feed.nullNodeRows", "cull.feed.trackedIdsFed", "cull.feed.trackedFramesFed", "cull.feed.trackedIdsUmbra",
    "cull.feed.trackedFramesUmbra",
    "cull.feed.refsHidden", "cull.policy.switches", "cull.policy.previsCalls", "cull.policy.framesVanilla", "cull.policy.framesFeed", "cull.policy.framesTable",
    "cull.feed.microsSunRead", "cull.feed.microsShadowWrite", "cull.feed.mapsMoved",
    "cull.feed.dynamicTestsMain", "cull.feed.dynamicVisibleMain", "cull.feed.dynamicTestsSun", "cull.feed.dynamicVisibleSun", "cull.feed.dynamicTestsRain", "cull.feed.dynamicVisibleRain",
    "cull.feed.umbraTests", "cull.feed.umbraVisible",
    "cull.mainMicros",
    "sizeCull.frames", "sizeCull.framesActive", "sizeCull.framesIdle",
    "sizeCull.lodTested", "sizeCull.lodSkipped", "sizeCull.groupsTested", "sizeCull.groupsSkipped", "sizeCull.grassShapesTested", "sizeCull.shapesSkipped",
    "sizeCull.held", "sizeCull.nearKept", "sizeCull.unprojectable", "sizeCull.memoryFull", "sizeCull.listFull", "sizeCull.bytesRestored",
    "sizeCull.grassUnder2", "sizeCull.grassUnder4", "sizeCull.grassUnder8", "sizeCull.grassUnder16", "sizeCull.grassUnder32",
    "sizeCull.lodUnder2", "sizeCull.lodUnder4", "sizeCull.lodUnder8", "sizeCull.lodUnder16", "sizeCull.lodUnder32",
    "sizeCull.micros", "sizeCull.sampledFrames",
    "sizeCull.diag.seen", "sizeCull.diag.ordered", "sizeCull.diag.noProperty", "sizeCull.diag.alwaysDraw", "sizeCull.diag.skinned", "sizeCull.diag.excludedShader",
    "sizeCull.diag.instanced", "sizeCull.diag.instancedNotGrass", "sizeCull.diag.lodObjects", "sizeCull.diag.lodLandscape", "sizeCull.diag.neither",
    "sizeCull.diag.instancedAlwaysDraw",
};
constexpr std::array<std::string_view, static_cast<std::size_t>(Refusal::Count)> kRefusalNames{
    "refused.addressMismatch", "refused.hookNotChainable", "refused.otherCombinerOwnsCell", "refused.bakerFaulted", "refused.refusedFile",
    "refused.cacheMismatch", "refused.notMainThread", "refused.loadInProgress", "refused.water", "refused.sky", "refused.lod", "refused.far",
    "refused.sortedEffect", "refused.collisionOwner", "refused.animated", "refused.oddMesh", "refused.crossRoom", "refused.crossPortal",
    "refused.crossPrevisCluster", "refused.lightSetMismatch",
    "refused.planFileMissing", "refused.planFileBlocks", "refused.planPathUnusable", "refused.keyMismatch", "refused.noExtraData",
    "refused.refMissing", "refused.refNotInCell", "refused.refStale", "refused.refMoved", "refused.cellNotAttached", "refused.artTimeout",
    "refused.artIncomplete", "refused.engineCall", "refused.extraAlreadyThere",
    "refused.refMaterialChanged", "refused.refObjectMods", "refused.refSwapUnknown",
    "refused.tomeNotServed",
};
constexpr std::array<std::string_view, static_cast<std::size_t>(Feature::Count)> kFeatureNames{
    "safePoint", "events", "cache", "repairWiped", "rebuildMissing", "runtimeChanges", "moreObjectTypes", "settlements", "pipeline", "cull", "sizeCull",
};

#pragma pack(push, 4)
struct SharedHeader {
    std::uint32_t magic;     // 'FOB4'
    std::uint32_t version;   // 1
    std::uint32_t pid;
    volatile LONG sequence;  // odd while a write is in progress
    std::uint32_t length;    // text bytes that follow the header
    std::uint32_t capacity;
};
#pragma pack(pop)
constexpr std::uint32_t kMagic = 0x34424F46;  // "FOB4"
constexpr std::size_t kMappingSize = 64 * 1024;
}  // namespace

std::string_view Name(Counter c) noexcept { return kCounterNames[static_cast<std::size_t>(c)]; }
std::string_view Name(Refusal r) noexcept { return kRefusalNames[static_cast<std::size_t>(r)]; }
std::string_view Name(Feature f) noexcept { return kFeatureNames[static_cast<std::size_t>(f)]; }

void Counters::SetState(std::string_view state) {
    std::scoped_lock guard(lock_);
    state_ = state;
}

void Counters::SetFeatureActivity(Feature f, std::initializer_list<Counter> activity) {
    std::scoped_lock guard(lock_);
    activity_[Index(f)].assign(activity.begin(), activity.end());
}

void Counters::SetExtraLines(std::string lines) {
    std::scoped_lock guard(lock_);
    extra_ = std::move(lines);
}

std::optional<std::uint64_t> Counters::GetByName(std::string_view name) const {
    for (std::size_t i = 0; i < kCounterNames.size(); ++i)
        if (kCounterNames[i] == name) return values_[i].load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kRefusalNames.size(); ++i)
        if (kRefusalNames[i] == name) return refusals_[i].load(std::memory_order_relaxed);
    if (name == "safePoint.worstFrameMicros") return worstFrameMicros_.load(std::memory_order_relaxed);
    if (name == "safePoint.pending") return pending_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kFeatureNames.size(); ++i)
        if (name == std::format("feature.{}.enabled", kFeatureNames[i])) return enabled_[i].load(std::memory_order_relaxed) ? 1 : 0;
    return std::nullopt;
}

std::string Counters::SnapshotText(std::string_view header) const {
    std::string out(header);
    if (!out.empty() && out.back() != '\n') out += '\n';
    {
        std::scoped_lock guard(lock_);
        out += std::format("state={}\n", state_);
    }
    for (std::size_t i = 0; i < kCounterNames.size(); ++i) out += std::format("{}={}\n", kCounterNames[i], values_[i].load(std::memory_order_relaxed));
    out += std::format("safePoint.worstFrameMicros={}\nsafePoint.pending={}\n", worstFrameMicros_.load(std::memory_order_relaxed),
                       pending_.load(std::memory_order_relaxed));
    for (std::size_t i = 0; i < kRefusalNames.size(); ++i)
        out += std::format("{}={}\n", kRefusalNames[i], refusals_[i].load(std::memory_order_relaxed));
    for (std::size_t i = 0; i < kFeatureNames.size(); ++i)
        out += std::format("feature.{}.enabled={}\n", kFeatureNames[i], enabled_[i].load(std::memory_order_relaxed) ? 1 : 0);
    std::string idle;
    for (const auto& name : IdleEnabledFeatures()) idle += (idle.empty() ? "" : ",") + name;
    out += std::format("idleEnabledFeatures={}\n", idle);
    {
        std::scoped_lock guard(lock_);
        out += extra_;
    }
    return out;
}

std::string Counters::Line() const {
    std::string out;
    {
        std::scoped_lock guard(lock_);
        out = "state=" + state_;
    }
    for (std::size_t i = 0; i < kCounterNames.size(); ++i)
        if (const auto v = values_[i].load(std::memory_order_relaxed)) out += std::format(" {}={}", kCounterNames[i], v);
    if (const auto worst = worstFrameMicros_.load(std::memory_order_relaxed)) out += std::format(" safePoint.worstFrameMs={:.3f}", worst / 1000.0);
    for (std::size_t i = 0; i < kRefusalNames.size(); ++i)
        if (const auto v = refusals_[i].load(std::memory_order_relaxed)) out += std::format(" {}={}", kRefusalNames[i], v);
    return out;
}

std::vector<std::string> Counters::IdleEnabledFeatures() const {
    std::vector<std::string> out;
    std::scoped_lock guard(lock_);
    for (std::size_t f = 0; f < kFeatureNames.size(); ++f) {
        if (!enabled_[f].load(std::memory_order_relaxed)) continue;
        bool active = false;
        for (const auto c : activity_[f]) active = active || values_[Index(c)].load(std::memory_order_relaxed) != 0;
        if (!active) out.emplace_back(kFeatureNames[f]);
    }
    return out;
}

void Counters::ResetForTest() noexcept {
    for (auto& v : values_) v.store(0);
    for (auto& v : refusals_) v.store(0);
    for (auto& v : enabled_) v.store(false);
    worstFrameMicros_.store(0);
    pending_.store(0);
    std::scoped_lock guard(lock_);
    extra_.clear();
}

Counters& Stats() {
    static Counters* instance = new Counters();  // never freed: read by the log and snapshot threads until the process ends
    return *instance;
}

// ---- snapshot ---------------------------------------------------------------------------------------------------------

std::wstring SnapshotMappingName(std::uint32_t pid) { return std::format(L"Local\\RuntimeBaker.Counters.{}", pid); }

bool SnapshotPublisher::Open(std::uint32_t pid, const std::filesystem::path& file) {
    Close();
    file_ = file;
    const auto name = SnapshotMappingName(pid);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(kMappingSize), name.c_str());
    if (!mapping) return false;
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, kMappingSize);
    if (!view) {
        CloseHandle(mapping);
        return false;
    }
    mapping_ = mapping;
    view_ = view;
    auto* header = static_cast<SharedHeader*>(view_);
    header->magic = kMagic;
    header->version = 1;
    header->pid = pid;
    header->sequence = 0;
    header->length = 0;
    header->capacity = static_cast<std::uint32_t>(kMappingSize - sizeof(SharedHeader));
    return true;
}

void SnapshotPublisher::Publish(std::string_view text) noexcept {
    if (view_) {
        auto* header = static_cast<SharedHeader*>(view_);
        const auto length = static_cast<std::uint32_t>(std::min<std::size_t>(text.size(), header->capacity));
        InterlockedIncrement(&header->sequence);  // odd: writing
        std::memcpy(static_cast<char*>(view_) + sizeof(SharedHeader), text.data(), length);
        header->length = length;
        InterlockedIncrement(&header->sequence);  // even: complete
    }
    if (!file_.empty()) AtomicWriteFile(file_, text);
}

void SnapshotPublisher::Close() noexcept {
    if (view_) UnmapViewOfFile(view_);
    if (mapping_) CloseHandle(static_cast<HANDLE>(mapping_));
    view_ = mapping_ = nullptr;
}

std::optional<std::string> ReadSnapshot(std::uint32_t pid) {
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, SnapshotMappingName(pid).c_str());
    if (!mapping) return std::nullopt;
    std::optional<std::string> out;
    if (const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, kMappingSize)) {
        const auto* header = static_cast<const SharedHeader*>(view);
        for (int attempt = 0; attempt < 100 && header->magic == kMagic; ++attempt) {
            const LONG before = header->sequence;  // a plain read: the view is read-only (no interlocked write)
            MemoryBarrier();
            if (before & 1) {
                Sleep(0);
                continue;
            }
            std::string text(static_cast<const char*>(view) + sizeof(SharedHeader), std::min(header->length, header->capacity));
            MemoryBarrier();
            const LONG after = header->sequence;
            if (before == after) {
                out = std::move(text);
                break;
            }
        }
        UnmapViewOfFile(view);
    }
    CloseHandle(mapping);
    return out;
}

}  // namespace fobj
