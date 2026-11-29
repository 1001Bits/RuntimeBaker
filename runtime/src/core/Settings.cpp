// Faster Objects FO4: settings reader and the shipped INI generator.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Settings.h"

#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <optional>
#include <unordered_set>

namespace fobj {
namespace {
using K = SettingDef::Kind;
// The table the reader and ShippedIni() share. Order: the shipped file's order. Comments: one line each, shipped as
// "; <comment>" above the key.
constexpr std::array kDefs{
    SettingDef{"General", "bEnabled", K::Bool, 0, 1, "1 = on. 0 = the plugin does nothing at all this session (no hooks, no events, no cache).",
               &Settings::enabled},
    SettingDef{"General", "iLogLevel", K::Int, 0, 2, "Log detail: 0 = debug, 1 = info, 2 = warnings only.", &Settings::logLevel},
    SettingDef{"Frame", "fFrameBudgetMs", K::Float, 0.1, 50, "Milliseconds of main-thread work per frame at the safe point.",
               &Settings::frameBudgetMs},
    SettingDef{"Frame", "iSettleFrames", K::Int, 1, 600, "Frames to wait after a load before anything is changed in the scene.",
               &Settings::settleFrames},
    SettingDef{"Frame", "bThreadAsserts", K::Bool, 0, 1, "1 = count and log any scene change that is not on the main thread.",
               &Settings::threadAsserts},
    SettingDef{"Log", "iCountersIntervalSeconds", K::Int, 0, 3600, "Seconds between counter lines in the log (0 = none).",
               &Settings::countersIntervalSeconds},
    SettingDef{"Cache", "iCacheLocation", K::Int, 0, 2,
               "Where the cache is kept: 0 = a folder called Runtime Baker Cache next to Fallout4.exe (Fallout4VR.exe for VR), outside Data, or %LOCALAPPDATA%\\RuntimeBaker when it cannot be written there; 1 = %LOCALAPPDATA%\\RuntimeBaker (RuntimeBakerVR for VR); 2 = the folder in sCacheFolder.",
               &Settings::cacheLocation},
    SettingDef{"Cache", "sCacheFolder", K::String, 0, 0,
               "The cache folder when iCacheLocation=2 (absolute, never inside Data). It may use %MO2% (the Mod Organizer 2 instance's base folder), %VORTEX% (Vortex's staging folder) and environment variables such as %LOCALAPPDATA%; if one cannot be resolved, local app data is used. Without an iCacheLocation line, a folder here means iCacheLocation=2.",
               &Settings::cacheFolder},
    SettingDef{"Features", "bRepairWipedCells", K::Bool, 0, 1, "1 = stop the engine wiping the precombines of the cells in sInjectCells or the pipeline's plans.",
               &Settings::repairWipedCells},
    SettingDef{"Features", "bRebuildMissingCells", K::Bool, 0, 1, "1 = give listed cells that have no precombine data our baked data after they attach.",
               &Settings::rebuildMissingCells},
    SettingDef{"Features", "bRuntimeChanges", K::Bool, 0, 1, "1 = when a precombined object is disabled, moved or scrapped, show the originals in its cell.",
               &Settings::runtimeChanges},
    SettingDef{"Features", "bReenableGamePrecombines", K::Bool, 0, 1, "1 = when any INI turns precombines or previs off (bUseCombinedObjects=0 or bUsePreCulledObjects=0 in Fallout4.ini, Fallout4Prefs.ini, Fallout4Custom.ini or a mod's own INI), turn them back on at startup; a scrapped object still disappears (needs bRuntimeChanges).",
               &Settings::reenableGamePrecombines},
    SettingDef{"Features", "bMoreObjectTypes", K::Bool, 0, 1, "1 = hide the drawn shapes of non-static objects that a baked chunk already draws.",
               &Settings::moreObjectTypes},
    SettingDef{"Features", "bSettlements", K::Bool, 0, 1, "1 = draw settlements' player-built objects from merged chunks, baked in the background (needs bPipeline, bServeBakedFiles, bBakePrevis and bMoreObjectTypes).",
               &Settings::settlements},
    SettingDef{"Inject", "sInjectCells", K::String, 0, 0, "Cell form ids the features above act on, separated by commas (lab list). Empty = none.",
               &Settings::injectCells},
    SettingDef{"Inject", "bServeBakedFiles", K::Bool, 0, 1, "1 = listed cells load their _OC files from <cache>\\meshes\\precombined\\fobj\\<cell>.",
               &Settings::serveBakedFiles},
    SettingDef{"Inject", "iPrevisMode", K::Int, 0, 2, "0 = leave previs dates alone, 1 = restore proven dates and turn previs off for unproven baked art, 2 = always off.",
               &Settings::previsMode},
    SettingDef{"Inject", "iArtTimeoutFrames", K::Int, 30, 36000, "Frames to wait for queued art before showing the originals again.",
               &Settings::artTimeoutFrames},
    SettingDef{"Inject", "iMaxDropsPerFrame", K::Int, 1, 64, "Cells that can go back to their originals at one safe point.", &Settings::maxDropsPerFrame},
    SettingDef{"Inject", "iVerifyBatch", K::Int, 8, 8192, "References checked or hidden per work item.", &Settings::verifyBatch},
    SettingDef{"Inject", "bCheckMaterialSwaps", K::Bool, 0, 1,
               "1 = a cell is refused when an object's material swap or object mods differ from what its precombine was baked with, or cannot be read on this game version; with bRuntimeChanges such a change during play takes the cell back to its originals. 0 = not checked: a repainted object can show its old material in a precombine.",
               &Settings::checkMaterialSwaps},
    SettingDef{"Pipeline", "bPipeline", K::Bool, 0, 1, "1 = find broken cells in the load order and repair them on a background thread; sInjectCells then adds cells to the classes below.",
               &Settings::pipeline},
    SettingDef{"Pipeline", "bClassWiped", K::Bool, 0, 1, "1 = repair wiped cells; the engine's own data stays when nothing else changed (needs bRepairWipedCells).", &Settings::classWiped},
    SettingDef{"Pipeline", "bClassStale", K::Bool, 0, 1, "1 = rebake cells whose objects a plugin changed after the precombines were built (needs bServeBakedFiles).", &Settings::classStale},
    SettingDef{"Pipeline", "bClassReplacedMeshes", K::Bool, 0, 1,
               "1 = rebake precombined cells whose meshes a loose file or a later archive replaced, so the new meshes and their collision show; nearest first, 200 cells a launch (needs bServeBakedFiles; replaced materials and textures already show and are not looked for).",
               &Settings::classReplacedMeshes},
    SettingDef{"Pipeline", "bClassStaleOverwrite", K::Bool, 0, 1, "1 = rebake cells where a later plugin put an older build back over a rebuild (needs bServeBakedFiles).",
               &Settings::classStaleOverwrite},
    SettingDef{"Pipeline", "bClassMissingInteriors", K::Bool, 0, 1, "1 = build precombines for mods' interiors that have none (needs bRebuildMissingCells and bServeBakedFiles).",
               &Settings::classMissingInteriors},
    SettingDef{"Pipeline", "bClassMissingExteriors", K::Bool, 0, 1,
               "1 = build precombines for mods' own exterior cells that have none, and previs for their blocks (needs bRebuildMissingCells, bServeBakedFiles and "
               "bBakePrevis). A cell uses them only once our previs of its block is in the game; until then it stays as the mod left it.",
               &Settings::classMissingExteriors},
    SettingDef{"Pipeline", "bClassAugmented", K::Bool, 0, 1, "1 = merge objects plugins added to an intact cell (needs bMoreObjectTypes and bServeBakedFiles).", &Settings::classAugmented},
    SettingDef{"Pipeline", "iBakeMemoryMb", K::Int, 32, 4096, "Megabytes of source meshes the background bake holds in memory.", &Settings::bakeMemoryMb},
    SettingDef{"Pipeline", "iScaledCollision", K::Int, 0, 1, "0 = a scaled object's collision stays unscaled when no scaled copy is cached (counted), 1 = also have the engine make the missing copies at the main menu of every launch (about 1.2 ms of the main thread per shape); the launch after that bakes them in.",
               &Settings::scaledCollision},
    SettingDef{"Pipeline", "bCacheFullCheck", K::Bool, 0, 1, "1 = check every cached file's contents each launch, 0 = only its size.", &Settings::cacheFullCheck},
    SettingDef{"Pipeline", "iSessionsKept", K::Int, 1, 64, "Load orders whose baked cells stay in the cache.", &Settings::sessionsKept},
    SettingDef{"Pipeline", "iBakeMode", K::Int, 0, 1,
               "0 = bake in the game, in the background. 1 = offline only: run RuntimeBakerOffline.exe after changing the load order; the game uses what it "
               "made and never bakes the load order itself. When the load order, archives, loose meshes or these settings changed since, the game shows "
               "one message and repairs nothing until the tool ran again. Settlement merges (bSettlements) still bake in the game when you build in a "
               "settlement (they need the settlement as it is), and scaled objects keep an unscaled collision copy; bSettlements=0 for no bake at all.",
               &Settings::bakeMode},
    SettingDef{"Pipeline", "bClassStalePrevis", K::Bool, 0, 1,
               "1 = also bake new previs where a plugin moved, deleted or disabled objects the previs was made with (needs bBakePrevis).", &Settings::classStalePrevis},
    SettingDef{"Pipeline", "bBakePrevis", K::Bool, 0, 1, "1 = bake new previs for the blocks and interiors whose precombines the pipeline rebuilt, so previs stays on there (needs bServeBakedFiles).",
               &Settings::bakePrevis},
    SettingDef{"Pipeline", "iPrevisThreads", K::Int, 0, 64, "Threads for baking previs while you play, at low priority: 0 = two.",
               &Settings::previsThreads},
    SettingDef{"Pipeline", "iPrevisMenuThreads", K::Int, 0, 64, "Threads for baking previs while the game sits at its main menu: 0 = all logical processors but one.",
               &Settings::previsMenuThreads},
    SettingDef{"Pipeline", "iMinFreeDiskMB", K::Int, 0, 1048576, "Free space in MB the bake always leaves on the cache drive: below it, baking stops for this session and the rest bakes at a later launch (0 = no check).",
               &Settings::minFreeDiskMB},
    SettingDef{"Cull", "iCullMode", K::Int, 0, 3, "Runtime occlusion in the main view: 0 = off, 1 = sphere Hi-Z, 2 = GPU box test, 3 = chunk table.", &Settings::cullMode},
    SettingDef{"Cull", "bForcePrevisOff", K::Bool, 0, 1, "1 = turn the game's previs off everywhere, as the console's tpc does.", &Settings::forcePrevisOff},
    SettingDef{"Cull", "bAudit", K::Bool, 0, 1, "1 = check what the culler hid against the depth of each audit frame and count false culls (uses the GPU on those frames).", &Settings::cullAudit},
    SettingDef{"Cull", "iAuditEvery", K::Int, 1, 600, "Frames per audit frame.", &Settings::cullAuditEvery},
    SettingDef{"Cull", "fAuditMaxShift", K::Float, 0, 64, "The audit draws the next frame with the culler off and compares the two only if the camera moved less than this many pixels; otherwise that comparison is skipped.", &Settings::cullAuditMaxShift},
    SettingDef{"Cull", "bCullWithPrevis", K::Bool, 0, 1, "1 = the culler also works where previs is on. 0 = cells with previs pay nothing.", &Settings::cullWithPrevis},
    SettingDef{"Cull", "iGridWidth", K::Int, 16, 1024, "Width of the Hi-Z grid; its height is half.", &Settings::cullGridWidth},
    SettingDef{"Cull", "bCullMeshes", K::Bool, 0, 1, "1 = also test the meshes of an object that stays (the box test always does).", &Settings::cullMeshes},
    SettingDef{"Cull", "fNearExempt", K::Float, 1, 4096, "Nothing within this distance of the eye is hidden or hides anything.", &Settings::cullNearExempt},
    SettingDef{"Cull", "bExcludeMoving", K::Bool, 0, 1, "1 = actors and doors never hide what stands behind them.", &Settings::cullExcludeMoving},
    SettingDef{"Cull", "fMinFrameMs", K::Float, 0, 100, "The culler works only while the smoothed frame time is at least this many milliseconds (0 = always).", &Settings::cullMinFrameMs},
    SettingDef{"Cull", "fMinYield", K::Float, 0, 1, "Below this share of tested objects hidden, test only in probe bursts (0 = always test).", &Settings::cullMinYield},
    SettingDef{"Cull", "iProbeInterval", K::Int, 2, 3600, "Frames per probe cycle.", &Settings::cullProbeInterval},
    SettingDef{"Cull", "iProbeBurst", K::Int, 1, 3600, "Frames of a probe cycle that test.", &Settings::cullProbeBurst},
    SettingDef{"Cull", "iVisibleRetest", K::Int, 0, 64, "An object found visible is tested again after 1 to this many frames (0 or 1 = every frame).", &Settings::cullVisibleRetest},
    SettingDef{"Cull", "iHiddenRetest", K::Int, 0, 64, "An object found hidden is tested again after this many frames while the camera stands still (0 or 1 = every frame).", &Settings::cullHiddenRetest},
    SettingDef{"Cull", "iStillEvery", K::Int, 1, 64, "Frames per depth capture and box pass while the camera stands still (1 = every frame).", &Settings::cullStillEvery},
    SettingDef{"Cull", "iMovingEvery", K::Int, 1, 8, "Frames per depth capture and box pass while the camera moves (1 = every frame).", &Settings::cullMovingEvery},
    SettingDef{"Cull", "iWaitMicros", K::Int, 0, 5000, "How long a culling job waits for this frame's grid, in microseconds (0 = never).", &Settings::cullWaitMicros},
    SettingDef{"Cull", "fBoxMaxShift", K::Float, 0, 512, "A box test result is used while the eye stays this close to where it was drawn.", &Settings::cullBoxMaxShift},
    SettingDef{"Cull", "iBoxDownsample", K::Int, 1, 8, "The box test's depth target is the rendered area divided by this.", &Settings::cullBoxDownsample},
    SettingDef{"Cull", "iDepthConvention", K::Int, 0, 1, "0 = read the depth convention from the renderer, 1 = assume standard depth when it cannot be read.", &Settings::cullDepthConvention},
    SettingDef{"Cull", "iHistorySeconds", K::Int, 0, 3600, "Per-second culler lines kept in the counter file.", &Settings::cullHistorySeconds},
    SettingDef{"Cull", "bYieldToOtherCullers", K::Bool, 0, 1, "1 = the culler stays off while another plugin culls, and size culling while another plugin culls by size or culls grass.", &Settings::yieldToOtherCullers},
    SettingDef{"Cull", "sVisTableFolder", K::String, 0, 0, "Folder of the baked visibility tables for iCullMode=3 (absolute). Empty = mode 3 stays off.", &Settings::cullVisTableFolder},
    SettingDef{"Cull", "bVisShadowCompare", K::Bool, 0, 1, "1 = with iCullMode=3 previs stays on and the table hides nothing: its answer is compared with what previs left, in the counter file.", &Settings::cullVisShadowCompare},
    SettingDef{"Cull", "sVisPrevisDumpFile", K::String, 0, 0, "With bVisShadowCompare=1: a file of camera positions, lines 'name cell x y z yaw'. Once per position, when the camera comes within 64 units, the log gets what previs hid, chunk by chunk, over the table's bits. Empty = off.", &Settings::cullVisPrevisDumpFile},
    SettingDef{"Cull", "bVisWipedCellsOcclude", K::Bool, 0, 1, "1 = a table may count on a covered cell whose precombines were wiped: its references stand in for its chunks. 0 = such a table never answers.", &Settings::cullVisWipedCellsOcclude},
    SettingDef{"Cull", "iFeedMode", K::Int, 0, 2, "With iCullMode=3 and previs on: 0 = off, 1 = previs runs and the table removes the chunks it hides from previs's list, 2 = where a table covers the camera its answer replaces previs's query.", &Settings::cullFeedMode},
    SettingDef{"Cull", "iSeatHook", K::Int, 0, 2, "0 = the culler hooks every fade node and every mesh, 1 = one hook per fade node behind a camera check, taken out of the game's code while the culler rests, 2 = the same hook, never taken out (for lab comparisons).", &Settings::cullSeatHook},
    SettingDef{"Cull", "iFeedDynamicOcclusion", K::Int, 0, 1, "With iFeedMode=2: 1 = dynamic objects in view are also tested against the previous frames' depth of what stands still (Hi-Z), 0 = frustum only.", &Settings::cullFeedDynamicOcclusion},
    SettingDef{"Cull", "bFeedInteriors", K::Bool, 0, 1, "With iFeedMode=2: 1 = the feed answers in interiors too, 0 = interiors keep the game's previs (the feed does not cull by rooms and portals yet). A policy line for the cell wins.", &Settings::cullFeedInteriors},
    SettingDef{"Cull", "sCellPolicyFile", K::String, 0, 0, "With iFeedMode=2: a file of lines '<cell form id> <vanilla|feed|table>' (and 'default <run>') choosing per camera cell the game's previs, the feed, or the table with previs off. Empty = the feed everywhere.", &Settings::cullCellPolicyFile},
    SettingDef{"Cull", "fFeedShadowMinRatio", K::Float, 0, 0.05, "With iFeedMode=2: an object whose size is below this share of its distance from the camera throws no sun shadow (0 = off, as the game: every one in reach does; 0.002 is a test value).", &Settings::cullFeedShadowMinRatio},
    SettingDef{"SizeCull", "iMode", K::Int, 0, 2, "Leave out grass groups and distant object LOD too small on screen to matter: 0 = off, 1 = count only (hides nothing), 2 = on. Small objects can pop in and out.", &Settings::sizeCullMode},
    SettingDef{"SizeCull", "fGrassPixels", K::Float, 0, 32, "A grass or ground-cover group smaller than this many pixels on screen is left out (0 = never).", &Settings::sizeCullGrassPixels},
    SettingDef{"SizeCull", "fLodPixels", K::Float, 0, 32, "A distant object LOD shape smaller than this many pixels on screen is left out (0 = never).", &Settings::sizeCullLodPixels},
    SettingDef{"SizeCull", "fRestoreRatio", K::Float, 1, 2, "Something left out comes back only once it is this many times its threshold, so it does not flicker at the edge.", &Settings::sizeCullRestoreRatio},
    SettingDef{"SizeCull", "fMinDistance", K::Float, 0, 100000, "Nothing nearer than this many units is left out.", &Settings::sizeCullMinDistance},
    SettingDef{"Compatibility", "bYieldToOtherCombiners", K::Bool, 0, 1,
               "1 = leave cells alone while F4FS, Runtime Combiner or Precombines Be Gone build precombines.", &Settings::yieldToOtherCombiners},
    SettingDef{"Compatibility", "bChainHooks", K::Bool, 0, 1, "1 = work alongside other plugins' hooks at the same engine call.",
               &Settings::chainHooks},
    SettingDef{"Lab", "bCounterSnapshot", K::Bool, 0, 1, "1 = publish activity counters for test tools (shared memory and a file).",
               &Settings::counterSnapshot},
    SettingDef{"Lab", "iSnapshotIntervalMs", K::Int, 100, 60000, "Milliseconds between counter snapshots.", &Settings::snapshotIntervalMs},
    SettingDef{"Lab", "bLabDriver", K::Bool, 0, 1,
               "Test labs only: 1 = with DTL_BENCH_DIR set, run the test harness's console commands where its probe cannot (VR). Never needed in play.",
               &Settings::labDriver},
};

std::string_view Trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) text.remove_suffix(1);
    return text;
}

