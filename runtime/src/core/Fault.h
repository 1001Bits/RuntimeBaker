// Faster Objects FO4: fail closed (lessons report 1.13 code review and checklist 13): error codes instead of exceptions;
// no exception may unwind into engine code, so every callback boundary (safe point, event sinks, F4SE messages, hooks)
// catches everything; after the first baker fault, baking stops for the session; a feature that faults is off for the
// rest of the session and says so once.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Counters.h"

#include <atomic>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace fobj {

class FaultState {
public:
    // Turns `feature` off for the session (first reason is kept and logged once).
    void Fault(Feature feature, std::string_view reason) noexcept;
    bool Ok(Feature feature) const noexcept { return !faulted_[Index(feature)].load(std::memory_order_acquire); }
    std::string Reason(Feature feature) const;

    // The baker latch: the first fault stops all baking until the game restarts.
    void BakerFault(std::string_view reason) noexcept;
    bool BakingAllowed() const noexcept { return !bakerFaulted_.load(std::memory_order_acquire); }

    void ResetForTest() noexcept;

private:
    static constexpr std::size_t Index(Feature f) noexcept { return static_cast<std::size_t>(f); }
    std::atomic<bool> faulted_[static_cast<std::size_t>(Feature::Count)]{};
    std::atomic<bool> bakerFaulted_{false};
    mutable std::mutex reasonLock_;
    std::string reasons_[static_cast<std::size_t>(Feature::Count)];
};

FaultState& Faults();

// Runs `fn` at an engine callback boundary: any exception is caught, counted, logged once per site and faults `feature`.
// Returns false when it threw.
template <class F>
bool Guarded(const char* site, Feature feature, F&& fn) noexcept {
    try {
        std::forward<F>(fn)();
        return true;
    } catch (const std::exception& error) {
        Stats().Add(Counter::ExceptionsCaught);
        Faults().Fault(feature, std::string(site) + ": " + error.what());
    } catch (...) {
        Stats().Add(Counter::ExceptionsCaught);
        Faults().Fault(feature, std::string(site) + ": unknown exception");
    }
    return false;
}

}  // namespace fobj
