// Faster Objects FO4: the engine side of the worker pipeline.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/PipelineHost.h"

#include "core/Addresses.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hooks.h"
#include "core/Log.h"
#include "core/Others.h"
#include "core/Paths.h"
#include "core/Runtime.h"
#include "core/WorkQueue.h"
#include "pipeline/EngineFiles.h"
#include "pipeline/GameOptions.h"
#include "pipeline/Pipeline.h"
#include "pipeline/SettlementEdits.h"
#include "plugin/Engine.h"
#include "plugin/Features.h"
#include "inject/Injector.h"
#include "plugin/InjectEngine.h"
#include "plugin/ScaledEngine.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace fobj::pipeline_host {
namespace {
// How long the main thread's clock may stand before the worker holds: longer than any frame the main menu or the game shows.
constexpr ULONGLONG kClockStoppedMs = 500;

std::atomic<ULONGLONG> g_clock{0};
std::atomic<bool> g_atMenu{false};  // the main menu, no game loaded (Tick)

// The settlement rows and their blocks' tomes this session started with (inject::PinSettlements): set once from the plans before the
// data load, then every table the worker publishes keeps them and holds back any other settlement row until the next start.
inject::SettlementPins* g_pins = new inject::SettlementPins();
std::atomic<bool> g_heldLogged{false};

class Host final : public pipeline::IHost {
public:
    bool MainThreadAlive() noexcept override { return GetTickCount64() - g_clock.load(std::memory_order_relaxed) < kClockStoppedMs; }

    void Publish(std::shared_ptr<const inject::PlanTable> table) noexcept override {
        try {
            if (table) {
                std::size_t held = 0;
                table = inject::WithPinnedSettlements(*table, *g_pins, &held);
                if (held && !g_heldLogged.exchange(true))
                    Log().Info("pipeline: {} settlement rows are kept for the next game start (a settlement's merge never changes during a session)", held);
            }
        } catch (...) {
            return;  // no table rather than one that could change a settlement in this session
        }
        std::scoped_lock guard(lock_);
        pending_ = std::move(table);
        hasPending_.store(true, std::memory_order_release);
    }

    bool AtMainMenu() noexcept override { return g_atMenu.load(std::memory_order_relaxed); }
    std::vector<std::uint32_t> NearCells() noexcept override {
        try {
            std::scoped_lock guard(nearLock_);
            return std::vector<std::uint32_t>(near_.rbegin(), near_.rend());
        } catch (...) {
            return {};
        }
    }
    // Main thread: a cell attached. Never waits for the worker: a busy lock skips this one.
    void NoteAttached(std::uint32_t cell) noexcept {
        std::unique_lock guard(nearLock_, std::try_to_lock);
        if (!guard) return;
        try {
            std::erase(near_, cell);
            near_.push_back(cell);
            if (near_.size() > 32) near_.erase(near_.begin());
        } catch (...) {
        }
    }
    bool CanProduceScaled() noexcept override { return scaled_engine::Available(); }

    void RequestScaled(std::vector<pipeline::ScaledRequest> requests) noexcept override {
        try {
            std::scoped_lock guard(lock_);
            for (auto& request : requests) scaledIn_.push_back(std::move(request));
            hasScaled_.store(!scaledIn_.empty(), std::memory_order_release);
        } catch (...) {
        }
    }

    bool TakeScaled(pipeline::ScaledResult& out) noexcept override {
        std::scoped_lock guard(lock_);
        if (scaledOut_.empty()) return false;
        out = std::move(scaledOut_.front());
        scaledOut_.pop_front();
        return true;
    }