bool EqualsNoCase(std::string_view a, std::string_view b) { return a.size() == b.size() && Lower(a) == Lower(b); }

// A value without its trailing comment (";" or "#" after the value) and surrounding quotes.
std::string_view CleanValue(std::string_view value, bool text) {
    value = Trim(value);
    if (!text) {
        const auto comment = value.find_first_of(";#");
        if (comment != std::string_view::npos) value = Trim(value.substr(0, comment));
    }
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') || (value.front() == '\'' && value.back() == '\'')))
        value = value.substr(1, value.size() - 2);
    return value;
}

std::optional<bool> ParseBool(std::string_view v) {
    const auto l = Lower(v);
    if (l == "1" || l == "true" || l == "on" || l == "yes") return true;
    if (l == "0" || l == "false" || l == "off" || l == "no") return false;
    return std::nullopt;
}

std::optional<double> ParseNumber(std::string_view v, bool integer) {
    if (v.empty()) return std::nullopt;
    if (v.front() == '+') v.remove_prefix(1);
    double out = 0;
    if (integer) {
        long long n = 0;
        const auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), n);
        if (error != std::errc{} || end != v.data() + v.size()) return std::nullopt;
        out = static_cast<double>(n);
    } else {
        const auto [end, error] = std::from_chars(v.data(), v.data() + v.size(), out);
        if (error != std::errc{} || end != v.data() + v.size() || !std::isfinite(out)) return std::nullopt;
    }
    return out;
}

