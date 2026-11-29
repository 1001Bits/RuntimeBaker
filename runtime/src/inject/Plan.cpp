// Faster Objects FO4: the plan table and its loader.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "inject/Plan.h"

#include "Json.h"
#include "core/Cache.h"
#include "core/Paths.h"
#include "inject/NifCheck.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <stdexcept>
#include <system_error>

namespace fobj::inject {
namespace {
namespace fs = std::filesystem;
using bake::Json;

std::optional<std::uint32_t> ParseHex(std::string_view text) {
    if (text.starts_with("0x") || text.starts_with("0X")) text.remove_prefix(2);
    std::uint32_t value = 0;
    if (text.empty() || text.size() > 8) return std::nullopt;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

std::string_view Trimmed(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

// 0000e12e_01b8656e_oc.nif -> key; 0000e12e_physics.nif -> physics. The cell part is the low 24 bits, as the engine prints it.
struct NameParts {
    bool valid{false}, physics{false};
    std::uint32_t key{0};
};
NameParts ParseFileName(std::string_view lower, std::uint32_t cell) {
    NameParts parts;
    const auto prefix = std::format("{:08x}_", cell & 0x00FFFFFF);
    if (!lower.starts_with(prefix)) return parts;
    lower.remove_prefix(prefix.size());
    if (lower == "physics.nif") {
        parts.valid = parts.physics = true;
        return parts;
    }
    if (lower.size() != 15 || !lower.ends_with("_oc.nif")) return parts;
    if (const auto key = ParseHex(lower.substr(0, 8))) {
        parts.valid = true;
        parts.key = *key;
    }
    return parts;
}

std::optional<fs::path> FindFolder(const fs::path& cacheRoot, std::uint32_t cell) {
    std::error_code e;
    const auto root = cacheRoot / L"meshes" / L"precombined" / L"fobj";
    const auto wanted = std::format("{:08x}", cell);
    std::optional<fs::path> best;
    fs::file_time_type bestTime{};
    for (fs::directory_iterator it(root, e), end; !e && it != end; it.increment(e)) {
        if (!it->is_directory(e)) continue;
        const auto name = Lower(Utf8(it->path().filename()));
        if (name != wanted && !name.starts_with(wanted + "-")) continue;
        const auto time = it->last_write_time(e);
        if (!best || time > bestTime) {
            best = it->path();
            bestTime = time;
        }
    }
    return best;
}

void ReadManifests(const fs::path& folder, CellPlan& plan) {
    std::error_code e;
    std::unordered_set<std::uint32_t> seen;
    for (fs::recursive_directory_iterator it(folder / L"manifest", e), end; !e && it != end; it.increment(e)) {
        if (!it->is_regular_file(e) || Lower(Utf8(it->path().extension())) != ".json") continue;
        const auto text = ReadWholeFile(it->path(), 64u << 20);
        if (!text) throw std::runtime_error("unreadable manifest " + Utf8(it->path().filename()));
        const auto json = Json::Parse(*text);
        const auto key = ParseHex(json.At("key").AsString());
        if (!key) throw std::runtime_error("manifest without a key");
        for (const auto& row : json.At("refs").AsArray()) {
            const auto form = ParseHex(row.At("ref").AsString());
            if (!form) throw std::runtime_error("manifest ref without a form id");
            if (!seen.insert(*form).second) continue;
            PlanRef ref;
            ref.form = *form;
            ref.key = *key;
            ref.keep3d = row.At("keep3d").AsBool();
            plan.refs.push_back(ref);
        }
    }
    std::sort(plan.refs.begin(), plan.refs.end(), [](const PlanRef& a, const PlanRef& b) { return a.form < b.form; });
}

void ReadMeta(const fs::path& folder, CellPlan& plan) {
    const auto text = ReadWholeFile(folder / L"fobj-plan.json", 16u << 20);
    if (!text) return;
    const auto json = Json::Parse(*text);
    if (const auto* date = json.Get("precombine_date")) plan.precombineDate = static_cast<std::uint16_t>(date->AsNumber());
    if (const auto* date = json.Get("vis_calc_date")) plan.visCalcDate = static_cast<std::uint16_t>(date->AsNumber());
    if (const auto* ids = json.Get("previs_ids_match")) plan.previsIdsMatch = ids->AsBool();
    if (const auto* own = json.Get("needs_own_tome")) plan.needsOwnTome = own->AsBool();
    if (const auto* plugin = json.Get("plugin")) plan.plugin = Lower(plugin->AsString());
    if (const auto* rows = json.Get("keys")) {
        std::vector<std::uint32_t> keys;
        for (const auto& row : rows->AsArray()) {
            const auto key = ParseHex(row.AsString());
            if (!key) throw std::runtime_error("fobj-plan.json: bad key");
            keys.push_back(*key);
        }
        auto a = keys, b = plan.keys;
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        if (a != b) throw std::runtime_error("fobj-plan.json keys differ from the files");
        plan.keys = std::move(keys);
    }
}
}  // namespace

std::string_view Name(CellClass value) noexcept {
    switch (value) {
    case CellClass::Intact: return "intact";
    case CellClass::Wiped: return "wiped";
    case CellClass::Stale: return "stale";
    case CellClass::Augmented: return "augmented";
    case CellClass::Missing: return "missing";
    default: return "unknown";
    }
}

std::string EnginePath(const CellPlan& plan, std::string_view file) {
    return Lower(plan.plugin.empty() ? std::format("precombined\\{}", file) : std::format("precombined\\{}\\{}", plan.plugin, file));
}
std::string RewrittenPath(const CellPlan& plan, std::string_view file) { return std::format("PreCombined\\FObj\\{}\\{}", plan.folder, file); }
std::string RegisteredName(const CellPlan& plan, std::string_view file) {
    return Lower(std::format("meshes\\precombined\\fobj\\{}\\{}", plan.folder, file));
}
std::filesystem::path PlanFolderPath(const std::filesystem::path& cacheRoot, std::string_view folder) {
    return cacheRoot / L"meshes" / L"precombined" / L"fobj" / Wide(folder);
}
std::string VisEnginePath(std::string_view plugin, std::uint32_t root) { return Lower(std::format("vis\\{}\\{:08x}.uvd", plugin, root & 0x00FFFFFFu)); }
std::string VisRewrittenPath(const VisPlan& vis) { return std::format("Vis\\FObj\\{}\\{}", vis.folder, vis.disk); }
std::string VisRegisteredName(const VisPlan& vis) { return Lower(std::format("vis\\fobj\\{}\\{}", vis.folder, vis.disk)); }
std::filesystem::path VisFolderPath(const std::filesystem::path& cacheRoot, std::string_view folder) {
    return cacheRoot / L"vis" / L"fobj" / Wide(folder);
}

PlanTable::PlanTable(std::vector<CellPlan> plans, std::vector<VisPlan> vis)
    : plans_(std::move(plans)), vis_(std::move(vis)), kept_(new std::atomic<bool>[plans_.size() + 1]{}) {
    for (std::size_t i = 0; i < plans_.size(); ++i) {
        const auto& plan = plans_[i];
        byCell_[plan.cell] = i;
        for (const auto& file : plan.files) rewrites_[EnginePath(plan, file.name)] = RewrittenPath(plan, file.DiskName());
        for (const auto& ref : plan.refs) planRefs_.insert(ref.form);
    }
    // A cell our tome covers has previs that refers to its chunks as they are now (Injector's DecidePrevis asks FindVis): the proof
    // lives in the table, never in a row, so a table without the tome has none.
    for (std::size_t i = 0; i < vis_.size(); ++i) {
        const auto& v = vis_[i];
        visRewrites_[VisEnginePath(v.plugin, v.root)] = {VisRewrittenPath(v), v.root};
        for (const auto cell : v.cells) visByCell_.try_emplace(cell, i);
    }
    // A member's own name asks for its root's tome. After every root and never over a name already taken, so a member never takes
    // another tome's root name (nor an earlier member's); and only where the table gives the member this tome (FindVis), so the
    // tome it is served is the one TomeServed and RestoreDateOf look at.
    for (std::size_t i = 0; i < vis_.size(); ++i) {
        const auto& v = vis_[i];
        for (const auto& m : v.members) {
            const auto at = visByCell_.find(m.cell);
            if (m.cell == v.root || m.plugin.empty() || at == visByCell_.end() || at->second != i) continue;
            visRewrites_.try_emplace(VisEnginePath(m.plugin, m.cell), VisRewrite{VisRewrittenPath(v), m.cell});
        }
    }
}

bool VisPlan::HasMember(std::uint32_t cell) const noexcept {
    return cell != root && std::any_of(members.begin(), members.end(), [&](const VisMember& m) { return m.cell == cell; });
}

const CellPlan* PlanTable::Find(std::uint32_t cell) const noexcept {
    const auto it = byCell_.find(cell);
    return it == byCell_.end() ? nullptr : &plans_[it->second];
}

const char* PlanTable::Rewrite(std::string_view enginePath) const noexcept {
    if (rewrites_.empty() || enginePath.size() >= 260) return nullptr;
    try {
        std::string key(enginePath);
        for (auto& c : key) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c == '/') c = '\\';
        }
        if (key.starts_with("meshes\\")) key.erase(0, 7);
        const auto it = rewrites_.find(key);
        return it == rewrites_.end() ? nullptr : it->second.c_str();
    } catch (...) {
        return nullptr;
    }
}

const char* PlanTable::RewriteVis(std::string_view enginePath, std::uint32_t* asker) const noexcept {
    if (asker) *asker = 0;
    if (visRewrites_.empty() || enginePath.size() >= 260) return nullptr;
    try {
        std::string key(enginePath);
        for (auto& c : key) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c == '/') c = '\\';
        }
        // As BSResource::PrepareName (OG 0x141B7CD40) with the prefix "vis\": the name starts at "vis\" at the start or after a slash.
        if (!key.starts_with("vis\\")) {
            const auto at = key.find("\\vis\\");
            if (at == std::string::npos) return nullptr;
            key.erase(0, at + 1);
        }
        const auto it = visRewrites_.find(key);
        if (it == visRewrites_.end()) return nullptr;
        if (asker) *asker = it->second.asker;
        return it->second.path.c_str();
    } catch (...) {
        return nullptr;
    }
}

