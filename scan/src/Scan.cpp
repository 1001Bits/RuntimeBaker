// Faster Objects FO4 scanner: the entry point.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Scan.h"

#include "PluginReader.h"
#include "ScanCache.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <system_error>

namespace fobj::scan {
namespace fs = std::filesystem;
namespace {

double Since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

struct Resolved {
    std::vector<PluginEntry> plugins;
    std::vector<PluginIdentity> identities;
};

// The load order's stable key: names in order, each file's identity, the rule versions; never a pointer or a load index.
std::string ScanKey(const ScanRequest& request, const Resolved& order) {
    CacheKeyBuilder key("scan-classify");
    std::string names;
    for (std::size_t i = 0; i < order.plugins.size(); ++i) {
        const PluginIdentity& id = order.identities[i];
        key.Plugin(id.lowerName, id.size, static_cast<std::uint64_t>(id.mtime));
        key.Value("crc:" + id.lowerName, static_cast<std::int64_t>(id.sampleCrc));
        names += id.lowerName;
        names += '\n';
    }
    key.Value("order", names);  // the builder sorts its rows: the order needs a row of its own
    key.Value("result-schema", static_cast<std::int64_t>(kResultSchema));
    key.Value("extract-schema", static_cast<std::int64_t>(kExtractSchema));
    key.Value("rule-version", static_cast<std::int64_t>(kRuleVersion));
    key.Value("guardian", static_cast<std::int64_t>(request.guardian ? 1 : 0));
    key.Value("all-stale", static_cast<std::int64_t>(request.allStaleExamples ? 1 : 0));
    return key.Key();
}

bool Resolve(const ScanRequest& request, Resolved& out, std::vector<std::string>& warnings, std::string* error) {
    out.plugins = ResolvableOrder(request.plugins, warnings, error);
    if (error && !error->empty()) return false;
    for (const auto& p : out.plugins) {
        auto id = ReadPluginIdentity(p.path, p.name);
        if (!id) {
            if (error) *error = std::format("cannot read plugin {}", Utf8(p.path));
            return false;
        }
        out.identities.push_back(std::move(*id));
    }
    return true;
}

void FillPlugins(const World& world, ScanResult& res) {
    res.plugins.clear();
    for (const WorldFile& f : world.files) {
        ScanPlugin p;
        p.name = f.name;
        p.lower = f.lower;
        p.path = f.path.native();
        p.size = f.identity.size;
        p.mtime = f.identity.mtime;
        p.sampleCrc = f.identity.sampleCrc;
        p.master = f.header.master;
        p.light = f.header.light;
        p.vanilla = f.vanilla;
        p.formVersion = f.header.formVersion;
        p.hedrVersion = f.header.hedrVersion;
        res.plugins.push_back(std::move(p));
    }
    res.badRecords = world.badRecords;
}

std::unique_ptr<World> LoadResolved(const ScanRequest& request, const Resolved& order, ScanStats* stats, std::vector<std::string>* warnings, std::string* error) {
    auto world = std::make_unique<World>();
    const std::size_t n = order.plugins.size();
    if (n == 0) {
        if (error) *error = "the load order is empty";
        return nullptr;
    }
    // Headers first: flags give the slots, the record counts bound the reference table (reserved once, so the biggest
    // table is never copied).
    world->files.resize(n);
    std::vector<bool> lightFlags(n);
    std::uint64_t recordEstimate = 0;
    for (std::size_t i = 0; i < n; ++i) {
        WorldFile& f = world->files[i];
        f.name = order.plugins[i].name;
        f.lower = order.identities[i].lowerName;
        f.path = order.plugins[i].path;
        f.identity = order.identities[i];
        f.vanilla = IsVanillaPlugin(f.lower);
        std::string why;
        if (!ReadPluginHeader(f.path, f.header, &why)) {
            if (error) *error = why;
            return nullptr;
        }
        lightFlags[i] = f.header.light;
        // The header's count is not believed further than the file: a record or a group takes at least its 24-byte header.
        if (f.header.numRecords > 0) recordEstimate += std::min<std::uint64_t>(static_cast<std::uint64_t>(f.header.numRecords), f.identity.size / 24);
    }
    if (!world->forms.Assign(lightFlags, error)) return nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        WorldFile& f = world->files[i];
        for (const auto& m : f.header.masters) {
            const std::string lower = MasterKey(m);
            int found = -1;
            for (std::size_t j = 0; j < i; ++j) {
                if (world->files[j].lower == lower) {
                    found = static_cast<int>(j);
                    break;
                }
            }
            f.masterFiles.push_back(found);
        }
    }
    world->refs.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(recordEstimate, 40'000'000)));

    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < n; ++i) {
        if (request.cancel && request.cancel->load(std::memory_order_relaxed)) {
            if (error) *error = "cancelled";
            return nullptr;
        }
        const PluginIdentity& id = order.identities[i];
        const std::size_t refStart = world->refs.size();
        PluginExtract x;
        bool loaded = false;
        fs::path file;
        if (!request.cacheFolder.empty()) {
            file = ExtractPath(request.cacheFolder, id);
            if (!request.ignoreExtractCache) {
                std::string why;
                loaded = LoadExtract(file, id, x, world->refs, &why);
                std::error_code e;
                if (!loaded && warnings && why != "no extract" && fs::exists(file, e)) {
                    warnings->push_back(std::format("scan cache of {} rebuilt: {}", world->files[i].name, why));
                }
            }
        }
        if (loaded) {
            if (stats) ++stats->pluginsFromCache;
            world->files[i].header = x.header;
        } else {
            std::string why;
            if (!ExtractPlugin(order.plugins[i].path, x, world->refs, &why, request.cancel)) {
                if (error) *error = why;
                return nullptr;
            }
            if (stats) ++stats->pluginsParsed;
            if (!file.empty()) {
                std::string saveWhy;
                if (SaveExtract(file, id, x, std::span<const RefRec>(world->refs).subspan(refStart), &saveWhy)) {
                    RemoveOtherExtracts(request.cacheFolder, file, id);
                } else if (warnings) {
                    warnings->push_back(std::format("scan cache of {} not written: {}", world->files[i].name, saveWhy));
                }
            }
        }
        if (x.badRecords && warnings) {
            warnings->push_back(std::format("{}: {} records could not be read; their cells are not planned", world->files[i].name, x.badRecords));
        }
        world->Append(i, std::move(x), refStart);
    }
    if (stats) stats->readSeconds = Since(t0);
    const auto t1 = std::chrono::steady_clock::now();
    world->Finish();
    if (stats) {
        stats->indexSeconds = Since(t1);
        stats->refRecords = world->refs.size();
        stats->cellRecords = world->cells.size();
        stats->baseRecords = world->bases.size();
        stats->landRecords = world->lands.size();
        stats->worldBytes = world->MemoryBytes();
    }
    return world;
}

}  // namespace

