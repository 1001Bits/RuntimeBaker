// Faster Objects FO4: load-order scan -> policy -> bake -> cache -> plans. One low-priority worker thread, plain data only: it
// reads plugin and archive files through the Win32 file API and writes under the cache root, never calls the engine and never
// uses the engine's allocator (lessons torchfire-crash, save-load-crash, vr-lightdata-crash). What the engine must do happens on
// the main thread through IHost: the plugin's host hands finished tables to features::PublishTable at the safe point; the self
// test's host is a fake.
//
// When it works: after the data load (kGameDataReady), while the main menu or the game runs. It holds between units of work (a
// plugin, a cell, a key) during a save load and until injection opens, and whenever the main thread's clock stops (a blocking
// loading screen). The worker touches nothing of the engine, so this is not what keeps it safe: a load is simply where Skyrim's
// unresolved heap damage appeared with a cache thread running, and holding costs a few seconds of a background job.
//
// A second launch with the same plugins, policy and sources reads one session file and stats its sources: nothing is parsed,
// baked or written. First launch, a changed load order or a changed source: only the cells whose plan or sources changed bake.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "LoadOrder.h"
#include "core/Counters.h"
#include "inject/Plan.h"
#include "pipeline/BakeCache.h"
#include "pipeline/Policy.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fobj::bake {
struct PlanCell;
}
namespace fobj::scan {
class World;
}