std::string DefaultText(const SettingDef& def) {
    const Settings defaults{};
    return std::visit(
        [&](auto member) -> std::string {
            const auto& value = defaults.*member;
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, bool>) return value ? "1" : "0";
            else if constexpr (std::is_same_v<T, int>) return std::to_string(value);
            else if constexpr (std::is_same_v<T, double>) return std::format("{}", value);
            else return value;
        },
        def.member);
}

std::string ValueText(const Settings& s, const SettingDef& def) {
    return std::visit(
        [&](auto member) -> std::string {
            const auto& value = s.*member;
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, bool>) return value ? "1" : "0";
            else if constexpr (std::is_same_v<T, int>) return std::to_string(value);
            else if constexpr (std::is_same_v<T, double>) return std::format("{}", value);
            else return "\"" + value + "\"";
        },
        def.member);
}
}  // namespace

std::span<const SettingDef> SettingDefs() { return kDefs; }

SettingsResult ParseSettings(std::string_view text) noexcept {
    SettingsResult result;
    try {
        if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
        if (text.size() >= 2 && ((text[0] == '\xFF' && text[1] == '\xFE') || (text[0] == '\xFE' && text[1] == '\xFF'))) {
            result.warnings.emplace_back("the INI is UTF-16; save it as UTF-8 (all settings keep their defaults)");
            return result;
        }
        std::string section;
        std::unordered_set<std::string> seen;  // lower "section/key" pairs read once: a repeated key warns, the last one wins
        std::size_t lineNo = 0;
        while (!text.empty()) {
            ++lineNo;
            const auto end = text.find('\n');
            auto line = Trim(text.substr(0, end));
            text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
            if (line.empty() || line.front() == ';' || line.front() == '#') continue;
            if (line.front() == '[') {
                const auto close = line.find(']');
                if (close == std::string_view::npos) {
                    result.warnings.push_back(std::format("line {}: section header without ']'", lineNo));
                    continue;
                }
                section = std::string(Trim(line.substr(1, close - 1)));
                continue;
            }
            const auto eq = line.find('=');
            if (eq == std::string_view::npos) {
                result.warnings.push_back(std::format("line {}: no '=' (ignored)", lineNo));
                continue;
            }
            const auto key = Trim(line.substr(0, eq));
            const SettingDef* def = nullptr;
            for (const auto& d : kDefs)
                if (EqualsNoCase(d.key, key) && EqualsNoCase(d.section, section)) def = &d;
            if (!def) {
                // A known key in the wrong section still counts, with a note (sections only group them).
                for (const auto& d : kDefs)
                    if (EqualsNoCase(d.key, key)) def = &d;
                if (!def) {
                    result.warnings.push_back(std::format("line {}: unknown setting [{}] {} (ignored)", lineNo, section, key));
                    continue;
                }
                result.warnings.push_back(std::format("line {}: {} belongs in [{}], read anyway", lineNo, def->key, def->section));
            }
            if (!seen.insert(Lower(std::string(def->section) + "/" + std::string(def->key))).second)
                result.warnings.push_back(std::format("line {}: {} is set again; the last value counts", lineNo, def->key));
            const auto value = CleanValue(line.substr(eq + 1), def->kind == K::String);
            bool ok = true;
            std::visit(
                [&](auto member) {
                    auto& target = result.settings.*member;
                    using T = std::decay_t<decltype(target)>;
                    if constexpr (std::is_same_v<T, bool>) {
                        if (const auto b = ParseBool(value)) target = *b;
                        else ok = false;
                    } else if constexpr (std::is_same_v<T, int> || std::is_same_v<T, double>) {
                        const auto n = ParseNumber(value, std::is_same_v<T, int>);
                        if (n && *n >= def->minimum && *n <= def->maximum) target = static_cast<T>(*n);
                        else ok = false;
                    } else {
                        target = std::string(value);
                    }
                },
                def->member);
            if (!ok) {
                // Lesson (code review E2 in the Skyrim plugin): one bad value costs only that setting.
                const Settings defaults{};
                std::visit([&](auto member) { result.settings.*member = defaults.*member; }, def->member);
                result.warnings.push_back(std::format("line {}: {}={} is not valid{}; using the default {}", lineNo, def->key, value,
                                                      def->kind == K::Int || def->kind == K::Float
                                                          ? std::format(" (range {} to {})", def->minimum, def->maximum)
                                                          : std::string(def->kind == K::Bool ? " (use 1 or 0)" : ""),
                                                      DefaultText(*def)));
                std::erase(result.present, def->key);  // an earlier good line of the same key no longer counts either
            } else if (std::find(result.present.begin(), result.present.end(), def->key) == result.present.end()) {
                result.present.push_back(def->key);
            }
        }
        // Before 1.0.0 had iCacheLocation, a folder in sCacheFolder was the cache: an INI that names one and has no iCacheLocation keeps it.
        if (!result.settings.cacheFolder.empty() && std::find(result.present.begin(), result.present.end(), "iCacheLocation") == result.present.end())
            result.settings.cacheLocation = 2;
    } catch (...) {
        result.settings = Settings{};
        result.present.clear();
        result.warnings.emplace_back("the INI could not be read; all settings keep their defaults");
    }
    return result;
}