    // Main thread. Never waits for the worker: when it holds the lock, the next frame tries again.
    std::shared_ptr<const inject::PlanTable> PeekPending() noexcept {
        std::unique_lock guard(lock_, std::try_to_lock);
        return guard ? pending_ : nullptr;
    }
    void ClearPending(const std::shared_ptr<const inject::PlanTable>& table) noexcept {
        std::unique_lock guard(lock_, std::try_to_lock);
        if (!guard || pending_ != table) return;
        pending_.reset();
        hasPending_.store(false, std::memory_order_release);
    }
    bool HasPending() const noexcept { return hasPending_.load(std::memory_order_acquire); }
    std::mutex nearLock_;
    std::vector<std::uint32_t> near_;
    bool HasScaled() const noexcept { return hasScaled_.load(std::memory_order_acquire); }

    bool TakeScaledRequest(pipeline::ScaledRequest& out) noexcept {
        std::unique_lock guard(lock_, std::try_to_lock);
        if (!guard || scaledIn_.empty()) return false;
        out = std::move(scaledIn_.front());
        scaledIn_.pop_front();
        hasScaled_.store(!scaledIn_.empty(), std::memory_order_release);
        return true;
    }
    void GiveScaledResult(pipeline::ScaledResult result) noexcept {
        try {
            std::scoped_lock guard(lock_);
            scaledOut_.push_back(std::move(result));
        } catch (...) {
        }
    }

private:
    std::mutex lock_;
    std::shared_ptr<const inject::PlanTable> pending_;
    std::atomic<bool> hasPending_{false}, hasScaled_{false};
    std::deque<pipeline::ScaledRequest> scaledIn_;
    std::deque<pipeline::ScaledResult> scaledOut_;
};

Host* g_host = nullptr;                  // never freed: the worker may run until the process ends
pipeline::Pipeline* g_pipeline = nullptr;  // likewise; lesson gloomreach-ctd: nothing of ours is destroyed under the engine
std::atomic<bool> g_publishQueued{false};
Settings g_settings;
std::shared_ptr<const inject::PlanTable> g_registering;
inject_engine::RegisterCursor g_cursor;

pipeline::Options MakeOptions(const Settings& s) {
    // The offline tool builds its options the same way (pipeline/GameOptions.h): one load order, one session key.
    pipeline::GameSetup game;
    game.runtime = engine::CurrentContext().runtime;
    game.dataRoot = GameDataFolder();
    game.localAppData = LocalAppDataFolder();
    // Our tomes need both BSVisDB hooks; Start also asks whether they went in.
    game.tomesServable = engine::AddressOk(Addr::VisRequestByName) && engine::AddressOk(Addr::VisDemandByName);
    for (const auto& module : LoadedModules())
        if (Lower(Utf8(module.filename())).find("precombineandprevisguardian") != std::string::npos) game.guardian = true;
    auto made = pipeline::OptionsForGame(s, game);
    if (!made.error.empty()) throw std::runtime_error(made.error);
    return std::move(made.options);
}

std::string g_earlyKey;

std::wstring WideFromAnsi(std::string_view text) {
    const int n = MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), wide.data(), n);
    return wide;
}

// Main thread, at the safe point. Registers files within the budget, and only then lets the hooks see the table: a row whose file
// the directory does not know yet would be a hole.
void PumpPublish() noexcept {
    g_publishQueued.store(false, std::memory_order_release);
    try {
        const auto phase = engine::Load().Current();
        if (phase != LoadState::Phase::NoGame && phase != LoadState::Phase::Active) return;
        auto table = g_host->PeekPending();
        if (!table) return;
        if (table != g_registering) {
            g_registering = table;
            g_cursor = {};
        }
        if (g_settings.serveBakedFiles && !inject_engine::RegisterPlanFilesSome(*table, g_settings, g_cursor, g_settings.frameBudgetMs / 2)) return;
        features::PublishTable(table);
        g_host->ClearPending(table);
        g_registering.reset();
        Log().Info("pipeline: {} plan rows and {} tomes in effect ({})", table->Plans().size(), inject_engine::TomesServable() ? table->VisPlans().size() : 0,
                   phase == LoadState::Phase::NoGame ? "main menu" : "game running: new rows act from their next attach");
    } catch (const std::exception& error) {
        Faults().Fault(Feature::Pipeline, std::string("publish: ") + error.what());
    } catch (...) {
        Faults().Fault(Feature::Pipeline, "publish: unknown exception");
    }
}

