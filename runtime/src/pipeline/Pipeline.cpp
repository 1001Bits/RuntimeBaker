// Faster Objects FO4: the worker pipeline.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/Pipeline.h"

#include "AssetDrift.h"
#include "Baker.h"
#include "Havok.h"
#include "KeyModel.h"
#include "NifBounds.h"
#include "PlanWriter.h"
#include "Scan.h"
#include "Scene.h"
#include "SceneToTiles.h"
#include "TomeBake.h"
#include "WorkshopRule.h"
#include "core/Cache.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hash.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Version.h"
#include "inject/NifCheck.h"
#include "pipeline/AssetView.h"
#include "pipeline/SaveLocations.h"

#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace fobj::pipeline {
namespace fs = std::filesystem;
namespace {

// What the bake does for a recipe beyond the plan: bumped when these rules change, so old entries are never read as current.
// 2: app-culled shapes are left out of every bake, and a material file that does not parse, a drawn shape without a lighting or
// effect shader and a kept collision blob the reader cannot parse refuse the cell. A later rule change with no layout change
// bumps scan::kRuleVersion (Scan.h) instead, which is part of the same keys.
// 3 (28 Nov 2026): each object's instances are written in OrderInstances' order.
// 4 (29 Nov 2026): a chunk holds objects of one vertex desc only (a merge-instanced chunk of mixed descs draws exploded triangles).
// 5 (29 Nov 2026): a chunk with a leaf-animated shape carries leaf values, the engine's 1.0 / 1.0 when the base has none.
// 6 (29 Nov 2026): every packed object is written with half-precision positions, as the CK does (a full-precision mesh drew garbage).
constexpr std::int64_t kBakeRules = 6;
// What the planner decides beyond the policy switches; bumped so sessions planned by the old rules are planned again.
// 2 (28 Nov 2026): the workshop rule leaves workshop-scrappable refs out of every build (a wiped cell of a scrap mod is a reshape).
// 3 (28 Nov 2026): a key the build itself left empty stays in the plan (only keys emptied by dropped refs go), so such keeps work again.
constexpr std::int64_t kSessionRules = 3;
// What our tomes are made by: the umbra port (scene rules, optimizer, writer). Part of every tome folder's name and of the session
// key when tomes are on, so a change that alters any tome's bytes must bump it (the census tools compare against vanilla first).
// 2 (21 Nov 2026): chunks of keys a row added beside the cell's XCRI (a settlement's objects) are targets only, never occluders.
// 3 (28 Nov 2026): the baked files' instance order changed (kBakeRules 3), so tomes made from them are made again.
// 4 (29 Nov 2026): chunks of mixed vertex descs are split (kBakeRules 4), which renumbers the chunks tomes count.
// 5 (29 Nov 2026): objects are grouped by their half-precision desc (kBakeRules 6), which renumbers them again.
constexpr std::int64_t kTomeRules = 5;

// The versions that made a session's bakes, as the last line of the last-session file: the rule version, the bake and session
// rules, the baker version and the plugin version. LoadEarlyPlans serves rows before the worker has checked anything, so it
// only takes a file whose line is this build's.
std::string VersionLine() {
    return std::format("rules {} bake {} session {} tomes {} baker {} plugin {}", scan::kRuleVersion, kBakeRules, kSessionRules, kTomeRules, kBakerVersion, kVersionString);
}

constexpr auto kPublishEvery = std::chrono::minutes(10);

using Clock = std::chrono::steady_clock;
double Since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

// The worker runs below normal priority. A lock the main thread also takes (the log) is held at normal priority, so a busy game
// cannot leave a low-priority lock holder waiting for a core while the main thread waits for it.
// Lowest priority on any core. Windows 11 keeps a low-priority thread of a hybrid processor on its efficiency cores (EcoQoS), even
// while performance cores idle: with a game busy on the efficiency cores the bake's threads stood Ready and unscheduled for minutes
// (14 Nov 2026, census 13 Nov). Opting the thread out of execution-speed throttling keeps the priority, so the game still goes first,
// and lets the thread use any idle core.
void LowPriorityAnyCore() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    THREAD_POWER_THROTTLING_STATE state{};
    state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    (void)SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof state);
}

class RaisedPriority {
public:
    RaisedPriority() noexcept { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); }
    ~RaisedPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST); }
};

template <class... A>
void Note(LogLevel level, std::format_string<A...> f, A&&... a) noexcept {
    try {
        const std::string text = std::format(f, std::forward<A>(a)...);
        RaisedPriority raised;
        Log().Write(level, text);
    } catch (...) {
    }
}

inject::CellClass ToPlanClass(scan::CellClass c) noexcept {
    switch (c) {
    case scan::CellClass::Intact: return inject::CellClass::Intact;
    case scan::CellClass::Wiped: return inject::CellClass::Wiped;
    case scan::CellClass::Stale: return inject::CellClass::Stale;
    case scan::CellClass::Augmented: return inject::CellClass::Augmented;
    case scan::CellClass::Missing: return inject::CellClass::Missing;
    default: return inject::CellClass::Unknown;
    }
}

Counter PlannedCounter(RepairClass c) noexcept {
    switch (c) {
    case RepairClass::Wiped: return Counter::PipelinePlannedWiped;
    case RepairClass::Stale: return Counter::PipelinePlannedStale;
    case RepairClass::StaleOverwrite: return Counter::PipelinePlannedStaleOverwrite;
    case RepairClass::MissingInterior: return Counter::PipelinePlannedMissingInterior;
    case RepairClass::Augmented: return Counter::PipelinePlannedAugmented;
    case RepairClass::ReplacedMesh: return Counter::PipelinePlannedReplacedMesh;
    case RepairClass::MissingExterior: return Counter::PipelinePlannedMissingExterior;
    default: return Counter::PipelinePlannedListed;
    }
}
Counter RefusedCounter(RepairClass c) noexcept {
    switch (c) {
    case RepairClass::Wiped: return Counter::PipelineRefusedWiped;
    case RepairClass::Stale: return Counter::PipelineRefusedStale;
    case RepairClass::StaleOverwrite: return Counter::PipelineRefusedStaleOverwrite;
    case RepairClass::MissingInterior: return Counter::PipelineRefusedMissingInterior;
    case RepairClass::Augmented: return Counter::PipelineRefusedAugmented;
    case RepairClass::ReplacedMesh: return Counter::PipelineRefusedReplacedMesh;
    case RepairClass::MissingExterior: return Counter::PipelineRefusedMissingExterior;
    default: return Counter::PipelineRefusedListed;
    }
}

const scan::CellReport* FindReport(const std::vector<scan::CellReport>& reports, std::uint32_t cell) {
    const auto it = std::lower_bound(reports.begin(), reports.end(), cell, [](const scan::CellReport& r, std::uint32_t c) { return r.cell < c; });
    return it != reports.end() && it->cell == cell ? &*it : nullptr;
}

// A form by plugin + local id. Never the load-order id: interior room keys hold runtime ids, and a bake outlives a plugin moving.
void AppendForm(std::string& out, const scan::World& w, std::uint32_t id) {
    const int file = w.FileOfForm(id);
    if (file < 0) {
        out += std::format("?{:08x}", id);
        return;
    }
    const bool light = (id >> 24) == 0xFE;
    out += w.files[static_cast<std::size_t>(file)].lower;
    out += std::format(":{:06x}", light ? id & 0xFFF : id & 0xFFFFFF);
}

std::uint32_t LocalCellId(std::uint32_t cell) noexcept { return (cell >> 24) == 0xFE ? cell & 0xFFF : cell & 0xFFFFFF; }

void AppendPart(std::string& out, const bake::PlanPart& p) {
    out += std::format("|m={}|e={}|h={}", p.model, p.edid, p.hidden);
    for (const double v : p.xf.r) out += std::format(",{:a}", v);
    out += std::format(",{:a},{:a},{:a},{:a}", p.xf.t.x, p.xf.t.y, p.xf.t.z, p.xf.s);
    if (p.colorRemap) out += std::format("|c={:a}", *p.colorRemap);
    if (p.leaf) out += std::format("|l={:a},{:a}", (*p.leaf)[0], (*p.leaf)[1]);
    for (const auto& list : p.swapChain) {
        out += "|s";
        for (const auto& row : list) {
            out += std::format(";{}>{}>{}", row.from, row.swap.to, row.swap.toRaw);
            if (row.swap.colorRemap) out += std::format(">{:a}", *row.swap.colorRemap);
        }
    }
}

}  // namespace

std::string PlanKeyOf(const scan::World& w, const bake::PlanCell& cell, Recipe recipe, bool roomKeys) {
    CacheKeyBuilder key("pipeline-cell");
    key.Value("rules", kBakeRules);
    key.Value("rule-version", static_cast<std::int64_t>(scan::kRuleVersion));
    key.Value("recipe", Name(recipe));
    key.Value("dir", cell.dir);
    std::string text;
    AppendForm(text, w, cell.cell);
    key.Value("cell", text);
    for (std::size_t k = 0; k < cell.keys.size(); ++k) {
        const auto& planKey = cell.keys[k];
        text.clear();
        // A computed interior key is a room or portal marker's runtime id, or a hash of a position. A marker is a ref of this cell.
        const std::int32_t marker = roomKeys ? w.WinnerOf(planKey.key & 0x7FFFFFFFu) : -1;
        if (marker >= 0 && w.refs[static_cast<std::size_t>(marker)].cell == cell.cell) {
            AppendForm(text, w, planKey.key & 0x7FFFFFFFu);
            text += std::format(":{}", planKey.key >> 31);
        } else {
            text = std::format("{:08x}", planKey.key);
        }
        key.Value(std::format("key{:06}", k), text);
        for (std::size_t r = 0; r < planKey.refs.size(); ++r) {
            const auto& ref = planKey.refs[r];
            text.clear();
            AppendForm(text, w, ref.ref);
            text += std::format("|{}|{}|{}|{}|{}|{:a}", ref.type, ref.keep3d, ref.edid, ref.collisionModel, ref.noCollision, ref.refScale);
            for (const auto& part : ref.parts) AppendPart(text, part);
            key.Value(std::format("ref{:06}.{:06}", k, r), text);
        }
    }
    return key.Key();
}

std::string SessionKeyFor(std::string_view scanKey, const Options& o) {
    CacheKeyBuilder key("pipeline-session");
    key.Value("rules", kSessionRules);
    key.Value("bake-rules", kBakeRules);
    key.Value("rule-version", static_cast<std::int64_t>(scan::kRuleVersion));
    key.Value("scan", std::string(scanKey));
    key.Value("policy", PolicyText(o.policy));
    key.Value("scaled", static_cast<std::int64_t>(o.scaled));
    if (o.previs) key.Value("tome-rules", kTomeRules);  // only when on: sessions without tomes keep their key
    return key.Key();
}

bool SameArchives(const std::vector<FileStamp>& a, const std::vector<FileStamp>& b) noexcept {
    try {
        if (a.size() != b.size()) return false;
        const auto name = [](const FileStamp& s) { return Lower(Utf8(bake::PathFromUtf8(s.path).filename())); };
        for (std::size_t i = 0; i < a.size(); ++i)
            if (a[i].size != b[i].size || a[i].mtime != b[i].mtime || name(a[i]) != name(b[i])) return false;
        return true;
    } catch (...) {
        return false;
    }
}

std::string LastSessionText(std::string_view sessionKey, const Options& options) {
    return std::format("{}\n{}\n{}\n{}\n", sessionKey, PolicyText(options.policy), static_cast<int>(options.scaled), VersionLine());
}