SettingsResult LoadSettings(const std::filesystem::path& path) noexcept {
    std::string text;
    std::string problem;  // the file is there and was not read (whole): said in the log, or the defaults would come without a word
    try {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            SettingsResult missing;
            if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND)
                missing.warnings.push_back(std::format("cannot open {} (error {}); all settings keep their defaults", Utf8(path), GetLastError()));
            return missing;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size)) {
            const DWORD code = GetLastError();
            problem = std::format("cannot read the size of {} (error {}); all settings keep their defaults", Utf8(path), code);
        } else if (size.QuadPart >= (1 << 20)) {
            problem = std::format("{} is {} bytes, too large for an INI (the limit is 1 MiB); all settings keep their defaults", Utf8(path), size.QuadPart);
        } else if (size.QuadPart > 0) {
            text.resize(static_cast<std::size_t>(size.QuadPart));
            DWORD read = 0;
            if (!ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr)) {
                const DWORD code = GetLastError();
                problem = std::format("cannot read {} (error {}); all settings keep their defaults", Utf8(path), code);
                read = 0;
            } else if (read != text.size()) {
                problem = std::format("only {} of {} bytes of {} were read; settings after that point keep their defaults", read, text.size(), Utf8(path));
            }
            text.resize(read);
        }
        CloseHandle(file);
    } catch (...) {
        SettingsResult failed;
        failed.warnings.emplace_back("the INI could not be read; all settings keep their defaults");
        return failed;
    }
    auto result = ParseSettings(text);
    result.fileFound = true;
    if (!problem.empty()) {
        try {
            result.warnings.insert(result.warnings.begin(), std::move(problem));
        } catch (...) {
        }
    }
    return result;
}

