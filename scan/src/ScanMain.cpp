// Faster Objects FO4 scanner CLI.
//   fobj_scan --list <loadorder.txt> | --plugins <plugins.txt> --data <Data> [--ccc <Fallout4.ccc>]
//             [--cache <folder>] [--force-parse] [--force-classify] [--guardian]
//             [--out <folder>] [--census-ids] [--all-stale] [--include-intact]
//             [--plans <folder>] [--select wiped,stale,missing,augmented] [--cells hex,hex] [--keys auto|xcri|computed]
//             [--max-cells N] [--data-root <Data>] [--no-loose] [--check-models <file.json>] [--swaps]
// --list reads "Name|absolute path" lines (the Python census' format), in that exact order; --plugins builds the engine's
// order. --out writes cells.json (the census' cells_<model>.json shape) and summary.json. --swaps counts the material swaps refs
// and bases name that are no MSWP of the load order (a plan leaves such a ref out, or refuses its cell) and the MSWP records a
// later plugin edited.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "ModelCheck.h"
#include "NifBounds.h"
#include "PlanWriter.h"
#include "ReportJson.h"
#include "Scan.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <Windows.h>
#include <Psapi.h>

#include <charconv>
#include <cstdio>
#include <format>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace fobj;
using namespace fobj::scan;