namespace {

// A key for a settlement's objects beside the engine's `key`: its two flag bits (small, non-occluder) and low bits from a fixed
// walk that `used` (every key the cell has or the row adds) does not hold yet. The same key and the same cell give the same key,
// so the bake cache keeps finding it.
std::uint32_t BesideKey(std::uint32_t key, std::unordered_set<std::uint32_t>& used) {
    std::uint32_t mix = key ^ 0x5F0B1EC7u;
    for (;;) {
        mix = mix * 0x9E3779B1u + 0x7F4A7C15u;
        const std::uint32_t candidate = (key & 0xC0000000u) | ((mix ^ (mix >> 15)) & 0x3FFFFFFFu);
        if (candidate != key && used.insert(candidate).second) return candidate;
    }
}

// Keys of the copy's XCRI list, unique, in its order (what the engine's data will hold, and its previs ids follow).
std::vector<std::uint32_t> XcriKeyList(const scan::World& w, std::uint32_t cell, std::int32_t file, std::vector<std::uint32_t>* refs) {
    std::vector<std::uint32_t> out;
    for (const auto ci : w.CopiesOf(cell)) {
        const auto& c = w.cells[ci];
        if (static_cast<std::int32_t>(c.file) != file) continue;
        const auto x = w.Xcri(c);
        if (!x.Valid() || !x.refCount) continue;
        out.clear();
        for (std::uint32_t i = 0; i < x.keyCount; ++i)
            if (std::find(out.begin(), out.end(), x.Key(i)) == out.end()) out.push_back(x.Key(i));
        if (refs) {
            refs->clear();
            for (std::uint32_t i = 0; i < x.refCount; ++i) refs->push_back(x.PairRef(i));
            std::sort(refs->begin(), refs->end());
        }
    }
    return out;
}

// The models the key model reads, opened when the first plan needs a NIF: a cell restored from its XCRI never does.
class LazyModels final : public scan::ModelSource {
public:
    LazyModels(const std::vector<scan::PluginEntry>& plugins, fs::path looseRoot, std::uint32_t& opens) : plugins_(plugins), looseRoot_(std::move(looseRoot)), opens_(opens) {}
    const scan::ModelInfo& Get(const std::string& model) override {
        if (!opened_) {
            opened_ = true;
            ++opens_;
            std::string error;
            models_ = std::make_unique<scan::ArchiveModelSource>();
            if (!models_->Open(scan::ArchivesForLoadOrder(plugins_), looseRoot_, &error)) {
                Note(LogLevel::Warn, "models unavailable: {}; computed plans are refused", error);
                models_.reset();
            }
        }
        if (models_) return models_->Get(model);
        static const scan::ModelInfo kNone = [] {
            scan::ModelInfo info;
            info.status = "error: no archives";
            return info;
        }();
        return kNone;
    }

private:
    const std::vector<scan::PluginEntry>& plugins_;
    fs::path looseRoot_;
    std::uint32_t& opens_;
    bool opened_{false};
    std::unique_ptr<scan::ArchiveModelSource> models_;
};

// The plans between planning and baking: on disk, not in memory (thousands of cells would hold a few hundred MB).
class SpillFile {
public:
    explicit SpillFile(fs::path path) : path_(std::move(path)) {}
    ~SpillFile() {
        if (file_) std::fclose(file_);
        if (!path_.empty()) DeleteFileW(path_.c_str());
    }
    SpillFile(const SpillFile&) = delete;
    SpillFile& operator=(const SpillFile&) = delete;
    bool Append(std::string_view text, std::uint64_t& offset) {
        if (!file_) {
            file_ = _wfopen(path_.c_str(), L"w+bD");  // D: delete on close, so Windows removes it even when the game is killed
            if (!file_) return false;
        }
        if (_fseeki64(file_, 0, SEEK_END) != 0) return false;
        offset = static_cast<std::uint64_t>(_ftelli64(file_));
        return std::fwrite(text.data(), 1, text.size(), file_) == text.size();
    }
    bool Read(std::uint64_t offset, std::uint64_t size, std::string& out) {
        if (!file_ || _fseeki64(file_, static_cast<long long>(offset), SEEK_SET) != 0) return false;
        out.resize(static_cast<std::size_t>(size));
        return std::fread(out.data(), 1, out.size(), file_) == out.size();
    }

private:
    fs::path path_;
    std::FILE* file_{nullptr};
};

struct Job {
    std::uint32_t cell{0};
    RepairClass repair{RepairClass::Listed};
    Recipe recipe{Recipe::None};
    std::string reason;
    inject::CellPlan row;   // keys, refs and dates; files and folder when the cache step knows them
    std::string planKey;
    std::uint64_t offset{0}, size{0};  // the plan's text in the spill file
    std::vector<std::uint32_t> addedRefs;  // Touched: refs the engine's data does not hold (sorted)
    // Planned only for a replaced mesh (RepairClass::ReplacedMesh): baked after the rest, nearest the player first, capped a launch.
    bool capped{false};
    bool exterior{false};
    std::uint32_t world{0};
    std::int32_t gridX{0}, gridY{0};
};

// Without us the ref would draw its own 3D: a build or a settlement's keys (the engine has no data for it), a wiped cell (the
// engine drops its data), a ref that keeps its 3D (a touched row's added refs, the non-static tier).
bool DrawsOwn3D(scan::CellClass cls, Recipe recipe, bool keep3d) noexcept {
    return keep3d || recipe == Recipe::Build || recipe == Recipe::Added || cls == scan::CellClass::Wiped;
}

// The plan as the bake sees it: Touched drops keys the engine will never ask for, and its added refs keep their own collision.
void ApplyRecipe(bake::PlanCell& cell, const Job& job) {
    if (job.recipe != Recipe::Touched) return;
    std::erase_if(cell.keys, [&](const bake::PlanKey& key) { return std::find(job.row.keys.begin(), job.row.keys.end(), key.key) == job.row.keys.end(); });
    for (auto& key : cell.keys) {
        for (auto& ref : key.refs) {
            if (std::binary_search(job.addedRefs.begin(), job.addedRefs.end(), ref.ref)) {
                ref.keep3d = true;
                ref.noCollision = true;
            }
        }
    }
}

bake::PlanCell ParseCell(std::string_view json) {
    std::string doc = "{\"archives\":[],\"cells\":[";
    doc += json;
    doc += "]}";
    auto plan = bake::LoadPlan(bake::Json::Parse(doc));
    if (plan.cells.size() != 1) throw std::runtime_error("a plan without its cell");
    return std::move(plan.cells.front());
}

std::string FileNameFor(std::uint32_t cell, std::uint32_t key, bool physics) {
    return physics ? std::format("{:08x}_physics.nif", cell & 0x00FFFFFF) : std::format("{:08x}_{:08x}_oc.nif", cell & 0x00FFFFFF, key);
}

using SehFn = void (*)(void*);
// No C++ objects in this frame (C2712). An access violation in a bake leaves the cell refused and baking stopped.
DWORD RunGuardedSeh(SehFn fn, void* argument) {
    __try {
        fn(argument);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}

// A reference with 3D enters the engine's previs id map by its form id (TESObjectREFR::Set3DVerySimple); RegisterWithPrecomputed-
// Visibility then keeps it there only when it uses static visibility, and every other one becomes a dynamic object tested against
// the occlusion buffer (OG dump og81). The static ones are the cells' XPRI lists (the CK writes there exactly the references it put
// in the tome), and they are drawn only when the tome's query finds them. So a tome of ours must hold every XPRI reference that
// still draws on its own: not precombined (the rows' own builds, else the winning XCRI) and not without 3D. Returns those it misses.
std::vector<std::uint32_t> StaticRefsLeftOut(const scan::World& w, const umbra::UmbraScene& scene, const umbra::PrecombineOverrides& own) {
    std::unordered_set<std::uint32_t> inScene;
    for (const auto& [ref, cell] : scene.previsRefs) inScene.insert(ref);
    std::unordered_map<std::uint32_t, umbra::RefOutcome> outcome;
    for (const auto& d : scene.decisions) outcome[d.ref] = d.outcome;
    std::vector<std::uint32_t> missing;
    for (const auto cell : scene.blockCells) {
        const auto copies = w.CopiesOf(cell);
        if (copies.empty()) continue;
        const auto& winner = w.cells[copies.back()];  // the engine reads XPRI from the winning record only
        std::unordered_set<std::uint32_t> combined;
        if (const auto it = own.find(cell); it != own.end()) {
            combined.insert(it->second.refs.begin(), it->second.refs.end());
        } else {
            for (auto c = copies.rbegin(); c != copies.rend(); ++c) {  // the winning XCRI, as the scene builder reads it
                const scan::XcriView x = w.Xcri(w.cells[*c]);
                if (!x.Valid() || !x.refCount) continue;
                for (std::uint32_t i = 0; i < x.refCount; ++i) combined.insert(x.PairRef(i));
                break;
            }
        }
        for (std::uint32_t i = 0; i < winner.xpriCount; ++i) {
            const auto ref = w.xpri[winner.xpriOff + i];
            if (inScene.contains(ref) || combined.contains(ref)) continue;
            if (const auto it = outcome.find(ref); it != outcome.end()) {
                const auto o = it->second;
                if (o == umbra::RefOutcome::No3D || o == umbra::RefOutcome::Disabled || o == umbra::RefOutcome::NoBase || o == umbra::RefOutcome::TempId) continue;
                // Scrappable at a workshop: the CK's own rule keeps it out of the tome as well, though its XPRI lists it (vanilla
                // Sanctuary: tree 0002353C in 0000DD3F's XPRI, in no vanilla tome object of block 0000DD61).
                if (o == umbra::RefOutcome::WorkshopRecipe) continue;
            } else if (const auto winnerRef = w.WinnerOf(ref); winnerRef < 0 ||
                       (w.refs[static_cast<std::size_t>(winnerRef)].flags & (scan::kFlagDeleted | scan::kFlagDisabled)) != 0) {
                continue;  // not loaded, deleted or disabled: no 3D
            }
            missing.push_back(ref);
        }
    }
    return missing;
}

// Cells whose previs no longer fits the objects it lists. The previs in effect is the winning cell record's VISI and XPRI; the
// plugin that baked it is the earliest copy with that same date and list (a later plugin that only carried them over did not bake).
// A reference in that XPRI is stale when its winning version differs from the version that plugin could see (itself and its
// masters) in what the tome encodes: where it stands, how it turns and scales, its base, whether it is there at all or starts
// disabled, its enable parent. A tome keeps occluding with such an object as it was (a deleted wall still hides what stood
// behind it), and a moved object is fed from where it was. Only cells with previs on (VISI set).
std::vector<std::uint32_t> StalePrevisCellsIn(const scan::World& w, std::uint32_t* staleRefs) {
    constexpr scan::StaleMask kTomeKinds = scan::Bit(scan::StaleKind::CellMoved) | scan::Bit(scan::StaleKind::BaseSwapped) | scan::Bit(scan::StaleKind::Position) |
                                           scan::Bit(scan::StaleKind::Rotation) | scan::Bit(scan::StaleKind::Scale) | scan::Bit(scan::StaleKind::Deleted) |
                                           scan::Bit(scan::StaleKind::InitiallyDisabled) | scan::Bit(scan::StaleKind::EnableParent);
    std::vector<std::uint32_t> out;
    std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> builders;  // owner file -> BuilderSet
    std::uint32_t refsFound = 0;
    for (const auto cell : w.CellIds()) {
        const auto copies = w.CopiesOf(cell);
        if (copies.empty()) continue;
        const auto& winner = w.cells[copies.back()];
        if (winner.visi == 0 || winner.xpriCount == 0) continue;
        const std::span<const std::uint32_t> list(w.xpri.data() + winner.xpriOff, winner.xpriCount);
        std::uint32_t owner = winner.file;
        for (const auto ci : copies) {
            const auto& c = w.cells[ci];
            if (c.visi != winner.visi || c.xpriCount != winner.xpriCount) continue;
            if (!std::equal(list.begin(), list.end(), w.xpri.begin() + c.xpriOff)) continue;
            owner = c.file;
            break;
        }
        auto it = builders.find(owner);
        if (it == builders.end()) it = builders.emplace(owner, scan::BuilderSet(w, owner)).first;
        const auto& sees = it->second;
        bool stale = false;
        for (const auto ref : list) {
            const auto win = w.WinnerOf(ref);
            if (win < 0) continue;
            std::int32_t seen = -1;
            w.ForEachVersion(ref, [&](std::uint32_t index) {
                const auto file = w.refs[index].file;
                if (file < sees.size() && sees[file]) seen = static_cast<std::int32_t>(index);
            });
            if (seen < 0 || seen == win) continue;
            if (scan::RefDiff(w.refs[static_cast<std::size_t>(seen)], w.refs[static_cast<std::size_t>(win)]) & kTomeKinds) {
                ++refsFound;
                stale = true;
            }
        }
        if (stale) out.push_back(cell);
    }
    if (staleRefs) *staleRefs = refsFound;
    return out;
}

// The cells the player was just in or near (newest first) as scores below every distance, the newest the lowest: the host's few
// attached cells, or at the main menu the saves' seed, which spans several saves (SaveLocations.h).
std::unordered_map<std::uint32_t, std::int64_t> RecentScores(const std::vector<std::uint32_t>& lately) {
    std::unordered_map<std::uint32_t, std::int64_t> out;
    const auto n = static_cast<std::int64_t>(lately.size());
    for (std::size_t i = 0; i < lately.size(); ++i) out.try_emplace(lately[i], static_cast<std::int64_t>(i) - n - 1);
    return out;
}

// The block to bake next: one holding a cell the player was just in or near (the newest first); else the nearest block of the
// worldspace of the newest exterior cell among those (grid distance from its root); else the first one left in the list's order.
std::size_t NearestBlock(const scan::World& w, const std::vector<umbra::BlockInfo>& blocks, const std::vector<bool>& taken, const std::vector<std::uint32_t>& lately) {
    const auto recent = RecentScores(lately);
    bool exterior = false;
    std::uint32_t world = 0;
    std::int32_t x = 0, y = 0;
    for (const auto cell : lately) {
        const auto copies = w.CopiesOf(cell);
        if (copies.empty()) continue;
        const auto& rec = w.cells[copies.back()];
        if (rec.world == 0 || !(rec.bits & scan::cellbits::kHasGrid)) continue;
        exterior = true;
        world = rec.world;
        x = rec.gridX;
        y = rec.gridY;
        break;
    }
    std::size_t best = blocks.size();
    std::int64_t bestScore = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (taken[i]) continue;
        const auto& b = blocks[i];
        std::int64_t score = std::numeric_limits<std::int64_t>::max() - 1;
        bool isRecent = false;
        for (const auto c : b.cells)
            if (const auto it = recent.find(c); it != recent.end()) score = std::min(score, it->second), isRecent = true;
        if (const auto it = recent.find(b.rootCell); it != recent.end()) score = std::min(score, it->second), isRecent = true;
        if (!isRecent && exterior && !b.interior && b.world == world) score = std::max(std::abs(static_cast<std::int64_t>(b.rootX) - x), std::abs(static_cast<std::int64_t>(b.rootY) - y));
        if (score < bestScore) {
            bestScore = score;
            best = i;
        }
    }
    return best;
}

std::uint64_t PeakWorkingSet() noexcept {
    PROCESS_MEMORY_COUNTERS m{};
    m.cb = sizeof m;
    return GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m) ? m.PeakWorkingSetSize : 0;
}

// The tile threads of every tome bake going at once (BakeTomes runs several): a pool thread takes a turn before each tile and gives
// it back after. At most limit() turns are out, and the waiting thread with the lowest priority number goes first: a settlement's
// tome (0), then the tomes in the order they started. Priority 0 may take one turn over the limit while it holds none, so the
// settlement the player stands in never waits for another tome's long tile to end.
class TileBudget {
public:
    explicit TileBudget(std::function<int()> limit) : limit_(std::move(limit)) {}

    // False when `stop` says so first.
    bool Take(std::uint32_t priority, const std::function<bool()>& stop) {
        std::unique_lock lock(lock_);
        ++waiting_[priority];
        bool ok = true;
        for (;;) {
            if (stop()) {
                ok = false;
                break;
            }
            const bool first = waiting_.begin()->first == priority;
            if (first && (busy_ < Limit() || (priority == 0 && urgent_ == 0))) break;
            changed_.wait_for(lock, std::chrono::milliseconds(100));  // also for limit(): the player left the main menu or came back
        }
        if (--waiting_[priority] == 0) waiting_.erase(priority);
        if (ok) {
            ++busy_;
            if (priority == 0) ++urgent_;
        }
        changed_.notify_all();  // the next priority may go now
        return ok;
    }
    void Give(std::uint32_t priority) {
        {
            std::scoped_lock lock(lock_);
            --busy_;
            if (priority == 0) --urgent_;
        }
        changed_.notify_all();
    }
    // A turn free and no thread waiting: room for one more tome.
    bool Idle() {
        std::scoped_lock lock(lock_);
        return waiting_.empty() && busy_ < Limit();
    }

private:
    int Limit() const {
        int n = 1;
        try {
            n = limit_();
        } catch (...) {
        }
        return std::max(1, n);
    }
    std::function<int()> limit_;
    std::mutex lock_;
    std::condition_variable changed_;
    std::map<std::uint32_t, std::uint32_t> waiting_;  // priority -> threads waiting
    int busy_{0}, urgent_{0};
};

// One tome bake on a thread of its own (BakeTomes). The worker reads `result` once `done` is set.
struct TomeJob {
    std::size_t pick{0};             // its block in BakeTomes' list
    std::uint32_t seq{0};            // in the order bakes started
    std::uint64_t generation{0};     // PipelineRun::settleGeneration when its scene was built
    umbra::UmbraScene scene;
    inject::VisPlan tome;
    umbra::TomeBakeOptions options;
    umbra::TomeBakeLive live;
    umbra::TomeBakeResult result;
    DWORD fault{0};                  // an exception that is no C++ one, in the bake
    std::atomic<bool> done{false};
    Clock::time_point begin{Clock::now()};
    std::thread thread;

    TomeJob() = default;
    TomeJob(const TomeJob&) = delete;
    TomeJob& operator=(const TomeJob&) = delete;
    ~TomeJob() {
        if (thread.joinable()) thread.join();
    }
    void Run() noexcept {
        LowPriorityAnyCore();
        const auto fn = [](void* argument) {
            auto* job = static_cast<TomeJob*>(argument);
            job->result = umbra::BakeTome(job->scene, job->options);
        };
        fault = RunGuardedSeh(fn, this);
        done.store(true, std::memory_order_release);
    }
};

}  // namespace

struct PipelineRun {
    Pipeline& p;
    const Options& o;
    RunReport& r;
    CachePaths paths;
    std::vector<scan::PluginEntry> plugins;
    std::vector<SessionRow> rows;
    Session session;
    scan::ScanResult scanned;
    std::uint32_t lastPublishedRows{0};
    std::size_t lastPublishedTomes{0};
    std::vector<inject::VisPlan> tomes;  // our previs, published with the rows (Previs)
    bool changed{false};                 // a row or tome was replaced (same counts): the next Publish goes out
    Clock::time_point lastPublish{};
    // Scaled collision (Options::scaled): the keys this session's cells hold an unscaled copy of (NoteScaled), those looked at this
    // launch (AskScaled), and how many requests the engine has not answered yet. Worker thread only.
    std::set<std::string> scaledKeys, scaledSeen;
    std::size_t scaledOutstanding{0};
    std::optional<bool> canProduce;
    bool scaledLogged{false};
    std::uint32_t scaledLate{0};  // made after the main run ended (the player came back to the main menu)
    // The launch's loose meshes and materials, listed once after the scan (ListAssets).
    std::unique_ptr<AssetView> assetView;
    std::uint32_t deferred{0};  // cells with replaced meshes left for a later launch
    bool saveOnPublish{false};  // the main run plans (a session miss): each table published is saved too (SaveProgress)
    bool mainDone{false};       // the main run finished: a save from now on is a complete session
    // Our previs: the tile threads every tome bake shares (made on the worker before the first bake starts), the bakes started so
    // far, the one whose tiles the status shows, and the settlement rows changed so far (a tome whose scene is older is built
    // again). Worker thread, but for the atomic.
    std::unique_ptr<TileBudget> tileBudget;
    std::uint32_t tomeSeq{0};
    std::atomic<std::uint32_t> shownTome{0};
    std::uint64_t settleGeneration{0};
    bool tomeFaulted{false};
    // Refusals by class and reason: the first few of each are logged per cell, the rest only in NoteRefusals' summary.
    std::map<std::pair<RepairClass, std::string>, std::uint32_t> refusals;
    static constexpr std::uint32_t kRefusalsLogged = 3;
    // The disk floor (Options::minFreeDiskBytes), asked at most every two seconds; once below it the bake stays stopped this session.
    Clock::time_point diskCheckedAt{};
    bool diskLow{false};
    // Exterior cells' places, kept from the world for the nearest-first order of the bake (the world is gone by then).
    struct Spot {
        std::uint32_t world{0};
        std::int32_t x{0}, y{0};
    };
    std::unordered_map<std::uint32_t, Spot> spots;
    // Before any cell attached (the main menu): the cells around the player in the newest saves, then the last session's recent
    // cells; once cells attach, the host's own (SaveLocations.h). Worker thread only.
    saves::SeedResult seed;
    saves::RecentCells recentCells;
    fs::path RecentCellsFile() const { return paths.Work() / L"recent-cells.txt"; }
    void SeedBakeOrder(const scan::World& w) {
        if (!seed.names.Empty()) return;  // once a run: the plan's world, or the previs phase's when nothing was planned
        saves::SeedRequest request;
        request.myGames = o.myGames;
        request.saves = o.seedSaves;
        request.recentFile = RecentCellsFile();
        seed = saves::SeedFromSaves(w, request);
        Note(LogLevel::Info, "{}", seed.line);
    }
    std::vector<std::uint32_t> NearNow() {
        auto attached = p.host_.NearCells();
        if (attached.empty()) return seed.cells;
        recentCells.Remember(attached, seed.names, RecentCellsFile(), GetTickCount64());
        return attached;
    }

    // The bake's sources, opened once.
    std::unique_ptr<bake::ArchiveSet> archives;
    std::unique_ptr<bake::SourceCache> sources;
    std::unique_ptr<bake::MaterialCache> materials;
    bake::SourceRecorder recorder;
    std::uint32_t tempSequence{0};

    Clock::time_point started = Clock::now(), lastStatus{};

    PipelineRun(Pipeline& owner, RunReport& report) : p(owner), o(owner.options_), r(report) { paths.root = o.cacheRoot; }

    // ---- where the worker is ----------------------------------------------------------------------------------------------------
    template <class F>
    void UpdateProgress(F&& change, bool force = false) {
        std::string text;
        {
            std::scoped_lock guard(p.progressLock_);
            change(p.progress_);
            p.progress_.seconds = Since(started);
            const auto now = Clock::now();
            if (!force && now - lastStatus < std::chrono::milliseconds(997)) return;
            lastStatus = now;
            text = ProgressText(p.progress_);
        }
        (void)AtomicWriteFile(paths.Work() / L"status.txt", std::string_view(text));
    }
    void SetPhase(std::string_view phase, std::uint32_t total) {
        UpdateProgress([&](Progress& g) {
            g.phase = phase;
            g.done = 0;
            g.total = total;
            g.cell = 0;
            g.tilesDone = g.tilesTotal = 0;
        }, true);
    }
    void SetUnit(std::uint32_t done, std::uint32_t cell) {
        UpdateProgress([&](Progress& g) {
            g.done = done;
            g.cell = cell;
            g.tilesDone = g.tilesTotal = 0;
        });
    }

    bool Stopped() const noexcept { return p.stop_.load(std::memory_order_acquire); }

    // Between units of work. False: stop.
    bool WaitGate() {
        bool waited = false;
        while (!Stopped() && (p.Holding() || !p.host_.MainThreadAlive())) {
            if (!waited) {
                waited = true;
                Stats().Add(Counter::PipelineHolds);
                UpdateProgress([](Progress& g) { g.holding = true; }, true);
            }
            Sleep(47);
        }
        if (waited) UpdateProgress([](Progress& g) { g.holding = false; }, true);
        return !Stopped();
    }