void PumpScaled() noexcept {
    // The main menu only: no scene, and a long entry costs a menu frame, not a game frame.
    if (engine::Load().Current() != LoadState::Phase::NoGame || !g_host->HasScaled()) return;
    const auto begin = GetTickCount64();
    do {
        pipeline::ScaledRequest request;
        if (!g_host->TakeScaledRequest(request)) return;
        g_host->GiveScaledResult(scaled_engine::Produce(request));
    } while (static_cast<double>(GetTickCount64() - begin) < g_settings.frameBudgetMs && g_host->HasScaled());
}
}  // namespace

std::vector<scan::PluginEntry> EnginePlugins(std::string* why) {
    std::vector<scan::PluginEntry> plugins;
    if (!engine::AddressOk(Addr::DataHandlerLoad)) {
        if (why) *why = "the data handler is not verified for this game version";
        return plugins;
    }
    // mov rcx,[rip+disp]: the singleton's address comes from the verified bytes themselves.
    const auto site = engine::AddressOf(Addr::DataHandlerLoad);
    std::int32_t disp = 0;
    std::memcpy(&disp, reinterpret_cast<const void*>(site + 3), 4);
    const auto slot = site + 7 + disp;
    std::uintptr_t handler = 0;
    if (IsReadable(slot, 8)) std::memcpy(&handler, reinterpret_cast<const void*>(slot), 8);
    const auto dataRoot = GameDataFolder();
    for (const auto& file : pipeline::ReadEngineFiles(handler, why)) {
        // The engine keeps file names in the ANSI code page; everything of ours is UTF-8.
        const auto wide = WideFromAnsi(file.name);
        plugins.push_back({Utf8(std::wstring_view(wide)), dataRoot / wide});
    }
    return plugins;
}

std::shared_ptr<const inject::PlanTable> EarlyPlans(const Settings& settings) {
    try {
        auto loaded = pipeline::LoadEarlyPlans(MakeOptions(settings));
        if (loaded.sessionKey.empty()) {
            Log().Info("pipeline: no plans before the data load: {}", loaded.why);
            return {};
        }
        // A partial table does not stand for the session: the worker publishes the whole of it even when the session is unchanged.
        if (!loaded.partial) g_earlyKey = loaded.sessionKey;
        Log().Info("pipeline: {} plan rows and {} tomes from the last launch, before the data load (session {}){}", loaded.plans.size(), loaded.tomes.size(),
                   loaded.sessionKey.substr(0, 12), loaded.partial ? std::format("; {}", loaded.why) : std::string());
        if (loaded.plans.empty() && loaded.tomes.empty()) return {};
        const inject::PlanTable first(std::move(loaded.plans), std::move(loaded.tomes));
        *g_pins = inject::PinSettlements(first);
        std::size_t held = 0;
        auto table = inject::WithPinnedSettlements(first, *g_pins, &held);
        if (!g_pins->rows.empty() || held)
            Log().Info("pipeline: {} settlement blocks pinned for this session ({} rows, {} tomes); {} settlement rows without their tome wait for the next start",
                       g_pins->roots.size(), g_pins->rows.size(), g_pins->tomes.size(), held);
        return table;
    } catch (const std::exception& error) {
        Log().Warn("pipeline: no plans before the data load: {}", error.what());
        return {};
    }
}

