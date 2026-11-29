// Faster Objects FO4: settings (Data\F4SE\Plugins\FasterObjectsFO4.ini). Lessons (report 1.13 code review, report 4):
// a non-throwing reader with typed defaults; a bad value costs only that setting (default + one warning, never
// "everything off"); the shipped INI is generated from the code defaults and the self test proves they are equal;
// bEnabled=0 stops all work (nothing beyond the version gate).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace fobj {

// Defaults (owner, 20 Nov: "everything should be on and we should validate everything"): every player-facing feature on, except the
// culler ([Cull] iCullMode, iFeedMode, iFeedDynamicOcclusion all 0; owner, 20 Nov): it is an opt-in measuring tool that needs chunk tables
// players do not have. Size culling ([SizeCull] iMode) is off too (owner, 21 Nov): grass by group was measured to skip nothing (z3-sizecount:
// 92% of groups within the near distance, the rest all over 32 px) and object LOD is not built yet. Lab and debug knobs (bForcePrevisOff, bAudit, bVisShadowCompare, dump
// files, bFeedInteriors) stay off. Nothing ships before each is validated.
struct Settings {
    // [General]
    bool enabled{true};       // bEnabled: 0 = the plugin does nothing (no hooks, no events, no bake, no cache)
    int logLevel{1};          // iLogLevel: 0 debug, 1 info, 2 warnings only
    // [Frame]
    double frameBudgetMs{2.0};  // fFrameBudgetMs: main-thread work per frame at the safe point
    int settleFrames{1};        // iSettleFrames: frames after a load before anything is injected
    bool threadAsserts{true};   // bThreadAsserts: count and log scene changes off the main thread
    // [Log]
    int countersIntervalSeconds{30};  // iCountersIntervalSeconds: counters line period (0 = off)
    // [Cache] (Paths.h PlanCacheRoot)
    int cacheLocation{0};     // iCacheLocation: 0 "Runtime Baker Cache" beside the game's executable (local app data when that cannot be written), 1 local app data, 2 sCacheFolder
    std::string cacheFolder;  // sCacheFolder: the folder of iCacheLocation=2 (absolute, never under Data); without an iCacheLocation key a folder here means 2
    // [Features] (all off until a lab run measured them)
    bool repairWipedCells{true};
    bool rebuildMissingCells{true};
    bool runtimeChanges{true};
    bool reenableGamePrecombines{true};  // bReenableGamePrecombines: an INI's bUseCombinedObjects=0 / bUsePreCulledObjects=0 turned back on
    bool moreObjectTypes{true};
    bool settlements{true};
    // [Inject] (only read when a [Features] switch above is on)
    std::string injectCells;      // sInjectCells: explicit cell form ids for the lab ("0000E12E, 0001F2A3"); empty = none
    bool serveBakedFiles{true};  // bServeBakedFiles: give listed cells the _OC files under <cache>\meshes\precombined\fobj
    int previsMode{1};            // iPrevisMode: 0 leave, 1 restore a proven date and force off unproven baked art, 2 always off
    int artTimeoutFrames{900};    // iArtTimeoutFrames: frames to wait for the engine to attach queued art
    int maxDropsPerFrame{4};      // iMaxDropsPerFrame: cells dropped at one safe point
    int verifyBatch{256};         // iVerifyBatch: refs checked or hidden per work item
    bool checkMaterialSwaps{true};  // bCheckMaterialSwaps: a ref's material swap and object mods must be the bake's, or its cell is refused
    // [Pipeline] (all off until a lab run measured them): find broken cells in the load order and repair them on a worker
    bool pipeline{true};               // bPipeline
    bool classWiped{true};             // bClassWiped: wiped cells (the engine's data stays when the build is unchanged)
    bool classStale{true};             // bClassStale
    bool classReplacedMeshes{true};    // bClassReplacedMeshes: precombines whose meshes a loose file or a later archive replaced
    bool classStaleOverwrite{true};    // bClassStaleOverwrite: an older build put back over a plugin's rebuild
    bool classMissingInteriors{true};  // bClassMissingInteriors: mods' own interiors without precombines
    bool classMissingExteriors{true};  // bClassMissingExteriors: mods' own exterior cells without precombines, with our previs of their blocks
    bool classAugmented{true};         // bClassAugmented: plugins added refs to an intact cell
    int bakeMemoryMb{256};              // iBakeMemoryMb: source meshes the bake holds before it empties its cache
    int scaledCollision{1};             // iScaledCollision: 0 unscaled copy (counted), 1 also ask the engine at the main menu
    bool cacheFullCheck{true};          // bCacheFullCheck: CRC and block check of every cached file each launch, not only its size
    int sessionsKept{8};                // iSessionsKept: load orders whose cache survives the sweep
    int bakeMode{0};                    // iBakeMode: 0 bake in the game, 1 offline only (RuntimeBakerOffline.exe bakes, the game never does)
    bool classStalePrevis{true};       // bClassStalePrevis: blocks whose previs-listed objects a plugin moved, deleted or disabled get a tome
    bool bakePrevis{true};             // bBakePrevis: bake our own previs (tomes) for blocks whose precombines the pipeline rebuilt
    int previsThreads{0};               // iPrevisThreads: tome bake threads while a game runs (0 = two)
    int previsMenuThreads{0};           // iPrevisMenuThreads: tome bake threads at the main menu (0 = the logical processors, less one)
    int minFreeDiskMB{4096};            // iMinFreeDiskMB: free space the bake leaves on the cache drive (0 = no check)
    // [Cull] (all off until a lab run measured them): runtime occlusion in the main view, and previs off everywhere
    int cullMode{0};              // iCullMode: 0 off, 1 sphere Hi-Z, 2 GPU box test, 3 the registered chunk table culler
    bool forcePrevisOff{false};   // bForcePrevisOff: previs off everywhere (as the console's tpc)
    bool cullAudit{false};        // bAudit: check what the culler hid against each audit frame's depth and count false culls
    int cullAuditEvery{8};        // iAuditEvery: frames per audit frame
    double cullAuditMaxShift{0.25};  // fAuditMaxShift: the exact audit compares two frames only if the camera moved less than this many pixels between them
    bool cullWithPrevis{false};   // bCullWithPrevis: the culler also works in cells where previs is on
    int cullGridWidth{128};       // iGridWidth: the Hi-Z grid's width; its height is half
    bool cullMeshes{true};        // bCullMeshes: also test the meshes of a fade node that stays (always on for the box test)
    double cullNearExempt{64.0};  // fNearExempt: nothing within this distance of the eye is hidden or hides anything
    bool cullExcludeMoving{true}; // bExcludeMoving: actors and doors never hide anything
    double cullMinFrameMs{5.0};   // fMinFrameMs: gate, the culler works only while the smoothed frame time is at least this (0 = always)
    double cullMinYield{0.01};    // fMinYield: gate, below this share of tested objects hidden, test only in probe bursts (0 = always)
    int cullProbeInterval{32};    // iProbeInterval: frames per probe cycle
    int cullProbeBurst{4};        // iProbeBurst: frames in it that test
    int cullVisibleRetest{8};     // iVisibleRetest: an object found visible is tested again after 1 to this many frames
    int cullHiddenRetest{4};      // iHiddenRetest: an object found hidden is tested again after this many frames while the camera stands still (0 or 1 = every frame)
    int cullStillEvery{4};        // iStillEvery: frames per depth capture and box pass while the camera stands still (1 = every frame)
    int cullMovingEvery{2};       // iMovingEvery: frames per depth capture and box pass while it moves (1 = every frame)
    int cullWaitMicros{0};        // iWaitMicros: how long a culling job waits for this frame's grid (0 = never)
    double cullBoxMaxShift{16.0}; // fBoxMaxShift: a box result is used while the eye stays this close to where it was drawn
    int cullBoxDownsample{2};     // iBoxDownsample: the box test's depth target is the rendered area divided by this
    int cullDepthConvention{0};   // iDepthConvention: 0 read from the renderer, 1 assume standard depth when it cannot be read
    int cullHistorySeconds{900};  // iHistorySeconds: per-second lines kept in the counter file
    bool yieldToOtherCullers{true};  // bYieldToOtherCullers: iCullMode stays off while another plugin culls, [SizeCull] while another culls by size or culls grass
    std::string cullVisTableFolder;  // sVisTableFolder: the baked visibility tables of iCullMode=3; empty: mode 3 stays off
    std::string cullVisPrevisDumpFile;  // sVisPrevisDumpFile: bVisShadowCompare=1, camera positions at which what previs hid is written to the log, chunk by chunk (empty: off)
    bool cullVisShadowCompare{false};  // bVisShadowCompare: iCullMode=3 hides nothing, previs stays on, and the table's answer is compared with previs's result
    bool cullVisWipedCellsOcclude{true};  // bVisWipedCellsOcclude: a table may count on a covered cell whose precombines were wiped, its references standing in for its chunks
    int cullFeedMode{0};          // iFeedMode: 0 off; 1 previs runs and the table takes its hidden chunks out of previs's list; 2 the table's answer replaces previs's query where a table covers the camera
    int cullSeatHook{1};          // iSeatHook: 0 the seat hooks every fade node and every mesh; 1 one gated hook per fade node, taken out of the code while the culler rests; 2 the same, never taken out
    int cullFeedDynamicOcclusion{0};  // iFeedDynamicOcclusion: iFeedMode=2, 1 = the dynamic objects the frustum passes are also tested against our Hi-Z of the statics' depth
    bool cullFeedInteriors{false};     // bFeedInteriors: iFeedMode=2 answers in interiors too (0: interiors keep the game's previs; the feed does not cull by rooms and portals)
    std::string cullCellPolicyFile;    // sCellPolicyFile: iFeedMode=2, per camera cell vanilla, feed or table with previs off (empty: feed everywhere)
    double cullFeedShadowMinRatio{0.0};  // fFeedShadowMinRatio: iFeedMode=2, an object whose size (radius, half a box diagonal) is below this share of its distance throws no sun shadow (0 = all do)
    // [SizeCull] (off until a lab run measured it): grass groups and object-LOD shapes of the main view too small on screen to matter are left out
    int sizeCullMode{0};                 // iMode: 0 off (nothing hooked), 1 count only (hides nothing), 2 skip
    double sizeCullGrassPixels{8.0};     // fGrassPixels: a grass group smaller than this many output pixels goes (0 = never)
    double sizeCullLodPixels{4.0};       // fLodPixels: an object-LOD shape smaller than this goes (0 = never)
    double sizeCullRestoreRatio{1.2};    // fRestoreRatio: one that went comes back only at this many times its threshold
    double sizeCullMinDistance{3000.0};  // fMinDistance: nothing nearer than this many units goes
    // [Compatibility]
    bool yieldToOtherCombiners{true};  // bYieldToOtherCombiners: hold cell features while F4FS/BROC/PBG own precombines
    bool chainHooks{true};             // bChainHooks: chain onto other plugins' hooks (0: refuse those features)
    // [Lab]
    bool counterSnapshot{true};  // bCounterSnapshot: shared-memory + file snapshot of the counters
    int snapshotIntervalMs{1000};
    bool labDriver{false};       // bLabDriver: LAB ONLY, with DTL_BENCH_DIR set: answer the bench probe's mailbox where the probe cannot (VR)
};

