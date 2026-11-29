// Faster Objects FO4: the lab driver's game side (see LabDriver.h and core/Mailbox.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/LabDriver.h"

#include "core/Cache.h"
#include "core/Hooks.h"
#include "core/Log.h"
#include "core/Mailbox.h"
#include "core/Paths.h"
#include "plugin/Engine.h"

#include <Windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace fobj::lab_driver {
namespace {
namespace fs = std::filesystem;

// The player's fields, as InjectEngine reads every reference's (TESObjectREFR: parentCell +0xB8, angles +0xC0, position +0xD0,
// loadedData +0xF0 with its 3D at +0x08; TESForm id +0x14; TESObjectCELL state +0x44, 7 attaching and 8 attached).
constexpr std::ptrdiff_t kFormId = 0x14, kRefParent = 0xB8, kRefAngle = 0xC0, kRefLocation = 0xD0, kRefLoaded = 0xF0, kLoaded3D = 0x08,
                         kCellState = 0x44;
// A batch the main thread has not taken by then gets the probe's loading answer; the harness waits on (a load that blocks the frame).
constexpr ULONGLONG kTakeTimeoutMs = 40000;

enum Stage : int { kIdle, kQueued, kRunning, kDone };

using NameFn = const void* (*)();                         // InterfaceStrings::Q*: the menu's BSFixedString (a function-local static)
using OpenFn = bool (*)(const void* ui, const void* name);  // UI::GetMenuOpen(this, const BSFixedString&)
using ExecuteFn = void (*)(const char*);                  // Console::ExecuteCommand

struct Menus {
    std::uintptr_t uiSlot{0};  // where the UI singleton's pointer lives
    NameFn console{nullptr}, mainMenu{nullptr}, loadingMenu{nullptr};
    OpenFn open{nullptr};
    bool ready{false};
};

struct Driver {
    fs::path folder;
    bool configured{false};
    std::atomic<bool> active{false};
    std::uint64_t ignored{0};
    std::mutex lock;
    mailbox::Batch batch;  // under lock
    std::string ack;       // under lock
    std::atomic<int> stage{kIdle};
    std::atomic<ULONGLONG> queuedAt{0};
    ExecuteFn execute{nullptr};
    Menus menus;
    std::uintptr_t playerSlot{0};
    mailbox::MoveWatch move;  // main thread
};
Driver& D() {
    static auto* driver = new Driver;  // never destroyed: the watcher may run until the process ends
    return *driver;
}

template <class T>
T Field(const std::byte* object, std::ptrdiff_t offset) noexcept {
    T value{};
    std::memcpy(&value, object + offset, sizeof(T));
    return value;
}

// A rip-relative operand in verified code: the displacement at site + at, the next instruction at site + next.
std::uintptr_t Target(std::uintptr_t site, int at, int next) noexcept {
    std::int32_t disp{};
    std::memcpy(&disp, reinterpret_cast<const void*>(site + at), sizeof(disp));
    return site + next + static_cast<std::intptr_t>(disp);
}

// The menu checks from the three verified sites (their layouts in Addresses.h); all must agree on the UI singleton and GetMenuOpen.
Menus FindMenus() noexcept {
    Menus m;
    if (!engine::AddressOk(Addr::ConsoleMenuSite) || !engine::AddressOk(Addr::MainMenuSite) || !engine::AddressOk(Addr::LoadingMenuSite)) return m;
    const auto c = engine::AddressOf(Addr::ConsoleMenuSite), mm = engine::AddressOf(Addr::MainMenuSite), lm = engine::AddressOf(Addr::LoadingMenuSite);
    const auto ui = Target(c, 3, 7), open = Target(c, 26, 30);
    if (Target(mm, 3, 7) != ui || Target(lm, 3, 7) != ui || Target(mm, 19, 23) != open || Target(lm, 19, 23) != open) {
        Log().Warn("lab driver: the menu checks disagree on the UI singleton or UI::GetMenuOpen: menus not read");
        return m;
    }
    m.uiSlot = ui;
    m.open = reinterpret_cast<OpenFn>(open);
    m.console = reinterpret_cast<NameFn>(Target(c, 15, 19));
    m.mainMenu = reinterpret_cast<NameFn>(Target(mm, 8, 12));
    m.loadingMenu = reinterpret_cast<NameFn>(Target(lm, 8, 12));
    m.ready = true;
    return m;
}

// Main thread only (the engine's own menu check, as Main::OnIdle makes it).
std::optional<bool> MenuOpen(NameFn name) noexcept {
    const auto& m = D().menus;
    if (!m.ready || !name) return std::nullopt;
    const void* ui = nullptr;
    if (!CopyIfReadable(&ui, m.uiSlot, sizeof(ui)) || !ui) return std::nullopt;
    const void* fixed = name();
    if (!fixed) return std::nullopt;
    return m.open(ui, fixed);
}

// The state as the game shows it now (main thread).
mailbox::State RawState() noexcept {
    auto& d = D();
    mailbox::State s;
    const auto phase = engine::Load().Current();
    const auto mainMenu = MenuOpen(d.menus.mainMenu), loading = MenuOpen(d.menus.loadingMenu), console = MenuOpen(d.menus.console);
    if (mainMenu && loading && console) {
        s.menusRead = true;
        s.mainMenu = *mainMenu;
        s.loading = *loading || phase == LoadState::Phase::Loading || phase == LoadState::Phase::Settling;
        s.console = *console;
    } else {
        s.mainMenu = phase == LoadState::Phase::Boot || phase == LoadState::Phase::NoGame;
        s.loading = phase == LoadState::Phase::Loading || phase == LoadState::Phase::Settling;
    }
    s.tickMs = GetTickCount64();
    s.thread = GetCurrentThreadId();
    const std::byte* player = nullptr;
    alignas(16) std::byte head[0x100]{};
    if (d.playerSlot && CopyIfReadable(&player, d.playerSlot, sizeof(player)) && player &&
        CopyIfReadable(head, reinterpret_cast<std::uintptr_t>(player), sizeof(head))) {
        s.player = true;
        std::memcpy(s.angles, head + kRefAngle, sizeof(s.angles));
        std::memcpy(s.position, head + kRefLocation, sizeof(s.position));
        s.hasPosition = true;
        std::byte cell[0x48]{};
        if (const auto* parent = Field<const std::byte*>(head, kRefParent);
            parent && CopyIfReadable(cell, reinterpret_cast<std::uintptr_t>(parent), sizeof(cell))) {
            s.cell = Field<std::uint32_t>(cell, kFormId);
            const auto state = Field<std::uint8_t>(cell, kCellState);
            s.cellAttached = state == 7 || state == 8;
        }
        const void* root = nullptr;
        if (const auto* loaded = Field<const std::byte*>(head, kRefLoaded))
            if (!CopyIfReadable(&root, reinterpret_cast<std::uintptr_t>(loaded) + kLoaded3D, sizeof(root))) root = nullptr;
        s.player3d = root != nullptr;
    }
    return s;
}

// What the harness gets: a move the console has not finished counts as loading.
mailbox::State ReadState() noexcept {
    auto s = RawState();
    if (D().move.Update(s, GetTickCount64())) s.loading = true;
    return s;
}

// The batch, line by line, on the main thread. As the probe's: executed counts the lines done; an error stops the batch.
std::string Run(const mailbox::Batch& batch) {
    auto& d = D();
    std::size_t executed = 0;
    std::string error;
    for (const auto& line : batch.lines) {
        const auto kind = mailbox::Classify(line);
        if (kind == mailbox::LineKind::Directive) {
            error = line.starts_with("@capture") ? "capture is not available in the RuntimeBaker lab driver" : "Unknown probe directive " + line;
            break;
        }
        if (kind == mailbox::LineKind::Console) {
            if (!d.execute) {
                error = "the console is not mapped on this game version";
                break;
            }
            if (mailbox::MovesPlayer(line)) d.move.Start(RawState().cell, GetTickCount64());
            d.execute(line.c_str());  // the engine queues it; a fault reaches the crash logger, as with the probe
        }
        ++executed;
    }
    return mailbox::AckJson(batch.sequence, executed, batch.lines.size(), error, mailbox::StateJson(ReadState()));
}

bool Write(const std::string& name, std::string_view text) noexcept { return !AtomicWriteFile(D().folder / Wide(name), text); }

std::string ReadText(const char* name) {
    return ReadWholeFile(D().folder / Wide(name), mailbox::kMaxFileBytes).value_or(std::string());
}

void WriteAck(std::uint64_t sequence, std::string_view text) {
    if (!Write(std::format("{}.ack.json", sequence), text)) Log().Warn("lab driver: the ack of batch {} could not be written", sequence);
}

// The watcher (its own thread): reads commands.cmd, hands a new batch to the main thread and writes its ack. No engine call here.
void Watch() {
    auto& d = D();
    std::uint64_t last = d.ignored;
    ULONGLONG nextOwnerCheck = 0;
    for (;;) {
        Sleep(100);
        try {
            const auto now = GetTickCount64();
            if (now >= nextOwnerCheck) {
                nextOwnerCheck = now + 2000;
                // Another driver took the mailbox after us: stand down for the session.
                if (mailbox::OtherDriverAnswers(ReadText("probe-loaded.json"), ReadText("ready.json"))) {
                    int expected = kQueued;
                    d.stage.compare_exchange_strong(expected, kIdle);
                    d.active.store(false, std::memory_order_release);
                    Log().Warn("lab driver: another driver answers {} now: this one stands down", Utf8(d.folder));
                    return;
                }
            }
            const int stage = d.stage.load(std::memory_order_acquire);
            if (stage == kDone) {
                std::string ack;
                std::uint64_t sequence = 0;
                {
                    std::scoped_lock guard(d.lock);
                    ack.swap(d.ack);
                    sequence = d.batch.sequence;
                }
                WriteAck(sequence, ack);
                d.stage.store(kIdle, std::memory_order_release);
                continue;
            }
            if (stage == kQueued) {
                int expected = kQueued;
                if (now - d.queuedAt.load(std::memory_order_acquire) >= kTakeTimeoutMs && d.stage.compare_exchange_strong(expected, kIdle)) {
                    std::uint64_t sequence = 0;
                    {
                        std::scoped_lock guard(d.lock);
                        sequence = d.batch.sequence;
                    }
                    WriteAck(sequence, mailbox::ErrorAckJson(sequence, mailbox::kLoadingError));
                }
                continue;
            }
            if (stage != kIdle) continue;
            auto batch = mailbox::ParseBatch(ReadText("commands.cmd"), last);
            if (!batch) continue;
            last = batch->sequence;
            if (!batch->valid) {
                WriteAck(batch->sequence, mailbox::ErrorAckJson(batch->sequence, "invalid command batch"));
                continue;
            }
            {
                std::scoped_lock guard(d.lock);
                d.batch = std::move(*batch);
            }
            d.queuedAt.store(now, std::memory_order_release);
            d.stage.store(kQueued, std::memory_order_release);
        } catch (...) {
        }
    }
}

}  // namespace

