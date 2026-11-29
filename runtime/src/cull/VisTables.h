// Faster Objects FO4: iCullMode 3, the baked chunk visibility tables (fobj_vis, vis/FobjVisTable.h), as a culler for the seat. Engine free: the
// offline test drives it on real tables, CullEngine.cpp feeds it from the game.
//
// Wrong data makes objects vanish, so whatever does not agree draws:
//   - A table (<cell>.fvis) answers for a camera in its cell's view cells. No file, a bad file, or another load order: no answer there. A cell without a table of its own is
//     ordinary (a bake covers more cells than it has cameras in): it is noted, nothing else changes, and its chunks can still be hidden through another cell's table.
//   - Its rows name the covered cells. A covered cell takes part once its manifest (<cell>.fvim) has been read, belongs to the same bake as the table
//     (chunkListHash) and holds what the game attached: the same number of chunks, and nearly all of them the bound of the same chunk (LiveBoundFits). Until then its chunks draw.
//   - A row with bit 0 set helped hide others' chunks with its occluders. The table answers only while every such cell is attached and checked: an occluder that is
//     not there, or not what the bake saw, could leave anything behind it hidden in plain view. Nearly every row has that bit (land counts), so one refused neighbour
//     normally turns off every table covering it.
//   - A covered cell whose precombines were wiped has no chunks at all, whatever the bake read: its references stand on their own, with their own 3D, so the geometry that occludes
//     is still there. It counts as checked once they have loaded, unless bVisWipedCellsOcclude=0. Nothing of its own can be hidden, as none of it is a chunk. A plugin that moved
//     those references is not seen here: the bake's geometry comes from the _OC files.
//   - A cell refused for what it holds (its manifest, its chunks, a change) stays refused for the session, over loads and new attaches. Every refusal is counted and
//     logged once per cell and reason.
//
// Form ids, as vis/FobjVisTable.h defines them: file names, TableHeader::cell, NeighborRow::cell and ChunkId::cell all hold the form id as loaded, so they are compared
// whole, high byte included, and never masked. That is only right for the load order the bake saw, and the format has no per-plugin names to remap from: a table whose
// loadOrderHash is not this game's plugin list (each file's lower-case name, size and sample CRC, in engine order, as the tool's LoadOrderHash) is refused. The list is not there
// before the data has loaded, so it is asked for once a cell has attached, and again at each scan until the engine hands it over; meanwhile the tables wait.
//
// Threads, by the Skyrim lessons: files are read and hashed on our own worker, which touches only our own data and never the engine; the plugin list is copied on the
// main thread first. What the worker read is taken over only in OnScene, at the safe point, with no culling job running. BeginFrame does no file I/O and allocates nothing while a
// table answers, and TestFade reads what BeginFrame published.
//
// Not checked at run time: NeighborRow::occluderHash and sourcesHash. Recomputing them needs each key's references and the LAND and _OC bytes, which the game does
// not hand over. The load order hash stands in for what a plugin changes; OnCellChanged for what a script changes while the reference hooks are in.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "FobjVisTable.h"
#include "LoadOrder.h"
#include "cull/Culler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fobj::cull {

// Why a cell hides nothing. The order of Counter::CullVis* from CullVisCellsWithoutTable on.
enum class VisRefusal : std::uint8_t {
    NoTable,         // no <cell>.fvis: noted, no refusal: a camera in this cell has no answer, and nothing else changes
    TableFormat,     // it does not parse: size, magic, version, offsets, a row out of range
    TableHash,       // its body hash does not match
    WrongCell,       // the file names another cell than its header
    LoadOrder,       // the bake saw another plugin list, or a plugin file could not be read for the hash
    NoManifest,      // a table covers this attached cell, and it has no <cell>.fvim
    ManifestFormat,
    ManifestHash,
    ChunkList,       // a table's row and this cell's manifest are from different bakes
    ChunkCount,      // the game attached another number of chunks than the manifest holds
    Bound,           // too many live chunks are not the manifest's: the index would hide the wrong chunk
    Changed,         // a precombined reference of this cell changed at run time
    OccluderCell,    // this cell's table is off: a covered cell whose occluders it counts on was refused
    Count
};
const char* RefusalText(VisRefusal why) noexcept;

