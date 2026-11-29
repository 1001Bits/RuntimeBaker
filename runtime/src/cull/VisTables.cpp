// Faster Objects FO4: iCullMode 3, the baked chunk visibility tables (see VisTables.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/VisTables.h"

#include "PluginReader.h"
#include "core/Counters.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <ranges>
#include <system_error>

namespace fobj::cull {
namespace {

namespace fs = std::filesystem;
constexpr auto relaxed = std::memory_order_relaxed;

static_assert(static_cast<std::size_t>(Counter::CullVisRefusedOccluderCell) - static_cast<std::size_t>(Counter::CullVisCellsWithoutTable) == static_cast<std::size_t>(VisRefusal::OccluderCell),
              "the counters from Counter::CullVisCellsWithoutTable on follow the order of VisRefusal");
static_assert(static_cast<std::size_t>(VisRefusal::OccluderCell) + 1 == static_cast<std::size_t>(VisRefusal::Count));

constexpr Counter CounterOf(VisRefusal why) noexcept {
    return static_cast<Counter>(static_cast<std::size_t>(Counter::CullVisCellsWithoutTable) + static_cast<std::size_t>(why));
}

// Far above any table the tool writes (a dense one is under 1 MB): a file this large is not one.
constexpr std::uintmax_t kMaxFileBytes = 256u << 20;

enum class FileRead : std::uint8_t { Ok, Missing, Bad };

FileRead ReadAligned(const fs::path& path, std::vector<std::uint64_t>& storage, std::size_t& size) {
    std::error_code error;
    const auto length = fs::file_size(path, error);
    if (error) {
        std::error_code again;
        return fs::exists(path, again) ? FileRead::Bad : FileRead::Missing;
    }
    if (length > kMaxFileBytes) return FileRead::Bad;
    storage.assign(static_cast<std::size_t>((length + 7) / 8), 0);
    std::ifstream file(path, std::ios::binary);
    if (!file) return FileRead::Bad;
    file.read(reinterpret_cast<char*>(storage.data()), static_cast<std::streamsize>(length));
    if (!file) return FileRead::Bad;
    size = static_cast<std::size_t>(length);
    return FileRead::Ok;
}

// The header, when the file can be its own: its size and magic, read before anything is trusted. Which hash is wrong is told apart from a file that does not parse by
// checking the hash first, with the views' own check off.
template <class Header>
const Header* Peek(const std::vector<std::uint64_t>& storage, std::size_t size, std::uint32_t magic) noexcept {
    if (size < sizeof(Header)) return nullptr;
    const auto* header = reinterpret_cast<const Header*>(storage.data());
    return header->magic == magic && header->fileSize == size ? header : nullptr;
}

}  // namespace

const char* RefusalText(VisRefusal why) noexcept {
    switch (why) {
    case VisRefusal::NoTable: return "no table of its own";
    case VisRefusal::TableFormat: return "the table does not parse";
    case VisRefusal::TableHash: return "the table's hash does not match";
    case VisRefusal::WrongCell: return "the file holds another cell";
    case VisRefusal::LoadOrder: return "the table was baked for another load order";
    case VisRefusal::NoManifest: return "no manifest";
    case VisRefusal::ManifestFormat: return "the manifest does not parse";
    case VisRefusal::ManifestHash: return "the manifest's hash does not match";
    case VisRefusal::ChunkList: return "table and manifest are from different bakes";
    case VisRefusal::ChunkCount: return "the chunk count differs from the manifest";
    case VisRefusal::Bound: return "too many chunks' bounds are not the manifest's";
    case VisRefusal::Changed: return "a precombined reference changed";
    case VisRefusal::OccluderCell: return "a cell whose occluders the table counts on was refused";
    case VisRefusal::Count: break;
    }
    return "unknown";
}

std::unique_ptr<VisFiles> LoadVisFiles(const fs::path& folder, std::uint32_t cell) {
    const auto begin = std::chrono::steady_clock::now();
    auto files = std::make_unique<VisFiles>();
    files->cell = cell;

    std::size_t size = 0;
    switch (ReadAligned(folder / std::format("{:08X}.fvis", cell), files->tableBytes, size)) {
    case FileRead::Missing: files->tableRefused = VisRefusal::NoTable; break;
    case FileRead::Bad: files->tableRefused = VisRefusal::TableFormat; break;
    case FileRead::Ok: {
        const auto* base = reinterpret_cast<const unsigned char*>(files->tableBytes.data());
        const auto* header = Peek<vis::TableHeader>(files->tableBytes, size, vis::kTableMagic);
        if (!header) {
            files->tableRefused = VisRefusal::TableFormat;
        } else if (vis::Fnv1a64(base + sizeof(vis::TableHeader), size - sizeof(vis::TableHeader)) != header->bodyHash) {
            files->tableRefused = VisRefusal::TableHash;
        } else if (!files->table.Open(base, size, false)) {
            files->tableRefused = VisRefusal::TableFormat;
        } else if (files->table.Header().cell != cell) {
            files->table.Close();
            files->tableRefused = VisRefusal::WrongCell;
        }
        break;
    }
    }
    if (files->tableRefused) std::vector<std::uint64_t>().swap(files->tableBytes);

    size = 0;
    switch (ReadAligned(folder / std::format("{:08X}.fvim", cell), files->manifestBytes, size)) {
    case FileRead::Missing: files->manifestRefused = VisRefusal::NoManifest; break;
    case FileRead::Bad: files->manifestRefused = VisRefusal::ManifestFormat; break;
    case FileRead::Ok: {
        const auto* base = reinterpret_cast<const unsigned char*>(files->manifestBytes.data());
        const auto* header = Peek<vis::ManifestHeader>(files->manifestBytes, size, vis::kManifestMagic);
        if (!header) {
            files->manifestRefused = VisRefusal::ManifestFormat;
        } else if (vis::Fnv1a64(base + sizeof(vis::ManifestHeader), size - sizeof(vis::ManifestHeader)) != header->bodyHash) {
            files->manifestRefused = VisRefusal::ManifestHash;
        } else if (!files->manifest.Open(base, size, false)) {
            files->manifestRefused = VisRefusal::ManifestFormat;
        } else if (files->manifest.Header().cell != cell) {
            files->manifest = vis::ManifestView{};
            files->manifestRefused = VisRefusal::WrongCell;
        }
        break;
    }
    }
    if (files->manifestRefused) std::vector<std::uint64_t>().swap(files->manifestBytes);

    files->micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count());
    return files;
}

