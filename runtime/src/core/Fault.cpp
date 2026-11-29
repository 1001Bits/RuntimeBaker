// Faster Objects FO4: fail closed.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Fault.h"

#include "core/Log.h"

namespace fobj {

void FaultState::Fault(Feature feature, std::string_view reason) noexcept {
    const bool first = !faulted_[Index(feature)].exchange(true, std::memory_order_acq_rel);
    if (!first) return;
    try {
        std::scoped_lock guard(reasonLock_);
        reasons_[Index(feature)] = reason;
    } catch (...) {
    }
    Log().Error("{} turned off for this session: {}", Name(feature), reason);
}

std::string FaultState::Reason(Feature feature) const {
    std::scoped_lock guard(reasonLock_);
    return reasons_[Index(feature)];
}

void FaultState::BakerFault(std::string_view reason) noexcept {
    if (bakerFaulted_.exchange(true, std::memory_order_acq_rel)) return;
    Stats().Refuse(Refusal::BakerFaulted);
    Log().Error("baking stopped for this session after its first fault: {}", reason);
}

void FaultState::ResetForTest() noexcept {
    for (auto& f : faulted_) f.store(false);
    bakerFaulted_.store(false);
    std::scoped_lock guard(reasonLock_);
    for (auto& r : reasons_) r.clear();
}

FaultState& Faults() {
    static FaultState* instance = new FaultState();
    return *instance;
}

}  // namespace fobj