namespace fobj::pipeline {

// What a bake's bytes depend on, in plugin + local ids and never load-order ids: a computed interior key that is a room or portal
// marker holds that marker's runtime id, and the bake must survive its plugin moving in the load order. Order counts: a key's position
// names its file. `computedInteriorKeys`: this cell's keys came from the key model, inside.
std::string PlanKeyOf(const scan::World& world, const bake::PlanCell& cell, Recipe recipe, bool computedInteriorKeys);

// What to do about a physics system a ref wants at a scale other than 1, when the scaled cache does not hold it.
enum class ScaledMode : std::uint8_t {
    Unscaled,  // iScaledCollision=0: the unscaled copy goes into the file and is counted per cell and in total
    Produce,   // iScaledCollision=1: the same now; the bake keeps a request for it (scaled\wanted), every launch asks the engine at the main
               // menu's safe point for the shapes the session's cells still lack (lab run hs-01: 1,226 entries in 1.47 s, about 1.2 ms each
               // on the main thread), requests not answered before the menu is left wait for the next launch, and the launch after a shape
               // lands rebakes the cells that use it (the offline tool's next run, with iBakeMode=1)
};

struct ScaledRequest {
    std::string key;
    float scale{1.0f};
    std::vector<std::uint8_t> source;
    float thenScale{1.0f};  // a second clone with this scale (a SCOL part of a scaled ref); 1: one clone
};
struct ScaledResult {
    std::string key;
    std::vector<std::uint8_t> bytes;  // the packfile; empty with `error` when the engine could not make it
    std::string error;
    bool retry{false};  // the engine path was not there for it (off the main thread, faulted or unverified): asked again next launch
};

// The engine side, as the worker sees it. Called on the worker thread; nothing here may call the engine there.
class IHost {
public:
    virtual ~IHost() = default;
    // False while the main thread's clock has stopped: a loading screen that blocks it, or a long hitch.
    virtual bool MainThreadAlive() noexcept = 0;
    // A finished table for the main thread to pick up at the safe point. Never blocks on the main thread.
    virtual void Publish(std::shared_ptr<const inject::PlanTable> table) noexcept = 0;
    // True while the game sits at its main menu (no game loaded): the bake may use more threads then.
    virtual bool AtMainMenu() noexcept { return false; }
    // The cells the player was most recently in or near (attached), newest first: the bake takes the nearest work first.
    virtual std::vector<std::uint32_t> NearCells() noexcept { return {}; }
    virtual bool CanProduceScaled() noexcept { return false; }
    // True while the engine answers RequestScaled (the main menu): the worker waits for the answers only then.
    virtual bool ScaledServed() noexcept { return AtMainMenu(); }
    virtual void RequestScaled(std::vector<ScaledRequest> requests) noexcept { (void)requests; }
    virtual bool TakeScaled(ScaledResult& out) noexcept {
        (void)out;
        return false;
    }
};

struct Options {
    std::filesystem::path cacheRoot;
    std::filesystem::path scanFolder;   // the scanner's cache, when it is not <cacheRoot>\scan
    std::filesystem::path dataRoot;     // the loose Data folder (empty: no loose files)
    std::filesystem::path pluginsTxt;   // only for the fallback load order and the early plans' stamp
    std::filesystem::path cccFile;
    PolicyOptions policy;
    bool guardian{false};               // PrecombineAndPrevisGuardian is loaded
    ScaledMode scaled{ScaledMode::Unscaled};
    std::size_t bakeMemoryBytes{256u << 20};  // source meshes held in memory before the bake's cache is emptied
    bool fullCheck{true};               // every launch: CRC and block check of every cached file, not only its size
    std::size_t keepSessions{8};
    // Our previs: a tome for every exterior block (3x3 cells around its root) and interior where a row's baked art changes what
    // the vanilla tome refers to (its chunk ids), so previs stays on there instead of being forced off. Only when the host can serve
    // tomes (both BSVisDB hooks in).
    bool previs{false};
    int previsThreads{0};               // while a game runs; 0: two
    int previsMenuThreads{0};           // at the main menu; 0: the logical processors, less one (at least 1)
    // The bake stops for the session once the cache drive has less free space than this (0: no check); asked before every cell and
    // tome. A large load order's cache can outgrow the drive (25 Nov lab: 5.9 GB after 551 of 3128 cells filled C:).
    std::uint64_t minFreeDiskBytes{4ull << 30};
    // bSettlements: after its main run the worker stays up and turns settlement snapshots into rows (their player-built objects
    // in new keys, the objects keeping their own 3D) and the block's tome. Needs previs on, or the new chunks would have no tome.
    bool settlements{false};
    std::string earlySessionKey;        // the session already published before the data load: no second publish of the same rows
    // Before any cell attached (the main menu), the nearest-first order starts from the player's location in the newest `seedSaves`
    // saves of the game's save folder under `myGames` (Documents\My Games\<game folder>; empty: no save is read), then from the
    // last session's recent cells (pipeline\recent-cells.txt). SaveLocations.h.
    std::filesystem::path myGames;
    std::size_t seedSaves{5};
    // bClassReplacedMeshes: cells planned only for a replaced mesh baked a launch, nearest the player first; the rest wait for the
    // next launch. A large replacer pack can name thousands of cells (design A5), each a bake and its block's tome.
    std::uint32_t replacedMeshesPerLaunch{200};
    // iBakeMode=1: the game only serves a session the offline tool finished; a launch whose session is not there stops before planning
    // (RunReport::offlineMiss) and bakes nothing. Settlements still run (Options::settlements) once a session was served.
    bool offlineOnly{false};
    // The offline tool's menu: scan, plan and ask the cache, then stop. Nothing is baked and nothing is written (no session, no
    // marker): RunReport::survey says what a bake would still do.
    bool surveyOnly{false};
    // LoadEarlyPlans checks the recorded sources of the rows it serves within this time (main thread, before the data load); a
    // check that does not finish in it serves nothing.
    // 1000, not 250 (29 Nov 2026): the Sim Settlements 2 city lab's 126 rows took 0.48 s to check even with the folder probe that skips
    // missing folders (1.2 s before it), so no row was served before the first attach: wipes in early interiors went unstopped and
    // settlement rows came only after their cells had loaded. A small load order takes a few milliseconds of it.
    std::chrono::milliseconds earlySourceBudget{1000};
    // Self test seams: corrupts a file's bytes after it is written; throws from inside a bake.
    std::function<void(std::vector<std::uint8_t>&)> testCorruptFile;
    std::function<void(std::uint32_t cell)> testBeforeBakeCell;
    std::function<void()> testAfterProgressSave;  // after each session save made while the main run publishes (and after a settlement)
    std::function<void(const inject::VisPlan& tome, bool settlement)> testTomeScene;  // a tome's scene built, before the cache is asked
    std::size_t testTomesAtOnce{0};  // 0: the pipeline's own limit
    bool testKeepWorkerPriority{false};
    std::size_t testEarlyRowsInBudget{0};  // LoadEarlyPlans: out of time after this many checked rows (0: the clock decides)
};

// A settlement's player-built objects as the main thread saw them, outside workshop mode: plain data, form ids as the game has
// them now (created refs are FFxxxxxx; their bases are plugin forms the worker reads from the plugins). materialSwap: the swap the
// main thread read on the object (0: none); objects with object mods, or whose swap could not be read, are not handed over.
struct BuiltRef {
    std::uint32_t ref{0}, base{0}, materialSwap{0};
    float position[3]{};
    float rotation[3]{};  // radians, as the reference's data
    float scale{1.0f};
    bool disabled{false};
};
struct SettlementSnapshot {
    std::uint32_t cell{0};
    std::vector<BuiltRef> refs;
};

// The load order as plain data, copied from the engine on the main thread. Empty: the worker builds it from plugins.txt.
struct Request {
    std::vector<scan::PluginEntry> plugins;
};

enum class CellState : std::uint8_t { Refused, Kept, Baked, Reused };
struct CellOutcome {
    std::uint32_t cell{0};
    RepairClass repair{RepairClass::Listed};
    Recipe recipe{Recipe::None};
    CellState state{CellState::Refused};
    std::string reason;
    std::string folder;
    std::uint32_t files{0}, keys{0}, refs{0}, unscaled{0};
};

struct RunReport {
    bool ok{false};                  // false: no scan result, every repair holds this session
    std::string error;
    std::string loadOrderSource;     // "engine", "plugins.txt"
    std::string sessionKey;
    bool sessionHit{false};
    std::string sessionMissReason;
    bool offlineMiss{false};         // offline only, and no finished session for this load order: nothing was baked or served
    std::uint32_t pluginsParsed{0}, pluginsFromCache{0};
    bool resultFromCache{false};
    std::uint32_t worldLoads{0}, modelOpens{0}, archiveOpens{0};
    std::array<std::uint32_t, static_cast<std::size_t>(RepairClass::Count)> planned{}, refused{};
    std::uint32_t cellsNotSelected{0}, cellsKept{0}, cellsBaked{0}, cellsReused{0}, cellsRefused{0};
    std::uint64_t filesWritten{0}, bytesWritten{0};
    std::uint32_t publishes{0}, rowsPublished{0};
    std::uint32_t scaledHits{0}, scaledUnscaled{0}, scaledRequested{0}, scaledProduced{0};
    // The launch's scaled collision ask (iScaledCollision=1): shapes the session's cells still lack, refused by the engine (now or
    // earlier), with no request on record (a bake from before requests were kept), made but their cells not rebaked yet, not answered
    // when the worker's main run ended (the main menu was left: the next launch asks again).
    std::uint32_t scaledWanted{0}, scaledRefused{0}, scaledNoRequest{0}, scaledWaitingRebake{0}, scaledLeft{0};
    std::uint32_t tomesWanted{0}, tomesBaked{0}, tomesReused{0}, tomesRefused{0};
    std::uint32_t tomesAtOnce{0};  // the most tomes of the main run's previs phase that baked at the same time
    std::uint32_t settlementsBaked{0}, settlementsReused{0}, settlementsRefused{0};
    std::uint32_t sessionSaves{0};  // saves before the run was over: at each table published by the main run, after each settlement
    double previsSeconds{0};
    bool bakerFaulted{false};
    bool workerFaulted{false};
    EntrySweep sweep;
    double scanSeconds{0}, verifySeconds{0}, planSeconds{0}, bakeSeconds{0}, totalSeconds{0};
    // The launch's loose meshes and materials (one listing, every launch) and bClassReplacedMeshes: what the listing cost, what the
    // check cost and found. replacedMeshCells counts every build found using a replaced mesh, selected or not.
    double assetViewSeconds{0}, assetCheckSeconds{0};
    std::uint32_t looseFiles{0}, looseFolders{0};
    std::uint32_t replacedMeshCells{0}, replacedMeshDeferred{0}, assetModelsAsked{0}, assetPairsRead{0}, assetReadFailures{0};
    std::uint64_t peakWorkingSetBytes{0};
    std::vector<CellOutcome> cells;
    std::uint32_t workerThread{0};
    // Options::surveyOnly: what a bake would still do. cellsTotal counts every cell the policy looked at (0 when the session was a hit:
    // nothing is left, so no share is needed). Previs counts the cells of the blocks whose tome would be baked; a block counts as done
    // when this load order's session already holds its tome and none of its cells is rebaked (its scene is not hashed here).
    struct Survey {
        bool valid{false};
        std::uint32_t plugins{0};
        std::uint32_t cellsTotal{0}, cellsBroken{0}, cellsToBake{0};
        std::uint64_t refsToBake{0};
        std::uint32_t previsCells{0}, previsCellsToBake{0};
        std::uint32_t tomesWanted{0}, exteriorTomesToBake{0}, interiorTomesToBake{0};
    } survey;
};

// Where the worker is, for the player: also written to <cache>\pipeline\status.txt at most once a second (the offline tool and a
// curious player read it there). `done`/`total` count the phase's units (cells, tomes); `tiles` the current tome's tiles.
struct Progress {
    std::string phase{"waiting"};  // waiting, scan, plan, cache, bake, previs, done, failed
    std::uint32_t done{0}, total{0};
    std::uint32_t cell{0};          // the cell or tome root being worked on
    std::uint32_t tilesDone{0}, tilesTotal{0};
    bool holding{false};            // paused: a save load, or the main thread's clock stopped
    double seconds{0};              // since the worker started
};
std::string ProgressText(const Progress& progress);

class Pipeline {
public:
    Pipeline(IHost& host, Options options);
    // Any thread. A copy of where the worker is.
    Progress CurrentProgress() const;
    ~Pipeline();
    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    void Start(Request request);
    // Main thread: a save load started (true), injection opened or no game is loaded (false). Polled between units of work and
    // inside the scanner's reader.
    void SetHold(bool hold) noexcept { hold_.store(hold, std::memory_order_release); }
    bool Holding() const noexcept { return hold_.load(std::memory_order_acquire); }
    bool Finished() const noexcept { return finished_.load(std::memory_order_acquire); }
    // Ends the worker soon (self test; the plugin leaves it running until it is done or the process ends).
    void Stop() noexcept;
    // Any thread: a settlement's objects to combine (Options::settlements). A newer snapshot of the same cell replaces a waiting one.
    void SubmitSettlement(SettlementSnapshot snapshot) noexcept;
    // Any thread: snapshots are taken now, from the main run's previs phase on (every other row is made by then) and after it.
    bool TakesSettlements() const noexcept { return servingSettlements_.load(std::memory_order_acquire) || Finished(); }
    // Snapshots taken and finished (the self test waits on it).
    std::uint32_t SettlementsDone() const noexcept { return settlementsDone_.load(std::memory_order_acquire); }
    // After Finished().
    const RunReport& Report() const noexcept { return report_; }

private:
    friend struct PipelineRun;
    void Worker() noexcept;