// Is this live bound the bound of the manifest's chunk? Not a comparison of numbers: the manifest holds the bound the _OC file stores, while the game rebuilds a chunk's centre and
// radius from its instances when it loads (BSPackedCombinedGeomDataExtra::BuildMergeInstancedTriShapeData and BuildTriShapeData set the geometry's local translate and modelBound
// radius from what they accumulate), so the two differ on correct data. Both enclose the same geometry, which is all that can be asked. Measured on 72 real pairs (first runs,
// the first chunk of each cell over a 2-unit limit): the centres at most 0.23 of the larger radius apart (231 units), the radii at most 1.47 apart.
inline bool LiveBoundFits(const vis::ManifestChunk& row, const Bound& live) noexcept {
    const float dx = row.x - live.center[0], dy = row.y - live.center[1], dz = row.z - live.center[2];
    const float larger = std::max(row.r, live.radius), lesser = std::min(row.r, live.radius);
    const float reach = 0.5f * larger + 32.f;
    return dx * dx + dy * dy + dz * dz <= reach * reach && larger <= 2.f * lesser + 32.f;
}
// A cell stands while at most this many of its chunks fall outside: any one rule can miss on an odd chunk, and a shifted index misses on far more. Measured on all 165 real manifests
// of the final tables, comparing each chunk with its neighbour's row: at most 63% still fit in any cell, so at least 37% of the chunks fail where 10% are allowed.
constexpr std::uint32_t OutsideAllowed(std::uint32_t chunks) noexcept { return std::max(1u, chunks / 10u); }

// One cell's two files as read off disk. The views point into the byte arrays, which stay put while this object lives.
struct VisFiles {
    std::uint32_t cell{0};
    std::vector<std::uint64_t> tableBytes, manifestBytes;
    vis::TableView table;
    vis::ManifestView manifest;
    std::optional<VisRefusal> tableRefused, manifestRefused;  // set: the view is closed
    std::uint64_t micros{0};
};
// Any thread; touches files only. Throws only on running out of memory.
std::unique_ptr<VisFiles> LoadVisFiles(const std::filesystem::path& folder, std::uint32_t cell);

// The tool's LoadOrderHash over these plugin files, in this order. Empty: a file could not be read. Any thread; touches files only.
std::optional<std::uint64_t> VisLoadOrderHash(std::span<const scan::PluginEntry> plugins) noexcept;

class VisTableCuller final : public ICuller {
public:
    struct Options {
        std::filesystem::path folder;
        float nearExempt{0.f};  // nothing whose bound comes this close to the eye is hidden (fNearExempt); 0: no such rule
        bool wipedCellsOcclude{true};  // bVisWipedCellsOcclude
        // The plugin list the engine loaded, asked on the main thread once a cell has attached and at each scan until it answers. Empty, with a reason: not yet.
        std::function<std::vector<scan::PluginEntry>(std::string* why)> plugins;
        // Instead of hashing `plugins` (the offline test).
        std::optional<std::uint64_t> loadOrderHash;
    };
    // A check that fails this many scans in a row refuses a cell not yet verified: bounds that have not settled right after an attach get another look. A verified cell
    // that stops matching is refused at once.
    static constexpr std::uint32_t kBoundTries = 3;
    // A wiped cell counts as checked when the engine says its references have loaded, or after this many scans (each 16 safe points) if it never says.
    static constexpr std::uint32_t kWipedScans = 32;

