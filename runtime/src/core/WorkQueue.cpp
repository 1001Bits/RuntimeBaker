// Faster Objects FO4: main-thread work queue, thread asserts and the engine event queue.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/WorkQueue.h"

#include "core/Counters.h"
#include "core/Log.h"

#include <Windows.h>

namespace fobj {
namespace {
std::atomic<std::uint32_t> g_mainThread{0};
std::atomic<bool> g_assertsOn{true};

double NowMs() noexcept {
    static const double perTick = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1000.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER v{};
    QueryPerformanceCounter(&v);
    return static_cast<double>(v.QuadPart) * perTick;
}
}  // namespace

namespace main_thread {
void Bind(std::uint32_t id) noexcept { g_mainThread.store(id, std::memory_order_release); }
void UnbindForTest() noexcept { g_mainThread.store(0, std::memory_order_release); }
bool Bound() noexcept { return g_mainThread.load(std::memory_order_acquire) != 0; }
bool IsCurrent() noexcept {
    const auto id = g_mainThread.load(std::memory_order_acquire);
    return id != 0 && id == GetCurrentThreadId();
}
std::uint32_t Id() noexcept { return g_mainThread.load(std::memory_order_acquire); }
}  // namespace main_thread

void SetThreadAssertsEnabled(bool on) noexcept { g_assertsOn.store(on, std::memory_order_relaxed); }

bool AssertSceneThread(const char* site) noexcept {
    if (main_thread::IsCurrent()) return true;
    Stats().Add(Counter::ThreadViolations);
    Stats().Refuse(Refusal::NotMainThread);
    if (g_assertsOn.load(std::memory_order_relaxed))
        Log().Once(LogLevel::Error, std::string("thread:") + (site ? site : "?"), 0,
                   "scene change '{}' refused on thread {} (main thread {}{})", site ? site : "?", GetCurrentThreadId(), main_thread::Id(),
                   main_thread::Bound() ? "" : ", not bound yet");
    return false;
}

bool WorkQueue::PushItem(const Item& item) {
    std::scoped_lock guard(lock_);
    if (items_.size() >= capacity) return false;
    items_.push_back(item);
    return true;
}

WorkQueue::DrainStats WorkQueue::Drain(double budgetMs) noexcept {
    DrainStats stats;
    const double begin = NowMs();
    double longestItem = 0;
    const char* longestName = nullptr;
    for (;;) {
        Item item;
        {
            std::scoped_lock guard(lock_);
            if (items_.empty()) break;
            if (stats.run > 0 && NowMs() - begin >= budgetMs) {
                stats.deferred = static_cast<std::uint32_t>(items_.size());
                stats.overBudget = true;
                break;
            }
            item = items_.front();
            items_.pop_front();
        }
        const double itemBegin = NowMs();
        item.fn(item.payload);  // noexcept by construction (WorkQueue::Push)
        const double itemMs = NowMs() - itemBegin;
        if (itemMs > longestItem) {
            longestItem = itemMs;
            longestName = item.name;
        }
        ++stats.run;
    }
    stats.ms = NowMs() - begin;
    std::scoped_lock guard(lock_);
    if (stats.ms > worst_.frameMs) worst_ = {stats.ms, longestItem, longestName};
    if (stats.ms > worstEverMs_) worstEverMs_ = stats.ms;
    return stats;
}

void WorkQueue::Clear() noexcept {
    std::scoped_lock guard(lock_);
    items_.clear();
}

std::size_t WorkQueue::Pending() const noexcept {
    std::scoped_lock guard(lock_);
    return items_.size();
}

WorkQueue::Worst WorkQueue::TakeWorst() noexcept {
    std::scoped_lock guard(lock_);
    const auto out = worst_;
    worst_ = {};
    return out;
}

const char* Name(EventKind kind) noexcept {
    switch (kind) {
    case EventKind::CellPreAttach: return "cellPreAttach";
    case EventKind::CellPostAttach: return "cellPostAttach";
    case EventKind::CellPreDetach: return "cellPreDetach";
    case EventKind::CellPostDetach: return "cellPostDetach";
    case EventKind::WorkshopPlaced: return "workshopPlaced";
    case EventKind::WorkshopDestroyed: return "workshopDestroyed";
    case EventKind::WorkshopMoved: return "workshopMoved";
    case EventKind::RefDisabled: return "refDisabled";
    case EventKind::RefEnabled: return "refEnabled";
    case EventKind::RefMoved: return "refMoved";
    case EventKind::RefRotated: return "refRotated";
    case EventKind::RefChangedSpace: return "refChangedSpace";
    case EventKind::RefMaterialChanged: return "refMaterialChanged";
    default: return "?";
    }
}

bool EventQueue::Push(EventKind kind, std::uint32_t formId, std::uint32_t otherFormId) noexcept {
    const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
    if (main_thread::Bound() && !main_thread::IsCurrent()) Stats().Add(Counter::EventsOffMainThread);
    try {
        std::scoped_lock guard(lock_);
        if (events_.size() >= capacity) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            overflow_.store(true, std::memory_order_relaxed);
            Stats().Add(Counter::EventsDropped);
            return false;
        }
        events_.push_back({kind, formId, otherFormId, thread, sequence_.fetch_add(1, std::memory_order_relaxed)});
    } catch (...) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        overflow_.store(true, std::memory_order_relaxed);
        Stats().Add(Counter::EventsDropped);
        return false;
    }
    Stats().Add(Counter::EventsQueued);
    return true;
}

std::vector<EngineEvent> EventQueue::Take() noexcept {
    std::vector<EngineEvent> out;
    std::scoped_lock guard(lock_);
    out.swap(events_);
    return out;
}

void EventQueue::Clear() noexcept {
    std::scoped_lock guard(lock_);
    events_.clear();
}

}  // namespace fobj