std::string ShippedIni() {
    std::string out;
    out += "; Runtime Baker settings. Missing keys and invalid values use the defaults shown here.\r\n";
    out += "; Choices made in the MCM menu or the F4SE Menu Framework page are kept in Data\\MCM\\Settings\\RuntimeBaker.ini and override the same keys here.\r\n";
    std::string_view section;
    for (const auto& def : kDefs) {
        if (def.section != section) {
            if (!section.empty()) out += "\r\n";
            section = def.section;
            out += std::format("[{}]\r\n", section);
        }
        out += std::format("; {}\r\n{}={}\r\n", def.comment, def.key, DefaultText(def));
    }
    return out;
}

std::string Describe(const Settings& settings) {
    std::string out;
    for (const auto& def : kDefs) out += std::format("{}{}={}", out.empty() ? "" : " ", def.key, ValueText(settings, def));
    return out;
}

// ---- the menus' file ----------------------------------------------------------------------------------------------------

namespace {
// The ids of package-data/MCM/Config/RuntimeBaker/config.json (the self test checks that file against this list).
constexpr std::array<std::string_view, 6> kMenuKeys{"iCacheLocation", "sCacheFolder", "bPipeline", "bBakePrevis", "bSettlements", "bReenableGamePrecombines"};

const SettingDef* FindDef(std::string_view key) noexcept {
    for (const auto& def : kDefs)
        if (EqualsNoCase(def.key, key)) return &def;
    return nullptr;
}

bool IsMenuKey(std::string_view key) noexcept {
    return std::any_of(kMenuKeys.begin(), kMenuKeys.end(), [&](std::string_view k) { return EqualsNoCase(k, key); });
}
}  // namespace