std::optional<std::uint64_t> VisLoadOrderHash(std::span<const scan::PluginEntry> plugins) noexcept {
    std::uint64_t hash = 0xCBF29CE484222325ull;
    for (const auto& plugin : plugins) {
        const auto identity = scan::ReadPluginIdentity(plugin.path, plugin.name);
        if (!identity) return std::nullopt;
        hash = vis::Fnv1a64(identity->lowerName.data(), identity->lowerName.size(), hash);
        hash = vis::Fnv1a64(&identity->size, sizeof identity->size, hash);
        hash = vis::Fnv1a64(&identity->sampleCrc, sizeof identity->sampleCrc, hash);
    }
    return hash;
}

VisTableCuller::VisTableCuller(Options options) : options_(std::move(options)) {}

VisTableCuller::~VisTableCuller() {
    {
        std::scoped_lock lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

ICuller::Needs VisTableCuller::GetNeeds() const noexcept {
    Needs needs;
    needs.chunksOnly = true;
    needs.scene = true;
    return needs;
}

// ---- the worker: files only ------------------------------------------------------------------------------------------------------------
void VisTableCuller::Worker() noexcept {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return stop_ || hashWanted_ || !jobs_.empty(); });
        if (stop_) return;
        ++working_;
        if (hashWanted_) {
            hashWanted_ = false;
            const auto plugins = std::move(plugins_);
            lock.unlock();
            const auto hash = VisLoadOrderHash(plugins);
            lock.lock();
            hashResult_ = hash;
            hashDone_ = true;
        } else {
            const Job job = jobs_.front();
            jobs_.pop_front();
            lock.unlock();
            std::unique_ptr<VisFiles> files;
            try {
                files = LoadVisFiles(options_.folder, job.cell);
            } catch (...) {
                files.reset();  // the main thread refuses the cell
            }
            lock.lock();
            try {
                done_.push_back(Done{job, std::move(files)});
            } catch (...) {
            }
        }
        --working_;
    }
}

void VisTableCuller::StartOnce() {
    if (started_) return;
    started_ = true;
    std::error_code error;
    if (fs::is_directory(options_.folder, error)) Log().Info("[Cull] visibility tables from {}", Utf8(options_.folder));
    else Log().Warn("[Cull] visibility tables: the folder {} does not exist: nothing is hidden", Utf8(options_.folder));
    if (options_.loadOrderHash) {
        orderKnown_ = true;
        order_ = options_.loadOrderHash;
    }
    worker_ = std::thread([this] { Worker(); });
}

