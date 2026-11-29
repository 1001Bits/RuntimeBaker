// Faster Objects FO4 scanner: the entry point the runtime calls from a worker thread. Plain data in, plain data out; no
// engine object, no exception past these functions. On any problem ok is false with a reason, and the caller holds its
// repairs for the session (fail closed).
//
//   ScanRequest req;  req.plugins = ...;  req.cacheFolder = cacheRoot / L"scan";
//   ScanResult res = RunScan(req);                      // cached: a second launch parses nothing
//   if (res.ok) for (const CellReport& c : res.cells) ...;
//   // bake plans, only when something needs baking:
//   auto world = LoadWorld(req, nullptr, &error);       // from the per-plugin extract cache
//   ArchiveModelSource models; models.Open(ArchivesForLoadOrder(req.plugins), dataFolder, &error);
//   KeyModel model(*world, models);
//   PlanOutcome plans = WritePlans(*world, res.cells, model, policy, setup);
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "Classify.h"
#include "LoadOrder.h"
#include "World.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace fobj::scan {

// The one number to bump when a rule changes and no file layout does: what the plugin reader keeps or calls damaged, how cells
// are classified and planned, which shapes and collision a bake holds, what a bake refuses. It is part of the extract name, the
// result key, the pipeline's plan and session keys and its last-session file, so after a bump nothing made by the old rules is
// read as current: plugins are parsed again once and every planned cell bakes again. (The layout numbers stay where the
// layouts are: kExtractSchema and kResultSchema in ScanCache.h, the bake and session rules in the pipeline.)
inline constexpr u32 kRuleVersion = 1;

struct ScanRequest {
    std::vector<PluginEntry> plugins;  // the final load order
    std::filesystem::path cacheFolder; // empty: no cache at all
    bool guardian = false;             // PrecombineAndPrevisGuardian is present
    bool allStaleExamples = false;
    bool ignoreResultCache = false;    // reclassify, still reading extracts from the cache
    bool ignoreExtractCache = false;   // parse every plugin
    const std::atomic<bool>* cancel = nullptr;
};

struct ScanStats {
    u32 pluginsParsed = 0, pluginsFromCache = 0;
    bool resultFromCache = false;
    u64 refRecords = 0, cellRecords = 0, baseRecords = 0, landRecords = 0;
    u64 worldBytes = 0;
    double readSeconds = 0.0, indexSeconds = 0.0, classifySeconds = 0.0, totalSeconds = 0.0;
};

struct ScanPlugin {
    std::string name, lower;
    std::wstring path;
    u64 size = 0;
    std::int64_t mtime = 0;
    u32 sampleCrc = 0;
    bool master = false, light = false, vanilla = false;
    u32 formVersion = 0;
    float hedrVersion = 0.0f;
    u32 badRecords = 0;
};

struct ScanResult {
    bool ok = false;
    std::string error;                  // ok == false: why
    std::string key;                    // the load order's stable cache key
    std::vector<std::string> warnings;  // plugins skipped for missing masters, cache files rebuilt, damaged records
    std::vector<ScanPlugin> plugins;    // the load order that was classified; CellReport file numbers index this
    std::vector<CellReport> cells;      // every class except None, sorted by cell id
    std::array<u32, static_cast<std::size_t>(CellClass::Count)> totals{};
    u64 refs3d = 0;
    u32 badRecords = 0;
    ScanStats stats;
    std::vector<std::string> FileNames() const;
    // An engine id as the Python census prints it (list position in the high byte).
    FormMap Forms() const;
};

// Classifies the load order, from the result cache when nothing changed. Never throws.
ScanResult RunScan(const ScanRequest& request) noexcept;

// The whole merged world, from the extract cache where it can. For plans and tools. nullptr with a reason on failure.
std::unique_ptr<World> LoadWorld(const ScanRequest& request, ScanStats* stats, std::string* error) noexcept;

// Classifies an already loaded world (no caching).
ScanResult ClassifyLoaded(const World& world, const ScanRequest& request) noexcept;

// The plugins that can really load: each one's masters must exist earlier in the order. The rest are dropped with a
// warning (the engine would not load them either), and so are those depending on them.
std::vector<PluginEntry> ResolvableOrder(const std::vector<PluginEntry>& plugins, std::vector<std::string>& warnings, std::string* error) noexcept;

}  // namespace fobj::scan