// One setting: where it lives, its type and range, and the member it fills.
struct SettingDef {
    enum class Kind : std::uint8_t { Bool, Int, Float, String };
    std::string_view section, key;  // key with its type prefix (bEnabled, iLogLevel, fFrameBudgetMs, sCacheFolder)
    Kind kind;
    double minimum, maximum;  // Int/Float only
    std::string_view comment;
    std::variant<bool Settings::*, int Settings::*, double Settings::*, std::string Settings::*> member;
};
std::span<const SettingDef> SettingDefs();

struct SettingsResult {
    Settings settings;
    std::vector<std::string> warnings;  // one per bad line; the plugin logs each once
    bool fileFound{false};
    std::vector<std::string_view> present;  // the keys (SettingDef::key) whose value was read and valid, each once
};

// Parses INI text (UTF-8, optional BOM). Never throws: an unreadable value keeps its default and adds one warning.
SettingsResult ParseSettings(std::string_view text) noexcept;
// Reads the file through a wide path; a missing file gives the defaults without a warning.
SettingsResult LoadSettings(const std::filesystem::path& path) noexcept;
// The shipped INI text, generated from SettingDefs() and the code defaults.
std::string ShippedIni();
// "bEnabled=1 iLogLevel=1 ..." for the log (every value as it is in effect).
std::string Describe(const Settings& settings);