// The first scene comes at the first safe point, before the game has read a single plugin (first runs: "the data handler cannot be read"), so nothing is asked before a cell has
// attached, and an empty answer only means not yet. The tables wait meanwhile: only a table whose hash has been seen to differ is refused.
void VisTableCuller::AskLoadOrder(const SceneScan& scene) {
    if (orderKnown_ || orderAsked_ || scene.cells.empty()) return;
    std::string why = "no source for it";
    auto plugins = options_.plugins ? options_.plugins(&why) : std::vector<scan::PluginEntry>{};
    if (plugins.empty()) {
        if (!orderWarned_) {
            orderWarned_ = true;
            Log().Warn("[Cull] visibility tables: this game's load order cannot be read yet ({}): the tables wait, asking again at each scan", why);
        }
        return;
    }
    orderAsked_ = true;
    {
        std::scoped_lock lock(mutex_);
        plugins_ = std::move(plugins);
        hashWanted_ = true;
    }
    wake_.notify_one();
}

bool VisTableCuller::Busy() const {
    std::scoped_lock lock(mutex_);
    return hashWanted_ || working_ != 0 || !jobs_.empty();
}

// ---- refusals --------------------------------------------------------------------------------------------------------------------------
void VisTableCuller::Refuse(std::uint32_t cell, VisRefusal why, std::string_view detail) {
    const std::uint64_t key = (std::uint64_t{cell} << 8) | static_cast<std::uint64_t>(why);
    if (!reported_.insert(key).second) return;
    Stats().Add(CounterOf(why));
    // A cell without a table is ordinary, and a warning flushes the log file: not on the main thread for that.
    if (why == VisRefusal::NoTable) Log().Debug("[Cull] visibility tables: cell {:08X}: {}{}{}", cell, RefusalText(why), detail.empty() ? "" : ", ", detail);
    else Log().Warn("[Cull] visibility tables: cell {:08X}: {}{}{}", cell, RefusalText(why), detail.empty() ? "" : ", ", detail);
}

void VisTableCuller::RefuseCell(Cell& cell, VisRefusal why, std::string_view detail) {
    cell.check = Check::Refused;
    refused_.try_emplace(cell.id, why);
    Refuse(cell.id, why, detail);
}

void VisTableCuller::Retire(std::unique_ptr<Cell> cell) {
    ++manifests_;
    if (current_ == cell.get()) current_ = nullptr;
    answer_.store(nullptr, std::memory_order_release);
    retired_.push_back(std::move(cell));
}

// ---- the safe point --------------------------------------------------------------------------------------------------------------------
bool VisTableCuller::TakeResults() {
    std::vector<Done> done;
    bool hashDone = false;
    std::optional<std::uint64_t> hash;
    {
        std::scoped_lock lock(mutex_);
        done.swap(done_);
        hashDone = hashDone_;
        hashDone_ = false;
        hash = hashResult_;
    }
    bool changed = false;
    if (hashDone) {
        orderKnown_ = true;
        order_ = hash;
        changed = true;
        if (order_) Log().Info("[Cull] visibility tables: this game's load order hash is {:016X}", *order_);
        else Log().Warn("[Cull] visibility tables: a plugin file could not be read for the load order hash: every table is refused");
    }
    for (auto& item : done) {
        // From before a load, for a cell that left, or a second read of a cell that came back: dropped.
        if (item.job.generation != generation_) continue;
        const auto found = cells_.find(item.job.cell);
        if (found == cells_.end() || found->second->files) continue;
        Cell& cell = *found->second;
        auto files = std::move(item.files);
        if (!files) {
            files = std::make_unique<VisFiles>();
            files->cell = cell.id;
            files->tableRefused = VisRefusal::TableFormat;
            files->manifestRefused = VisRefusal::ManifestFormat;
        }
        Stats().Add(Counter::CullVisLoadMicros, files->micros);
        if (files->tableRefused) Refuse(cell.id, *files->tableRefused);
        else Stats().Add(Counter::CullVisTablesLoaded);
        // An attached cell no table names needs no manifest (a temporary cell, one outside every bake): that is reported only when a table counts on it, in Rebuild.
        if (files->manifestRefused == VisRefusal::NoManifest) cell.check = Check::Refused;
        else if (files->manifestRefused) RefuseCell(cell, *files->manifestRefused);
        else Stats().Add(Counter::CullVisManifestsLoaded);
        cell.files = std::move(files);
        ++manifests_;
        changed = true;
    }
    return changed;
}

bool VisTableCuller::SyncCells(const SceneScan& scene) {
    bool changed = false;
    for (auto it = cells_.begin(); it != cells_.end();) {
        if (std::ranges::find(scene.cells, it->first, &SceneCell::cell) != scene.cells.end()) {
            ++it;
            continue;
        }
        Retire(std::move(it->second));
        it = cells_.erase(it);
        changed = true;
    }
    for (const auto& row : scene.cells) {
        if (cells_.contains(row.cell)) continue;
        auto cell = std::make_unique<Cell>();
        cell->id = row.cell;
        if (refused_.contains(row.cell)) cell->check = Check::Refused;
        cells_.emplace(row.cell, std::move(cell));
        {
            std::scoped_lock lock(mutex_);
            jobs_.push_back(Job{row.cell, generation_});
        }
        wake_.notify_one();
        changed = true;
    }
    return changed;
}

