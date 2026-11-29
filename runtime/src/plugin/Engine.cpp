// Faster Objects FO4: address checks, the safe point, event sinks, save/load phases.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/Engine.h"

#include "core/Addresses.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hooks.h"
#include "core/Log.h"
#include "cull/CullEngine.h"
#include "plugin/Features.h"
#include "plugin/LabDriver.h"

#include <Windows.h>

#include <array>
#include <cstring>

namespace fobj::engine {
namespace {

Context g_context;
std::array<bool, static_cast<std::size_t>(Addr::Count)> g_ok{};
LoadState g_load;
WorkQueue g_work;
EventQueue g_events;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_resetPending{false};
std::uint32_t g_loadThread = 0;

// The safe point's original (WaitForThreads, or the hook another plugin put on that call).
using WaitFn = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
std::uintptr_t g_original = 0;  // set by the hook helper before the call site is patched

bool Ok(Addr a) noexcept { return g_ok[static_cast<std::size_t>(a)]; }
std::uintptr_t At(Addr a) noexcept {
    const auto* entry = FindAddress(g_context.runtime, a);
    return entry && entry->rva ? g_context.base + entry->rva : 0;
}

// TESForm::formID is at +0x14 in every supported runtime (OG PDB; CommonLibF4 RE::TESForm for NG/AE).
// Through a guarded copy, not IsReadable: that is a VirtualQuery for every event, whose cost grows with the heap region behind the form.
std::uint32_t FormIdOf(const void* form) noexcept {
    std::uint32_t id = 0;
    if (!form || !CopyIfReadable(&id, reinterpret_cast<std::uintptr_t>(form) + 0x14, sizeof id)) return 0;
    return id;
}

void ResetSession() noexcept {
    // Plain data only: nothing here touches an engine object (lesson save-load-crash: no engine work at load start).
    g_work.Clear();
    // A load that started off the main thread resets here, after the load: its cell attaches are already queued. Their cells
    // are kept (plain ids), so the features that look at attached cells see them once injection opens.
    std::vector<std::uint32_t> attached;
    for (const auto& event : g_events.Take())
        if (event.kind == EventKind::CellPostAttach) attached.push_back(event.formId);
    g_events.Clear();
    features::Reset();
    features::NoteLoadAttached(std::move(attached));
    cull::Reset();
    Log().ResetRateLimits();
    Stats().Add(Counter::StateResets);
}

// ---- the safe point ---------------------------------------------------------------------------------------------------

void OnSafePoint() noexcept {
    static bool bound = false;
    if (!bound) {
        bound = true;
        main_thread::Bind(GetCurrentThreadId());
        Log().Info("safe point running on thread {} (the plugin loaded on thread {}); scene changes happen only here", GetCurrentThreadId(),
                   g_loadThread);
    }
    if (!AssertSceneThread("safe point")) return;  // another thread reached this call: never work there
    Stats().Add(Counter::SafePointFrames);
    if (!Faults().Ok(Feature::SafePoint)) return;
    Guarded("safe point", Feature::SafePoint, [] {
        if (g_resetPending.exchange(false)) ResetSession();
        if (g_events.TakeOverflow()) Log().Once(LogLevel::Warn, "events-overflow", 0, "engine event queue overflowed: the dropped events are lost (nothing rescans the loaded cells; the next load starts clean)");
        for (const auto& event : g_events.Take()) {
            if (event.kind == EventKind::CellPostAttach) g_load.OnCellAttached();
            features::OnEvent(event);
            cull::OnEvent(event);
        }
        if (g_load.OnFrame(g_context.settings.settleFrames)) {
            Stats().Add(Counter::InjectionOpened);
            Stats().SetState("active");
            Log().Info("load finished and {} frame(s) ran: scene changes allowed (generation {})", g_context.settings.settleFrames,
                       g_load.Generation());
            features::OnInjectionOpened();
        }
        features::OnFrame();
        cull::OnFrame();
        lab_driver::OnFrame();
        const auto drained = g_work.Drain(g_context.settings.frameBudgetMs);
        Stats().Add(Counter::SafePointItemsRun, drained.run);
        if (drained.overBudget) {
            Stats().Add(Counter::SafePointOverBudgetFrames);
            Stats().Add(Counter::SafePointItemsDeferred, drained.deferred);
        }
        Stats().SetPending(g_work.Pending());
        Stats().SetWorstFrameMicros(static_cast<std::uint64_t>(g_work.WorstEverMs() * 1000.0));
        // The worst frame of our main-thread work, once per counters interval when anything ran (report 2: hitches).
        static ULONGLONG nextWorst = 0;
        const auto now = GetTickCount64();
        const auto interval = static_cast<ULONGLONG>(g_context.settings.countersIntervalSeconds > 0 ? g_context.settings.countersIntervalSeconds : 30) * 1000;
        if (now >= nextWorst) {
            nextWorst = now + interval;
            const auto worst = g_work.TakeWorst();
            if (worst.item)  // something ran in the interval
                Log().Info("[Frame] worst safe-point frame {:.3f} ms (budget {:.2f} ms), longest item {:.3f} ms '{}', {} pending",
                           worst.frameMs, g_context.settings.frameBudgetMs, worst.itemMs, worst.item ? worst.item : "-", g_work.Pending());
        }
    });
}

// Forwards the call's register arguments and returns what the original returned (lesson: a hook that returned nothing
// crashed the first frame); our work runs after it, when the frame's jobs have finished.
std::uint64_t SafePointThunk(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) {
    const auto result = reinterpret_cast<WaitFn>(g_original)(a, b, c, d);
    OnSafePoint();
    return result;
}

// ---- event sinks (layout of BSTEventSink<T>: slot 0 destructor, slot 1 ProcessEvent) -----------------------------------

struct CellAttachDetachEvent {  // CommonLibF4 RE::CellAttachDetachEvent (0x10)
    const void* cell;
    std::int32_t type;  // 0 pre-attach, 1 post-attach, 2 pre-detach, 3 post-detach
};
struct WorkshopItemEvent {  // Workshop::ItemPlacedEvent / ItemDestroyedEvent / ItemMovedEvent (0x10)
    const void* workshop;   // NiPointer<TESObjectREFR>, read as a raw pointer: no reference count is touched here
    const void* item;
};

class CellSink {
public:
    virtual ~CellSink() = default;
    virtual std::int32_t ProcessEvent(const CellAttachDetachEvent& event, void*) {
        Guarded("cell attach/detach sink", Feature::Events, [&] {
            static constexpr EventKind kinds[] = {EventKind::CellPreAttach, EventKind::CellPostAttach, EventKind::CellPreDetach,
                                                  EventKind::CellPostDetach};
            if (event.type < 0 || event.type > 3) return;
            const auto kind = kinds[event.type];
            if (kind == EventKind::CellPostAttach) Stats().Add(Counter::CellAttached);
            if (kind == EventKind::CellPostDetach) Stats().Add(Counter::CellDetached);
            if (kind == EventKind::CellPostAttach || kind == EventKind::CellPostDetach) {
                static std::atomic<bool> noted{false};
                if (!noted.exchange(true))
                    Log().Info("first cell {} event on thread {} (main thread {})", kind == EventKind::CellPostAttach ? "attach" : "detach",
                               GetCurrentThreadId(), main_thread::Id());
            }
            g_events.Push(kind, FormIdOf(event.cell), 0);
        });
        return 0;  // BSEventNotifyControl::kContinue
    }
};

template <EventKind Kind, Counter Count>
class WorkshopSink {
public:
    virtual ~WorkshopSink() = default;
    virtual std::int32_t ProcessEvent(const WorkshopItemEvent& event, void*) {
        Guarded("workshop sink", Feature::Events, [&] {
            Stats().Add(Count);
            g_events.Push(Kind, FormIdOf(event.item), FormIdOf(event.workshop));
        });
        return 0;
    }
};

// Static, never destroyed by the engine (it never deletes sinks); one instance each.
CellSink g_cellSink;
WorkshopSink<EventKind::WorkshopPlaced, Counter::WorkshopPlaced> g_placedSink;
WorkshopSink<EventKind::WorkshopDestroyed, Counter::WorkshopDestroyed> g_destroyedSink;
WorkshopSink<EventKind::WorkshopMoved, Counter::WorkshopMoved> g_movedSink;

using RegisterFn = void (*)(void* sink);

}  // namespace

LoadState& Load() { return g_load; }
WorkQueue& Work() { return g_work; }
EventQueue& Events() { return g_events; }
bool SafePointInstalled() noexcept { return g_installed.load(std::memory_order_acquire); }
bool AddressOk(Addr addr) noexcept { return Ok(addr); }
std::uintptr_t AddressOf(Addr addr) noexcept { return At(addr); }
const Context& CurrentContext() noexcept { return g_context; }

bool Init(const Context& context) {
    g_context = context;
    g_loadThread = GetCurrentThreadId();
    SetThreadAssertsEnabled(context.settings.threadAsserts);
    std::uint32_t mismatches = 0;
    for (const auto& check : VerifyAll(context.base, context.runtime)) {
        g_ok[static_cast<std::size_t>(check.id)] = check.ok;
        const auto* entry = FindAddress(context.runtime, check.id);
        const auto evidence = entry ? Name(entry->evidence) : "?";
        if (check.ok) {
            Log().Info("address {} +0x{:X}: verified ({})", Name(check.id), entry ? entry->rva : 0, evidence);
        } else {
            ++mismatches;
            Stats().Refuse(Refusal::AddressMismatch);
            Log().Warn("address {} +0x{:X}: {} ({}); what needs it stays off", Name(check.id), entry ? entry->rva : 0, check.problem, evidence);
        }
    }
    Log().Info("address table {}: {} entries, {} not usable", RuntimeName(context.runtime), static_cast<int>(Addr::Count), mismatches);
    // The safe point may also be redirected by another plugin's hook (the hook helper chains onto it at kPostPostLoad).
    const bool waitOk = Ok(Addr::WaitForThreads);
    if (!waitOk) {
        Faults().Fault(Feature::SafePoint, "JobListManager::WaitForThreads differs from the verified engine bytes");
        return false;
    }
    return true;
}

bool InstallSafePoint() {
    if (g_installed.load()) return true;
    if (!Faults().Ok(Feature::SafePoint)) return false;
    const auto site = At(Addr::SafePointCall), target = At(Addr::WaitForThreads);
    if (!site || !target) {
        Faults().Fault(Feature::SafePoint, "the safe point is not mapped for this runtime");
        return false;
    }
    const auto result = HookCallSite(site, target, reinterpret_cast<const void*>(&SafePointThunk), g_context.settings.chainHooks, &g_original);
    if (!result) {
        Stats().Refuse(Refusal::HookNotChainable);
        Faults().Fault(Feature::SafePoint, "safe point hook refused: " + result.detail);
        return false;
    }
    g_installed.store(true, std::memory_order_release);
    Stats().SetFeatureEnabled(Feature::SafePoint, true);
    Stats().SetFeatureActivity(Feature::SafePoint, {Counter::SafePointFrames});
    Log().Info("safe point {} at Main::OnIdle+0x{:X} -> JobListManager::WaitForThreads{}{}", Name(result.status),
               site - g_context.base, result.status == HookResult::Status::Chained ? ", " : "", result.detail);
    return true;
}

void RegisterSinks() {
    if (!SafePointInstalled()) {
        Log().Warn("no safe point: engine event sinks not registered (their events would have nowhere to go)");
        return;
    }
    Guarded("register sinks", Feature::Events, [] {
        const auto reg = [](Addr a, void* sink, const char* what) {
            if (!Ok(a)) {
                Log().Warn("{} events: not registered ({} unusable)", what, Name(a));
                return false;
            }
            reinterpret_cast<RegisterFn>(At(a))(sink);
            Log().Info("{} events: sink registered", what);
            return true;
        };
        bool any = reg(Addr::CellAttachRegisterSink, &g_cellSink, "cell attach/detach");
        any = reg(Addr::WorkshopRegisterPlaced, &g_placedSink, "workshop placed") || any;
        any = reg(Addr::WorkshopRegisterDestroyed, &g_destroyedSink, "workshop destroyed") || any;
        any = reg(Addr::WorkshopRegisterMoved, &g_movedSink, "workshop moved") || any;
        Stats().SetFeatureEnabled(Feature::Events, any);
        Stats().SetFeatureActivity(Feature::Events, {Counter::EventsQueued});
    });
}

void OnPreLoadGame() {
    Stats().Add(Counter::LoadsStarted);
    Stats().SetState("loading");
    g_load.OnLoadStart();
    features::OnLoadStarting();
    // Lesson save-load-crash: reset at load start on the main thread. F4SE sends this message from the game's load on the
    // main thread; if it ever arrives elsewhere, the reset waits for the next safe point instead.
    if (main_thread::IsCurrent()) {
        ResetSession();
    } else {
        g_resetPending.store(true);
        Log().Once(LogLevel::Warn, "load-start-thread", 0, "load start on thread {} (main thread {}): reset deferred to the safe point",
                   GetCurrentThreadId(), main_thread::Id());
    }
    Log().Info("load start: session state reset, scene changes closed (generation {})", g_load.Generation());
}

void OnPostLoadGame(bool success) {
    Stats().Add(Counter::LoadsFinished);
    g_load.OnLoadEnd(success);
    Stats().SetState(success ? "settling" : "noGame");
    Log().Info("load {}: scene changes open after {} frame(s) at the safe point", success ? "finished" : "failed (nothing opens)",
               g_context.settings.settleFrames);
}

void OnNewGame() {
    g_load.OnNewGame();
    g_resetPending.store(true);
    Stats().SetState("settling");
    Log().Info("new game: scene changes open after {} frame(s) at the safe point", g_context.settings.settleFrames);
}

}  // namespace fobj::engine