    explicit VisTableCuller(Options options);
    ~VisTableCuller() override;  // for the offline test: the plugin's own instance is never destroyed
    VisTableCuller(const VisTableCuller&) = delete;
    VisTableCuller& operator=(const VisTableCuller&) = delete;

    const char* Name() const noexcept override { return "visibility table"; }
    Needs GetNeeds() const noexcept override;
    bool BeginFrame(const FrameView& view) override;
    Verdict TestFade(const FadeCandidate& candidate) noexcept override;
    void Reset() noexcept override;
    void SkipFrame() noexcept override;
    void OnScene(const SceneScan& scene) override;
    void OnCellChanged(std::uint32_t cell) override;
    // A live table holds a view cell at `eye`. It reads what the last scene left (liveTables_ changes only in OnScene and Reset, at the safe point), so it is
    // for callers between two safe points: the main thread, or a job of the frame, which never runs during one.
    bool Covers(const std::array<float, 3>& eye) const noexcept override;

    // For a caller that asks about the same chunks every frame (iFeedMode): main thread, after BeginFrame answered. AnswerKey changes when another table answers or
    // the tables were rebuilt; while it holds, ResolveBit's answers hold: the bit of a chunk in the answering table, -1 when that table has no answer for it or its
    // bound is not the manifest's chunk (TestFade keeps those too). AnswerSlot changes when the camera moved to another view cell (the words then hold other bits).
    // The near exemption is the caller's: a chunk whose bound comes within NearExempt() of the eye is drawn.
    std::uint64_t AnswerKey() const noexcept;
    std::int32_t AnswerSlot() const noexcept;
    const std::uint64_t* AnswerWords() const noexcept;
    // The answering table's cell and bit count (0 when none answers). Main thread, after BeginFrame.
    std::uint32_t AnswerCell() const noexcept;
    std::uint32_t AnswerBits() const noexcept;
    std::int32_t ResolveBit(const ChunkId& chunk, const Bound& bound) const noexcept;
    // References (table format 2, S\cull-notes\table-v2.txt). MatchRef, main thread at the safe point: the row of a live reference in its owner cell's manifest
    // (FindRef), when MatchesRef holds for its placement hash and live bound; -1: drawn. Also gathers the offsets for the log. RefsKey changes when manifests come or
    // go (matches made before then are stale). RefBit: that row's bit in the answering table, only once ValidateRefs matched the owner cell there; -1 otherwise.
    std::int32_t MatchRef(std::uint32_t owner, std::uint32_t form, std::uint64_t placementHash, const Bound& live) noexcept;
    std::uint64_t RefsKey() const noexcept { return manifests_; }
    bool AnyRefs() const noexcept { return refManifests_ != 0; }
    bool HasRefs() const noexcept;
    std::int32_t RefBit(std::uint32_t owner, std::int32_t index) const noexcept;
    // The cell whose table holds a view cell at the eye (last frame's answering table first, then any attached table that parsed), and how far the eye is inside
    // that cell (an exterior's grid square; infinity for an interior). False: no table holds the eye. Main thread.
    bool CameraCell(const std::array<float, 3>& eye, std::uint32_t& cell, float& insideBy) const noexcept;
    float NearExempt() const noexcept { return options_.nearExempt; }
    // What a caller decided through those bits, for the counters TestFade keeps.
    void CountAnswers(std::uint32_t lookups, std::uint32_t hidden, std::uint32_t nearKept) noexcept;