// Does each attached cell hold what its manifest says? Every scan: art dropped or replaced later shows here too. It is a few thousand float comparisons in all.
bool VisTableCuller::CheckCells(const SceneScan& scene) {
    bool changed = false;
    for (auto& [id, owned] : cells_) {
        Cell& cell = *owned;
        if (cell.check == Check::Refused || !cell.files || cell.files->manifestRefused) continue;
        const auto live = std::ranges::find(scene.cells, id, &SceneCell::cell);
        if (live == scene.cells.end()) continue;
        const auto& manifest = cell.files->manifest;
        const std::uint32_t expected = manifest.Header().chunkCount;
        const Check before = cell.check;
        const bool wasWiped = cell.wiped;
        cell.wiped = false;
        if (!live->registered) {
            // Its chunks are not complete yet (or are going away), or it has none: the engine sets the flag only for a cell with some.
            cell.misses = 0;
            cell.check = expected == 0 ? Check::Verified : Check::Waiting;
            if (expected != 0 && live->noCombinedArt && options_.wipedCellsOcclude) {
                // Wiped: there are no chunks to wait for, and the geometry stands as references once those have loaded.
                if (live->refsLoaded || ++cell.wipedScans >= kWipedScans) {
                    cell.check = Check::Verified;
                    cell.wiped = true;
                    if (reported_.insert((std::uint64_t{id} << 8) | 0xFFu).second) {
                        Stats().Add(Counter::CullVisCellsWiped);
                        Log().Info("[Cull] visibility tables: cell {:08X} has no combined art (wiped): the bake's {} chunks do not exist, its references stand in as occluders ({})", id, expected,
                                   live->refsLoaded ? "they have loaded" : "after waiting for them");
                    }
                }
            } else if (!live->noCombinedArt) {
                cell.wipedScans = 0;
            }
        } else {
            std::optional<VisRefusal> miss;
            std::string detail;
            bool unsettled = false;
            std::uint32_t outside = 0;
            float worstOffset = 0.f, worstShare = 0.f, worstRatio = 1.f;
            if (live->chunks != expected) {
                miss = VisRefusal::ChunkCount;
                detail = std::format("the game attached {}, the manifest holds {}", live->chunks, expected);
            } else {
                const auto bounds = scene.chunks.subspan(live->firstChunk, live->chunks);
                std::optional<std::uint32_t> firstOutside;
                for (std::uint32_t i = 0; i < expected; ++i) {
                    const Bound& b = bounds[i];
                    // No world bound yet: nothing to compare.
                    if (!(b.radius > 0.f)) {
                        unsettled = true;
                        continue;
                    }
                    const auto& row = manifest.Chunk(i);
                    if (!LiveBoundFits(row, b)) {
                        ++outside;
                        if (!firstOutside) firstOutside = i;
                    }
                    if (before != Check::Verified) {
                        // For the log line: the real spread of the game's bounds around the file's.
                        const float dx = row.x - b.center[0], dy = row.y - b.center[1], dz = row.z - b.center[2];
                        const float offset = std::sqrt(dx * dx + dy * dy + dz * dz), larger = std::max(row.r, b.radius), lesser = std::min(row.r, b.radius);
                        worstOffset = std::max(worstOffset, offset);
                        if (larger > 0.f) worstShare = std::max(worstShare, offset / larger);
                        if (lesser > 0.f) worstRatio = std::max(worstRatio, larger / lesser);
                    }
                }
                if (outside > OutsideAllowed(expected) && firstOutside) {
                    const auto& row = manifest.Chunk(*firstOutside);
                    const Bound& b = bounds[*firstOutside];
                    miss = VisRefusal::Bound;
                    detail = std::format("{} of {} outside the rule, first chunk {}: live ({:.1f}, {:.1f}, {:.1f}) r {:.1f}, manifest ({:.1f}, {:.1f}, {:.1f}) r {:.1f}", outside, expected, *firstOutside, b.center[0], b.center[1], b.center[2],
                                         b.radius, row.x, row.y, row.z, row.r);
                }
            }
            if (miss) {
                if (before == Check::Verified || ++cell.misses >= kBoundTries) {
                    RefuseCell(cell, *miss, detail);
                } else {
                    cell.check = Check::Waiting;
                }
            } else {
                cell.misses = 0;
                cell.check = unsettled ? Check::Waiting : Check::Verified;
                if (cell.check == Check::Verified && before != Check::Verified) {
                    Stats().Add(Counter::CullVisChunksOutsideRule, outside);
                    Log().Info("[Cull] visibility tables: cell {:08X} matches its manifest: {} chunks, {} outside the rule, largest offset {:.0f} units ({:.2f} of the radius), largest radius ratio {:.2f}", id, expected, outside, worstOffset,
                               worstShare, worstRatio);
                }
            }
        }
        if (cell.check != before) {
            changed = true;
            if (cell.check == Check::Verified) Stats().Add(Counter::CullVisCellsVerified);
        }
        // Verified either way, but its chunks came or went: the tables' rows follow.
        if (cell.wiped != wasWiped) changed = true;
    }
    return changed;
}