const VisPlan* PlanTable::FindVis(std::uint32_t cell) const noexcept {
    const auto it = visByCell_.find(cell);
    return it == visByCell_.end() ? nullptr : &vis_[it->second];
}

void PlanTable::NoteKept(std::uint32_t cell) const noexcept {
    if (const auto it = byCell_.find(cell); it != byCell_.end()) kept_[it->second].store(true, std::memory_order_release);
}
bool PlanTable::WasKept(std::uint32_t cell) const noexcept {
    const auto it = byCell_.find(cell);
    return it != byCell_.end() && kept_[it->second].load(std::memory_order_acquire);
}
void PlanTable::ClearKept() const noexcept {
    for (std::size_t i = 0; i < plans_.size(); ++i) kept_[i].store(false, std::memory_order_release);
}

std::vector<std::uint32_t> ParseCellList(std::string_view text, std::vector<std::string>* bad) {
    std::vector<std::uint32_t> out;
    while (!text.empty()) {
        const auto comma = text.find_first_of(",; ");
        const auto item = Trimmed(text.substr(0, comma));
        text = comma == std::string_view::npos ? std::string_view{} : text.substr(comma + 1);
        if (item.empty()) continue;
        if (const auto id = ParseHex(item); id && *id != 0) {
            if (std::find(out.begin(), out.end(), *id) == out.end()) out.push_back(*id);
        } else if (bad) {
            bad->emplace_back(item);
        }
    }
    return out;
}