    void AddRow(SessionRow row, CellOutcome outcome) {
        outcome.cell = row.plan.cell;
        outcome.repair = row.repair;
        outcome.recipe = row.recipe;
        outcome.reason = row.reason;
        outcome.folder = row.plan.folder;
        outcome.files = static_cast<std::uint32_t>(row.plan.files.size());
        outcome.keys = static_cast<std::uint32_t>(row.plan.keys.size());
        outcome.refs = static_cast<std::uint32_t>(row.plan.refs.size());
        const auto index = static_cast<std::size_t>(row.repair);
        if (row.refused) {
            ++r.refused[index];
            ++r.cellsRefused;
            Stats().Add(RefusedCounter(row.repair));
            if (++refusals[{row.repair, row.reason}] <= kRefusalsLogged)
                Note(LogLevel::Info, "cell {:08X} [{}] not repaired: {}", row.plan.cell, Name(row.repair), row.reason);
        } else {
            ++r.planned[index];
            Stats().Add(PlannedCounter(row.repair));
            const char* state = outcome.state == CellState::Kept ? "kept" : outcome.state == CellState::Baked ? "baked" : "from cache";
            Note(LogLevel::Info, "cell {:08X} [{}] {} ({}): {} keys, {} refs, {} files{}{}", row.plan.cell, Name(row.repair), Name(row.recipe), state, outcome.keys, outcome.refs,
                 outcome.files, outcome.unscaled ? std::format(", {} scaled collision shapes unscaled", outcome.unscaled) : std::string(), std::format(": {}", row.reason));
        }
        r.cells.push_back(std::move(outcome));
        rows.push_back(std::move(row));
    }

    // One line for every refusal of the run, most common reason first: a modded load order gives hundreds of cells nothing to do.
    void NoteRefusals() {
        if (refusals.empty()) return;
        std::vector<std::pair<std::uint32_t, const std::pair<RepairClass, std::string>*>> order;
        order.reserve(refusals.size());
        for (const auto& [key, count] : refusals) order.emplace_back(count, &key);
        std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string text;
        for (const auto& [count, key] : order) text += std::format("{}{} [{}] {}", text.empty() ? "" : ", ", count, Name(key->first), key->second);
        Note(LogLevel::Info, "pipeline: {} cells not repaired: {}", r.cellsRefused, text);
    }

    void Refuse(std::uint32_t cell, scan::CellClass cls, RepairClass repair, Recipe recipe, std::string reason, std::string planKey = {}) {
        SessionRow row;
        row.planKey = std::move(planKey);
        row.plan.cell = cell;
        row.plan.cls = ToPlanClass(cls);
        row.repair = repair;
        row.recipe = recipe;
        row.refused = true;
        row.reason = std::move(reason);
        AddRow(std::move(row), CellOutcome{});
    }

    void Publish(bool final) {
        std::uint32_t count = 0;
        for (const auto& row : rows)
            if (!row.refused) ++count;
        // Tomes alone are worth a table too (bClassStalePrevis needs no row).
        if ((count == 0 && tomes.empty()) || (count == lastPublishedRows && tomes.size() == lastPublishedTomes && !changed)) return;
        // Doubling: a published table is never freed, so the tables of a long first launch stay within twice the last one. Tomes
        // come one at a time over minutes: by the clock, or at the end.
        const bool due = final || lastPublishedRows == 0 || count >= lastPublishedRows * 2 || Clock::now() - lastPublish >= kPublishEvery;
        if (!due) return;
        std::vector<inject::CellPlan> plans;
        plans.reserve(count);
        for (const auto& row : rows)
            if (!row.refused) plans.push_back(row.plan);
        auto table = std::make_shared<const inject::PlanTable>(std::move(plans), tomes);
        lastPublishedTomes = tomes.size();
        changed = false;
        {
            RaisedPriority raised;
            p.host_.Publish(std::move(table));
        }
        lastPublishedRows = count;
        lastPublish = Clock::now();
        ++r.publishes;
        r.rowsPublished = count;
        Stats().Add(Counter::PipelinePublishes);
        if (saveOnPublish && !mainDone) SaveProgress();
    }

    std::vector<std::string> ArchiveList() {
        auto list = scan::ArchivesForLoadOrder(plugins);
        std::sort(list.begin(), list.end());
        return list;
    }

    // ---- a session from an earlier launch ------------------------------------------------------------------------------------
    bool VerifySession(const Session& s, std::string* why, std::set<std::string>* unscaled) {
        if (s.key != r.sessionKey || !s.complete) {
            *why = s.complete ? "another session" : "the last run did not finish";
            return false;
        }
        if (!SameArchives(StampFiles(ArchiveList()), s.archives)) {
            *why = "an archive changed";
            return false;
        }
        // The launch's listing against the session's: a loose mesh or material that appeared, changed or went is a miss, so the miss
        // path checks every entry's sources and builds and hashes every tome's scene again (a loose file that only a tome's
        // neighbour geometry reads is in no entry's sources).
        if (!assetView || s.assetStamp.empty() || s.assetStamp != assetView->stamp) {
            *why = "a loose mesh or material was added, changed or removed";
            return false;
        }
        if (s.deferred) {
            *why = std::format("{} cells with replaced meshes wait for this launch", s.deferred);
            return false;
        }
        // The stamps match, so the listing is the folders as the last launch left them: sources are looked up in it, no file is touched.
        const LooseLookup loose = [this](std::string_view path) { return assetView->Stat(path); };
        for (const auto& row : s.rows) {
            if (row.refused && !row.planKey.empty()) {
                // A plan that would not bake gets another try when one of its sources changes.
                Entry refused;
                std::string detail;
                if (ReadEntryFor(paths, row.planKey, refused, &detail) && !SourcesUnchangedQuick(paths, refused, loose, &detail)) {
                    *why = std::format("cell {:08X}: a refused plan's source changed: {}", row.plan.cell, detail);
                    return false;
                }
                continue;
            }
            if (row.plan.folder.empty()) continue;
            if (!WaitGate()) return false;
            const auto text = ReadWholeFile(paths.EntryFolder(row.plan.folder) / Wide(kEntryMarker), 64u << 20);
            Entry entry;
            std::string detail;
            if (!text) detail = "no marker";
            else if (EntryFromJson(*text, entry, &detail) && VerifyEntryFiles(paths, entry, o.fullCheck, &detail)) {
                for (const auto& sc : entry.scaled)
                    if (!sc.hit && unscaled) unscaled->insert(sc.key);
                // iBakeMode=1: the game never bakes, so a shape the engine made since leaves the row as it is (its file still holds the
                // unscaled copy, as when the offline tool baked it); the tool's next run rebakes the cell with it.
                if (o.offlineOnly) std::erase_if(entry.scaled, [](const EntryScaled& sc) { return !sc.hit; });
                if (SourcesUnchangedQuick(paths, entry, loose, &detail) && ScaledRecorded(entry, &detail)) continue;
            }
            *why = std::format("cell {:08X}: {}", row.plan.cell, detail);
            return false;
        }
        for (const auto& tome : s.tomes) {
            if (!WaitGate()) return false;
            std::string detail;
            if (VerifyTome(paths, tome, o.fullCheck, &detail)) continue;
            *why = std::format("tome {:08X}: {}", tome.root, detail);
            return false;
        }
        return true;
    }

    void TakeSession(Session&& s) {
        // Settlement merging off (bSettlements=0): the rows an earlier session made for it are not served, whatever else stands.
        if (!o.settlements) std::erase_if(s.rows, [](const SessionRow& row) { return row.repair == RepairClass::Settlement; });
        for (auto& row : s.rows) {
            CellOutcome outcome;
            outcome.state = row.refused ? CellState::Refused : row.plan.folder.empty() ? CellState::Kept : CellState::Reused;
            if (!row.refused) {
                if (outcome.state == CellState::Kept) {
                    ++r.cellsKept;
                    Stats().Add(Counter::PipelineCellsKept);
                } else {
                    ++r.cellsReused;
                    Stats().Add(Counter::PipelineCellsReused);
                }
            }
            AddRow(std::move(row), std::move(outcome));
        }
        tomes = std::move(s.tomes);
        r.tomesReused = static_cast<std::uint32_t>(tomes.size());
        std::error_code e;
        fs::last_write_time(paths.SessionFile(r.sessionKey), fs::file_time_type::clock::now(), e);  // used: survives the sweep
    }

    // ---- the bake -------------------------------------------------------------------------------------------------------------
    bake::ArchiveSet& OpenArchives() {
        if (!archives) {
            auto set = std::make_unique<bake::ArchiveSet>();
            for (const auto& a : scan::ArchivesForLoadOrder(plugins)) {
                const std::string lower = Lower(a);
                if (lower.find(" - voices") != std::string::npos || lower.find(" - sounds") != std::string::npos) continue;
                std::string error;
                if (set->Add(a, &error)) continue;
                // A texture archive without "textures" in its name holds no mesh and no material: not this archive's fault, and not ours.
                if (!error.starts_with("not a GNRL")) throw std::runtime_error(error);
                Note(LogLevel::Info, "archive skipped: {}", error);
            }
            // The launch's listing when there is one: the same files, and no second walk of the folders.
            if (assetView && !o.dataRoot.empty()) set->SetLooseFiles(assetView->LooseIndex());
            else if (!o.dataRoot.empty()) set->SetLooseRoot(o.dataRoot);
            ++r.archiveOpens;
            sources = std::make_unique<bake::SourceCache>(*set);
            materials = std::make_unique<bake::MaterialCache>(*set);
            archives = std::move(set);
        }
        return *archives;
    }

    enum class BakeResult { Done, Refused, Fault, Stopped };

    void BakeCellBody(Job& job, const bake::PlanCell& cell, Entry& entry, BakeResult& result, std::string& detail) {
        if (o.testBeforeBakeCell) o.testBeforeBakeCell(job.cell);
        OpenArchives();
        recorder = {};
        sources->SetRecorder(&recorder);
        materials->SetRecorder(&recorder);
        std::vector<bake::ScaledUse> uses;
        bake::BakeOptions options;
        options.scaledCache = Utf8(paths.Scaled());
        options.scaledUses = &uses;
        options.keepAllCollision = job.recipe == Recipe::Reshape || job.recipe == Recipe::Build;
        bake::BakeStats stats;

        std::error_code e;
        const auto temp = paths.Work() / std::format(L"baking-{}-{}", GetCurrentProcessId(), tempSequence++);
        fs::create_directories(temp, e);
        if (e) {
            result = BakeResult::Fault;
            detail = std::format("cannot create the bake folder: {}", e.message());
            return;
        }
        struct TempFolder {
            fs::path path;
            ~TempFolder() {
                std::error_code ignored;
                if (!path.empty()) fs::remove_all(path, ignored);
            }
        } cleanup{temp};

        Sha256Builder hash;
        const auto writeFile = [&](std::string_view disk, std::uint32_t keyIndex, bool physics, std::vector<std::uint8_t>& bytes, std::string* refusal) -> bool {
            if (o.testCorruptFile) o.testCorruptFile(bytes);
            const auto path = temp / Wide(disk);
            const auto span = std::as_bytes(std::span(bytes.data(), bytes.size()));
            if (const auto error = AtomicWriteFile(path, span)) {
                Stats().Add(Counter::CacheWriteFailures);
                result = BakeResult::Fault;
                detail = std::format("cannot write {}: {}", disk, error.message());
                return false;
            }
            // The whitelist on what is on disk, not on what we meant to write (checklist 5: on every baked file, twice).
            const auto back = ReadWholeFile(path, 512u << 20);
            if (!back || back->size() != bytes.size()) {
                result = BakeResult::Fault;
                detail = std::format("{}: read back {} bytes of {}", disk, back ? back->size() : 0, bytes.size());
                return false;
            }
            const auto backBytes = std::as_bytes(std::span(back->data(), back->size()));
            const auto check = inject::CheckOcNif(backBytes);
            if (!check.ok) {
                Stats().Refuse(Refusal::RefusedFile);
                *refusal = std::format("{}: {}", disk, check.detail);
                return false;
            }
            bake::BakeStats ignored;
            if (const auto strict = bake::CheckOcNif(bytes, ignored); !strict.empty()) {
                Stats().Refuse(Refusal::RefusedFile);
                *refusal = std::format("{}: {}", disk, strict);
                return false;
            }
            hash.Add(std::string_view(disk));
            hash.Add(backBytes);
            EntryFile file;
            file.disk = disk;
            file.keyIndex = keyIndex;
            file.physics = physics;
            file.size = bytes.size();
            file.crc = Crc32(backBytes);
            entry.files.push_back(std::move(file));
            Stats().Add(Counter::CacheFilesWritten);
            ++r.filesWritten;
            r.bytesWritten += bytes.size();
            return true;
        };

        std::string refusal;
        for (std::size_t k = 0; k < cell.keys.size(); ++k) {
            if (!WaitGate()) {
                result = BakeResult::Stopped;
                return;
            }
            const auto& key = cell.keys[k];
            std::vector<bake::Chunk> chunks;
            bake::CollisionSet collision;
            std::vector<std::uint8_t> bytes;
            try {
                chunks = bake::GroupKey(key, *sources, *materials, options, stats);
                bake::OrderInstances(chunks);
                collision = bake::CollectCollision(key, *sources, options, stats);
                if (chunks.empty()) {
                    // Nothing to draw. A build simply has no such key; a restore leaves the key to the engine's own file, right as
                    // long as the refs still stand, which a reshape cannot say.
                    if (!recorder.unreadable.empty()) {
                        const auto& [name, why] = *recorder.unreadable.begin();
                        result = BakeResult::Refused;
                        detail = std::format("{} cannot be read: {}", name, why);
                        return;
                    }
                    if (job.recipe == Recipe::Reshape && !key.refs.empty()) {
                        result = BakeResult::Refused;
                        detail = std::format("key {:08X} has refs and nothing to draw, and the vanilla file would draw them as they were", key.key);
                        return;
                    }
                    continue;
                }
                bytes = bake::WriteOcNif(job.cell, key.key, chunks, collision, *materials, options, stats);
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception& error) {
                // A source the readers cannot take. No file was made, nothing is suspect: this cell stays with the engine, the next one bakes.
                result = BakeResult::Refused;
                detail = std::format("key {:08X}: {}", key.key, error.what());
                return;
            }
            if (!recorder.unreadable.empty()) {
                // The bake would be missing what the game shows. No file: this cell stays with the engine.
                const auto& [name, why] = *recorder.unreadable.begin();
                result = BakeResult::Refused;
                detail = std::format("{} cannot be read: {}", name, why);
                return;
            }
            if (const auto verify = bake::VerifyOcNif(bytes, chunks, collision); !verify.empty()) {
                // The baker's own output does not match its model: the baker is what is wrong. Nothing more bakes this session.
                Stats().Add(Counter::CacheVerifyFailures);
                Stats().Refuse(Refusal::RefusedFile);
                Faults().BakerFault(std::format("cell {:08X} key {:08X}: {}", job.cell, key.key, verify));
                r.bakerFaulted = true;
                result = BakeResult::Refused;
                detail = verify;
                return;
            }
            if (!writeFile(std::format("{:04}_oc.nif", k), static_cast<std::uint32_t>(k), false, bytes, &refusal)) {
                if (!refusal.empty()) {
                    Faults().BakerFault(std::format("cell {:08X}: {}", job.cell, refusal));
                    r.bakerFaulted = true;
                    result = BakeResult::Refused;
                    detail = std::move(refusal);
                }
                return;
            }
            Stats().Add(Counter::CacheFilesVerified);
            if (sources->Bytes() > o.bakeMemoryBytes) sources->Clear();
        }
        if (job.recipe == Recipe::Reshape) {
            auto bytes = bake::WriteEmptyPhysicsNif(job.cell);
            if (!writeFile("physics.nif", 0, true, bytes, &refusal)) {
                if (!refusal.empty()) {
                    Faults().BakerFault(std::format("cell {:08X}: {}", job.cell, refusal));
                    r.bakerFaulted = true;
                    result = BakeResult::Refused;
                    detail = std::move(refusal);
                }
                return;
            }
        }
        FillSources(entry);
        std::map<std::string, EntryScaled> scaled;
        for (auto& use : uses) {
            auto& row = scaled[use.key];
            row.key = use.key;
            row.hit = use.hit;
            if (use.hit) {
                ++r.scaledHits;
                Stats().Add(Counter::ScaledHits);
                std::error_code size;
                row.size = fs::file_size(paths.Scaled() / Wide(use.key + ".bin"), size);
            } else {
                ++r.scaledUnscaled;
                Stats().Add(Counter::ScaledUnscaled);
                if (o.scaled == ScaledMode::Produce) {
                    const ScaledWant want{use.key, use.scale, use.thenScale, std::move(use.source)};
                    if (const auto error = WriteScaledWant(paths, want)) Note(LogLevel::Warn, "scaled collision {}: its request is not kept: {}", use.key, error.message());
                }
            }
        }
        for (auto& [name, row] : scaled) entry.scaled.push_back(std::move(row));

        if (entry.files.empty()) {
            result = BakeResult::Refused;
            detail = std::format("no key of the {} planned has anything to draw", cell.keys.size());
            return;
        }
        const auto digest = hash.Finish();
        entry.folder = std::format("{:06x}-{}", LocalCellId(job.cell), Hex(std::span(digest.data(), 8)));
        if (const auto error = AtomicWriteFile(temp / Wide(kEntryMarker), std::string_view(EntryToJson(entry)))) {
            result = BakeResult::Fault;
            detail = std::format("cannot write the marker: {}", error.message());
            return;
        }
        // Temp + rename for the folder too: a reader sees all of an entry or none. An older partial copy of the same content goes first.
        const auto target = paths.EntryFolder(entry.folder);
        fs::create_directories(paths.Entries(), e);
        std::error_code removed;
        fs::remove_all(target, removed);
        if (!MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
            result = BakeResult::Fault;
            detail = std::format("cannot move the bake to {}: error {}", entry.folder, GetLastError());
            return;
        }
        cleanup.path.clear();
        result = BakeResult::Done;
    }

    void FillSources(Entry& entry) const {
        entry.sources.clear();
        for (const auto& [name, id] : recorder.seen) {
            EntrySource source;
            source.path = name;
            source.origin = id.origin;
            source.loose = id.loose;
            source.size = id.size;
            source.mtime = id.mtime;
            source.crc = id.crc32;
            entry.sources.push_back(std::move(source));
        }
    }