// What each table may answer for now. No culling job runs here, and the frame's answer was taken back.
void VisTableCuller::Rebuild() {
    ++rebuilds_;
    liveTables_.clear();
    refManifests_ = 0;
    for (const auto& [id, owned] : cells_)
        if (owned->files && !owned->files->manifestRefused && owned->files->manifest.RefCount()) ++refManifests_;
    for (auto& [id, owned] : cells_) {
        Cell& cell = *owned;
        const bool wasLive = cell.live;
        cell.live = false;
        cell.rows.clear();
        if (!cell.files || cell.files->tableRefused || !orderKnown_) continue;
        auto& view = cell.files->table;
        if (view.Disabled()) continue;
        if (!order_ || view.Header().loadOrderHash != *order_) {
            // Its form ids could name other cells in this load order.
            view.Disable();
            if (order_) Refuse(id, VisRefusal::LoadOrder, std::format("table {:016X}, game {:016X}", view.Header().loadOrderHash, *order_));
            else Refuse(id, VisRefusal::LoadOrder, "a plugin file could not be read for this game's hash");
            continue;
        }
        bool occludersThere = true;
        std::optional<std::uint32_t> refusedOccluder;
        for (std::uint32_t i = 0; i < view.NeighborCount(); ++i) {
            const auto& row = view.Neighbor(i);
            const auto found = cells_.find(row.cell);
            const Cell* covered = found == cells_.end() ? nullptr : found->second.get();
            bool ok = covered && covered->check == Check::Verified;
            bool refused = refused_.contains(row.cell);
            if (covered && covered->files && covered->files->manifestRefused == VisRefusal::NoManifest) {
                Refuse(row.cell, VisRefusal::NoManifest, std::format("table {:08X} covers it", id));
                refused = true;
            }
            if (ok) {
                const auto& manifest = covered->files->manifest.Header();
                if (manifest.chunkListHash != row.chunkListHash || manifest.chunkCount != row.chunks) {
                    Refuse(row.cell, VisRefusal::ChunkList, std::format("table {:08X}", id));
                    ok = false;
                    refused = true;
                }
            }
            // A wiped cell's chunks do not exist: nothing to answer for, but its occluders count as there.
            if (ok && row.chunks && !covered->wiped) cell.rows.push_back(Row{row.cell, row.firstBit, row.chunks, &covered->files->manifest});
            if (!ok && (row.flags & 1u)) {
                occludersThere = false;
                if (refused && !refusedOccluder) refusedOccluder = row.cell;
            }
        }
        if (refusedOccluder) {
            view.Disable();
            cell.rows.clear();
            Refuse(id, VisRefusal::OccluderCell, std::format("covered cell {:08X}", *refusedOccluder));
            continue;
        }
        if (!occludersThere || cell.rows.empty()) {
            cell.rows.clear();
            continue;
        }
        std::ranges::sort(cell.rows, {}, &Row::cell);
        // Format 2: a covered cell's refs may be hidden through this table once its manifest's ref list is the one the bake wrote.
        if (view.HasRefs()) {
            for (std::uint32_t i = 0; i < view.NeighborCount(); ++i) {
                const auto found = cells_.find(view.Neighbor(i).cell);
                const Cell* covered = found == cells_.end() ? nullptr : found->second.get();
                const bool ok = covered && covered->files && !covered->files->manifestRefused && covered->check == Check::Verified;
                // Not (or no longer) verified: its refs stay drawn (a hash no manifest has clears the cell's bit).
                view.ValidateRefs(view.Neighbor(i).cell, ok ? covered->files->manifest.RefListHash() : 0);
            }
        }
        cell.words.assign(view.SetWords(), 0);
        cell.cursor.Attach(&view, cell.words.data());
        cell.live = true;
        liveTables_.push_back(&cell);
        if (!wasLive) {
            Stats().Add(Counter::CullVisTablesLive);
            Log().Info("[Cull] visibility tables: cell {:08X} answers: {} covered cells with chunks, {} bits", id, cell.rows.size(), view.Header().bits);
        }
    }
    if (current_ && !current_->live) current_ = nullptr;
}

