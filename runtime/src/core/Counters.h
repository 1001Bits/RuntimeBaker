// Faster Objects FO4: activity counters per feature (lesson hiz-eye-drop-bug: features silently doing nothing; checklist
// 16 "a run where a feature did nothing fails"). Counted lock-free from any thread; shown in the log's counters line and
// published as a text snapshot in shared memory and a file that the lab harness reads and asserts on.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fobj {

enum class Counter : std::uint16_t {
    // the safe point and its work queue
    SafePointFrames, SafePointItemsRun, SafePointItemsDeferred, SafePointOverBudgetFrames, ThreadViolations, ExceptionsCaught,
    // engine events (queued as plain data)
    EventsQueued, EventsDropped, EventsOffMainThread, CellAttached, CellDetached, WorkshopPlaced, WorkshopDestroyed, WorkshopMoved,
    // save/load
    LoadsStarted, LoadsFinished, InjectionOpened, StateResets,
    // cache
    CacheFilesWritten, CacheWriteFailures, CacheFilesVerified, CacheVerifyFailures, CacheOrphansRemoved, CacheRebakesNeeded,
    // cell features (stubs in this build)
    CellsScanned, AddedKeysHeld, ChangesOwn3D, CellsRepaired, CellsRebuilt, KeysInjected, RefsMerged, Drops, CellsHeldForOtherOwner,
    PrecombinesOffByIni,  // the game's INI turns precombines off (bUseCombinedObjects=0): every cell feature stays off
    // scene flags (Ownership.h)
    FlagsSet, FlagsUndone, FlagsLeftToOthers, FlagsHeld,
    // injection (src/inject, src/plugin/InjectEngine)
    PlansLoaded, PlansRefused, FilesRegistered, FilesServed, WipesPrevented, DatesWritten, CellsVerified, ExtrasCreated, ArtAttached,
    RefsHidden, PrevisRestored, PrevisForcedOff, PrevisSuspendedBlocks, PrevisSuspendedCells, ChangesSeen, ChangesOnPlanRefs, RefsReAdded, TwoTierCulled, TwoTierUncullEvents,
    TwoTierKeptUnbaked,  // meshes of a two-tier reference no chunk holds (skinned, animated, billboard, particles): left drawing
    TomesRegistered, TomesServed,
    PreloadsSkipped,  // cells whose row adds keys: the engine's index preload skipped, so their art loads with our keys
    // material swaps and object mods (parity B): plan refs compared at verify and by the poll of active cells, changes the poll found,
    // settlement objects handed over with a swap of their own, and left out (object mods, or a swap that could not be read)
    SwapsChecked, SwapsPolled, SwapChanges, SettlementObjectsSwapped, SettlementObjectsLeftOut,
    // the worker pipeline (src/pipeline): one pair per class it repairs
    PipelineRuns, PipelineSessionHits, PipelinePluginsParsed, PipelineHolds, PipelinePublishes, PipelineCellsNotSelected, PipelineCellsKept, PipelineCellsBaked,
    PipelineCellsReused, PipelinePlannedWiped, PipelinePlannedStale, PipelinePlannedStaleOverwrite, PipelinePlannedMissingInterior, PipelinePlannedAugmented,
    PipelinePlannedListed, PipelineRefusedWiped, PipelineRefusedStale, PipelineRefusedStaleOverwrite, PipelineRefusedMissingInterior, PipelineRefusedAugmented,
    PipelineRefusedListed, BakeRefusals, BakeFaults,
    BakeDiskLow,  // the bake stopped for the session: the cache drive fell below iMinFreeDiskMB
    // the pipeline's tomes (previs of the blocks and interiors whose precombines it rebuilt)
    PipelineTomesBaked, PipelineTomesReused, PipelineTomesRefused,
    // bClassReplacedMeshes: cells planned and refused for a mesh replaced since their precombines were built
    PipelinePlannedReplacedMesh, PipelineRefusedReplacedMesh,
    // bClassMissingExteriors: mods' own exterior cells planned and refused
    PipelinePlannedMissingExterior, PipelineRefusedMissingExterior,
    // scaled collision: from the cache, the unscaled copy used and counted, asked of the engine, made by the engine; still lacked by
    // the session's cells at a launch, refused by the engine
    ScaledHits, ScaledUnscaled, ScaledRequested, ScaledProduced, ScaledWanted, ScaledRefused,
    // the culler (src/cull). Frames: seen, worked, sat out by reason.
    CullFrames, CullFramesActive, CullFramesPrevisOn, CullFramesFast, CullFramesLowYield, CullFramesNoCalibration, CullFramesNotReady,
    // objects: fade nodes and meshes tested and hidden, skipped by the visible table, asked before the frame's grid was ready
    CullFadeTested, CullFadeHidden, CullMeshTested, CullMeshHidden, CullVisibleSkipped, CullUntested, CullMoversNoted, CullExcludedShader,
    // the Hi-Z grid
    CullCaptures, CullCapturesSkipped, CullReadbacks, CullGridBuilds, CullGridLate, CullGridStale, CullGridJump,
    // the box test
    CullBoxesRegistered, CullBoxesEdge, CullBoxesNoModel, CullBoxesWaiting, CullBoxesInvalid, CullBoxPasses, CullBoxReadbacks, CullBoxStale, CullBoxShifted, CullBoxMeshReads,
    // the audit
    CullAuditFrames, CullAuditChecked, CullFalseCulls, CullFalsePixels2, CullFalsePixels4, CullFalsePixels16, CullFalsePixels64,
    // the seat's chunk table and previs off
    CullChunkTables, CullChunksKnown, PrevisOffCalls,
    // iCullMode 3, the visibility tables. Files read; attached cells without a table of their own (no refusal: a camera there has no answer, nothing else changes); then why a
    // cell hides nothing, once per cell (the order of VisRefusal, VisTables.h)
    CullVisTablesLoaded, CullVisManifestsLoaded,
    CullVisCellsWithoutTable, CullVisRefusedTableFormat, CullVisRefusedTableHash, CullVisRefusedWrongCell, CullVisRefusedLoadOrder, CullVisRefusedNoManifest, CullVisRefusedManifestFormat,
    CullVisRefusedManifestHash, CullVisRefusedChunkList, CullVisRefusedChunkCount, CullVisRefusedBound, CullVisRefusedChanged, CullVisRefusedOccluderCell,
    // cells checked against their manifest, tables that went live, frames with an answer, with a table waiting for its cells, and with no table for the camera
    CullVisCellsVerified, CullVisTablesLive, CullVisFramesAnswered, CullVisFramesWaiting, CullVisFramesNoTable,
    // chunks: looked up, hidden, kept though the table hid them (their live bound was not the manifest's; nearer than fNearExempt); the worker's time reading files
    CullVisLookups, CullVisChunksHidden, CullVisBoundKept, CullVisNearKept, CullVisLoadMicros,
    // the exact audit: frames compared, frames drawn with the culler off, comparisons not made (the camera moved; anything else), audit frames with more culls than the list holds
    CullExactFrames, CullExactOffFrames, CullExactSkippedMoved, CullExactSkippedOther, CullExactOverflowFrames,
    // hidden objects compared; pixels nearer with the culler off, anywhere and in a hidden object's sphere; the objects and chunks responsible, per frame and distinct
    CullExactObjectsChecked, CullExactAllPixels, CullExactWrongPixels, CullExactWrongObjects, CullExactWrongChunks, CullExactDistinctWrongObjects, CullExactDistinctWrongChunks,
    // the same comparison between two frames both with the culler off: the check's own noise
    CullExactControlFrames, CullExactControlAllPixels, CullExactControlWrongPixels, CullExactControlWrongObjects,
    // iCullMode 3: covered cells with no combined art, their references standing in; chunks found outside the same-chunk rule in cells that passed
    CullVisCellsWiped, CullVisChunksOutsideRule,
    // the box test, from the results read back: boxes drawn, passed, failed; failed but its bound changed since, so not applied. Plain: on sampled frames, against the target before erosion
    CullBoxDrawn, CullBoxPassed, CullBoxFailed, CullBoxBoundChanged, CullBoxPlainDrawn, CullBoxPlainFailed,
    // hidden verdicts read from the cache, frames that paid only for the seat's inert path and the frame's gates, and frames whose camera stayed within half a pixel
    CullHiddenReused, CullFramesRested, CullFramesStill,
    // iFeedMode (CullEngine.cpp): previs's query skipped for a table's answer, frames answered that way, frames previs ran, frames with no table answer once the query was skipped,
    // frames filtered (mode 1), frames whose answer failed
    CullFeedLaunchesSkipped, CullFeedFramesReplaced, CullFeedFramesUmbra, CullFeedFramesNoAnswer, CullFeedFramesFiltered, CullFeedFramesFailed,
    // ids handed to the main view; chunks the table hid; ids outside the frustum; ids registered since the set was read (kept unseen); ids the engine looks up in every file
    CullFeedIds, CullFeedIdsHidden, CullFeedIdsOutside, CullFeedIdsUnknown, CullFeedIdsExpanded, CullFeedShadowIds, CullFeedRainIds,
    // dynamic objects' boxes answered and found visible; static sets read (at the safe point, in the frame), the set's size (a gauge), id log overruns
    CullFeedDynamicTests, CullFeedDynamicVisible, CullFeedSets, CullFeedSetsInFrame, CullFeedSetIds, CullFeedLogOverflows,
    // microseconds: the main list, the dynamic queries, the sun's and rain's lists, the mode 1 filter, the static set at the safe point
    CullFeedMicrosStatic, CullFeedMicrosDynamic, CullFeedMicrosShadow, CullFeedMicrosFilter, CullFeedMicrosSet,
    // iSeatHook=1: frames the culler would have worked while the seat was out of the code, and times it went in or out
    CullFramesSeatOut, CullSeatSwitches,
    // the main list reused for an unmoved camera; the sun's static casters reused and built; nodes read by the static set's reads (new rows and the refreshed eighth)
    CullFeedMainReused, CullFeedCastersReused, CullFeedCastersBuilt, CullFeedSetNodesRead,
    // microseconds: the sun's dynamic query (part of microsShadow), the casters' builds (part of it too), the chunk rows resolved to the table's bits (part of microsStatic);
    // the slowest caster build so far (a gauge)
    CullFeedMicrosShadowDynamic, CullFeedMicrosCasters, CullFeedMicrosResolve, CullFeedCastersWorstMicros,
    // the slowest static set read so far (a gauge); reads that found the set as it was
    CullFeedSetWorstMicros, CullFeedSetsSame,
    // iSeatHook=1: frames the seat's hook was out of the game's code; fade nodes whose meshes all stood visible, kept as one visible verdict
    CullFramesSeatOutOfCode, CullSeatNodesSettled,
    // our main thread: the worst frame of ours so far (microseconds, a gauge), frames where ours passed 5 ms; the slowest seat or feed hook call on a job thread (a gauge);
    // the slowest switch of the seat in or out of the code (a gauge); cells whose chunk walk was done again (their preCombined array changed)
    CullMainWorstMicros, CullMainFramesOverBudget, CullJobHookWorstMicros, CullSeatSwitchWorstMicros, CullCellsWalked,
    // iFeedDynamicOcclusion: dynamic boxes our Hi-Z hid; depth captures for it; frames with no usable grid; microseconds building its pyramid (main thread)
    CullFeedOccluded, CullFeedOcclusionCaptures, CullFeedOcclusionNoGrid, CullFeedMicrosPyramid,
    // its pyramid: built for another camera than the query's (built again, waited for); movers merged above the reduce's limit; frames with too many to keep
    CullFeedOcclusionRebuilt, CullFeedMoversMerged, CullFeedMoversOverflow,
    // the landscape: LAND rows in the static set (rows with a visibility callback by id; a gauge), LAND ids the main list left out (self-check, every 32nd list),
    // safe points where the feed stood down because exterior cells were attached with no landscape in the set
    CullFeedLandRows, CullFeedLandNotFed, CullFeedTerrainBlocked,
    // BSPreCulledObjects' visibility callbacks: ids with one (a gauge), of those the ids with no row in the set (a gauge), id map entries in use without a node (a gauge);
    // ids the frame marked visible for them (TrackVisibility, read before CallVisibilityCallbacks clears them) and the frames counted, apart for frames the feed
    // answered and all others
    CullFeedCallbackIds, CullFeedCallbackIdsNoRow, CullFeedNullNodeRows, CullFeedTrackedIdsFed, CullFeedTrackedFramesFed, CullFeedTrackedIdsUmbra, CullFeedTrackedFramesUmbra,
    // references the table hid in the main list; sCellPolicyFile: switches, previs switched on or off, frames run as vanilla, feed, table
    CullFeedRefsHidden, CullPolicySwitches, CullPolicyPrevisCalls, CullPolicyFramesVanilla, CullPolicyFramesFeed, CullPolicyFramesTable,
    // microseconds, both part of microsShadow: reading the sun's direction, writing the sun's id list; map reads skipped because the engine's map changed while its
    // array was checked with the lock let go
    CullFeedMicrosSunRead, CullFeedMicrosShadowWrite, CullFeedMapsMoved,
    // the dynamic tests and their visible answers by buffer (dynamicTests and dynamicVisible are their sums): the main view, the sun, the rain
    CullFeedDynamicTestsMain, CullFeedDynamicVisibleMain, CullFeedDynamicTestsSun, CullFeedDynamicVisibleSun, CullFeedDynamicTestsRain, CullFeedDynamicVisibleRain,
    // frames Umbra's own query answered (framesUmbra): the box tests passed on to Umbra's own test during that query (every buffer of the engine's), and those it found visible
    CullFeedUmbraTests, CullFeedUmbraVisible,
    // our main thread: the microseconds of our own code, every frame's summed (per frame: over safePoint.frames)
    CullMainMicros,
    // [SizeCull] (src/cull/SizeCull*): frames seen, measured, sat out (a load, a free camera, an orthographic view, no output size, a fault)
    SizeCullFrames, SizeCullFramesActive, SizeCullFramesIdle,
    // object-LOD shapes and grass groups measured and left out; grass shapes seen at AddP1, and grass shapes whose every group went (not added, or not registered)
    SizeCullLodTested, SizeCullLodSkipped, SizeCullGroupsTested, SizeCullGroupsSkipped, SizeCullGrassShapesTested, SizeCullShapesSkipped,
    // left out only thanks to the band above the threshold; kept for being nearer than fMinDistance, for reaching the near plane; not remembered (the table's two slots
    // held others), not cleared (the frame's list was full); engine bytes set back after the world pass
    SizeCullHeld, SizeCullNearKept, SizeCullUnprojectable, SizeCullMemoryFull, SizeCullListFull, SizeCullBytesRestored,
    // what would go at 2, 4, 8, 16 and 32 output pixels, grass groups and object-LOD shapes apart (iMode=1 only; each counts what is under its size, beyond fMinDistance)
    SizeCullGrassUnder2, SizeCullGrassUnder4, SizeCullGrassUnder8, SizeCullGrassUnder16, SizeCullGrassUnder32,
    SizeCullLodUnder2, SizeCullLodUnder4, SizeCullLodUnder8, SizeCullLodUnder16, SizeCullLodUnder32,
    // the culling threads' time in the test, all threads together, summed over the sampled frames (every 7th; per frame: micros over sampledFrames)
    SizeCullMicros, SizeCullSampledFrames,
    // its diagnosis, on the sampled frames: shapes handed to the test and each fact on its own (SizeCull.h Reason): ordered-group state, no shader property,
    // always draw, skinned, water or sky shader, multistream, multistream whose shader is not grass, the LOD-objects and LOD-landscape flags, neither
    // multistream nor LOD objects, multistream and always draw at once
    SizeCullDiagSeen, SizeCullDiagOrdered, SizeCullDiagNoProperty, SizeCullDiagAlwaysDraw, SizeCullDiagSkinned, SizeCullDiagExcludedShader, SizeCullDiagInstanced,
    SizeCullDiagInstancedNotGrass, SizeCullDiagLodObjects, SizeCullDiagLodLandscape, SizeCullDiagNeither, SizeCullDiagInstancedAlwaysDraw,
    Count
};