void Start(const Settings& settings) {
    if (g_pipeline) return;
    g_settings = settings;
    pipeline::Options options;
    try {
        options = MakeOptions(settings);
    } catch (const std::exception& error) {
        Stats().Refuse(Refusal::PlanPathUnusable);
        Log().Warn("pipeline: no cache folder ({}): every repair holds this session", error.what());
        return;
    }
    if (options.previs && !inject_engine::TomesServable()) {
        options.previs = false;
        options.policy.tomes = false;
        options.policy.previsStale = false;
        Log().Warn("pipeline: bBakePrevis=1, but the previs hooks are not in: no tomes this session");
    }
    options.earlySessionKey = g_earlyKey;
    // At the main menu the bake starts near the player's places in the newest saves: the worker reads them, nothing is read here.
    if (const auto documents = DocumentsFolder(); !documents.empty()) {
        const auto& folder = engine::CurrentContext().myGamesFolder;
        options.myGames = documents / L"My Games" / (folder.empty() ? std::wstring(GameFolderName(engine::CurrentContext().runtime)) : folder);
    }
    pipeline::Request request;
    std::string why;
    request.plugins = EnginePlugins(&why);
    if (request.plugins.empty()) Log().Warn("pipeline: the engine's load order was not read ({}): building it from plugins.txt", why);
    else Log().Info("pipeline: {} plugins copied from the engine's load order", request.plugins.size());
    g_clock.store(GetTickCount64(), std::memory_order_relaxed);
    g_host = new Host();
    g_pipeline = new pipeline::Pipeline(*g_host, std::move(options));
    g_pipeline->Start(std::move(request));
}

// A settlement: a cell whose runtime-created objects reach this count is worth a snapshot.
constexpr std::size_t kMinBuiltObjects = 8;
std::unordered_map<std::uint32_t, std::uint64_t>* g_lastSnapshot = new std::unordered_map<std::uint32_t, std::uint64_t>();  // main thread
// Cells attached before the worker takes snapshots (its main run has not reached the previs phase: a first start, an emptied cache):
// checked again once it does, if still attached. Without this a player who loads into a settlement on a first start got no merge
// until the cell attached again (g2-launch1, 20 Nov: every settlement check skipped, none later). Main thread.
std::vector<std::uint32_t>* g_earlySettlements = new std::vector<std::uint32_t>();
constexpr std::size_t kMaxEarlySettlements = 61;

// Workshop edits (placed, moved, scrapped): the edited cell gets its snapshot again once no edit has touched it for kEditQuietMs,
// while the player is still there. The worker then bakes the row and its tome in the background, and the next visit finds the
// settlement as it was left. Without this the attach after an edit took the snapshot and still found the old row (refused: the
// objects no longer fit), so the rebuilt row came only at the visit after that (owner, 26 Nov: rebuild right after an edit).
constexpr std::uint64_t kEditQuietMs = 9973;
pipeline::SettlementEdits* g_edits = new pipeline::SettlementEdits(kEditQuietMs);  // main thread
// Not every change sends a workshop event (Papyrus PlaceAtMe and Disable, console edits, quest scripts): the attached cells that had
// a snapshot are read again every kEditPollMs, and a hash that differs from the snapshot's and from the last read counts as an edit.
constexpr std::uint64_t kEditPollMs = 14983;
std::uint64_t g_lastPoll = 0;  // main thread
std::unordered_map<std::uint32_t, std::uint64_t>* g_lastPolled = new std::unordered_map<std::uint32_t, std::uint64_t>();  // main thread