void VisTableCuller::OnScene(const SceneScan& scene) {
    retired_.clear();
    LogRefsSeen();
    StartOnce();
    AskLoadOrder(scene);
    bool changed = TakeResults();
    changed = SyncCells(scene) || changed;
    changed = CheckCells(scene) || changed;
    if (changed || dirty_) {
        dirty_ = false;
        answer_.store(nullptr, std::memory_order_release);
        Rebuild();
    }
}

void VisTableCuller::OnCellChanged(std::uint32_t cell) {
    const auto found = cells_.find(cell);
    if (found != cells_.end()) {
        RefuseCell(*found->second, VisRefusal::Changed);
    } else {
        refused_.try_emplace(cell, VisRefusal::Changed);
        Refuse(cell, VisRefusal::Changed);
    }
    answer_.store(nullptr, std::memory_order_release);
    dirty_ = true;
}

void VisTableCuller::Reset() noexcept {
    ++rebuilds_;
    answer_.store(nullptr, std::memory_order_release);
    current_ = nullptr;
    ++generation_;
    dirty_ = false;
    liveTables_.clear();
    try {
        {
            std::scoped_lock lock(mutex_);
            jobs_.clear();
        }
        for (auto& [id, cell] : cells_) retired_.push_back(std::move(cell));
    } catch (...) {
        // Out of memory while keeping them: what is left goes with cells_ below. Nothing reads them: the answer was taken back and a load is starting.
    }
    cells_.clear();
}

// ---- the frame -------------------------------------------------------------------------------------------------------------------------
// Why this camera has no answer, in one line every few seconds: what a lab run needs to see without a debugger.
void VisTableCuller::LogNoAnswer(float x, float y, float z) const {
    std::string tables;
    for (const auto& [id, owned] : cells_) {
        const auto* files = owned->files.get();
        if (!files || files->tableRefused) continue;
        const auto& view = files->table;
        if (owned->live) {
            tables += std::format(" {:08X} answers, {}", id, view.FindSlot(x, y, z) >= 0 ? "a slot here" : "no slot here");
            continue;
        }
        if (view.Disabled()) {
            tables += std::format(" {:08X} off", id);
            continue;
        }
        tables += std::format(" {:08X} waits for", id);
        std::uint32_t waitingFor = 0;
        for (std::uint32_t i = 0; i < view.NeighborCount(); ++i) {
            const auto& row = view.Neighbor(i);
            const auto found = cells_.find(row.cell);
            if (found == cells_.end()) {
                tables += std::format(" {:08X} (not attached)", row.cell);
                ++waitingFor;
            } else if (found->second->check != Check::Verified) {
                tables += std::format(" {:08X} ({})", row.cell, found->second->files ? "chunks not complete or bounds not settled" : "still reading");
                ++waitingFor;
            }
        }
        if (!waitingFor) tables += orderKnown_ ? " nothing: no chunks to answer for" : " the load order";
    }
    Log().Info("[Cull] visibility tables: no answer at camera ({:.0f}, {:.0f}, {:.0f}): {} cells attached, load order {},{}", x, y, z, cells_.size(), !orderKnown_ ? "not read yet" : order_ ? "read" : "unreadable",
               tables.empty() ? " no table among them" : tables);
}

bool VisTableCuller::BeginFrame(const FrameView& view) {
    FlushCounts();
    answer_.store(nullptr, std::memory_order_release);
    eye_ = view.eye;
    const float x = view.eye[0], y = view.eye[1], z = view.eye[2];
    // A camera stands in one table's area as long as it stays in that cell, so last frame's table is asked first. Cells attached at once hold few tables.
    const auto answers = [&](Cell& table) {
        if (table.files->table.FindSlot(x, y, z) < 0) return false;
        table.hidden = table.cursor.Update(x, y, z);
        return table.hidden != nullptr;
    };
    Cell* chosen = current_ && answers(*current_) ? current_ : nullptr;
    if (!chosen) {
        for (Cell* table : liveTables_) {
            if (table != current_ && answers(*table)) {
                chosen = table;
                break;
            }
        }
    }
    current_ = chosen;
    if (!chosen) {
        // Why nothing is hidden: a table holds this camera but not all its cells are checked yet, or none does.
        const bool waiting = std::ranges::any_of(cells_, [&](const auto& entry) {
            const auto& files = entry.second->files;
            return files && !files->tableRefused && files->table.FindSlot(x, y, z) >= 0;
        });
        Stats().Add(waiting ? Counter::CullVisFramesWaiting : Counter::CullVisFramesNoTable);
        const auto now = std::chrono::steady_clock::now();
        if (!cells_.empty() && now - noAnswerLogged_ >= std::chrono::seconds(5)) {
            noAnswerLogged_ = now;
            LogNoAnswer(x, y, z);
        }
        return false;
    }
    Stats().Add(Counter::CullVisFramesAnswered);
    answer_.store(chosen, std::memory_order_release);
    return true;
}