enum class Refusal : std::uint16_t {
    AddressMismatch, HookNotChainable, OtherCombinerOwnsCell, BakerFaulted, RefusedFile, CacheMismatch, NotMainThread,
    LoadInProgress, ExcludedWater, ExcludedSky, ExcludedLod, ExcludedFar, ExcludedSortedEffect, ExcludedCollisionOwner,
    ExcludedAnimated, ExcludedOddMesh, CrossRoom, CrossPortal, CrossPrevisCluster, LightSetMismatch,
    // injection: why a cell stayed with what the engine did
    PlanFileMissing, PlanFileBlocks, PlanPathUnusable, KeyMismatch, NoExtraData, RefMissing, RefNotInCell, RefStale, RefMoved, CellNotAttached,
    ArtTimeout, ArtIncomplete, EngineCallFailed, ExtraAlreadyThere,
    // a plan ref's material swap is not the one the bake applied; it carries object mods; its swap cannot be read (this game version,
    // or a plan that does not say which swap the bake used)
    RefMaterialChanged, RefObjectMods, RefSwapUnknown,
    // an exterior row whose keys are all new (a mod's cell built from nothing) waits for our tome of its block, and it was not in the game
    TomeNotServed,
    Count
};

// Features whose "enabled but idle" state fails a lab run.
enum class Feature : std::uint8_t { SafePoint, Events, Cache, RepairWiped, RebuildMissing, RuntimeChanges, MoreObjectTypes, Settlements, Pipeline, Cull, SizeCull, Count };