std::span<const std::string_view> MenuKeys() noexcept { return kMenuKeys; }

std::filesystem::path MenuSettingsPath(const std::filesystem::path& dataFolder) {
    return dataFolder / L"MCM" / L"Settings" / L"RuntimeBaker.ini";
}

MenuOverlay ApplyMenuSettings(Settings& settings, const SettingsResult& menu) {
    MenuOverlay out;
    for (const auto key : menu.present) {
        const auto* def = FindDef(key);
        if (!def) continue;
        if (!IsMenuKey(key)) {
            out.ignored.emplace_back(key);
            continue;
        }
        std::visit([&](auto member) { settings.*member = menu.settings.*member; }, def->member);
        out.applied.push_back(std::format("{}={}", def->key, ValueText(settings, *def)));
    }
    return out;
}

std::string SetIniValue(std::string_view text, std::string_view section, std::string_view key, std::string_view value) {
    const std::string_view eol = text.find("\r\n") != std::string_view::npos || text.find('\n') == std::string_view::npos ? "\r\n" : "\n";
    std::string out;
    out.reserve(text.size() + key.size() + value.size() + section.size() + 8);
    bool inSection = false, done = false;
    std::size_t sectionEnd = std::string::npos;  // in `out`: just after the section's last non-blank line
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto raw = text.substr(0, end == std::string_view::npos ? text.size() : end + 1);  // with its line break
        text.remove_prefix(raw.size());
        const auto line = Trim(raw.substr(0, raw.find('\n')));
        if (!done && !line.empty() && line.front() == '[') {
            const auto close = line.find(']');
            const bool ours = close != std::string_view::npos && EqualsNoCase(Trim(line.substr(1, close - 1)), section);
            if (inSection && !ours && sectionEnd != std::string::npos) {
                // Leaving our section without the key: it goes after the section's last line.
                out.insert(sectionEnd, std::format("{}={}{}", key, value, eol));
                done = true;
            }
            inSection = ours;
            out += raw;
            if (ours) sectionEnd = out.size();
            continue;
        }
        if (!done && inSection && !line.empty() && line.front() != ';' && line.front() != '#') {
            const auto eq = line.find('=');
            if (eq != std::string_view::npos && EqualsNoCase(Trim(line.substr(0, eq)), key)) {
                out += std::format("{}={}{}", key, value, raw.ends_with("\r\n") ? "\r\n" : raw.ends_with('\n') ? "\n" : "");
                done = true;
                continue;
            }
        }
        out += raw;
        if (inSection && !line.empty()) sectionEnd = out.size();
    }
    if (done) return out;
    if (inSection && sectionEnd != std::string::npos) {
        // The section is the file's last: the key goes after its last line (a last line without a break gets one).
        std::string tail = out.substr(sectionEnd);
        out.resize(sectionEnd);
        if (!out.empty() && out.back() != '\n') out += eol;
        out += std::format("{}={}{}", key, value, eol);
        out += tail;
        return out;
    }
    if (!out.empty() && out.back() != '\n') out += eol;
    if (!out.empty()) out += eol;
    out += std::format("[{}]{}{}={}{}", section, eol, key, value, eol);
    return out;
}