    void BakeCell(Job& job, const bake::PlanCell& cell, Entry& entry, BakeResult& result, std::string& detail) {
        // The body has C++ objects; the guard has none (the access violation case).
        struct Call {
            PipelineRun* run;
            Job* job;
            const bake::PlanCell* cell;
            Entry* entry;
            BakeResult* result;
            std::string* detail;
        } call{this, &job, &cell, &entry, &result, &detail};
        const auto fn = [](void* argument) {
            auto* c = static_cast<Call*>(argument);
            try {
                c->run->BakeCellBody(*c->job, *c->cell, *c->entry, *c->result, *c->detail);
            } catch (const std::exception& error) {
                *c->result = BakeResult::Fault;
                *c->detail = error.what();
            } catch (...) {
                *c->result = BakeResult::Fault;
                *c->detail = "unknown exception";
            }
        };
        const DWORD code = RunGuardedSeh(fn, &call);
        if (code) {
            result = BakeResult::Fault;
            detail = std::format("exception {:08X} in the bake", code);
        }
        if (sources) sources->SetRecorder(nullptr);
        if (materials) materials->SetRecorder(nullptr);
    }

    // Files, folder and sizes of an entry into the row. Build: keys that baked to nothing are not keys at all.
    void FinishRow(Job& job, const bake::PlanCell& cell, const Entry& entry) {
        job.row.folder = entry.folder;
        job.row.files.clear();
        std::set<std::uint32_t> baked;
        for (const auto& f : entry.files) {
            inject::PlanFile file;
            if (f.physics) {
                file.name = FileNameFor(job.cell, 0, true);
                file.physics = true;
            } else {
                const auto key = cell.keys.at(f.keyIndex).key;
                file.name = FileNameFor(job.cell, key, false);
                file.key = key;
                baked.insert(key);
            }
            file.disk = f.disk;
            file.size = f.size;
            job.row.files.push_back(std::move(file));
        }
        if (job.recipe == Recipe::Build) {
            std::erase_if(job.row.keys, [&](std::uint32_t key) { return !baked.contains(key); });
            std::erase_if(job.row.refs, [&](const inject::PlanRef& ref) { return !baked.contains(ref.key); });
        }
    }

    void RewriteMarker(const Entry& entry) {
        (void)AtomicWriteFile(paths.EntryFolder(entry.folder) / Wide(kEntryMarker), std::string_view(EntryToJson(entry)));
    }

    // ---- the run ----------------------------------------------------------------------------------------------------------------
    bool Scan() {
        const auto t0 = Clock::now();
        if (!request_plugins_ready()) return false;
        scan::ScanRequest request;
        request.plugins = plugins;
        request.cacheFolder = o.scanFolder.empty() ? paths.Scan() : o.scanFolder;
        request.guardian = o.guardian;
        request.cancel = &p.hold_;
        for (;;) {
            if (!WaitGate()) return false;
            scanned = scan::RunScan(request);
            if (!scanned.ok && scanned.error.ends_with("cancelled") && !Stopped()) continue;  // a load started: from the caches, once it is over
            break;
        }
        r.scanSeconds = Since(t0);
        r.pluginsParsed = scanned.stats.pluginsParsed;
        r.pluginsFromCache = scanned.stats.pluginsFromCache;
        r.resultFromCache = scanned.stats.resultFromCache;
        r.survey.plugins = static_cast<std::uint32_t>(scanned.plugins.size());
        Stats().Add(Counter::PipelinePluginsParsed, scanned.stats.pluginsParsed);
        for (const auto& warning : scanned.warnings) Note(LogLevel::Warn, "scan: {}", warning);
        if (!scanned.ok) {
            r.error = std::format("the scan failed: {}", scanned.error);
            Note(LogLevel::Warn, "{}; every repair holds this session", r.error);
            return false;
        }
        Note(LogLevel::Info, "scan: {} plugins from {}, {} parsed, {} extracts cached, result {} in {:.2f} s; WIPED {}, STALE {}, AUGMENTED {}, MISSING {}", scanned.plugins.size(), r.loadOrderSource,
             scanned.stats.pluginsParsed, scanned.stats.pluginsFromCache, scanned.stats.resultFromCache ? "cached" : "classified", r.scanSeconds,
             scanned.totals[static_cast<std::size_t>(scan::CellClass::Wiped)], scanned.totals[static_cast<std::size_t>(scan::CellClass::Stale)],
             scanned.totals[static_cast<std::size_t>(scan::CellClass::Augmented)], scanned.totals[static_cast<std::size_t>(scan::CellClass::Missing)]);
        return true;
    }

    bool request_plugins_ready() {
        plugins = p.request_.plugins;
        if (!plugins.empty()) {
            r.loadOrderSource = "engine";
            return true;
        }
        r.loadOrderSource = "plugins.txt";
        scan::PluginsTxtRequest request;
        request.pluginsTxt = o.pluginsTxt;
        request.dataFolder = o.dataRoot;
        request.cccFile = o.cccFile;
        std::vector<std::string> warnings;
        std::string error;
        if (!scan::BuildLoadOrder(request, plugins, warnings, &error)) {
            r.error = std::format("no load order: {}", error);
            Note(LogLevel::Warn, "{}; every repair holds this session", r.error);
            return false;
        }
        for (const auto& warning : warnings) Note(LogLevel::Info, "load order: {}", warning);
        return true;
    }

    std::string SessionKey() const { return SessionKeyFor(scanned.key, o); }

    bool LoadWorldUntilDone(std::unique_ptr<scan::World>& world) {
        scan::ScanRequest request;
        request.plugins = plugins;
        request.cacheFolder = o.scanFolder.empty() ? paths.Scan() : o.scanFolder;
        request.guardian = o.guardian;
        request.cancel = &p.hold_;
        for (;;) {
            if (!WaitGate()) return false;
            scan::ScanStats stats;
            std::string error;
            world = scan::LoadWorld(request, &stats, &error);
            r.pluginsParsed += stats.pluginsParsed;
            r.pluginsFromCache += stats.pluginsFromCache;
            Stats().Add(Counter::PipelinePluginsParsed, stats.pluginsParsed);
            if (world) {
                ++r.worldLoads;
                return true;
            }
            if (error.ends_with("cancelled") && !Stopped()) continue;
            r.error = std::format("the plugins could not be read for planning: {}", error);
            Note(LogLevel::Warn, "{}; every repair holds this session", r.error);
            return false;
        }
    }

    // ---- replaced meshes (bClassReplacedMeshes) -----------------------------------------------------------------------------------
    // The loose meshes and materials, once a launch, on the worker: the session check compares their stamp, the bake and the
    // replaced-mesh check read the same listing.
    void ListAssets() {
        assetView = std::make_unique<AssetView>(AssetView::List(o.dataRoot, StampFiles(ArchiveList())));
        r.assetViewSeconds = assetView->seconds;
        r.looseFiles = static_cast<std::uint32_t>(assetView->loose.size());
        r.looseFolders = assetView->folders;
        Note(LogLevel::Info, "assets: {} loose meshes and materials in {} folders, listed in {:.3f} s", r.looseFiles, r.looseFolders, r.assetViewSeconds);
    }

    fs::path VerdictsFile() const { return paths.Work() / L"asset-verdicts.txt"; }

    // The builds Select left out that use a replaced mesh join the selection as their own class. `assets` stays empty when the
    // archives cannot be read (nothing is compared: fail closed). False only when the worker stops.
    bool FindReplaced(const scan::World& world, const std::vector<const scan::CellReport*>& drawn, std::vector<const scan::CellReport*>& selected,
                      std::vector<Selection>& selections, std::unique_ptr<ArchiveAssets>& resolver, std::unique_ptr<scan::AssetDriftCheck>& assets,
                      std::unordered_map<std::uint32_t, scan::AssetDrift>& found) {
        const auto t0 = Clock::now();
        resolver = std::make_unique<ArchiveAssets>(*assetView);
        std::string error;
        if (!resolver->Open(world, &error)) {
            Note(LogLevel::Warn, "replaced meshes are not looked for this launch: {}", error);
            resolver.reset();
            return true;
        }
        resolver->LoadVerdicts(VerdictsFile());
        assets = std::make_unique<scan::AssetDriftCheck>(world, *resolver);
        for (const auto* report : drawn) {
            if (!WaitGate()) return false;
            auto drift = assets->Cell(report->cell, static_cast<scan::u32>(report->xcriFile));
            if (!drift.replaced) continue;
            ++r.replacedMeshCells;
            auto selection = SelectReplaced(*report, o.policy);
            if (!selection.selected) continue;
            --r.cellsNotSelected;
            selected.push_back(report);
            selections.push_back(std::move(selection));
            found.emplace(report->cell, std::move(drift));
        }
        r.assetCheckSeconds += Since(t0);
        return true;
    }

    void NoteSpots(const scan::World& w) {
        for (const auto cell : w.CellIds()) {
            const auto copies = w.CopiesOf(cell);
            if (copies.empty()) continue;
            const auto& rec = w.cells[copies.back()];
            if (rec.world == 0 || !(rec.bits & scan::cellbits::kHasGrid)) continue;
            spots[cell] = Spot{rec.world, rec.gridX, rec.gridY};
        }
    }

    // The jobs' places and the host's cells' places (kept in `spots`) for saves::NearestFirst, the bake's nearest-first order: a cell
    // the player was just in or near (newest first); else the nearest exterior in the worldspace of the newest exterior cell among
    // those (grid distance); else the list's order.
    static std::vector<saves::Place> PlacesOf(const std::vector<Job*>& jobs) {
        std::vector<saves::Place> out;
        out.reserve(jobs.size());
        for (const auto* job : jobs) out.push_back({job->cell, job->world, job->gridX, job->gridY, job->exterior});
        return out;
    }
    bool SpotOf(std::uint32_t cell, saves::Place& out) const {
        const auto it = spots.find(cell);
        if (it == spots.end()) return false;
        out = {cell, it->second.world, it->second.x, it->second.y, true};
        return true;
    }

    // Policy and plan text for every selected cell. Refused rows go straight to the session.
    bool Plan(std::vector<Job>& jobs, SpillFile& spill) {
        const auto t0 = Clock::now();
        // bClassReplacedMeshes: the builds the engine keeps drawing are checked for replaced meshes once the world is loaded. Without
        // served files nothing could come of it, so nothing is looked at.
        const bool checkAssets = o.policy.replacedMeshes && o.policy.serveFiles && assetView;
        if (o.policy.replacedMeshes && !o.policy.serveFiles) Note(LogLevel::Info, "bClassReplacedMeshes needs bServeBakedFiles: replaced meshes are not looked for");
        std::vector<const scan::CellReport*> selected;
        std::vector<Selection> selections;
        std::vector<const scan::CellReport*> drawn;  // left out, but the engine draws their build: the replaced-mesh candidates
        for (const auto& report : scanned.cells) {
            auto selection = Select(report, o.policy);
            if (selection.selected) {
                selected.push_back(&report);
                selections.push_back(std::move(selection));
            } else {
                ++r.cellsNotSelected;
                if (checkAssets && DrawsOwnBuild(report)) drawn.push_back(&report);
                if (report.unreliable && std::find(o.policy.listed.begin(), o.policy.listed.end(), report.cell) != o.policy.listed.end())
                    Refuse(report.cell, report.cls, RepairClass::Listed, Recipe::None, selection.reason);
                else if (report.unreliable) Note(LogLevel::Info, "cell {:08X}: unreliable, never planned: {}", report.cell, selection.reason);
            }
        }
        for (const auto cell : o.policy.listed)
            if (!FindReport(scanned.cells, cell)) Refuse(cell, scan::CellClass::None, RepairClass::Listed, Recipe::None, ListedWithoutReport());
        if (selected.empty() && drawn.empty()) {
            Stats().Add(Counter::PipelineCellsNotSelected, r.cellsNotSelected);
            Note(LogLevel::Info, "policy: nothing selected ({} rows looked at)", scanned.cells.size());
            r.planSeconds = Since(t0);
            return true;
        }
        std::unique_ptr<scan::World> world;
        if (!LoadWorldUntilDone(world)) return false;
        SeedBakeOrder(*world);
        // The Creation Kit's workshop rule (umbra/WorkshopRule.h): a ref whose base a recipe creates stays out of a build when it stands
        // near a workshop. With a scrap mod's recipes, the objects the player may now scrap keep their own 3D in every build we bake,
        // so the workshop can pick them, as a CK bake with that mod would leave them.
        std::vector<std::uint32_t> workshopRefs;
        {
            const auto w0 = Clock::now();
            umbra::PluginExtras extras;
            std::string extrasError;
            if (!extras.Read(*world, &extrasError)) {
                r.error = std::format("the plugins' recipes could not be read for the workshop rule: {}", extrasError);
                Note(LogLevel::Warn, "{}; every repair holds this session", r.error);
                return false;
            }
            umbra::WorkshopRuleStats rule;
            workshopRefs = umbra::WorkshopRuleRefs(*world, extras, &rule);
            Note(LogLevel::Info, "workshop rule: {} craftable bases, {} workshops with {} build areas, {} refs stay out of precombines, {:.2f} s", rule.craftable,
                 rule.workshops, rule.buildAreas, rule.refs, Since(w0));
        }
        std::unique_ptr<ArchiveAssets> resolver;
        std::unique_ptr<scan::AssetDriftCheck> assets;
        std::unordered_map<std::uint32_t, scan::AssetDrift> replacedBuilds;  // the cells selected for a replaced mesh: their finding
        if (checkAssets && !FindReplaced(*world, drawn, selected, selections, resolver, assets, replacedBuilds)) return false;
        Stats().Add(Counter::PipelineCellsNotSelected, r.cellsNotSelected);
        {
            LazyModels models(plugins, o.dataRoot, r.modelOpens);
            scan::KeyModel keyModel(*world, models);
            keyModel.SetWorkshopRefs(workshopRefs);
            for (std::size_t i = 0; i < selected.size(); ++i) {
                if (!WaitGate()) return false;
                const auto& report = *selected[i];
                const auto repair = selections[i].cls;
                scan::XcriDrift drift;
                const std::int32_t sourceFile = report.lostFile >= 0 ? report.lostFile : report.xcriFile;
                if (NeedsDrift(report) && sourceFile >= 0) drift = scan::CheckXcriDrift(*world, report.cell, static_cast<scan::u32>(sourceFile), &workshopRefs);
                auto choice = ChooseRecipe(report, repair, drift, o.policy);
                if (repair == RepairClass::ReplacedMesh) {
                    if (const auto it = replacedBuilds.find(report.cell); it != replacedBuilds.end())
                        choice.reason += std::format("; {} of {} models replaced, first {} (ref {:08X})", it->second.replaced, it->second.models, it->second.first, it->second.firstRef);
                } else if (assets && sourceFile >= 0 && KeepsVanillaArt(choice.recipe)) {
                    // Selected for another reason, with a recipe that leaves vanilla art or physics: a replaced mesh makes it a reshape.
                    const auto a0 = Clock::now();
                    const auto found = assets->Cell(report.cell, static_cast<scan::u32>(sourceFile));
                    r.assetCheckSeconds += Since(a0);
                    if (found.replaced) {
                        ++r.replacedMeshCells;
                        choice = WithReplacedModels(std::move(choice), found, o.policy);
                    }
                }
                if (choice.recipe == Recipe::None) {
                    Refuse(report.cell, report.cls, repair, Recipe::None, std::move(choice.reason));
                    continue;
                }
                scan::PlanPolicy policy;
                // An augmented cell baked whole for a replaced mesh: the build's own keys and refs (its XCRI); the refs plugins added keep
                // their own 3D, as in a cell nobody repaired.
                if (report.cls == scan::CellClass::Augmented && choice.recipe != Recipe::Touched) policy.keys = scan::PlanPolicy::Keys::Xcri;
                scan::PlannedCell info;
                std::string json = scan::PlanCellJson(*world, &report, report.cell, keyModel, policy, info);
                if (!info.refused.empty()) {
                    Refuse(report.cell, report.cls, repair, choice.recipe, std::format("no plan: {}", info.refused));
                    continue;
                }
                if ((info.workshopRefs || info.emptyKeys) && (choice.recipe == Recipe::Keep || choice.recipe == Recipe::Restore)) {
                    // The policy reshapes a build that loses refs (drift.workshop): a keep or restore leaves the vanilla art or _physics
                    // file holding what the plan left out. Fail closed if the two ever disagree.
                    Refuse(report.cell, report.cls, repair, choice.recipe,
                           std::format("the plan leaves {} workshop-scrappable refs and {} empty keys out, which a {} cannot do", info.workshopRefs, info.emptyKeys,
                                       Name(choice.recipe)));
                    continue;
                }
                if (info.workshopRefs)
                    Note(LogLevel::Info, "cell {:08X}: {} refs of its build are workshop recipes near a workshop: they keep their own 3D ({} keys left without a ref)", report.cell,
                         info.workshopRefs, info.emptyKeys);
                if (info.unknownSwaps) Note(LogLevel::Info, "cell {:08X}: {} refs left out, they keep their own 3D ({})", report.cell, info.unknownSwaps, info.skipReasons);
                Job job;
                job.cell = report.cell;
                job.repair = repair;
                job.recipe = choice.recipe;
                job.reason = std::move(choice.reason);
                job.capped = repair == RepairClass::ReplacedMesh;
                job.exterior = !report.interior && report.hasGrid;
                job.world = report.world;
                job.gridX = report.gridX;
                job.gridY = report.gridY;
                auto cell = ParseCell(json);
                job.row.cell = report.cell;
                job.row.cls = ToPlanClass(report.cls);
                job.row.plugin = cell.dir;
                job.row.precombineDate = drift.pcmb;
                job.row.visCalcDate = drift.visi;
                // Every key of an exterior build is new to the block's previs: served only with our tome of the block (Plan.h).
                job.row.needsOwnTome = job.recipe == Recipe::Build && job.exterior;
                if (job.recipe == Recipe::Touched) {
                    // The engine keeps its own key list. A key it does not have is a file it never asks for: those refs stay as they are.
                    std::vector<std::uint32_t> xcriRefs;
                    job.row.keys = XcriKeyList(*world, report.cell, sourceFile, &xcriRefs);
                    for (const auto& key : cell.keys)
                        for (const auto& ref : key.refs)
                            if (!std::binary_search(xcriRefs.begin(), xcriRefs.end(), ref.ref)) job.addedRefs.push_back(ref.ref);
                    std::sort(job.addedRefs.begin(), job.addedRefs.end());
                    ApplyRecipe(cell, job);
                    if (cell.keys.empty()) {
                        Refuse(report.cell, report.cls, repair, job.recipe, "every added ref falls in a key the build does not have");
                        continue;
                    }
                } else {
                    for (const auto& key : cell.keys) job.row.keys.push_back(key.key);
                }
                for (const auto& key : cell.keys) {
                    for (const auto& ref : key.refs) {
                        inject::PlanRef row;
                        row.form = ref.ref;
                        row.key = key.key;
                        row.keep3d = ref.keep3d;
                        row.own3dInGame = DrawsOwn3D(report.cls, job.recipe, ref.keep3d);
                        if (const auto winner = world->WinnerOf(ref.ref); winner >= 0) {
                            const auto& rec = world->refs[static_cast<std::size_t>(winner)];
                            row.hasPlacement = true;
                            std::copy(std::begin(rec.pos), std::end(rec.pos), row.position);
                            std::copy(std::begin(rec.rot), std::end(rec.rot), row.rotation);
                            // The plan writer baked the winning record's XMSP; the engine makes the ref's swap extra from it at load.
                            row.materialSwap = rec.xmsp;
                            row.swapKnown = true;
                        }
                        job.row.refs.push_back(row);
                    }
                }
                if (job.recipe != Recipe::Keep) {
                    job.planKey = PlanKeyOf(*world, cell, job.recipe, info.computed && report.interior);
                    if (!spill.Append(json, job.offset)) {
                        r.error = "the plan spill file could not be written";
                        Note(LogLevel::Warn, "{}; every repair holds this session", r.error);
                        return false;
                    }
                    job.size = json.size();
                }
                jobs.push_back(std::move(job));
            }
        }
        NoteSpots(*world);  // every exterior cell's place: the bake goes nearest the player first (Bake)
        if (resolver) {
            resolver->SaveVerdicts(VerdictsFile());
            r.assetModelsAsked = static_cast<std::uint32_t>(assets->Asked());
            r.assetPairsRead = resolver->pairsRead;
            r.assetReadFailures = resolver->readFailures;
            Note(LogLevel::Info, "replaced meshes: {} builds use one, {} models compared over {} archives ({} meshes), {} pairs of equal size read ({} MB), {} remembered, {} unreadable, {:.2f} s",
                 r.replacedMeshCells, r.assetModelsAsked, resolver->archives, resolver->meshesIndexed, resolver->pairsRead, resolver->bytesRead >> 20, resolver->verdictsKnown, resolver->readFailures,
                 r.assetCheckSeconds);
        }
        assets.reset();
        resolver.reset();
        const auto worldBytes = world->MemoryBytes();
        world.reset();
        r.planSeconds = Since(t0);
        Note(LogLevel::Info, "policy: {} cells selected, {} recipes, world {} MB, {:.2f} s", selected.size(), jobs.size(), worldBytes >> 20, r.planSeconds);
        return true;
    }