std::string_view Name(Counter counter) noexcept;    // "safePoint.frames"
std::string_view Name(Refusal refusal) noexcept;    // "refused.water"
std::string_view Name(Feature feature) noexcept;    // "repairWiped"

class Counters {
public:
    void Add(Counter c, std::uint64_t n = 1) noexcept { values_[Index(c)].fetch_add(n, std::memory_order_relaxed); }
    void Refuse(Refusal r, std::uint64_t n = 1) noexcept { refusals_[Index(r)].fetch_add(n, std::memory_order_relaxed); }
    std::uint64_t Get(Counter c) const noexcept { return values_[Index(c)].load(std::memory_order_relaxed); }
    std::uint64_t Get(Refusal r) const noexcept { return refusals_[Index(r)].load(std::memory_order_relaxed); }
    // Gauges: last values, not sums.
    void SetWorstFrameMicros(std::uint64_t value) noexcept { worstFrameMicros_.store(value, std::memory_order_relaxed); }
    void SetPending(std::uint64_t value) noexcept { pending_.store(value, std::memory_order_relaxed); }
    void SetState(std::string_view state);  // "loading", "settling", "active", ...
    void SetFeatureEnabled(Feature f, bool on) noexcept { enabled_[Index(f)].store(on, std::memory_order_relaxed); }
    void SetFeatureActivity(Feature f, std::initializer_list<Counter> activity);  // which counters prove f did something
    // Lines a feature adds at the end of the snapshot (the culler's per-second values); replaces what it set before. Any thread.
    void SetExtraLines(std::string lines);