void Configure(const Settings& settings) noexcept {
    try {
        auto& d = D();
        if (!settings.labDriver) return;
        std::wstring folder(32768, L'\0');
        const DWORD count = GetEnvironmentVariableW(L"DTL_BENCH_DIR", folder.data(), static_cast<DWORD>(folder.size()));
        if (!count || count >= folder.size()) {
            Log().Info("lab driver: bLabDriver=1 but DTL_BENCH_DIR is not set: off");
            return;
        }
        folder.resize(count);
        fs::path path(folder);
        std::error_code error;
        if (!path.is_absolute() || !fs::is_directory(path, error) || error) {
            Log().Warn("lab driver: DTL_BENCH_DIR is not an existing absolute folder: off");
            return;
        }
        d.folder = std::move(path);
        d.ignored = mailbox::SequenceOf(ReadText("commands.cmd"));
        d.configured = true;
        Log().Info("lab driver: armed on {} (batches up to {} are an earlier run's)", Utf8(d.folder), d.ignored);
    } catch (...) {
    }
}

void OnDataReady() noexcept {
    try {
        auto& d = D();
        if (!d.configured || d.active.load()) return;
        if (mailbox::OtherDriverAnswers(ReadText("probe-loaded.json"), ReadText("ready.json"))) {
            Log().Info("lab driver: the bench probe answers {}: this one stays out", Utf8(d.folder));
            return;
        }
        d.execute = engine::AddressOk(Addr::ConsoleExecute) ? reinterpret_cast<ExecuteFn>(engine::AddressOf(Addr::ConsoleExecute)) : nullptr;
        d.menus = FindMenus();
        d.playerSlot = engine::AddressOk(Addr::PlayerSingletonSite) ? Target(engine::AddressOf(Addr::PlayerSingletonSite), 12, 16) : 0;
        const auto runtime = RuntimeName(engine::CurrentContext().runtime);
        if (!Write("ready.json", mailbox::ReadyJson(GetCurrentProcessId(), runtime))) {
            Log().Warn("lab driver: ready.json could not be written: off");
            return;
        }
        d.active.store(true, std::memory_order_release);
        std::thread(Watch).detach();
        Log().Warn("lab driver: answering the bench mailbox in {} (LAB ONLY: [Lab] bLabDriver=1 with DTL_BENCH_DIR set); console {}, menus {}, "
                   "player {}",
                   Utf8(d.folder), d.execute ? "mapped" : "NOT mapped (console lines fail)", d.menus.ready ? "read" : "from the load phases",
                   d.playerSlot ? "read" : "NOT mapped (no cell or position)");
    } catch (...) {
    }
}

void OnFrame() noexcept {
    auto& d = D();
    if (!d.active.load(std::memory_order_acquire) || d.stage.load(std::memory_order_acquire) != kQueued) return;
    // A load holds the batch, as the probe's: the watcher answers with the probe's loading words after 40 s.
    if (engine::Load().Current() == LoadState::Phase::Loading || MenuOpen(d.menus.loadingMenu).value_or(false)) return;
    int expected = kQueued;
    if (!d.stage.compare_exchange_strong(expected, kRunning)) return;
    std::string ack;
    mailbox::Batch batch;
    {
        std::scoped_lock guard(d.lock);
        batch = d.batch;
    }
    try {
        ack = Run(batch);
    } catch (...) {
        ack = mailbox::ErrorAckJson(batch.sequence, "driver exception");
    }
    {
        std::scoped_lock guard(d.lock);
        d.ack = std::move(ack);
    }
    d.stage.store(kDone, std::memory_order_release);
}

}  // namespace fobj::lab_driver