// The snapshot of a settlement cell's player-built objects, handed to the worker when it differs from the last one. Main thread.
// The cell's player-built objects that go into a snapshot (object mods, or a swap that cannot be read here, keep their own 3D: their
// look in a chunk would be a guess) and their hash: the same objects where they were, with the same swaps, hash the same. False when
// the cell's list cannot be read.
bool ReadBuilt(std::uint32_t cell, std::vector<inject_engine::CreatedRef>& created, std::size_t& leftOut, std::uint64_t& hash) {
    created.clear();
    leftOut = 0;
    if (!inject_engine::CreatedRefsOf(cell, created)) return false;
    std::erase_if(created, [&](const inject_engine::CreatedRef& c) {
        const bool out = c.objectMods || (g_settings.checkMaterialSwaps && !c.swapRead);
        leftOut += out ? 1 : 0;
        return out;
    });
    hash = 0xcbf29ce484222325ull;
    const auto mix = [&](const void* p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) hash = (hash ^ static_cast<const std::uint8_t*>(p)[i]) * 0x100000001b3ull;
    };
    for (const auto& c : created) {
        mix(&c.ref, sizeof c.ref);
        mix(&c.base, sizeof c.base);
        mix(c.position, sizeof c.position);
        mix(c.rotation, sizeof c.rotation);
        mix(&c.scale, sizeof c.scale);
        const std::uint8_t flags = static_cast<std::uint8_t>((c.disabled ? 1 : 0) | (c.swapRead ? 2 : 0));
        mix(&flags, 1);
        mix(&c.materialSwap, sizeof c.materialSwap);
    }
    return true;
}

void CheckSettlement(std::uint32_t cell) noexcept {
    try {
        std::vector<inject_engine::CreatedRef> created;
        std::size_t leftOut = 0, swapped = 0;
        std::uint64_t hash = 0;
        const bool read = ReadBuilt(cell, created, leftOut, hash);
        Log().Info("settlement check {:08X}: {} created objects in the cell's list{}", cell, created.size() + leftOut,
                       read ? "" : " (the cell's list was not readable)");
        if (!read) return;
        if (created.size() < kMinBuiltObjects) return;
        // The same objects where they were, with the same swaps: the last snapshot's bake stands. A repaint is a new snapshot.
        auto& last = (*g_lastSnapshot)[cell];
        if (last == hash) return;
        last = hash;
        pipeline::SettlementSnapshot snapshot;
        snapshot.cell = cell;
        for (const auto& c : created) {
            pipeline::BuiltRef b;
            b.ref = c.ref;
            b.base = c.base;
            b.materialSwap = c.materialSwap;
            std::copy(std::begin(c.position), std::end(c.position), b.position);
            std::copy(std::begin(c.rotation), std::end(c.rotation), b.rotation);
            b.scale = c.scale;
            b.disabled = c.disabled;
            if (b.materialSwap) ++swapped;
            snapshot.refs.push_back(b);
        }
        Stats().Add(Counter::SettlementObjectsSwapped, swapped);
        Stats().Add(Counter::SettlementObjectsLeftOut, leftOut);
        Log().Info("settlement {:08X}: {} player-built objects handed to the worker, {} with a material swap of their own; {} left out (object mods, or a swap that cannot be read)",
                   cell, snapshot.refs.size(), swapped, leftOut);
        g_pipeline->SubmitSettlement(std::move(snapshot));
    } catch (...) {
    }
}

void OnCellAttached(std::uint32_t cell) noexcept {
    if (g_host) g_host->NoteAttached(cell);
    if (!g_pipeline || !features::SettlementsOn()) return;
    if (!g_pipeline->TakesSettlements()) {
        try {
            if (std::find(g_earlySettlements->begin(), g_earlySettlements->end(), cell) == g_earlySettlements->end() &&
                g_earlySettlements->size() < kMaxEarlySettlements)
                g_earlySettlements->push_back(cell);
        } catch (...) {
        }
        Log().Once(LogLevel::Info, "settlement-early", cell, "settlement check {:08X}: waits until the worker's cells are baked", cell);
        return;
    }
    CheckSettlement(cell);
}

void OnWorkshopEdit(std::uint32_t item, std::uint32_t workshop) noexcept {
    if (!g_pipeline || !features::SettlementsOn()) return;
    try {
        // The item's own cell (a settlement can span several); a scrapped item that cannot be read any more counts for its workshop's.
        std::uint32_t cell = inject_engine::ParentCellOf(item);
        if (!cell) cell = inject_engine::ParentCellOf(workshop);
        if (!cell) return;
        g_edits->Note(cell, GetTickCount64());
        Log().Once(LogLevel::Info, "settlement-edit", cell, "settlement {:08X}: edited; a new snapshot once it has been quiet for {} s", cell, kEditQuietMs / 1000);
    } catch (...) {
    }
}

