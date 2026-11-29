// Faster Objects FO4: save/load phases. Lesson save-load-crash (Skyrim 1.0.3: heap damage in the save loader's ref map
// with the cache present; suspects were engine work on our threads during loading screens and cleanup at load start):
// our state is reset at load start on the main thread, nothing is injected while a load runs, and injection opens only
// after the load finished and the safe point ran `settleFrames` frames. A generation number stamps every queued item, so
// work queued in one session never runs in the next.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <string_view>

namespace fobj {

class LoadState {
public:
    enum class Phase : std::uint8_t { Boot, NoGame, Loading, Settling, Active };

    void OnDataReady() noexcept;
    // F4SE kPreLoadGame. True: the caller must reset all session state now (main thread; Engine.cpp asserts it).
    bool OnLoadStart() noexcept;
    void OnLoadEnd(bool success) noexcept;  // F4SE kPostLoadGame (its data is the success flag)
    void OnNewGame() noexcept;              // F4SE kNewGame
    // A cell attached while no game was loaded: a coc from the main menu's console (no load messages are sent then).
    void OnCellAttached() noexcept;
    // Once per safe point. True when injection just opened.
    bool OnFrame(int settleFrames) noexcept;

    Phase Current() const noexcept { return phase_.load(std::memory_order_acquire); }
    bool InjectionAllowed() const noexcept { return Current() == Phase::Active; }
    std::uint64_t Generation() const noexcept { return generation_.load(std::memory_order_acquire); }

private:
    std::atomic<Phase> phase_{Phase::Boot};
    std::atomic<std::uint64_t> generation_{1};
    int settled_{0};  // frames counted in Settling (main thread)
};

std::string_view Name(LoadState::Phase phase) noexcept;

}  // namespace fobj