    // Keep rows first, then everything the cache already holds, so they are in the game while the rest bakes.
    bool UseCache(std::vector<Job>& jobs, SpillFile& spill, std::vector<Job*>& toBake) {
        SetPhase("cache", static_cast<std::uint32_t>(jobs.size()));
        std::uint32_t unit = 0;
        for (auto& job : jobs) {
            SetUnit(unit++, job.cell);
            if (!WaitGate()) return false;
            if (job.recipe == Recipe::Keep) {
                SessionRow row;
                row.plan = job.row;
                row.repair = job.repair;
                row.recipe = job.recipe;
                row.reason = job.reason;
                ++r.cellsKept;
                Stats().Add(Counter::PipelineCellsKept);
                CellOutcome outcome;
                outcome.state = CellState::Kept;
                AddRow(std::move(row), std::move(outcome));
                continue;
            }
            Entry entry;
            std::string why;
            if (!ReadEntryFor(paths, job.planKey, entry, &why)) {
                if (why != "no index row") Note(LogLevel::Info, "cell {:08X}: rebake: {}", job.cell, why);
                toBake.push_back(&job);
                continue;
            }
            Entry current;
            OpenArchives();
            if (!entry.refused.empty()) {
                if (!SourcesUnchanged(paths, entry, *archives, &current, &why)) {
                    Note(LogLevel::Info, "cell {:08X}: a refused plan is tried again: {}", job.cell, why);
                    toBake.push_back(&job);
                    continue;
                }
                Stats().Refuse(Refusal::RefusedFile);
                Refuse(job.cell, scan::CellClass::None, job.repair, job.recipe, std::format("refused earlier and nothing changed: {}", entry.refused), job.planKey);
                rows.back().plan.cls = job.row.cls;
                continue;
            }
            if (!VerifyEntryFiles(paths, entry, o.fullCheck, &why) || !SourcesUnchanged(paths, entry, *archives, &current, &why) || !ScaledRecorded(entry, &why)) {
                Note(LogLevel::Info, "cell {:08X}: rebake: {}", job.cell, why);
                Stats().Add(Counter::CacheRebakesNeeded);
                toBake.push_back(&job);
                continue;
            }
            NoteScaled(entry);
            bool moved = false;
            for (std::size_t i = 0; i < entry.sources.size(); ++i) moved = moved || current.sources[i].origin != entry.sources[i].origin;
            if (moved && !o.surveyOnly) RewriteMarker(current);  // a survey writes nothing
            std::string text;
            if (!spill.Read(job.offset, job.size, text)) throw std::runtime_error("the plan spill file could not be read");
            auto cell = ParseCell(text);
            ApplyRecipe(cell, job);
            FinishRow(job, cell, entry);
            SessionRow row;
            row.plan = job.row;
            row.repair = job.repair;
            row.recipe = job.recipe;
            row.reason = job.reason;
            ++r.cellsReused;
            Stats().Add(Counter::PipelineCellsReused);
            CellOutcome outcome;
            outcome.state = CellState::Reused;
            outcome.unscaled = entry.Unscaled();
            AddRow(std::move(row), std::move(outcome));
        }
        Publish(false);
        return true;
    }

    // Every cell nearest the player first, asked again before each bake (the player moves; at the main menu the newest saves' places,
    // SaveLocations.h). Each bake stands alone (its plan from the spill file, its own sources, files and row; the source cache only
    // saves reads, and is emptied by size, not by order), and the session's rows are found by cell, so the order changes only which
    // cells are in the game first. With no host cells and no seed it is the list's order. Cells planned only for a replaced mesh go
    // after the rest, at most Options::replacedMeshesPerLaunch of them a launch: a replacer pack can name thousands of cells. The
    // rest wait, and the session misses until none is left.
    bool Bake(std::vector<Job*>& toBake, SpillFile& spill) {
        const auto t0 = Clock::now();
        SetPhase("bake", static_cast<std::uint32_t>(toBake.size()));
        std::vector<Job*> first, later;
        for (auto* job : toBake) (job->capped ? later : first).push_back(job);
        std::uint32_t unit = 0;
        const saves::NearestFirst::PlaceOf spotOf = [this](std::uint32_t cell, saves::Place& out) { return SpotOf(cell, out); };
        saves::NearestFirst firstOrder(PlacesOf(first));
        for (std::size_t n = 0; n < first.size(); ++n) {
            const auto pick = firstOrder.Next(NearNow(), spotOf);
            if (pick >= first.size()) break;
            SetUnit(unit++, first[pick]->cell);
            if (!BakeOne(*first[pick], spill)) return false;
        }
        saves::NearestFirst laterOrder(PlacesOf(later));
        for (std::size_t n = 0; n < later.size(); ++n) {
            if (n >= o.replacedMeshesPerLaunch) {
                deferred = static_cast<std::uint32_t>(later.size() - n);
                break;
            }
            const auto pick = laterOrder.Next(NearNow(), spotOf);
            if (pick >= later.size()) break;
            SetUnit(unit++, later[pick]->cell);
            if (!BakeOne(*later[pick], spill)) return false;
        }
        r.replacedMeshDeferred = deferred;
        if (!later.empty()) Note(LogLevel::Info, "replaced meshes: {} cells baked nearest first, {} wait for a later launch", later.size() - deferred, deferred);
        r.bakeSeconds = Since(t0);
        return true;
    }

    bool DiskLow() {
        if (diskLow || !o.minFreeDiskBytes) return diskLow;
        const auto now = Clock::now();
        if (now - diskCheckedAt < std::chrono::milliseconds(1993)) return false;
        diskCheckedAt = now;
        std::error_code e;
        const auto info = std::filesystem::space(o.cacheRoot, e);
        if (e || info.available >= o.minFreeDiskBytes) return false;
        diskLow = true;
        Stats().Add(Counter::BakeDiskLow);
        Note(LogLevel::Warn, "bake stopped for this session: {} MB free on the cache drive, below iMinFreeDiskMB {}; the rest bakes at a later launch",
             info.available >> 20, o.minFreeDiskBytes >> 20);
        return true;
    }

    // One cell's bake into its row. False only when the worker stops.
    bool BakeOne(Job& job, SpillFile& spill) {
        if (!WaitGate()) return false;
        if (DiskLow()) {
            Refuse(job.cell, scan::CellClass::None, job.repair, job.recipe, "not baked this session: the cache drive is below iMinFreeDiskMB");
            rows.back().plan.cls = job.row.cls;
            session.complete = false;
            return true;
        }
        if (!Faults().BakingAllowed()) {
            Refuse(job.cell, scan::CellClass::None, job.repair, job.recipe, "baking stopped for this session after a fault");
            rows.back().plan.cls = job.row.cls;
            session.complete = false;
            return true;
        }
        std::string text;
        if (!spill.Read(job.offset, job.size, text)) throw std::runtime_error("the plan spill file could not be read");
        auto cell = ParseCell(text);
        text.clear();
        text.shrink_to_fit();
        ApplyRecipe(cell, job);

        Entry entry;
        entry.planKey = job.planKey;
        BakeResult result = BakeResult::Fault;
        std::string detail;
        const auto bakeBegin = Clock::now();
        BakeCell(job, cell, entry, result, detail);
        if (result == BakeResult::Stopped) return false;
        if (result == BakeResult::Fault) {
            // Unexpected: out of memory, a full disk, an exception inside the baker. No row: a fault says nothing about this cell's data.
            Faults().BakerFault(std::format("cell {:08X}: {}", job.cell, detail));
            r.bakerFaulted = true;
            Stats().Add(Counter::BakeFaults);
            session.complete = false;
            Refuse(job.cell, scan::CellClass::None, job.repair, job.recipe, std::format("bake fault: {}", detail));
            rows.back().plan.cls = job.row.cls;
            return true;
        }
        if (result == BakeResult::Refused) {
            // Deterministic: the same inputs make the same file, so it is not tried again until an input changes.
            entry.refused = detail;
            entry.files.clear();
            entry.folder.clear();
            FillSources(entry);
            (void)WriteIndexRow(paths, entry);
            Stats().Add(Counter::BakeRefusals);
            Refuse(job.cell, scan::CellClass::None, job.repair, job.recipe, std::format("bake refused: {}", detail), job.planKey);
            rows.back().plan.cls = job.row.cls;
            if (r.bakerFaulted) session.complete = false;
            return true;
        }
        if (const auto error = WriteIndexRow(paths, entry)) Note(LogLevel::Warn, "index row of {:08X} not written: {}", job.cell, error.message());
        FinishRow(job, cell, entry);
        SessionRow row;
        row.plan = job.row;
        row.repair = job.repair;
        row.recipe = job.recipe;
        row.reason = std::format("{}; {:.2f} s", job.reason, Since(bakeBegin));
        ++r.cellsBaked;
        Stats().Add(Counter::PipelineCellsBaked);
        CellOutcome outcome;
        outcome.state = CellState::Baked;
        outcome.unscaled = entry.Unscaled();
        AddRow(std::move(row), std::move(outcome));
        NoteScaled(entry);
        AskScaled();  // at the main menu the engine makes them between frames while the bake goes on
        DrainScaled(true);
        Publish(false);
        return true;
    }

    // ---- our previs ---------------------------------------------------------------------------------------------------------------
    // A tome for every exterior block (the 3x3 cells around its root) and interior where a row's baked art changes the chunk ids the
    // vanilla tome refers to. The scene is the one the Creation Kit builds (umbra::SceneBuilder), with every row's own keys, refs and
    // _OC files in place of the plugins' XCRI; the tome comes from the ported optimizer (umbra::BakeTome) on low-priority threads.
    // A tome is kept under the hash of everything the optimizer reads, so an unchanged scene is never baked twice, in any load
    // order. A scene that fails leaves its cells as before (previs forced off at iPrevisMode 1). Plain data and files only.
    // Options::surveyOnly, after the cache step: what a bake would still do. The cells left are those the cache does not hold; their
    // blocks' tomes are baked again (their chunks change), and so is any wanted tome this load order's unfinished session lacks. A
    // tome's scene is not built or hashed here (that needs every model), so a block can count as done though its neighbours changed.
    bool Survey(const std::vector<Job>& jobs, const std::vector<Job*>& toBake, const std::unordered_set<std::uint32_t>& earlierTomes) {
        auto& s = r.survey;
        s.cellsBroken = static_cast<std::uint32_t>(jobs.size());
        s.cellsTotal = s.cellsBroken + r.cellsNotSelected;
        s.cellsToBake = static_cast<std::uint32_t>(toBake.size());
        std::unordered_set<std::uint32_t> baking;
        for (const auto* job : toBake) {
            s.refsToBake += job->row.refs.size();
            baking.insert(job->cell);
        }
        if (o.previs) {
            std::vector<std::uint32_t> needing;
            for (const auto& row : rows)
                if (!row.refused && row.plan.BakedArt() && !row.plan.previsIdsMatch) needing.push_back(row.plan.cell);
            for (const auto* job : toBake)
                if (job->recipe != Recipe::Keep) needing.push_back(job->cell);  // its new art wants a tome of its block
            std::unique_ptr<scan::World> world;
            if (!LoadWorldUntilDone(world)) return false;
            if (o.policy.previsStale) {
                const auto stale = StalePrevisCellsIn(*world, nullptr);
                needing.insert(needing.end(), stale.begin(), stale.end());
            }
            std::sort(needing.begin(), needing.end());
            needing.erase(std::unique(needing.begin(), needing.end()), needing.end());
            std::unordered_map<std::uint32_t, umbra::BlockInfo> blocks;
            std::unordered_map<std::uint32_t, std::uint32_t> needingIn;  // root -> its cells that want the tome
            for (const auto cell : needing) {
                auto block = umbra::BlockOf(*world, cell);
                if (!block.valid) continue;
                ++s.previsCells;
                ++needingIn[block.rootCell];
                blocks.try_emplace(block.rootCell, std::move(block));
            }
            s.tomesWanted = static_cast<std::uint32_t>(blocks.size());
            for (const auto& [root, block] : blocks) {
                const bool rebaked = std::any_of(block.cells.begin(), block.cells.end(), [&](std::uint32_t c) { return baking.contains(c); });
                if (!rebaked && earlierTomes.contains(root)) continue;
                (block.interior ? s.interiorTomesToBake : s.exteriorTomesToBake) += 1;
                s.previsCellsToBake += needingIn[root];
            }
        }
        s.valid = true;
        Note(LogLevel::Info, "survey: {} of {} cells to rebuild, {} to bake ({} refs); previs for {} cells in {} blocks, {} exterior and {} interior tomes to bake",
             s.cellsBroken, s.cellsTotal, s.cellsToBake, s.refsToBake, s.previsCells, s.tomesWanted, s.exteriorTomesToBake, s.interiorTomesToBake);
        return true;
    }

    bool Previs() {
        if (!o.previs) return true;
        const auto t0 = Clock::now();
        std::vector<std::uint32_t> needing;
        for (const auto& row : rows)
            if (!row.refused && row.plan.BakedArt() && !row.plan.previsIdsMatch) needing.push_back(row.plan.cell);
        if (needing.empty() && !o.policy.previsStale) return true;
        std::unique_ptr<scan::World> world;
        if (!LoadWorldUntilDone(world)) return false;
        if (o.policy.previsStale) {
            std::uint32_t staleRefs = 0;
            const auto stale = StalePrevisCellsIn(*world, &staleRefs);
            Note(LogLevel::Info, "previs: {} cells list {} objects a plugin changed after their previs was made", stale.size(), staleRefs);
            needing.insert(needing.end(), stale.begin(), stale.end());
        }
        if (needing.empty()) return true;
        SeedBakeOrder(*world);
        const bool ok = BakeTomes(*world, needing, TomeCall::Main);
        r.previsSeconds = Since(t0);
        Note(LogLevel::Info, "previs: {} tomes baked, {} from the cache, {} refused, in {:.1f} s (up to {} at once)", r.tomesBaked, r.tomesReused, r.tomesRefused,
             r.previsSeconds, r.tomesAtOnce);
        return ok;
    }

    // The tile threads for a game being played and for the main menu, where nothing else wants the processors.
    std::pair<int, int> TileThreads() const {
        const int logical = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
        // Two while a game runs: with seven, the Vault 81 view's main loop went from 3.9 to 5.9-6.6 ms (lab runs u4v, 15 Nov).
        const int game = o.previsThreads > 0 ? o.previsThreads : std::min(2, logical);
        const int menu = o.previsMenuThreads > 0 ? o.previsMenuThreads : std::max(1, logical - 1);
        return {game, menu};
    }
    TileBudget& Budget() {
        if (!tileBudget) {
            const auto [game, menu] = TileThreads();
            tileBudget = std::make_unique<TileBudget>([this, game, menu] { return p.host_.AtMainMenu() ? menu : game; });
        }
        return *tileBudget;
    }