PlanLoad LoadCellPlan(const std::filesystem::path& cacheRoot, std::uint32_t cell, bool serveBakedFiles) noexcept {
    PlanLoad load;
    try {
        CellPlan plan;
        plan.cell = cell;
        if (!serveBakedFiles) {
            load.plan = std::move(plan);  // keep the engine's data and art: nothing to check on disk
            return load;
        }
        const auto folder = FindFolder(cacheRoot, cell);
        if (!folder) {
            load.refusal = Refusal::PlanFileMissing;
            load.detail = std::format("no folder {:08x} under {}\\meshes\\precombined\\fobj", cell, Utf8(cacheRoot));
            return load;
        }
        plan.folder = Lower(Utf8(folder->filename()));
        std::error_code e;
        for (fs::directory_iterator it(*folder, e), end; !e && it != end; it.increment(e)) {
            if (!it->is_regular_file(e)) continue;
            const auto name = Lower(Utf8(it->path().filename()));
            if (!name.ends_with(".nif")) continue;
            const auto parts = ParseFileName(name, cell);
            if (!parts.valid) {
                load.refusal = Refusal::PlanFileBlocks;
                load.detail = std::format("{}: the name does not belong to cell {:08X}", name, cell);
                return load;
            }
            const auto bytes = ReadWholeFile(it->path(), 512u << 20);
            if (!bytes) {
                load.refusal = Refusal::PlanFileMissing;
                load.detail = name + ": unreadable";
                return load;
            }
            const auto check = CheckOcNif(std::as_bytes(std::span(bytes->data(), bytes->size())));
            if (!check.ok) {
                load.refusal = Refusal::PlanFileBlocks;
                load.detail = name + ": " + check.detail;
                return load;
            }
            plan.files.push_back({name, parts.key, parts.physics, bytes->size()});
            if (!parts.physics) plan.keys.push_back(parts.key);
        }
        if (e || plan.keys.empty()) {
            load.refusal = Refusal::PlanFileMissing;
            load.detail = std::format("{}: no _oc.nif files", plan.folder);
            return load;
        }
        std::sort(plan.keys.begin(), plan.keys.end());
        ReadManifests(*folder, plan);
        ReadMeta(*folder, plan);
        if ((cell >> 24) != 0 && plan.plugin.empty()) {
            load.refusal = Refusal::PlanPathUnusable;
            load.detail = std::format("cell {:08X} is in a plugin and fobj-plan.json names none", cell);
            return load;
        }
        load.plan = std::move(plan);
    } catch (const std::exception& error) {
        load.plan.reset();
        load.refusal = Refusal::PlanFileBlocks;
        load.detail = error.what();
    } catch (...) {
        load.plan.reset();
        load.refusal = Refusal::PlanFileBlocks;
        load.detail = "unknown error";
    }
    return load;
}

KeepVerdict DecideKeep(const CellPlan* plan, const ExtraFacts& extra) noexcept {
    KeepVerdict verdict;
    if (!plan) return verdict;
    if (!extra.present) {
        verdict.refusal = Refusal::NoExtraData;
        return verdict;
    }
    if (extra.keys.empty() || extra.mapCount == 0) {
        verdict.refusal = Refusal::KeyMismatch;
        return verdict;
    }
    if (!plan->keys.empty()) {
        if (plan->keys.size() != extra.keys.size()) {
            verdict.refusal = Refusal::KeyMismatch;
            return verdict;
        }
        for (const auto key : extra.keys) {
            if (std::find(plan->keys.begin(), plan->keys.end(), key) == plan->keys.end()) {
                verdict.refusal = Refusal::KeyMismatch;
                return verdict;
            }
        }
    }
    verdict.keep = true;
    return verdict;
}

}  // namespace fobj::inject