    // For the offline test.
    bool Busy() const;                         // the worker is still reading; what it has finished is taken over at the next OnScene
    std::size_t LiveTables() const noexcept { return liveTables_.size(); }
    std::size_t Refusals() const noexcept { return reported_.size(); }
    void FlushCounts() noexcept;

private:
    struct Row {
        std::uint32_t cell{0}, firstBit{0}, chunks{0};
        const vis::ManifestView* manifest{nullptr};
    };
    enum class Check : std::uint8_t { Waiting, Verified, Refused };
    struct Cell {
        std::uint32_t id{0};
        std::unique_ptr<VisFiles> files;  // null until the worker has read them
        Check check{Check::Waiting};
        std::uint32_t misses{0};
        bool wiped{false};  // verified with no chunks at all: its references stand in
        std::uint32_t wipedScans{0};
        // As a table: what it may answer for, by cell. Rebuilt at the safe point only, read by culling jobs.
        std::vector<Row> rows;
        bool live{false};
        std::vector<std::uint64_t> words;
        vis::FrameCursor cursor;
        const std::uint64_t* hidden{nullptr};  // this frame's bits, when this is the frame's table
        // As a covered cell (format 2 manifests): what its live references showed against its ref rows, for the log line that sets MatchesRef's bound rule.
        struct RefSeen {
            std::uint32_t asked{0}, listed{0}, placed{0}, matched{0};
            float worstOffset{0.f}, worstShare{0.f}, worstRatio{1.f};
            bool dirty{false};
            std::chrono::steady_clock::time_point logged{};
        } refSeen;
    };
    struct Job {
        std::uint32_t cell{0};
        std::uint64_t generation{0};
    };
    struct Done {
        Job job;
        std::unique_ptr<VisFiles> files;
    };
    enum Tally : std::uint32_t { kLookups, kHidden, kBoundKept, kNearKept, kTallies };
    struct alignas(64) TallySlot {
        std::array<std::atomic<std::uint32_t>, kTallies> count{};
    };
    static constexpr std::uint32_t kTallySlots = 64;

    void Worker() noexcept;
    void StartOnce();
    void AskLoadOrder(const SceneScan& scene);
    bool TakeResults();
    bool SyncCells(const SceneScan& scene);
    bool CheckCells(const SceneScan& scene);
    void Rebuild();
    void Retire(std::unique_ptr<Cell> cell);
    void Refuse(std::uint32_t cell, VisRefusal why, std::string_view detail = {});
    void RefuseCell(Cell& cell, VisRefusal why, std::string_view detail = {});
    void LogNoAnswer(float x, float y, float z) const;
    void Bump(Tally tally) noexcept;
    static const Row* FindRow(const Cell& table, std::uint32_t cell) noexcept;

    Options options_;

    // Culling jobs read these.
    std::atomic<const Cell*> answer_{nullptr};
    std::array<float, 3> eye_{};
    std::array<TallySlot, kTallySlots> tallies_{};

    // Main thread.
    std::map<std::uint32_t, std::unique_ptr<Cell>> cells_;
    std::vector<Cell*> liveTables_;
    Cell* current_{nullptr};
    std::vector<std::unique_ptr<Cell>> retired_;  // freed at the next scene: no job can still be reading them by then
    std::uint64_t generation_{1};
    std::uint64_t rebuilds_{1};
    std::uint64_t manifests_{1};      // manifests that came or went
    std::uint32_t refManifests_{0};   // attached cells whose manifest lists refs
    void LogRefsSeen();  // Rebuild and Reset: tables' rows may have changed
    bool started_{false};
    bool dirty_{false};  // something changed between scenes: rebuild at the next
    bool orderAsked_{false}, orderWarned_{false};
    bool orderKnown_{false};
    std::optional<std::uint64_t> order_;  // known and empty: a plugin file could not be read for the hash
    std::map<std::uint32_t, VisRefusal> refused_;  // cells refused for the session
    std::set<std::uint64_t> reported_;             // (cell, reason) counted and logged
    std::chrono::steady_clock::time_point noAnswerLogged_{};

    // Main thread and worker.
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Job> jobs_;
    std::vector<Done> done_;
    std::vector<scan::PluginEntry> plugins_;
    bool hashWanted_{false}, hashDone_{false};
    std::optional<std::uint64_t> hashResult_;
    std::uint32_t working_{0};
    bool stop_{false};
    std::thread worker_;
};

}  // namespace fobj::cull
