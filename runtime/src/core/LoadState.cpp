// Faster Objects FO4: save/load phases.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/LoadState.h"

namespace fobj {

void LoadState::OnDataReady() noexcept {
    auto expected = Phase::Boot;
    phase_.compare_exchange_strong(expected, Phase::NoGame);
}

bool LoadState::OnLoadStart() noexcept {
    phase_.store(Phase::Loading, std::memory_order_release);
    generation_.fetch_add(1, std::memory_order_acq_rel);
    settled_ = 0;
    return true;
}

void LoadState::OnLoadEnd(bool success) noexcept {
    settled_ = 0;
    // A failed load leaves the game where it was (usually the main menu): nothing opens until the next load.
    phase_.store(success ? Phase::Settling : Phase::NoGame, std::memory_order_release);
}

void LoadState::OnNewGame() noexcept {
    generation_.fetch_add(1, std::memory_order_acq_rel);
    settled_ = 0;
    phase_.store(Phase::Settling, std::memory_order_release);
}

void LoadState::OnCellAttached() noexcept {
    auto expected = Phase::NoGame;
    if (phase_.compare_exchange_strong(expected, Phase::Settling)) {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        settled_ = 0;
    }
}

bool LoadState::OnFrame(int settleFrames) noexcept {
    if (Current() != Phase::Settling) return false;
    if (++settled_ < (settleFrames < 1 ? 1 : settleFrames)) return false;
    auto expected = Phase::Settling;
    return phase_.compare_exchange_strong(expected, Phase::Active);
}

std::string_view Name(LoadState::Phase phase) noexcept {
    switch (phase) {
    case LoadState::Phase::Boot: return "boot";
    case LoadState::Phase::NoGame: return "noGame";
    case LoadState::Phase::Loading: return "loading";
    case LoadState::Phase::Settling: return "settling";
    case LoadState::Phase::Active: return "active";
    default: return "?";
    }
}

}  // namespace fobj