std::vector<std::string> ScanResult::FileNames() const {
    std::vector<std::string> names;
    names.reserve(plugins.size());
    for (const auto& p : plugins) names.push_back(p.name);
    return names;
}

FormMap ScanResult::Forms() const {
    FormMap forms;
    std::vector<bool> flags;
    flags.reserve(plugins.size());
    for (const auto& p : plugins) flags.push_back(p.light);
    std::string ignored;
    forms.Assign(flags, &ignored);
    return forms;
}

std::vector<PluginEntry> ResolvableOrder(const std::vector<PluginEntry>& plugins, std::vector<std::string>& warnings, std::string* error) noexcept {
    std::vector<PluginEntry> out;
    try {
        std::vector<std::string> present;
        for (const auto& p : plugins) {
            PluginHeader h;
            std::string why;
            if (!ReadPluginHeader(p.path, h, &why)) {
                if (error) *error = why;
                return {};
            }
            std::string missing;
            for (const auto& m : h.masters) {
                const std::string lower = MasterKey(m);
                if (std::find(present.begin(), present.end(), lower) == present.end()) {
                    missing = m;
                    break;
                }
            }
            if (!missing.empty()) {
                warnings.push_back(std::format("plugin {} skipped: its master {} is not loaded before it", p.name, missing));
                continue;
            }
            present.push_back(Lower(p.name));
            out.push_back(p);
        }
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return out;
}

ScanResult ClassifyLoaded(const World& world, const ScanRequest& request) noexcept {
    ScanResult res;
    try {
        ClassifyOptions options;
        options.guardian = request.guardian;
        options.allStaleExamples = request.allStaleExamples;
        const auto t0 = std::chrono::steady_clock::now();
        ClassifyResult classified = ClassifyWorld(world, options);
        res.stats.classifySeconds = Since(t0);
        res.cells = std::move(classified.cells);
        res.totals = classified.totals;
        res.refs3d = classified.refs3d;
        FillPlugins(world, res);
        res.ok = true;
    } catch (const std::exception& e) {
        res.error = e.what();
    } catch (...) {
        res.error = "unknown error";
    }
    return res;
}

std::unique_ptr<World> LoadWorld(const ScanRequest& request, ScanStats* stats, std::string* error) noexcept {
    try {
        Resolved order;
        std::vector<std::string> warnings;
        if (!Resolve(request, order, warnings, error)) return nullptr;
        return LoadResolved(request, order, stats, &warnings, error);
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return nullptr;
}

ScanResult RunScan(const ScanRequest& request) noexcept {
    ScanResult res;
    const auto t0 = std::chrono::steady_clock::now();
    try {
        Resolved order;
        std::vector<std::string> warnings;
        std::string error;
        if (!Resolve(request, order, warnings, &error)) {
            res.error = error;
            return res;
        }
        const std::string key = ScanKey(request, order);
        const fs::path resultFile = request.cacheFolder.empty() ? fs::path{} : ResultPath(request.cacheFolder, key);
        if (!resultFile.empty() && !request.ignoreResultCache && !request.ignoreExtractCache) {
            std::string why;
            if (LoadResult(resultFile, key, res, &why)) {
                res.ok = true;
                res.stats = ScanStats{};
                res.stats.resultFromCache = true;
                res.stats.totalSeconds = Since(t0);
                return res;
            }
            res = ScanResult{};
        }
        ScanStats stats;
        auto world = LoadResolved(request, order, &stats, &warnings, &error);
        if (!world) {
            res.error = error;
            res.warnings = std::move(warnings);
            return res;
        }
        res = ClassifyLoaded(*world, request);
        const double classifySeconds = res.stats.classifySeconds;
        res.stats = stats;
        res.stats.classifySeconds = classifySeconds;
        res.key = key;
        res.warnings.insert(res.warnings.end(), warnings.begin(), warnings.end());
        world.reset();
        if (res.ok && !resultFile.empty()) {
            std::string saveWhy;
            if (SaveResult(resultFile, res, &saveWhy)) {
                SweepResults(request.cacheFolder, 8);
            } else {
                res.warnings.push_back("scan result not cached: " + saveWhy);
            }
        }
    } catch (const std::exception& e) {
        res = ScanResult{};
        res.error = e.what();
    } catch (...) {
        res = ScanResult{};
        res.error = "unknown error";
    }
    res.stats.totalSeconds = Since(t0);
    return res;
}

}  // namespace fobj::scan
