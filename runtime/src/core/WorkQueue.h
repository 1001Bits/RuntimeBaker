// Faster Objects FO4: main-thread work at the safe point, and the engine event queue.
// Lessons: vr-lightdata-crash (Skyrim VR: SKSE tasks ran on a worker while render jobs read the scene; every scene change
// now runs at one Ghidra-verified main-thread safe point, never in F4SE tasks, which run off the main thread on OG too),
// gloomreach-ctd (engine callbacks only record plain data; no shared or weak pointer graph is released on an engine
// thread), main-thread hitches (a per-frame time budget and the worst frame logged, report 2).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

namespace fobj {

// The main thread: bound at the first safe point (Engine.cpp). Before that, nothing may change the scene.
namespace main_thread {
void Bind(std::uint32_t threadId) noexcept;
void UnbindForTest() noexcept;
bool Bound() noexcept;
bool IsCurrent() noexcept;
std::uint32_t Id() noexcept;
}  // namespace main_thread

// Every call that changes the scene (0xC5 edits, Queue/DetachCombinedObjectArt, AddReference, AppCulled, attach/detach,
// scene flags) starts with this. Off the main thread: counted (safePoint.threadViolations, which a lab run asserts is 0),
// logged once per site, and the call must refuse (returns false).
bool AssertSceneThread(const char* site) noexcept;
void SetThreadAssertsEnabled(bool on) noexcept;

// A queued piece of main-thread work. The callable must be trivially copyable: it carries plain data only (form IDs,
// handles, indices), never a shared pointer, an engine smart pointer or a container whose destruction could free engine
// memory on another thread (lesson gloomreach-ctd).
class WorkQueue {
public:
    using Fn = void (*)(const void* payload) noexcept;
    struct Item {
        const char* name;
        Fn fn;
        alignas(8) std::byte payload[48];
    };

    template <class F>
    bool Push(const char* name, F f) {
        static_assert(std::is_trivially_copyable_v<F>, "queued work carries plain data only (lesson gloomreach-ctd)");
        static_assert(sizeof(F) <= sizeof(Item::payload), "queued work payload too large");
        static_assert(std::is_nothrow_invocable_v<F>, "queued work must be noexcept (no exception may unwind into the engine)");
        Item item{name, [](const void* p) noexcept { (*static_cast<const F*>(p))(); }, {}};
        new (item.payload) F(f);
        return PushItem(item);
    }

    struct DrainStats {
        std::uint32_t run{}, deferred{};
        double ms{};
        bool overBudget{false};
    };
    // Main thread: runs queued items until `budgetMs` is spent (at least one item per call, so nothing starves).
    DrainStats Drain(double budgetMs) noexcept;
    void Clear() noexcept;  // load start: drop everything queued (plain data only, so nothing is freed in the engine)
    std::size_t Pending() const noexcept;

    // Worst frame since the last TakeWorst (ms, and the item that ran longest in it).
    struct Worst {
        double frameMs{};
        double itemMs{};
        const char* item{nullptr};
    };
    Worst TakeWorst() noexcept;
    double WorstEverMs() const noexcept { return worstEverMs_; }

    std::size_t capacity{16384};  // beyond this, Push refuses (events.dropped); a feature then rescans

private:
    bool PushItem(const Item& item);
    mutable std::mutex lock_;
    std::deque<Item> items_;
    Worst worst_{};
    double worstEverMs_{0};
};

// Engine events as plain data.
enum class EventKind : std::uint8_t {
    CellPreAttach, CellPostAttach, CellPreDetach, CellPostDetach, WorkshopPlaced, WorkshopDestroyed, WorkshopMoved,
    // entry hooks on a precombined reference (formId = the reference, otherFormId = its cell)
    RefDisabled, RefEnabled, RefMoved, RefRotated, RefChangedSpace,
    // no hook: the injector's poll of active cells saw another material swap or object mods on a plan reference
    RefMaterialChanged
};
const char* Name(EventKind kind) noexcept;
struct EngineEvent {
    EventKind kind;
    std::uint32_t formId;       // the cell, or the workshop item
    std::uint32_t otherFormId;  // the workshop for workshop events
    std::uint32_t thread;       // the thread the engine sent it on
    std::uint64_t sequence;
};
static_assert(std::is_trivially_copyable_v<EngineEvent>);

class EventQueue {
public:
    // Any thread, from inside an engine sink: copies plain data and returns. Never blocks on anything but its own lock.
    bool Push(EventKind kind, std::uint32_t formId, std::uint32_t otherFormId) noexcept;
    // Main thread at the safe point.
    std::vector<EngineEvent> Take() noexcept;
    void Clear() noexcept;
    std::uint64_t Dropped() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    // A dropped event means the plain-data picture is incomplete: features must rescan the loaded cells.
    bool TakeOverflow() noexcept { return overflow_.exchange(false); }
    std::size_t capacity{65536};

private:
    std::mutex lock_;
    std::vector<EngineEvent> events_;
    std::atomic<std::uint64_t> sequence_{0}, dropped_{0};
    std::atomic<bool> overflow_{false};
};

}  // namespace fobj