namespace {

int Usage() {
    std::fputs(
        "usage: fobj_scan --list <loadorder.txt> | --plugins <plugins.txt> --data <Data> [--ccc <file>]\n"
        "                 [--cache <folder>] [--force-parse] [--force-classify] [--guardian]\n"
        "                 [--out <folder>] [--census-ids] [--all-stale] [--include-intact]\n"
        "                 [--plans <folder>] [--select wiped,stale,missing,augmented] [--cells hex,hex]\n"
        "                 [--keys auto|xcri|computed] [--max-cells N] [--data-root <Data>] [--no-loose]\n"
        "                 [--check-models <file.json>] [--swaps]\n",
        stderr);
    return 2;
}

void Memory(double& workingSet, double& privateBytes) {
    PROCESS_MEMORY_COUNTERS_EX m{};
    m.cb = sizeof m;
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m)) {
        workingSet = static_cast<double>(m.PeakWorkingSetSize) / 1048576.0;
        privateBytes = static_cast<double>(m.PeakPagefileUsage) / 1048576.0;
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring listFile, pluginsTxt, dataFolder, cccFile, cacheFolder, outFolder, plansFolder, dataRootArg, checkModels;
    std::string select, cellsArg, keysArg = "auto";
    bool guardian = false, forceParse = false, forceClassify = false, censusIds = false, allStale = false, includeIntact = false, noLoose = false, swaps = false;
    std::size_t maxCells = 64;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view a = argv[i];
        const auto next = [&]() -> std::wstring { return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring(); };
        if (a == L"--list") listFile = next();
        else if (a == L"--plugins") pluginsTxt = next();
        else if (a == L"--data") dataFolder = next();
        else if (a == L"--ccc") cccFile = next();
        else if (a == L"--cache") cacheFolder = next();
        else if (a == L"--out") outFolder = next();
        else if (a == L"--plans") plansFolder = next();
        else if (a == L"--data-root") dataRootArg = next();
        else if (a == L"--check-models") checkModels = next();
        else if (a == L"--select") select = Utf8(std::wstring_view(next()));
        else if (a == L"--cells") cellsArg = Utf8(std::wstring_view(next()));
        else if (a == L"--keys") keysArg = Utf8(std::wstring_view(next()));
        else if (a == L"--max-cells") maxCells = static_cast<std::size_t>(std::stoull(next()));
        else if (a == L"--guardian") guardian = true;
        else if (a == L"--force-parse") forceParse = true;
        else if (a == L"--force-classify") forceClassify = true;
        else if (a == L"--census-ids") censusIds = true;
        else if (a == L"--all-stale") allStale = true;
        else if (a == L"--include-intact") includeIntact = true;
        else if (a == L"--no-loose") noLoose = true;
        else if (a == L"--swaps") swaps = true;
        else return Usage();
    }
    if (listFile.empty() == pluginsTxt.empty()) return Usage();

    ScanRequest request;
    std::string error;
    std::vector<std::string> warnings;
    if (!listFile.empty()) {
        if (!ReadExplicitList(listFile, request.plugins, &error)) {
            std::printf("error: %s\n", error.c_str());
            return 1;
        }
    } else {
        if (dataFolder.empty()) return Usage();
        PluginsTxtRequest req;
        req.pluginsTxt = pluginsTxt;
        req.dataFolder = dataFolder;
        req.cccFile = cccFile;
        if (!BuildLoadOrder(req, request.plugins, warnings, &error)) {
            std::printf("error: %s\n", error.c_str());
            return 1;
        }
    }
    request.cacheFolder = cacheFolder;
    request.guardian = guardian;
    request.allStaleExamples = allStale;
    request.ignoreExtractCache = forceParse;
    request.ignoreResultCache = forceClassify;

    ScanResult result = RunScan(request);
    result.warnings.insert(result.warnings.begin(), warnings.begin(), warnings.end());
    double peakWs = 0.0, peakPrivate = 0.0;
    Memory(peakWs, peakPrivate);
    const ScanStats& s = result.stats;
    std::printf("plugins %zu: parsed %u, from cache %u, result from cache %s\n", result.plugins.size(), s.pluginsParsed, s.pluginsFromCache, s.resultFromCache ? "yes" : "no");
    std::printf("records: refs %llu, cells %llu, bases %llu, lands %llu; world %.0f MB\n", static_cast<unsigned long long>(s.refRecords), static_cast<unsigned long long>(s.cellRecords),
                static_cast<unsigned long long>(s.baseRecords), static_cast<unsigned long long>(s.landRecords), static_cast<double>(s.worldBytes) / 1048576.0);
    std::printf("time: read %.2f s, index %.2f s, classify %.2f s, total %.2f s; peak working set %.0f MB, peak private %.0f MB\n", s.readSeconds, s.indexSeconds, s.classifySeconds, s.totalSeconds, peakWs, peakPrivate);
    for (const auto& w : result.warnings) std::printf("warning: %s\n", w.c_str());
    if (!result.ok) {
        std::printf("error: %s\n", result.error.c_str());
        return 1;
    }
    std::printf("WIPED %u, STALE %u, AUGMENTED %u, MISSING %u, INTACT %u, NONE %u; refs to 3D %llu\n", result.totals[static_cast<std::size_t>(CellClass::Wiped)],
                result.totals[static_cast<std::size_t>(CellClass::Stale)], result.totals[static_cast<std::size_t>(CellClass::Augmented)], result.totals[static_cast<std::size_t>(CellClass::Missing)],
                result.totals[static_cast<std::size_t>(CellClass::Intact)], result.totals[static_cast<std::size_t>(CellClass::None)], static_cast<unsigned long long>(result.refs3d));
    if (!outFolder.empty()) {
        std::error_code e;
        fs::create_directories(outFolder, e);
        ReportOptions options;
        options.positionalIds = censusIds;
        options.includeIntact = includeIntact;
        AtomicWriteFile(fs::path(outFolder) / L"cells.json", std::string_view(CellsJson(result, options)));
        AtomicWriteFile(fs::path(outFolder) / L"summary.json", std::string_view(SummaryJson(result, peakWs, peakPrivate)));
    }

    PlanPolicy policy;
    if (select.find("wiped") != std::string::npos) policy.wiped = true;
    if (select.find("stale") != std::string::npos) policy.stale = true;
    if (select.find("missing") != std::string::npos) policy.missing = true;
    if (select.find("augmented") != std::string::npos) policy.augmented = true;
    policy.maxCellsPerPlan = maxCells;
    policy.keys = keysArg == "xcri" ? PlanPolicy::Keys::Xcri : (keysArg == "computed" ? PlanPolicy::Keys::Computed : PlanPolicy::Keys::Auto);
    for (std::string_view rest = cellsArg; !rest.empty();) {
        const auto comma = rest.find(',');
        const std::string_view one = rest.substr(0, comma);
        u32 id = 0;
        std::from_chars(one.data(), one.data() + one.size(), id, 16);
        if (id) policy.cells.push_back(id);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
    }
    if (plansFolder.empty() && checkModels.empty() && !swaps) return 0;

    // Plans and the model check need the whole world and the model files; both read through the caches.
    ScanStats worldStats;
    auto world = LoadWorld(request, &worldStats, &error);
    if (!world) {
        std::printf("error: %s\n", error.c_str());
        return 1;
    }
    std::printf("world loaded: parsed %u, from cache %u, read %.2f s, index %.2f s\n", worldStats.pluginsParsed, worldStats.pluginsFromCache, worldStats.readSeconds, worldStats.indexSeconds);
    if (swaps) {
        u64 refsUnknown = 0, refsSwapped = 0, basesUnknown = 0;
        u32 firstRef = 0;
        for (const u32 gc : world->CellIds()) {
            for (const u32 rec : world->ChildrenOf(gc)) {
                const RefRec& r = world->refs[rec];
                if (world->WinnerOf(r.fid) != static_cast<i32>(rec) || !r.xmsp) continue;
                ++refsSwapped;
                if (world->Mswp(r.xmsp)) continue;
                if (!refsUnknown++) firstRef = r.fid;
            }
        }
        for (const BaseRec& b : world->bases)
            if (b.mods && (b.sig == FourCC("STAT") || b.sig == FourCC("SCOL")) && !world->Mswp(b.mods)) ++basesUnknown;
        u64 edited = 0;
        for (const MswpRec& m : world->mswp)
            if (world->MswpEdited(m.fid) && world->MswpVersions(m.fid).data()[0] == static_cast<u32>(&m - world->mswp.data())) ++edited;
        std::printf("swaps: %llu winning refs with an XMSP, %llu of them name no MSWP of the load order (first %08X); %llu STAT/SCOL records' MODS name none; %llu MSWP records edited by a later plugin\n",
                    static_cast<unsigned long long>(refsSwapped), static_cast<unsigned long long>(refsUnknown), firstRef, static_cast<unsigned long long>(basesUnknown),
                    static_cast<unsigned long long>(edited));
        if (plansFolder.empty() && checkModels.empty()) return 0;
    }
    fs::path looseRoot = dataRootArg.empty() ? fs::path(dataFolder) : fs::path(dataRootArg);
    if (noLoose) looseRoot.clear();
    std::vector<std::string> archives;
    try {
        archives = ArchivesForLoadOrder(request.plugins);
    } catch (const std::exception& e) {
        std::printf("error: cannot list archives: %s\n", e.what());
        return 1;
    }
    ArchiveModelSource models;
    if (!models.Open(archives, looseRoot, &error)) {
        std::printf("error: %s\n", error.c_str());
        return 1;
    }
    if (!checkModels.empty()) {
        const auto t0 = GetTickCount64();
        const std::string report = RunModelCheck(*world, models);
        AtomicWriteFile(fs::path(checkModels), std::string_view(report));
        Memory(peakWs, peakPrivate);
        std::printf("model check: %zu models, %.1f s, peak working set %.0f MB\n", models.ModelCount(), static_cast<double>(GetTickCount64() - t0) / 1000.0, peakWs);
    }
    if (!plansFolder.empty()) {
        KeyModel model(*world, models);
        PlanSetup setup;
        setup.archives = archives;
        setup.dataRoot = Utf8(looseRoot);
        setup.outFolder = plansFolder;
        const auto t0 = GetTickCount64();
        PlanOutcome outcome = WritePlans(*world, result.cells, model, policy, setup);
        Memory(peakWs, peakPrivate);
        if (!outcome.ok) {
            std::printf("error: %s\n", outcome.error.c_str());
            return 1;
        }
        std::size_t planned = 0, refused = 0;
        std::string index = "[\n";
        bool first = true;
        for (const PlannedCell& c : outcome.cells) {
            if (!first) index += ",\n";
            first = false;
            index += std::format("{{\"cell\":\"{:08X}\",\"class\":{},\"computed\":{},\"augment_only\":{},\"keys\":{},\"refs\":{},\"parts\":{},\"dropped_refs\":{},\"skipped_refs\":{},\"plan_file\":{},\"refused\":{}}}", c.cell,
                                 JsonText(Name(c.cls)), c.computed, c.augmentOnly, c.keys, c.refs, c.parts, c.droppedRefs, c.skippedRefs, c.planFile, JsonText(c.refused));
            if (c.refused.empty()) {
                ++planned;
            } else {
                ++refused;
            }
        }
        index += "\n]\n";
        AtomicWriteFile(fs::path(plansFolder) / L"plan-index.json", std::string_view(index));
        std::printf("plans: %zu files, %zu cells planned, %zu refused, %.2f s, %zu models read, peak working set %.0f MB\n", outcome.files.size(), planned, refused, static_cast<double>(GetTickCount64() - t0) / 1000.0, models.ModelCount(), peakWs);
    }
    return 0;
}