    // How many tomes bake at once at most. A new one starts only while every running bake has taken all its tiles and a tile thread
    // stands idle: lab run ss2-rb1 (28 Nov 2026) sat at 2.8 of 15 threads for over 40 minutes on the last tiles of one large
    // interior, with 48 tomes waiting behind it.
    static constexpr std::size_t kTomesAtOnce = 3;
    // Main: the previs phase of the main run, which also takes settlement snapshots between its tomes. Settlement: the one tome of a
    // settlement's block, ahead of the main run's (priority 0 in the TileBudget).
    enum class TomeCall : std::uint8_t { Main, Settlement };

    // The tomes of the blocks (or interiors) holding these cells, nearest the player first; each replaces an earlier tome of ours
    // for the same root. False only when the worker stops.
    bool BakeTomes(const scan::World& worldRef, const std::vector<std::uint32_t>& needing, TomeCall call) {
        const scan::World* world = &worldRef;
        std::vector<umbra::BlockInfo> blocks;
        std::unordered_set<std::uint32_t> roots;
        for (const auto cell : needing) {
            auto block = umbra::BlockOf(*world, cell);
            if (!block.valid) {
                Note(LogLevel::Info, "cell {:08X}: no previs scene: {}", cell, block.error);
                continue;
            }
            if (roots.insert(block.rootCell).second) blocks.push_back(std::move(block));
        }
        r.tomesWanted += static_cast<std::uint32_t>(blocks.size());
        const auto refuse = [&](std::uint32_t root, std::string_view why) {
            ++r.tomesRefused;
            Stats().Add(Counter::PipelineTomesRefused);
            Note(LogLevel::Warn, "previs {:08X}: no tome, its cells keep previs off: {}", root, why);
        };
        // The cells we built from nothing: a tome is served under the own name of those of its block without RVIS (TomeMembers).
        std::vector<std::uint32_t> built;
        for (const auto& row : rows)
            if (!row.refused && row.repair == RepairClass::MissingExterior && row.recipe == Recipe::Build && row.plan.needsOwnTome && row.plan.BakedArt())
                built.push_back(row.plan.cell);
        std::sort(built.begin(), built.end());
        // Every row's own precombines: a scene reads all cells of its block and the ring around it. Made again once a settlement
        // changed the rows (settleGeneration), before the next scene.
        std::shared_ptr<umbra::PrecombineOverrides> overrides;
        std::uint64_t overridesGeneration = 0;
        const auto makeOverrides = [&] {
            auto made = std::make_shared<umbra::PrecombineOverrides>();
            for (const auto& row : rows) {
                if (row.refused || !row.plan.BakedArt()) continue;
                umbra::CellPrecombines own;
                own.keys = row.plan.keys;
                for (const auto& ref : row.plan.refs) own.refs.push_back(ref.form);
                // The engine keeps its own form -> key map for the keys a row does not bake (Touched, Added): those refs stay combined.
                const auto copies = world->CopiesOf(row.plan.cell);
                for (auto c = copies.rbegin(); c != copies.rend(); ++c) {
                    const scan::XcriView x = world->Xcri(world->cells[*c]);
                    if (!x.Valid() || !x.refCount) continue;
                    for (std::uint32_t i = 0; i < x.refCount; ++i) own.refs.push_back(x.PairRef(i));
                    break;
                }
                std::sort(own.refs.begin(), own.refs.end());
                own.refs.erase(std::unique(own.refs.begin(), own.refs.end()), own.refs.end());
                for (const auto& file : row.plan.files)
                    if (!file.physics) own.ocFiles[file.key] = paths.EntryFolder(row.plan.folder) / Wide(file.DiskName());
                (*made)[row.plan.cell] = std::move(own);
            }
            overrides = std::move(made);
            overridesGeneration = settleGeneration;
        };
        makeOverrides();
        umbra::BuildOptions buildOptions;
        // The builder keeps every model it loaded: a fresh one every kScenesPerBuilder scenes holds the memory of a long bake (a
        // large load order wants hundreds of tomes) to what a few scenes need. Opening one costs about a second.
        constexpr std::uint32_t kScenesPerBuilder = 16;
        const auto archiveList = scan::ArchivesForLoadOrder(plugins);
        std::unique_ptr<umbra::SceneBuilder> builder;
        std::uint32_t builderScenes = 0;
        std::string error;
        const auto freshBuilder = [&](const std::vector<bool>& taken) -> bool {
            builder.reset();
            buildOptions.precombineOverrides = overrides;
            builder = std::make_unique<umbra::SceneBuilder>(*world, o.dataRoot, buildOptions);
            if (!builder->Open(archiveList, &error)) return false;
            std::vector<std::uint32_t> landCells;
            for (std::size_t i = 0; i < blocks.size(); ++i)
                if (!taken[i]) landCells.push_back(blocks[i].rootCell);
            builder->PrepareLand(landCells);
            builderScenes = 0;
            return true;
        };
        if (!freshBuilder(std::vector<bool>(blocks.size(), false))) {
            for (const auto& block : blocks) refuse(block.rootCell, std::format("the archives cannot be opened: {}", error));
            return true;
        }

        // Every bake takes its tile turns from the shared budget. However this returns, the bakes still going end at their next tile
        // (abort) and are waited for before anything they read goes.
        TileBudget& budget = Budget();
        const auto threadCounts = TileThreads();
        std::atomic<bool> abort{false};
        umbra::TomeBakeOptions bakeOptions;
        bakeOptions.threads = std::max(threadCounts.first, threadCounts.second);
        bakeOptions.codeKey = static_cast<std::uint64_t>(kTomeRules);
        bakeOptions.onThreadStart = [] { LowPriorityAnyCore(); };
        // Polled before each tile: a save load or a stopped clock pauses the bake there; only a stop ends it.
        bakeOptions.cancel = [this, &abort] { return abort.load(std::memory_order_relaxed) || !WaitGate(); };
        Note(LogLevel::Info, "previs: {} tomes wanted, {} threads in a game, {} at the main menu", blocks.size(), threadCounts.first, threadCounts.second);
        const auto total = static_cast<std::uint32_t>(blocks.size());
        SetPhase("previs", total);
        std::vector<bool> taken(blocks.size(), false);
        std::size_t left = blocks.size();
        std::uint32_t begun = 0, shownRoot = 0, shownSeq = 0;
        struct Running {
            std::atomic<bool>& abort;
            std::vector<std::unique_ptr<TomeJob>> jobs;
            ~Running() {
                abort.store(true, std::memory_order_relaxed);
                jobs.clear();  // each waits for its thread
            }
        } running{abort, {}};

        // The next block, nearest the player first (asked again before every tome: the player moves while the bake runs): its tome
        // from the cache, a refusal, or a bake started. False: stop.
        const auto startNext = [&]() -> bool {
            const std::size_t pick = NearestBlock(*world, blocks, taken, NearNow());
            taken[pick] = true;
            --left;
            const std::uint32_t root = blocks[pick].rootCell;
            shownRoot = root;
            SetUnit(begun++, root);
            if (!WaitGate()) return false;
            if (DiskLow()) {
                refuse(root, "not baked this session: the cache drive is below iMinFreeDiskMB");
                return true;
            }
            if (tomeFaulted) {
                refuse(root, "tome baking stopped for this session after a fault");
                return true;
            }
            umbra::UmbraScene scene;
            try {
                const bool stale = overridesGeneration != settleGeneration;
                if (stale) makeOverrides();
                if ((stale || builderScenes++ >= kScenesPerBuilder) && !freshBuilder(taken)) {
                    for (std::size_t i = 0; i < blocks.size(); ++i) {
                        if (taken[i] && i != pick) continue;
                        taken[i] = true;
                        refuse(blocks[i].rootCell, std::format("the archives cannot be opened again: {}", error));
                    }
                    left = 0;
                    return true;
                }
                scene = builder->Build(root);
            } catch (const std::exception& e) {
                scene = {};
                scene.error = std::format("exception {}", e.what());
            }
            if (!scene.built) {
                refuse(root, scene.error.empty() ? std::string("nothing to build") : scene.error);
                return true;
            }
            if (const auto missing = StaticRefsLeftOut(*world, scene, *overrides); !missing.empty()) {
                refuse(root, std::format("{} references its cells' XPRI makes previs-fed are not in the scene (first {:08X})", missing.size(), missing.front()));
                return true;
            }
            const auto key = umbra::HashTileInput(umbra::ToTileGridInput(scene), umbra::ExtrasFor(scene), static_cast<std::uint64_t>(kTomeRules));
            inject::VisPlan tome;
            tome.root = root;
            const int file = world->FileOfForm(root);
            tome.plugin = file >= 0 ? world->files[static_cast<std::size_t>(file)].name : std::string();
            tome.folder = std::format("{:08x}-{:016x}", root & 0x00FFFFFFu, key);
            tome.disk = std::format("{:08x}.uvd", root & 0x00FFFFFFu);
            tome.cells = scene.blockCells.empty() ? blocks[pick].cells : scene.blockCells;
            if (tome.plugin.empty()) {
                refuse(root, "the cell's plugin is not in the load order");
                return true;
            }
            tome.members = TomeMembers(*world, tome, built);
            if (!tome.members.empty()) Note(LogLevel::Info, "previs {:08X}: {} cells we built ask for it under their own id", root, tome.members.size());
            if (o.testTomeScene) o.testTomeScene(tome, call == TomeCall::Settlement);
            std::string why;
            if (LoadTome(paths, tome, o.fullCheck, &why)) {
                ++r.tomesReused;
                Stats().Add(Counter::PipelineTomesReused);
                Note(LogLevel::Info, "previs {:08X}: tome from the cache ({} bytes)", root, tome.size);
                std::erase_if(tomes, [&](const inject::VisPlan& t) { return t.root == tome.root; });
                tomes.push_back(std::move(tome));
                Publish(false);
                return true;
            }
            auto job = std::make_unique<TomeJob>();
            job->pick = pick;
            job->seq = ++tomeSeq;
            job->generation = settleGeneration;
            job->scene = std::move(scene);
            job->tome = std::move(tome);
            job->options = bakeOptions;
            job->options.live = &job->live;
            const std::uint32_t priority = call == TomeCall::Settlement ? 0u : job->seq;
            job->options.beginTile = [this, &budget, &abort, priority] {
                return budget.Take(priority, [this, &abort] { return abort.load(std::memory_order_relaxed) || Stopped(); });
            };
            job->options.endTile = [&budget, priority] { budget.Give(priority); };
            // The status shows the tiles of the bake started last.
            job->options.progress = [this, seq = job->seq](std::size_t done, std::size_t all) {
                if (shownTome.load(std::memory_order_relaxed) != seq) return;
                UpdateProgress([&](Progress& g) {
                    g.tilesDone = static_cast<std::uint32_t>(done);
                    g.tilesTotal = static_cast<std::uint32_t>(all);
                });
            };
            shownSeq = job->seq;
            shownTome.store(shownSeq, std::memory_order_relaxed);
            TomeJob* const raw = job.get();
            running.jobs.push_back(std::move(job));
            if (call == TomeCall::Main) r.tomesAtOnce = std::max(r.tomesAtOnce, static_cast<std::uint32_t>(running.jobs.size()));
            try {
                raw->thread = std::thread([raw] { raw->Run(); });
            } catch (...) {
                raw->Run();  // no thread to be had: this one bakes it
            }
            return true;
        };

        // A finished bake into the cache and the table. False: stop.
        const auto finish = [&](TomeJob& job) -> bool {
            const std::uint32_t root = job.tome.root;
            if (job.fault) {
                // As in a cell's bake: the tome is refused and baking stops for the session.
                const auto why = std::format("exception {:08X} in the bake", job.fault);
                Faults().BakerFault(std::format("previs {:08X}: {}", root, why));
                tomeFaulted = true;
                r.bakerFaulted = true;
                Stats().Add(Counter::BakeFaults);
                session.complete = false;
                refuse(root, why);
                return true;
            }
            const umbra::TomeBakeResult& baked = job.result;
            if (baked.status == umbra::TomeBakeStatus::Cancelled) return false;
            if (baked.Ok()) {
                job.tome.size = baked.bytes.size();
                job.tome.crc = Crc32(std::as_bytes(std::span(baked.bytes.data(), baked.bytes.size())));
            }
            if (job.generation != settleGeneration) {
                // A settlement changed the rows while this baked, and its scene may lack the settlement's chunks. The tome stays in
                // the cache under its key; the block is built again from the rows as they are now and finds it there when nothing
                // its scene reads changed.
                if (baked.Ok()) (void)WriteTome(paths, job.tome, baked.bytes);
                taken[job.pick] = false;
                ++left;
                Note(LogLevel::Info, "previs {:08X}: a settlement changed the rows while its tome baked: built again", root);
                return true;
            }
            if (!baked.Ok()) {
                refuse(root, baked.error.empty() ? std::string(umbra::Name(baked.status)) : std::format("{}: {}", umbra::Name(baked.status), baked.error));
                return true;
            }
            if (const auto e = WriteTome(paths, job.tome, baked.bytes)) {
                refuse(root, std::format("the tome cannot be written: {}", e.message()));
                return true;
            }
            r.filesWritten += 1;
            r.bytesWritten += job.tome.size;
            ++r.tomesBaked;
            Stats().Add(Counter::PipelineTomesBaked);
            Note(LogLevel::Info, "previs {:08X}: {} bytes, {} tiles on {} threads, {:.1f} s ({} cells)", root, job.tome.size, baked.jobs, baked.threadsUsed, Since(job.begin),
                 job.tome.cells.size());
            std::erase_if(tomes, [&](const inject::VisPlan& t) { return t.root == root; });
            tomes.push_back(std::move(job.tome));
            Publish(false);
            return true;
        };

        for (;;) {
            for (std::size_t i = 0; i < running.jobs.size();) {
                if (!running.jobs[i]->done.load(std::memory_order_acquire)) {
                    ++i;
                    continue;
                }
                const std::unique_ptr<TomeJob> job = std::move(running.jobs[i]);
                running.jobs.erase(running.jobs.begin() + static_cast<std::ptrdiff_t>(i));
                if (job->thread.joinable()) job->thread.join();
                if (!finish(*job)) return false;
            }
            // A settlement the player made or changed: its row and its block's tome now, beside the bakes already going and ahead
            // of the tomes still to start.
            if (call == TomeCall::Main && o.settlements && ServeOneSettlement(world)) {
                SetPhase("previs", total);
                SetUnit(begun ? begun - 1 : 0, shownRoot);
                shownTome.store(shownSeq, std::memory_order_relaxed);
                continue;
            }
            const bool room = running.jobs.size() < (o.testTomesAtOnce ? o.testTomesAtOnce : kTomesAtOnce) &&
                              (running.jobs.empty() ||
                               (std::all_of(running.jobs.begin(), running.jobs.end(), [](const std::unique_ptr<TomeJob>& j) { return j->live.AllTaken(); }) && budget.Idle()));
            if (left > 0 && room) {
                if (!startNext()) return false;
                continue;
            }
            if (left == 0 && running.jobs.empty()) break;
            if (!WaitGate()) return false;
            Sleep(47);
        }
        return true;
    }

    // ---- settlements --------------------------------------------------------------------------------------------------------------
    // From the main run's previs phase on (every other row is made by then), between its tomes, and after the main run: snapshots
    // from the main thread become rows whose new keys hold a settlement's player-built objects (they keep their own 3D and
    // collision; only their drawn shapes hide once the chunks are in), and the block's tome. These rows live in memory only: a
    // settlement belongs to a save, and its bake is kept under the snapshot's content. Lab run ss3-rb1 (28 Nov 2026): with the
    // snapshots taken only after the main run, Sim Settlements 2's Sanctuary waited behind the previs of 110 tomes and was never
    // merged while the player stood in it.
    void ServeSettlements() {
        while (!Stopped()) {
            if (ServeOneSettlement(nullptr)) continue;
            DrainLate();
            Sleep(197);
        }
    }

    // The oldest waiting snapshot, if there is one. `world`: the previs phase's, else Settlement loads its own. True: one was taken.
    bool ServeOneSettlement(const scan::World* world) {
        SettlementSnapshot snapshot;
        {
            std::scoped_lock guard(p.settleLock_);
            if (!p.settleQueue_.empty()) {
                snapshot = std::move(p.settleQueue_.front());
                p.settleQueue_.erase(p.settleQueue_.begin());
            }
        }
        if (!snapshot.cell) return false;
        try {
            Settlement(snapshot, world);
        } catch (const std::exception& e) {
            ++r.settlementsRefused;
            Note(LogLevel::Warn, "settlement {:08X}: {}", snapshot.cell, e.what());
        }
        p.settlementsDone_.fetch_add(1, std::memory_order_release);
        return true;
    }