void OnLoadStarting() noexcept {
    if (g_pipeline) g_pipeline->SetHold(true);
    g_edits->Clear();  // the attach of the load takes its own snapshot of every settlement cell
    g_lastPolled->clear();
}

// The settlement cells that had a snapshot and are attached, read again: a change no workshop event reported counts as an edit.
void PollSettlements(std::uint64_t now) noexcept {
    try {
        for (const auto& [cell, snapped] : *g_lastSnapshot) {
            inject::CellFacts facts;
            if (!inject_engine::Engine().ReadCell(cell, facts) || !facts.attached) continue;
            std::vector<inject_engine::CreatedRef> created;
            std::size_t leftOut = 0;
            std::uint64_t hash = 0;
            if (!ReadBuilt(cell, created, leftOut, hash)) continue;
            auto& polled = (*g_lastPolled)[cell];
            if (hash != snapped && hash != polled) {
                g_edits->Note(cell, now);
                Log().Once(LogLevel::Info, "settlement-changed", cell, "settlement {:08X}: its player-built objects changed without a workshop event; a new snapshot once quiet",
                           cell);
            }
            polled = hash;
        }
    } catch (...) {
    }
}

void OnQueueCleared() noexcept { g_publishQueued.store(false, std::memory_order_release); }

void Tick() noexcept {
    if (!g_pipeline) return;
    g_clock.store(GetTickCount64(), std::memory_order_relaxed);
    const auto phase = engine::Load().Current();
    const bool open = phase == LoadState::Phase::NoGame || phase == LoadState::Phase::Active;
    g_atMenu.store(phase == LoadState::Phase::NoGame, std::memory_order_relaxed);
    g_pipeline->SetHold(!open);
    if (!open) return;
    if (g_host->HasPending() && !g_publishQueued.exchange(true, std::memory_order_acq_rel)) {
        bool pushed = false;
        try {
            pushed = engine::Work().Push("publish plans", []() noexcept { PumpPublish(); });
        } catch (...) {
        }
        if (!pushed) g_publishQueued.store(false, std::memory_order_release);
    }
    PumpScaled();
    if (phase == LoadState::Phase::Active && g_pipeline->TakesSettlements() && features::SettlementsOn()) {
        const auto now = GetTickCount64();
        if (now - g_lastPoll >= kEditPollMs) {
            g_lastPoll = now;
            PollSettlements(now);
        }
    }
    if (phase == LoadState::Phase::Active && !g_edits->Empty() && g_pipeline->TakesSettlements() && features::SettlementsOn()) {
        for (const auto cell : g_edits->Due(GetTickCount64())) {
            inject::CellFacts facts;
            if (!inject_engine::Engine().ReadCell(cell, facts) || !facts.attached) continue;  // gone: its next attach takes the snapshot
            Log().Info("settlement {:08X}: quiet after an edit, its player-built objects are read again", cell);
            CheckSettlement(cell);
        }
    }
    if (phase == LoadState::Phase::Active && !g_earlySettlements->empty() && g_pipeline->TakesSettlements()) {
        // The worker takes snapshots now: the settlements that attached before get their check, if they are still attached.
        std::vector<std::uint32_t> cells;
        cells.swap(*g_earlySettlements);
        std::size_t checked = 0;
        for (const auto cell : cells) {
            try {
                inject::CellFacts facts;
                if (!inject_engine::Engine().ReadCell(cell, facts) || !facts.attached) continue;
            } catch (...) {
                continue;
            }
            OnCellAttached(cell);
            ++checked;
        }
        Log().Info("settlement checks once the worker takes snapshots: {} of {} early cells still attached and checked", checked, cells.size());
    }
}

}  // namespace fobj::pipeline_host