std::uint64_t VisTableCuller::AnswerKey() const noexcept {
    const auto* table = answer_.load(std::memory_order_acquire);
    return table ? (reinterpret_cast<std::uintptr_t>(table) * 0x9E3779B97F4A7C15ull) ^ rebuilds_ : 0;
}

std::int32_t VisTableCuller::AnswerSlot() const noexcept {
    const auto* table = answer_.load(std::memory_order_acquire);
    return table ? table->cursor.Slot() : -1;
}

const std::uint64_t* VisTableCuller::AnswerWords() const noexcept {
    const auto* table = answer_.load(std::memory_order_acquire);
    return table ? table->hidden : nullptr;
}

std::uint32_t VisTableCuller::AnswerCell() const noexcept {
    const auto* table = answer_.load(std::memory_order_acquire);
    return table ? table->id : 0;
}

std::uint32_t VisTableCuller::AnswerBits() const noexcept {
    const auto* table = answer_.load(std::memory_order_acquire);
    return table && table->files ? table->files->table.Header().bits : 0;
}

std::int32_t VisTableCuller::ResolveBit(const ChunkId& chunk, const Bound& bound) const noexcept {
    const Cell* table = answer_.load(std::memory_order_acquire);
    if (!table) return -1;
    const Row* row = FindRow(*table, chunk.cell);
    if (!row || chunk.index >= row->chunks) return -1;
    if (!LiveBoundFits(row->manifest->Chunk(chunk.index), bound)) return -1;
    return static_cast<std::int32_t>(row->firstBit + chunk.index);
}

bool VisTableCuller::HasRefs() const noexcept {
    const auto* table = answer_.load(std::memory_order_acquire);
    return table && table->files && table->files->table.HasRefs();
}

std::int32_t VisTableCuller::RefBit(std::uint32_t owner, std::int32_t index) const noexcept {
    const Cell* table = answer_.load(std::memory_order_acquire);
    if (!table || index < 0 || !table->files) return -1;
    const auto bits = table->files->table.RefBitsOf(owner);
    if (static_cast<std::uint32_t>(index) >= bits.chunks) return -1;
    return static_cast<std::int32_t>(bits.first + static_cast<std::uint32_t>(index));
}

std::int32_t VisTableCuller::MatchRef(std::uint32_t owner, std::uint32_t form, std::uint64_t placementHash, const Bound& live) noexcept {
    const auto found = cells_.find(owner);
    if (found == cells_.end()) return -1;
    Cell& cell = *found->second;
    if (!cell.files || cell.files->manifestRefused || cell.check == Check::Refused) return -1;
    const auto& manifest = cell.files->manifest;
    if (!manifest.RefCount()) return -1;
    auto& seen = cell.refSeen;
    ++seen.asked;
    seen.dirty = true;
    const std::int32_t index = manifest.FindRef(form);
    if (index < 0) return -1;
    ++seen.listed;
    const auto& row = manifest.Ref(static_cast<std::uint32_t>(index));
    if (row.placementHash != placementHash) return -1;
    ++seen.placed;
    // The real spread of live bounds around the rows, placement matched: what the bound rule is to be set from.
    const float dx = row.x - live.center[0], dy = row.y - live.center[1], dz = row.z - live.center[2];
    const float offset = std::sqrt(dx * dx + dy * dy + dz * dz), larger = std::max(row.r, live.radius), lesser = std::min(row.r, live.radius);
    seen.worstOffset = std::max(seen.worstOffset, offset);
    if (larger > 0.f) seen.worstShare = std::max(seen.worstShare, offset / larger);
    if (lesser > 0.f) seen.worstRatio = std::max(seen.worstRatio, larger / lesser);
    if (!manifest.MatchesRef(static_cast<std::uint32_t>(index), placementHash, live.center[0], live.center[1], live.center[2], live.radius)) return -1;
    ++seen.matched;
    return index;
}

// At most one line a cell every ten seconds, when something new was seen.
void VisTableCuller::LogRefsSeen() {
    const auto now = std::chrono::steady_clock::now();
    for (auto& [id, owned] : cells_) {
        auto& seen = owned->refSeen;
        if (!seen.dirty || now - seen.logged < std::chrono::seconds(10)) continue;
        seen.dirty = false;
        seen.logged = now;
        Log().Info("[Cull] visibility tables: cell {:08X} references: {} asked, {} listed in its manifest, {} with the bake's placement, {} within the bound rule; largest offset {:.0f} "
                   "units ({:.2f} of the radius), largest radius ratio {:.2f}",
                   id, seen.asked, seen.listed, seen.placed, seen.matched, seen.worstOffset, seen.worstShare, seen.worstRatio);
    }
}