    void Settlement(const SettlementSnapshot& snapshot, const scan::World* given) {
        const std::uint32_t cell = snapshot.cell;
        SetPhase("settlement", 1);
        SetUnit(0, cell);
        if (!WaitGate()) return;
        const auto refuse = [&](const std::string& why) {
            ++r.settlementsRefused;
            Note(LogLevel::Info, "settlement {:08X}: not combined: {}", cell, why);
        };
        for (const auto& row : rows) {
            if (!row.refused && row.plan.cell == cell && row.repair != RepairClass::Settlement) {
                refuse(std::format("the cell has a {} row of its own", Name(row.recipe)));
                return;
            }
        }
        std::unique_ptr<scan::World> own;
        const scan::World* world = given;
        if (!world) {
            if (!LoadWorldUntilDone(own)) return;
            world = own.get();
        }
        // The objects as records the plan writer takes: created refs are in no plugin, their bases are.
        std::vector<scan::RefRec> records;
        records.reserve(snapshot.refs.size());
        const auto lastFile = static_cast<scan::u16>(world->files.empty() ? 0 : world->files.size() - 1);
        for (const auto& b : snapshot.refs) {
            scan::RefRec rec{};
            rec.fid = b.ref;
            rec.cell = cell;
            rec.base = b.base;
            rec.flags = b.disabled ? scan::kFlagDisabled : 0u;
            rec.xmsp = b.materialSwap;
            std::copy(std::begin(b.position), std::end(b.position), rec.pos);
            std::copy(std::begin(b.rotation), std::end(b.rotation), rec.rot);
            rec.scale = b.scale;
            rec.file = lastFile;
            rec.bits = static_cast<scan::u16>(static_cast<scan::u16>(scan::RefSig::REFR) << scan::refbits::kSigShift);
            records.push_back(rec);
        }
        // The engine's own keys stay first: the chunk ids of the new keys follow theirs.
        std::int32_t xcriFile = -1;
        for (const auto ci : world->CopiesOf(cell)) {
            const auto x = world->Xcri(world->cells[ci]);
            if (x.Valid() && x.refCount) xcriFile = world->cells[ci].file;
        }
        const auto engineKeys = xcriFile >= 0 ? XcriKeyList(*world, cell, xcriFile, nullptr) : std::vector<std::uint32_t>{};
        LazyModels models(plugins, o.dataRoot, r.modelOpens);
        scan::KeyModel keyModel(*world, models);
        // An object whose key the engine's own data already names (lab u7e-edit6: 73 of 103 in Sanctuary) goes into a key of its
        // own beside it. The engine's keys, files and chunk ids stay as they are, so whichever of its art and tome the engine
        // reuses from its caches still fits, and a scrap only ever touches added keys (lab u7e-edit11: rebuilding the engine's key
        // instead left art and tome to disagree, and a scrap dropped three cells). An exterior key is the CRC of a spatial slot
        // with two flag bits (0x40000000 small, 0x80000000 non-occluder): the new key keeps the bits and takes free low bits. An
        // interior key is a room's id, which the engine hands to its rooms: there such objects stay loose.
        const auto cellCopies = world->CopiesOf(cell);
        const bool exterior = !cellCopies.empty() && world->cells[cellCopies.back()].world != 0;
        std::unordered_map<std::uint32_t, std::uint32_t> beside;  // ref -> its new key
        std::size_t besideKeys = 0;
        if (exterior && !engineKeys.empty()) {
            std::unordered_set<std::uint32_t> used(engineKeys.begin(), engineKeys.end());
            std::vector<std::pair<std::uint32_t, std::uint32_t>> hits;  // (engine key, ref)
            for (const auto& rec : records) {
                if (keyModel.Check(rec) != scan::Eligibility::Eligible) continue;
                const auto k = keyModel.KeyOf(cell, rec);
                if (!k) continue;
                if (std::find(engineKeys.begin(), engineKeys.end(), *k) != engineKeys.end()) hits.emplace_back(*k, rec.fid);
                else used.insert(*k);
            }
            std::sort(hits.begin(), hits.end());
            std::unordered_map<std::uint32_t, std::uint32_t> keyFor;  // engine key -> the new one beside it
            for (const auto& [key, ref] : hits) {
                auto [at, fresh] = keyFor.try_emplace(key, 0u);
                if (fresh) at->second = BesideKey(key, used);
                beside[ref] = at->second;
            }
            besideKeys = keyFor.size();
        }
        scan::PlannedCell info;
        const std::string json = scan::ExtraRefsPlanJson(*world, cell, records, keyModel, engineKeys, info, beside.empty() ? nullptr : &beside);
        if (json.empty()) {
            refuse(info.skipReasons.empty() ? info.refused : std::format("{} ({})", info.refused, info.skipReasons));
            return;
        }
        auto plan = ParseCell(json);
        std::unordered_map<std::uint32_t, const BuiltRef*> byRef;
        for (const auto& b : snapshot.refs) byRef[b.ref] = &b;
        for (auto& key : plan.keys) {
            for (auto& ref : key.refs) {
                // The player's objects keep their own 3D and collision.
                const bool built = byRef.contains(ref.ref);
                ref.keep3d = built;
                ref.noCollision = built;
            }
        }
        Job job;
        job.cell = cell;
        job.repair = RepairClass::Settlement;
        job.recipe = Recipe::Added;
        job.reason = std::format("{} player-built objects in {} new keys ({} beside keys of the engine's own)", info.refs, info.keys, besideKeys);
        if (info.skippedRefs) Note(LogLevel::Info, "settlement {:08X}: {} of {} objects not combined: {}", cell, info.skippedRefs, snapshot.refs.size(), info.skipReasons);
        job.row.cell = cell;
        job.row.cls = inject::CellClass::Intact;
        job.row.plugin = plan.dir;
        job.row.keys = engineKeys;
        job.row.addedFrom = static_cast<std::uint32_t>(engineKeys.size());
        if (exterior) {  // the place the engine's index preloads ask by (the cell's last copy: the one the game uses)
            const auto& rec = world->cells[cellCopies.back()];
            if (rec.bits & scan::cellbits::kHasGrid) {
                job.row.gridKnown = true;
                job.row.worldId = rec.world;
                job.row.gridX = rec.gridX;
                job.row.gridY = rec.gridY;
            }
        }
        for (const auto& key : plan.keys) {
            if (std::find(engineKeys.begin(), engineKeys.end(), key.key) == engineKeys.end()) job.row.keys.push_back(key.key);
            for (const auto& ref : key.refs) {
                if (!byRef.contains(ref.ref)) continue;  // only the snapshot's objects are written
                inject::PlanRef row;
                row.form = ref.ref;
                row.key = key.key;
                row.keep3d = true;
                row.own3dInGame = true;
                if (const auto it = byRef.find(ref.ref); it != byRef.end()) {
                    row.hasPlacement = true;
                    std::copy(std::begin(it->second->position), std::end(it->second->position), row.position);
                    std::copy(std::begin(it->second->rotation), std::end(it->second->rotation), row.rotation);
                    row.materialSwap = it->second->materialSwap;  // what the plan writer baked as the object's own swap
                    row.swapKnown = true;
                }
                job.row.refs.push_back(row);
            }
        }
        job.planKey = PlanKeyOf(*world, plan, Recipe::Added, false);
        Entry entry;
        std::string why;
        CellState state = CellState::Reused;
        if (!ReadEntryFor(paths, job.planKey, entry, &why) || !entry.refused.empty() || !VerifyEntryFiles(paths, entry, o.fullCheck, &why)) {
            if (!entry.refused.empty()) {
                refuse(std::format("refused earlier: {}", entry.refused));
                return;
            }
            entry = Entry{};
            entry.planKey = job.planKey;
            BakeResult result = BakeResult::Fault;
            std::string detail;
            BakeCell(job, plan, entry, result, detail);
            if (result == BakeResult::Stopped) return;
            if (result != BakeResult::Done) {
                refuse(std::format("bake {}: {}", result == BakeResult::Refused ? "refused" : "fault", detail));
                return;
            }
            if (const auto error = WriteIndexRow(paths, entry)) Note(LogLevel::Warn, "index row of {:08X} not written: {}", cell, error.message());
            state = CellState::Baked;
        }
        FinishRow(job, plan, entry);
        // The rows change from here on: a tome of the main run's previs phase whose scene was built before is built again.
        ++settleGeneration;
        std::erase_if(rows, [&](const SessionRow& row) { return row.plan.cell == cell && row.repair == RepairClass::Settlement; });
        SessionRow row;
        row.plan = job.row;
        row.repair = job.repair;
        row.recipe = job.recipe;
        row.reason = job.reason;
        row.planKey = job.planKey;
        // Not AddRow: the report's cell list holds the main run's cells only (and the host may read the report once it is finished).
        Note(LogLevel::Info, "settlement {:08X}: {} ({}): {} keys, {} refs, {} files", cell, row.reason, state == CellState::Baked ? "baked" : "from cache",
             row.plan.keys.size(), row.plan.refs.size(), row.plan.files.size());
        rows.push_back(std::move(row));
        if (state == CellState::Baked) ++r.settlementsBaked;
        else ++r.settlementsReused;
        changed = true;
        // Its new chunks are static previs objects: only a tome that holds them draws them. Without one the cell would be served
        // with previs forced off, which costs far more than the merge saves (lab u7e-edit5: Sanctuary 2251 -> 3308 draws), so the
        // row goes again and the cell stays as the engine has it.
        // A tome from an earlier snapshot holds the old chunks: only the one baked now can prove the new row.
        const auto covers = [&](const inject::VisPlan& t) { return std::find(t.cells.begin(), t.cells.end(), cell) != t.cells.end(); };
        std::erase_if(tomes, covers);
        if (o.previs) (void)BakeTomes(*world, {cell}, TomeCall::Settlement);
        const bool tomed = std::any_of(tomes.begin(), tomes.end(), covers);
        if (!tomed) {
            std::erase_if(rows, [&](const SessionRow& r2) { return r2.plan.cell == cell && r2.repair == RepairClass::Settlement; });
            refuse("its block has no tome of ours, and previs off would cost more than the merge saves");
        }
        Publish(true);
        // Into the session as well: the engine keeps a cell's combined art across a trip away, so a settlement row mostly shows at the
        // next launch's first attach. The plans before that data load serve it; a save that no longer matches is refused ref by ref
        // at attach (refMissing hides the added keys, never a drop).
        SaveProgress();
    }

    // The session as it stands. `session.complete` is false once a bake faulted: such a run serves nothing before the next data load.
    Session SessionNow(bool complete) {
        Session s;
        s.key = r.sessionKey;
        s.scanKey = scanned.key;
        s.loadOrderStamp = LoadOrderStamp(o.pluginsTxt, o.cccFile);
        s.archives = StampFiles(ArchiveList());
        s.assetStamp = assetView ? assetView->stamp : std::string();
        s.deferred = deferred;
        std::vector<std::string> pluginPaths;
        for (const auto& plugin : plugins) pluginPaths.push_back(Utf8(plugin.path));
        s.plugins = StampFiles(pluginPaths);
        s.complete = complete && session.complete;
        s.servable = session.complete;
        s.rows = rows;
        s.tomes = tomes;
        return s;
    }

    // The rows as they are whenever the main run publishes a table, and after each settlement: the plans served before the next
    // data load come from this file. Lab run m1-ultrart-wait (17 Nov 2026): the rows went out at 22:11:33, stale-previs tomes then
    // baked for over six minutes, the game quit first, and without a session file the next launch served no early plans, so
    // UltraExteriorLighting wiped 0000E12E again: its keep row came after the cell's first load. Until the main run is done the
    // file is not complete (the next worker plans again and finishes the previs) but servable. No sweep: only a finished run sweeps.
    void SaveProgress() {
        if (r.sessionKey.empty() || !session.complete || Stopped()) return;
        if (const auto error = SaveSession(paths, SessionNow(mainDone))) {
            Note(LogLevel::Warn, "session not saved: {}", error.message());
            return;
        }
        (void)AtomicWriteFile(paths.Last(), std::string_view(LastSessionText(r.sessionKey, o)));
        ++r.sessionSaves;
        if (o.testAfterProgressSave) o.testAfterProgressSave();
    }

    // A session miss: the settlement rows of the earlier session of this load order stay while their files and sources do. They come
    // from snapshots of a save's player-built objects that this run cannot take again before the player's next visit, and the plans
    // before the data load already served them. A cell with a row of another kind now keeps that one (Settlement refuses the same).
    void KeepSettlements(std::vector<SessionRow>& earlier) {
        if (!o.settlements) return;  // bSettlements=0: an earlier session's settlement rows go
        for (auto& row : earlier) {
            if (row.refused || row.repair != RepairClass::Settlement || row.plan.folder.empty()) continue;
            if (std::any_of(rows.begin(), rows.end(), [&](const SessionRow& other) { return !other.refused && other.plan.cell == row.plan.cell; })) continue;
            const auto text = ReadWholeFile(paths.EntryFolder(row.plan.folder) / Wide(kEntryMarker), 64u << 20);
            Entry entry;
            std::string why = "no marker";
            const LooseLookup loose = [this](std::string_view path) { return assetView ? assetView->Stat(path) : std::nullopt; };
            if (!text || !EntryFromJson(*text, entry, &why) || !VerifyEntryFiles(paths, entry, o.fullCheck, &why) || !SourcesUnchangedQuick(paths, entry, loose, &why)) {
                Note(LogLevel::Info, "settlement {:08X}: the row of the last launch goes: {}", row.plan.cell, why);
                continue;
            }
            ++r.settlementsReused;
            NoteScaled(entry);
            CellOutcome outcome;
            outcome.state = CellState::Reused;
            AddRow(std::move(row), std::move(outcome));
        }
    }

    void SaveAndSweep() {
        if (Stopped()) return;
        if (const auto error = SaveSession(paths, SessionNow(true))) Note(LogLevel::Warn, "session not saved: {}", error.message());
        if (!session.complete) {
            Note(LogLevel::Warn, "this run did not finish: the next launch checks every cell again; nothing is swept");
            return;
        }
        const std::string last = LastSessionText(r.sessionKey, o);
        (void)AtomicWriteFile(paths.Last(), std::string_view(last));
        r.sweep = SweepEntries(paths, o.keepSessions, {});
        Stats().Add(Counter::CacheOrphansRemoved, r.sweep.removed);
        if (r.sweep.removed || r.sweep.tempRemoved || r.sweep.sessionsRemoved)
            Note(LogLevel::Info, "cache sweep: {} of {} entries removed ({} MB), {} index rows, {} sessions, {} leftovers; {} entries now", r.sweep.removed, r.sweep.before, r.sweep.bytesRemoved >> 20,
                 r.sweep.indexRemoved, r.sweep.sessionsRemoved, r.sweep.tempRemoved, r.sweep.after);
        if (!r.sweep.countOk) Note(LogLevel::Warn, "cache sweep: {} entries after it, {} expected: {}", r.sweep.after, r.sweep.kept, r.sweep.error);
    }

    // ---- scaled collision (Options::scaled) ---------------------------------------------------------------------------------------
    // Every launch, whatever baked: the shapes the session's cells hold an unscaled copy of and the scaled cache still lacks are asked of
    // the engine from the requests their bakes kept (scaled\wanted), answered at the main menu's safe point within the frame budget. What
    // is not answered before the menu is left stays on record for the next launch. A shape that lands makes the session's check miss
    // the cells that use it, once (SourcesUnchangedQuick), and they rebake with it; with iBakeMode=1 the offline tool's next run does.
    void NoteScaled(const Entry& entry) {
        for (const auto& s : entry.scaled)
            if (!s.hit) scaledKeys.insert(s.key);
    }
    // A cell baked before requests were kept holds unscaled copies the engine cannot be asked for: rebaked once, which records them.
    // Not by the game with iBakeMode=1 (it never bakes; the tool's next run does), and not with iScaledCollision=0.
    bool ScaledRecorded(const Entry& entry, std::string* why) const {
        if (o.scaled != ScaledMode::Produce || o.offlineOnly) return true;
        for (const auto& s : entry.scaled) {
            if (s.hit || ScaledStateOf(paths, s.key) != ScaledState::Unknown) continue;
            if (why) *why = std::format("scaled collision {} has no request on record (a bake from before they were kept): rebaked once to record it", s.key);
            return false;
        }
        return true;
    }
    // The keys of scaledKeys not looked at yet: each counted by its state, those with a request handed to the engine (no wait).
    void AskScaled() {
        if (o.scaled != ScaledMode::Produce) return;
        if (!canProduce) canProduce = p.host_.CanProduceScaled();
        std::vector<ScaledRequest> requests;
        for (const auto& key : scaledKeys) {
            if (!scaledSeen.insert(key).second) continue;
            const auto state = ScaledStateOf(paths, key);
            if (state == ScaledState::Have) {
                ++r.scaledWaitingRebake;
                continue;
            }
            if (state == ScaledState::Refused) {
                ++r.scaledRefused;
                continue;
            }
            ++r.scaledWanted;
            Stats().Add(Counter::ScaledWanted);
            if (state == ScaledState::Unknown) {
                ++r.scaledNoRequest;
                continue;
            }
            if (!*canProduce) continue;
            ScaledWant want;
            std::string why;
            if (!ReadScaledWant(paths, key, want, &why)) {
                Note(LogLevel::Warn, "scaled collision {}: {}: the request goes, its cell rebakes to record it again", key, why);
                DropScaledWant(paths, key);
                ++r.scaledNoRequest;
                continue;
            }
            requests.push_back(ScaledRequest{std::move(want.key), want.scale, std::move(want.source), want.thenScale});
        }
        if (requests.empty()) return;
        const auto n = requests.size();
        r.scaledRequested += static_cast<std::uint32_t>(n);
        Stats().Add(Counter::ScaledRequested, n);
        scaledOutstanding += n;
        RaisedPriority raised;
        p.host_.RequestScaled(std::move(requests));
    }
    // The engine's answers so far, no wait: each shape into the scaled cache (its request goes), or its refusal on record. `report`:
    // the main run is not over, so the report may count them (after it, only the counters do).
    void DrainScaled(bool report) {
        ScaledResult result;
        while (scaledOutstanding && p.host_.TakeScaled(result)) {
            --scaledOutstanding;
            if (result.bytes.empty() && result.retry) {
                // Not this shape's doing (the engine path was not there): its request stays for the next launch.
                Note(LogLevel::Info, "scaled collision {}: {}; asked again next launch", result.key, result.error);
                if (report) ++r.scaledLeft;
                continue;
            }
            std::string why = result.error;
            if (!result.bytes.empty() && !bake::ReadHavokSummary(result.bytes, &why)) why = "the engine's packfile does not read: " + why;
            else if (!result.bytes.empty()) {
                if (const auto error = StoreScaled(paths, result.key, result.bytes)) {
                    Note(LogLevel::Warn, "scaled collision {} not written: {}; asked again next launch", result.key, error.message());
                    if (report) ++r.scaledLeft;
                    continue;
                }
                Stats().Add(Counter::ScaledProduced);
                if (report) ++r.scaledProduced;
                else ++scaledLate;
                continue;
            }
            // Deterministic for this source and scale: never asked again; the cells keep the counted unscaled copy.
            Note(LogLevel::Warn, "scaled collision {}: the engine could not make it: {}", result.key, why);
            (void)RefuseScaled(paths, result.key, why);
            Stats().Add(Counter::ScaledRefused);
            if (report) ++r.scaledRefused;
        }
    }
    // The end of the main run: the rest of the ask, the answers while the engine still serves them (the main menu), then the
    // launch's one line. Unanswered requests stay with the host; ServeLate stores what comes back if the player returns to the menu.
    void FinishScaled() {
        AskScaled();
        while (scaledOutstanding && !Stopped() && p.host_.ScaledServed()) {
            DrainScaled(true);
            if (scaledOutstanding) Sleep(20);
        }
        DrainScaled(true);
        r.scaledLeft += static_cast<std::uint32_t>(scaledOutstanding);
        NoteScaledLine();
    }
    void NoteScaledLine() {
        if (scaledLogged) return;
        scaledLogged = true;
        if (o.scaled != ScaledMode::Produce) {
            if (!scaledKeys.empty())
                Note(LogLevel::Info, "scaled collision: off (iScaledCollision=0): {} shapes stay unscaled in this session's cells", scaledKeys.size());
            return;
        }
        std::string line = std::format("scaled collision: {} shapes still wanted by this session's cells, {} asked of the engine, {} made", r.scaledWanted,
                                       r.scaledRequested, r.scaledProduced);
        if (r.scaledRefused) line += std::format(", {} refused by it (they stay unscaled)", r.scaledRefused);
        if (r.scaledLeft) line += std::format("; {} not answered before the main menu was left: asked again next launch", r.scaledLeft);
        if (r.scaledNoRequest)
            line += std::format("; {} have no request on record ({})", r.scaledNoRequest, o.offlineOnly ? "the next offline bake records them" : "their cells rebake to record them");
        if (r.scaledWanted > r.scaledNoRequest && canProduce && !*canProduce)
            line += "; the engine cannot make them here (the game does at its main menu)";
        if (r.scaledWaitingRebake)
            line += std::format("; {} made earlier wait for their cells' rebake ({})", r.scaledWaitingRebake, o.offlineOnly ? "the next offline bake" : "the next launch");
        if (r.scaledProduced) line += o.offlineOnly ? "; the next offline bake rebakes the cells that use them" : "; the next launch rebakes the cells that use them";
        Note(LogLevel::Info, "{}", line);
    }
    // After the main run (the report is the host's to read now): answers that come later, if the player returns to the main menu.
    void DrainLate() {
        if (!scaledOutstanding) return;
        const auto before = scaledLate;
        DrainScaled(false);
        if (!scaledOutstanding && scaledLate != before) Note(LogLevel::Info, "scaled collision: {} more made at the main menu after the main run", scaledLate);
    }
    void ServeLate() {
        while (scaledOutstanding && !Stopped()) {
            DrainLate();
            if (scaledOutstanding) Sleep(241);
        }
    }