std::error_code SaveMenuSettings(const std::filesystem::path& file, std::span<const MenuValue> values) noexcept {
    try {
        std::string text;
        HANDLE in = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (in != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER size{};
            bool ok = GetFileSizeEx(in, &size) && size.QuadPart < (1 << 20);
            if (ok && size.QuadPart > 0) {
                text.resize(static_cast<std::size_t>(size.QuadPart));
                DWORD read = 0;
                ok = ReadFile(in, text.data(), static_cast<DWORD>(text.size()), &read, nullptr) && read == text.size();
            }
            const DWORD code = ok ? 0 : GetLastError();
            CloseHandle(in);
            // A file that is there and cannot be read whole is left alone: writing over it would lose what it holds.
            if (!ok) return {static_cast<int>(code ? code : ERROR_READ_FAULT), std::system_category()};
        } else if (const DWORD code = GetLastError(); code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            return {static_cast<int>(code), std::system_category()};
        }
        // UTF-16 (saved as Unicode by an editor) is left alone too: a line edit on its bytes would break it.
        if (text.size() >= 2 && ((text[0] == '\xFF' && text[1] == '\xFE') || (text[0] == '\xFE' && text[1] == '\xFF')))
            return std::make_error_code(std::errc::illegal_byte_sequence);
        // A UTF-8 mark is dropped: Windows' INI reader, which MCM uses, would read it as part of the first section's name.
        if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
        for (const auto& v : values) {
            const auto* def = FindDef(v.key);
            if (!def || !IsMenuKey(v.key)) return std::make_error_code(std::errc::invalid_argument);
            std::string value = v.value;
            std::erase_if(value, [](char c) { return c == '\r' || c == '\n'; });  // one line per key
            text = SetIniValue(text, def->section, def->key, value);
        }
        std::error_code error;
        std::filesystem::create_directories(file.parent_path(), error);
        if (error) return error;
        // In place, as MCM's WritePrivateProfileString does: under Mod Organizer the file then stays where the virtual Data folder
        // already keeps it (a temp file and a rename could land in another folder of its own).
        HANDLE out = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) return {static_cast<int>(GetLastError()), std::system_category()};
        DWORD written = 0;
        const bool ok = text.empty() || (WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size());
        const DWORD code = ok ? 0 : GetLastError();
        CloseHandle(out);
        if (!ok) return {static_cast<int>(code ? code : ERROR_WRITE_FAULT), std::system_category()};
        return {};
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

}  // namespace fobj