// ---- the menus' file ----------------------------------------------------------------------------------------------------
// The MCM menu (package-data/MCM/Config/RuntimeBaker) and the F4SE Menu Framework page (plugin/MenuPage) show the same few
// settings and keep the player's choices in one file, Data\MCM\Settings\RuntimeBaker.ini (MCM writes only the keys the player
// changed, under the same sections as RuntimeBaker.ini). At startup the keys in that file override RuntimeBaker.ini; both the
// plugin and the offline tool apply it.
std::span<const std::string_view> MenuKeys() noexcept;
std::filesystem::path MenuSettingsPath(const std::filesystem::path& dataFolder);
struct MenuOverlay {
    std::vector<std::string> applied;  // "key=value" taken from the menus' file
    std::vector<std::string> ignored;  // keys there that no menu shows (left to RuntimeBaker.ini)
};
// Copies the menu keys `menu` read (SettingsResult::present) over `settings`. A key the file does not have keeps its value, so
// iCacheLocation stays as RuntimeBaker.ini (or its legacy sCacheFolder) set it when the file only names a folder.
MenuOverlay ApplyMenuSettings(Settings& settings, const SettingsResult& menu);
// INI text with [section] key set to value: the key's line replaced where it is, else added at the end of its section, else the
// section added at the end. Sections and keys compare case-insensitively; every other line stays as it was.
std::string SetIniValue(std::string_view text, std::string_view section, std::string_view key, std::string_view value);
struct MenuValue {
    std::string_view key;  // one of MenuKeys()
    std::string value;     // as the INI holds it: "1", "0", "2", a folder as typed (no quotes: MCM reads the line as it is)
};
// Writes the values into the menus' file, keeping what else it holds; the folder is created. Not on a game thread (file work).
// Data is written to here, unlike the cache: this file is MCM's, which writes it in place the same way.
std::error_code SaveMenuSettings(const std::filesystem::path& file, std::span<const MenuValue> values) noexcept;

}  // namespace fobj