    void Run() {
        const auto t0 = Clock::now();
        Stats().Add(Counter::PipelineRuns);
        std::error_code e;
        fs::create_directories(paths.Work(), e);
        if (e) {
            r.error = std::format("the cache folder cannot be used: {}", e.message());
            Note(LogLevel::Warn, "{}; every repair holds this session", r.error);
            return;
        }
        SetPhase("scan", 0);
        if (!Scan()) return;
        ListAssets();
        r.sessionKey = SessionKey();
        session.complete = true;

        // A launch with nothing new: this one file, and a look at the sources.
        const auto verifyBegin = Clock::now();
        std::vector<SessionRow> earlierSettlements;
        std::unordered_set<std::uint32_t> earlierTomes;  // tome roots of this load order's unfinished session (a survey's estimate)
        {
            Session earlier;
            std::string why;
            std::set<std::string> unscaled;
            if (LoadSession(paths.SessionFile(r.sessionKey), earlier, &why) && VerifySession(earlier, &why, &unscaled)) {
                scaledKeys = std::move(unscaled);
                r.verifySeconds = Since(verifyBegin);
                r.sessionHit = true;
                Stats().Add(Counter::PipelineSessionHits);
                TakeSession(std::move(earlier));
                mainDone = true;
                if (o.earlySessionKey == r.sessionKey) {
                    Note(LogLevel::Info, "session {}: confirmed, the rows published before the data load stand", r.sessionKey.substr(0, 12));
                } else {
                    Publish(true);
                }
                r.ok = true;
                r.totalSeconds = Since(t0);
                if (o.surveyOnly) {
                    r.survey.valid = true;  // a finished session: nothing is left to bake
                    Note(LogLevel::Info, "survey: nothing left to bake, {} rows from the session", rows.size());
                    return;
                }
                Note(LogLevel::Info, "pipeline: nothing new: {} rows from the session in {:.3f} s ({:.3f} s of it listing loose files)", rows.size(), r.totalSeconds, r.assetViewSeconds);
                NoteRefusals();
                FinishScaled();
                return;
            }
            r.sessionMissReason = why;
            if (Stopped()) return;
            Note(LogLevel::Info, "session {}: {}", r.sessionKey.substr(0, 12), why);
            if (o.offlineOnly) {
                // iBakeMode=1: the game never bakes. What the offline tool made for another load order is not served either.
                r.offlineMiss = true;
                r.error = "the load order changed since the offline bake: run RuntimeBakerOffline";
                r.totalSeconds = Since(t0);
                Note(LogLevel::Warn, "pipeline: offline bake only (iBakeMode=1) and no finished session for this load order ({}): nothing is baked or "
                                     "repaired in the game; run RuntimeBakerOffline.exe",
                     why);
                return;
            }
            for (auto& row : earlier.rows)
                if (row.repair == RepairClass::Settlement) earlierSettlements.push_back(std::move(row));
            for (const auto& tome : earlier.tomes) earlierTomes.insert(tome.root);
        }
        r.verifySeconds = Since(verifyBegin);
        saveOnPublish = !o.surveyOnly;

        const auto spillPath = paths.Work() / std::format(L"spill-{}-0.tmp", GetCurrentProcessId());
        SpillFile spill(spillPath);
        std::vector<Job> jobs;
        SetPhase("plan", 0);
        if (!Plan(jobs, spill)) {
            return;
        }
        std::vector<Job*> toBake;
        if (!UseCache(jobs, spill, toBake)) return;
        if (o.surveyOnly) {
            if (!Survey(jobs, toBake, earlierTomes)) return;
            r.ok = true;
            r.totalSeconds = Since(t0);
            return;
        }
        AskScaled();  // the reused cells' shapes, while the bake runs (at the main menu the engine answers between frames)
        if (!Bake(toBake, spill)) return;
        KeepSettlements(earlierSettlements);
        Publish(true);
        // Every other row is made: settlement snapshots are taken from here on, between the previs phase's tomes.
        if (o.settlements) p.servingSettlements_.store(true, std::memory_order_release);
        if (!Previs()) return;
        Publish(true);
        SaveAndSweep();
        mainDone = true;
        r.ok = true;
        r.totalSeconds = Since(t0);
        std::uint32_t unscaled = 0;
        for (const auto& cell : r.cells) unscaled += cell.unscaled;
        Note(LogLevel::Info, "pipeline: {} cells baked, {} from cache, {} kept, {} refused; {} files, {} MB written; {} scaled shapes from the cache, {} unscaled copies in baked cells, in {:.1f} s",
             r.cellsBaked, r.cellsReused, r.cellsKept, r.cellsRefused, r.filesWritten, r.bytesWritten >> 20, r.scaledHits, unscaled, r.totalSeconds);
        NoteRefusals();
        FinishScaled();
    }
};

Pipeline::Pipeline(IHost& host, Options options) : host_(host), options_(std::move(options)) {}

std::vector<std::uint32_t> StalePrevisCells(const scan::World& world, std::uint32_t* staleRefs) { return StalePrevisCellsIn(world, staleRefs); }

std::vector<inject::VisMember> TomeMembers(const scan::World& world, const inject::VisPlan& tome, const std::vector<std::uint32_t>& built) {
    std::vector<inject::VisMember> out;
    for (const auto cell : tome.cells) {
        if (cell == tome.root || !std::binary_search(built.begin(), built.end(), cell)) continue;
        // QueueVisibilityData names the request after the cell's own file (GetFile(0)), whatever id it asks for.
        const int file = world.FileOfForm(cell);
        if (file < 0 || static_cast<std::size_t>(file) >= world.files.size() || world.files[static_cast<std::size_t>(file)].vanilla) continue;
        // With RVIS the engine asks under the root's id (TESObjectCELL::Load copies it to +0xE8): not ours to rename. Any copy, so no
        // load order or override decides it for us.
        const auto copies = world.CopiesOf(cell);
        if (copies.empty() || std::any_of(copies.begin(), copies.end(), [&](std::uint32_t c) { return world.cells[c].rvis != 0; })) continue;
        out.push_back({cell, world.files[static_cast<std::size_t>(file)].name});
    }
    return out;
}

Progress Pipeline::CurrentProgress() const {
    std::scoped_lock guard(progressLock_);
    return progress_;
}

std::string ProgressText(const Progress& g) {
    std::string out = std::format("{}", g.phase);
    if (g.total) out += std::format(" {}/{}", std::min(g.done + 1, g.total), g.total);
    if (g.cell) out += std::format(" cell {:08X}", g.cell);
    if (g.tilesTotal) out += std::format(" tiles {}/{}", g.tilesDone, g.tilesTotal);
    if (g.holding) out += " (paused)";
    out += std::format(" {:.0f} s", g.seconds);
    return out + "\n";
}

Pipeline::~Pipeline() {
    Stop();
    if (thread_.joinable()) thread_.join();
}

void Pipeline::Start(Request request) {
    request_ = std::move(request);
    thread_ = std::thread([this] { Worker(); });
}

void Pipeline::SubmitSettlement(SettlementSnapshot snapshot) noexcept {
    try {
        std::scoped_lock guard(settleLock_);
        std::erase_if(settleQueue_, [&](const SettlementSnapshot& s) { return s.cell == snapshot.cell; });
        settleQueue_.push_back(std::move(snapshot));
    } catch (...) {
    }
}

void Pipeline::Stop() noexcept {
    stop_.store(true, std::memory_order_release);
    hold_.store(true, std::memory_order_release);  // ends a scan that is reading
}

void Pipeline::Worker() noexcept {
    report_.workerThread = GetCurrentThreadId();
    if (!options_.testKeepWorkerPriority) LowPriorityAnyCore();
    SetThreadDescription(GetCurrentThread(), L"FObjPipeline");
    // Guarded for the exceptions: counted, logged once, the feature off for the session. The outer guard for what is no C++ exception.
    const auto fn = [](void* argument) {
        auto* self = static_cast<Pipeline*>(argument);
        Guarded("pipeline worker", Feature::Pipeline, [&] {
            PipelineRun run(*self, self->report_);
            run.Run();
            run.SetPhase(self->report_.ok ? "done" : "failed", 0);
            // The main run is over (Finished); settlements (taken since its previs phase) keep the worker up until Stop.
            self->finished_.store(true, std::memory_order_release);
            if (self->options_.settlements && self->report_.ok) run.ServeSettlements();
            else run.ServeLate();
        });
    };
    if (const DWORD code = RunGuardedSeh(fn, this)) {
        try {
            Stats().Add(Counter::ExceptionsCaught);
            Faults().Fault(Feature::Pipeline, std::format("exception {:08X}", code));
        } catch (...) {
        }
    }
    if (!Faults().Ok(Feature::Pipeline)) {
        try {
            report_.ok = false;
            report_.workerFaulted = true;
            report_.error = Faults().Reason(Feature::Pipeline);
            Faults().BakerFault(report_.error);
        } catch (...) {
        }
    }
    report_.peakWorkingSetBytes = PeakWorkingSet();
    finished_.store(true, std::memory_order_release);
}

EarlyPlans LoadEarlyPlans(const Options& options) noexcept {
    EarlyPlans out;
    try {
        CachePaths paths;
        paths.root = options.cacheRoot;
        const auto last = ReadWholeFile(paths.Last(), 1u << 20);
        if (!last) {
            out.why = "no earlier session";
            return out;
        }
        // Four lines: session key, policy, scaled mode, and the versions that made the bakes (LastSessionText). A changed switch
        // means another session. Another version line, or none (a file of a build that wrote three lines), means no earlier
        // session: these rows are served before the worker has checked anything, and their bakes were made by other rules.
        const auto line1 = last->find('\n');
        const auto line2 = line1 == std::string::npos ? std::string::npos : last->find('\n', line1 + 1);
        const auto line3 = line2 == std::string::npos ? std::string::npos : last->find('\n', line2 + 1);
        if (line3 == std::string::npos) {
            out.why = "the last-session file is damaged";
            return out;
        }
        if (last->substr(line3 + 1) != std::format("{}\n", VersionLine())) {
            out.why = "no earlier session of this version of the plugin and its bake rules";
            return out;
        }
        const auto key = last->substr(0, line1);
        const auto policy = last->substr(line1 + 1, line2 - line1 - 1);
        if (policy != PolicyText(options.policy)) {
            out.why = "the switches changed";
            return out;
        }
        if (last->substr(line2 + 1, line3 - line2 - 1) != std::format("{}", static_cast<int>(options.scaled))) {
            out.why = "the scaled collision mode changed";
            return out;
        }
        Session session;
        if (!LoadSession(paths.SessionFile(key), session, &out.why)) return out;
        if (!session.complete && !session.servable) {
            out.why = "the last run did not finish";
            return out;
        }
        if (session.loadOrderStamp != LoadOrderStamp(options.pluginsTxt, options.cccFile)) {
            out.why = "plugins.txt or Fallout4.ccc changed";
            return out;
        }
        std::vector<std::string> pluginPaths;
        for (const auto& stamp : session.plugins) pluginPaths.push_back(stamp.path);
        if (StampFiles(pluginPaths) != session.plugins) {
            out.why = "a plugin changed";
            return out;
        }
        // A loose replacer that appeared since the last launch: a row baked from the old file would show it in interiors that load
        // before the worker has looked. Every served row's recorded sources against the loose files, a folder listed at a time,
        // within the budget; a change, or a budget too short to look at all of them, serves no row (fail closed: the worker
        // publishes once it has checked).
        LooseProbe probe(options.dataRoot);
        const LooseLookup loose = [&probe](std::string_view path) { return probe.Stat(path); };
        const auto checkBegin = Clock::now();
        const auto noRows = [&](std::string why) {
            const double seconds = Since(checkBegin);
            const auto folders = probe.Folders();
            out = EarlyPlans{};
            out.why = std::move(why);
            out.sourceSeconds = seconds;
            out.sourceFolders = folders;
            return out;
        };
        // Settlement blocks first: a settlement row is used for the session only from this table and only with its block's tome
        // (inject::PinSettlements), and that tome is served only when every row of its cells was checked. A cold start (lab ss12,
        // 29 Nov 2026: the Sim Settlements 2 city's 131 rows took 0.87 s cold, 0.19 s warm) can run out of time: the rows checked
        // by then are served, the rest come from the worker.
        std::unordered_set<std::uint32_t> first;
        for (const auto& row : session.rows) {
            if (row.refused || row.repair != RepairClass::Settlement || !options.settlements) continue;
            first.insert(row.plan.cell);
            for (const auto& tome : session.tomes)
                if (std::find(tome.cells.begin(), tome.cells.end(), row.plan.cell) != tome.cells.end()) first.insert(tome.cells.begin(), tome.cells.end());
        }
        std::stable_partition(session.rows.begin(), session.rows.end(), [&](const SessionRow& row) { return first.contains(row.plan.cell); });
        std::unordered_set<std::uint32_t> unchecked;
        std::size_t checked = 0;
        for (auto& row : session.rows) {
            if (row.refused) continue;
            if (!options.settlements && row.repair == RepairClass::Settlement) continue;  // bSettlements=0: not served
            if (!unchecked.empty()) {
                unchecked.insert(row.plan.cell);
                continue;
            }
            if (!row.plan.folder.empty()) {
                const auto text = ReadWholeFile(paths.EntryFolder(row.plan.folder) / Wide(kEntryMarker), 64u << 20);
                Entry entry;
                std::string why;
                if (!text || !EntryFromJson(*text, entry, &why) || !VerifyEntryFiles(paths, entry, false, &why)) continue;  // not this launch
                const bool outOfTime = options.testEarlyRowsInBudget ? checked >= options.testEarlyRowsInBudget
                                                                     : Clock::now() - checkBegin > options.earlySourceBudget;
                if (outOfTime) {
                    unchecked.insert(row.plan.cell);
                    continue;
                }
                // Meshes and materials only: a scaled collision file the engine made since (iScaledCollision=1) leaves the row as it
                // was served last launch, and the worker rebakes it.
                entry.scaled.clear();
                if (!SourcesUnchangedQuick(paths, entry, loose, &why)) return noRows(std::format("cell {:08X}: {}", row.plan.cell, why));
                ++checked;
            }
            out.plans.push_back(std::move(row.plan));
        }
        if (!unchecked.empty() && out.plans.empty())
            return noRows(std::format("the served rows' sources could not be checked within {} ms", options.earlySourceBudget.count()));
        out.sourceSeconds = Since(checkBegin);
        out.sourceFolders = probe.Folders();
        // A tome whose file is gone or changed is not served: its cells' rows then keep previs off (they were stored proven). Nor is
        // one with a cell whose row was not checked: it counts that row's chunks.
        if (options.previs) {
            for (auto& tome : session.tomes) {
                if (std::any_of(tome.cells.begin(), tome.cells.end(), [&](std::uint32_t c) { return unchecked.contains(c); })) continue;
                std::string why;
                if (VerifyTome(paths, tome, false, &why)) out.tomes.push_back(std::move(tome));
            }
        }
        if (!unchecked.empty()) {
            out.partial = true;
            out.rowsUnchecked = static_cast<std::uint32_t>(unchecked.size());
            out.why = std::format("{} rows could not be checked within {} ms: they come from the worker", unchecked.size(), options.earlySourceBudget.count());
        }
        out.sessionKey = session.key;
    } catch (const std::exception& error) {
        out = EarlyPlans{};
        out.why = error.what();
    } catch (...) {
        out = EarlyPlans{};
        out.why = "unknown error";
    }
    return out;
}

}  // namespace fobj::pipeline