    IHost& host_;
    Options options_;
    Request request_;
    std::thread thread_;
    std::atomic<bool> hold_{false}, stop_{false}, finished_{false}, servingSettlements_{false};
    RunReport report_;
    mutable std::mutex progressLock_;
    Progress progress_;
    std::mutex settleLock_;
    std::vector<SettlementSnapshot> settleQueue_;
    std::atomic<std::uint32_t> settlementsDone_{0};
};

// Rows of the newest session, before the game reads any plugin: a wipe at the startup stage (a plugin's temp ref in an interior)
// happens before the worker can run, so a launch can only stop it with what the last launch learned. Only when the last-session
// file was written by this version of the plugin and of its scan and bake rules, and plugins.txt, Fallout4.ccc and every plugin's
// size and time are as they were, and every served row's recorded sources are as they were (a loose replacer that appeared since
// would otherwise show the old art in early-loaded interiors until the worker republishes); the worker checks everything else
// after the data load. Plain file reads, small, within Options::earlySourceBudget. Empty when nothing fits. The session may be one
// the last launch saved before it finished (the main run saves at every table it publishes), and holds that launch's settlement
// rows and their tomes.
struct EarlyPlans {
    std::vector<inject::CellPlan> plans;
    std::vector<inject::VisPlan> tomes;
    std::string sessionKey;
    std::string why;  // why not, for the log
    double sourceSeconds{0};       // the source check of the served rows
    std::uint32_t sourceFolders{0};  // loose folders it listed
    // The budget ran out before every row was checked: only the rows checked are served (settlement blocks first), with the tomes
    // all of whose cells' rows were checked. Such a table does not stand for the session: the worker publishes the whole of it.
    bool partial{false};
    std::uint32_t rowsUnchecked{0};
};
EarlyPlans LoadEarlyPlans(const Options& options) noexcept;

// Cells whose previs (the winning VISI and XPRI) lists objects a plugin moved, turned, scaled, re-based, deleted, disabled or gave an
// enable parent after the plugin that baked that previs (bClassStalePrevis). `staleRefs`: how many such objects.
std::vector<std::uint32_t> StalePrevisCells(const scan::World& world, std::uint32_t* staleRefs = nullptr);

// The cells of a tome's block served the tome under their own name (inject::VisMember): those in `built` (sorted: cells we built
// from nothing, MissingExterior rows whose bake went through), never the root, never a vanilla master's cell, and only when no copy
// of the cell's record has RVIS. Each with its own origin plugin, the folder the engine names its request after.
std::vector<inject::VisMember> TomeMembers(const scan::World& world, const inject::VisPlan& tome, const std::vector<std::uint32_t>& built);

// The session key of a scan result (its key) under these options: the plugin and the offline tool reach the same one for one load order
// with the same settings (GameOptions.h).
std::string SessionKeyFor(std::string_view scanKey, const Options& options);
// Two archive listings name the same files with the same sizes and times (by file name: the Data folder's spelling may differ between
// the game and the offline tool).
bool SameArchives(const std::vector<FileStamp>& a, const std::vector<FileStamp>& b) noexcept;

// The text of the last-session file (pipeline\last.txt) as a finished run writes it: the session key, the policy, the scaled
// mode, and one line with the versions that made the session's bakes (rule version, bake and session rules, baker version,
// plugin version). LoadEarlyPlans takes a file whose version line is another build's, or is missing, as "no earlier session".
std::string LastSessionText(std::string_view sessionKey, const Options& options);

}  // namespace fobj::pipeline