    std::optional<std::uint64_t> GetByName(std::string_view name) const;
    // Every value, one "name=value" per line, fixed order (the lab's file and shared memory format).
    std::string SnapshotText(std::string_view header) const;
    // The non-zero counters on one line (the log's counters line).
    std::string Line() const;
    // Features that are enabled but whose activity counters are all 0 (a lab run with any of these fails).
    std::vector<std::string> IdleEnabledFeatures() const;
    void ResetForTest() noexcept;

private:
    template <class E>
    static constexpr std::size_t Index(E e) noexcept { return static_cast<std::size_t>(e); }
    std::atomic<std::uint64_t> values_[static_cast<std::size_t>(Counter::Count)]{};
    std::atomic<std::uint64_t> refusals_[static_cast<std::size_t>(Refusal::Count)]{};
    std::atomic<bool> enabled_[static_cast<std::size_t>(Feature::Count)]{};
    std::vector<Counter> activity_[static_cast<std::size_t>(Feature::Count)];
    std::atomic<std::uint64_t> worstFrameMicros_{0}, pending_{0};
    mutable std::mutex lock_;  // state_, activity_ and extra_
    std::string state_{"boot"};
    std::string extra_;
};

Counters& Stats();

// Publishes snapshots for the lab: Local\FasterObjectsFO4.Counters.<pid> (a seqlock header + UTF-8 text) and a file
// written through temp + rename. Main or snapshot thread only (one writer).
class SnapshotPublisher {
public:
    bool Open(std::uint32_t pid, const std::filesystem::path& file);
    void Publish(std::string_view text) noexcept;
    void Close() noexcept;
    ~SnapshotPublisher() { Close(); }

private:
    void* mapping_{nullptr};
    void* view_{nullptr};
    std::filesystem::path file_;
};
std::wstring SnapshotMappingName(std::uint32_t pid);
// The lab side (and the self test): the current text, or nothing when the mapping does not exist.
std::optional<std::string> ReadSnapshot(std::uint32_t pid);

}  // namespace fobj