bool VisTableCuller::CameraCell(const std::array<float, 3>& eye, std::uint32_t& cell, float& insideBy) const noexcept {
    const auto holds = [&](const Cell& c) {
        const auto* files = c.files.get();
        if (!files || files->tableRefused || files->table.FindSlot(eye[0], eye[1], eye[2]) < 0) return false;
        const auto& header = files->table.Header();
        cell = header.cell;
        if (header.world == 0) {
            insideBy = std::numeric_limits<float>::infinity();
        } else {
            constexpr float kCellSize = 4096.f;
            const float x0 = static_cast<float>(header.gridX) * kCellSize, y0 = static_cast<float>(header.gridY) * kCellSize;
            insideBy = std::min({eye[0] - x0, x0 + kCellSize - eye[0], eye[1] - y0, y0 + kCellSize - eye[1]});
        }
        return true;
    };
    if (current_ && holds(*current_)) return true;
    for (const auto& [id, owned] : cells_)
        if (holds(*owned)) return true;
    cell = 0;
    insideBy = 0.f;
    return false;
}

void VisTableCuller::CountAnswers(std::uint32_t lookups, std::uint32_t hidden, std::uint32_t nearKept) noexcept {
    if (lookups) Stats().Add(Counter::CullVisLookups, lookups);
    if (hidden) Stats().Add(Counter::CullVisChunksHidden, hidden);
    if (nearKept) Stats().Add(Counter::CullVisNearKept, nearKept);
}

bool VisTableCuller::Covers(const std::array<float, 3>& eye) const noexcept {
    for (const Cell* table : liveTables_)
        if (table->live && table->files && table->files->table.FindSlot(eye[0], eye[1], eye[2]) >= 0) return true;
    return false;
}

void VisTableCuller::SkipFrame() noexcept {
    answer_.store(nullptr, std::memory_order_release);
    FlushCounts();
}

void VisTableCuller::Bump(Tally tally) noexcept {
    static std::atomic<std::uint32_t> nextSlot{0};
    thread_local const std::uint32_t slot = nextSlot.fetch_add(1, relaxed) % kTallySlots;
    auto& value = tallies_[slot].count[tally];
    value.store(value.load(relaxed) + 1, relaxed);
}

void VisTableCuller::FlushCounts() noexcept {
    static constexpr std::array<Counter, kTallies> kCounters{Counter::CullVisLookups, Counter::CullVisChunksHidden, Counter::CullVisBoundKept, Counter::CullVisNearKept};
    for (std::uint32_t tally = 0; tally < kTallies; ++tally) {
        std::uint64_t sum = 0;
        for (auto& slot : tallies_) sum += slot.count[tally].exchange(0, relaxed);
        if (sum) Stats().Add(kCounters[tally], sum);
    }
}

const VisTableCuller::Row* VisTableCuller::FindRow(const Cell& table, std::uint32_t cell) noexcept {
    const auto at = std::ranges::lower_bound(table.rows, cell, {}, &Row::cell);
    return at != table.rows.end() && at->cell == cell ? &*at : nullptr;
}

// Culling job threads. Everything is compared as it is, the form id whole: a chunk of a cell the table does not name has no answer here.
Verdict VisTableCuller::TestFade(const FadeCandidate& candidate) noexcept {
    const Cell* table = answer_.load(std::memory_order_acquire);
    if (!table || !candidate.chunk) return Verdict::Untested;
    const Row* row = FindRow(*table, candidate.chunk->cell);
    const std::uint32_t index = candidate.chunk->index;
    if (!row || index >= row->chunks) return Verdict::Untested;
    Bump(kLookups);
    if (!vis::IsHidden(table->hidden, row->firstBit + index)) return Verdict::Visible;
    const Bound& bound = candidate.bound;
    if (options_.nearExempt > 0.f) {
        const float dx = bound.center[0] - eye_[0], dy = bound.center[1] - eye_[1], dz = bound.center[2] - eye_[2];
        const float reach = bound.radius + options_.nearExempt;
        if (dx * dx + dy * dy + dz * dz <= reach * reach) {
            Bump(kNearKept);
            return Verdict::Visible;
        }
    }
    // A chunk outside the rule stays, in a cell that passed as well; and a node that changed since the last scan is caught here, for the price of a few float operations on what is
    // about to vanish.
    if (!LiveBoundFits(row->manifest->Chunk(index), bound)) {
        Bump(kBoundKept);
        return Verdict::Visible;
    }
    Bump(kHidden);
    return Verdict::Hidden;
}

}  // namespace fobj::cull
