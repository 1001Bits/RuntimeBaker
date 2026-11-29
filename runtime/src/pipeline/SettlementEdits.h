// Faster Objects FO4: workshop edits waiting to settle. A settlement cell gets its snapshot again once no edit has touched it for a
// while (the player places, moves and scraps in bursts), so the worker bakes the row while the player is still there and the next
// visit finds the settlement as it was left, not the bake from before the edit. Main thread. Pure.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace fobj::pipeline {

class SettlementEdits {
public:
    explicit SettlementEdits(std::uint64_t quietMs) noexcept : quietMs_(quietMs) {}

    // An edit in this cell at nowMs: its wait starts over. Cell 0 (not known) is ignored.
    void Note(std::uint32_t cell, std::uint64_t nowMs) {
        if (!cell) return;
        for (auto& row : pending_) {
            if (row.first == cell) {
                row.second = nowMs;
                return;
            }
        }
        pending_.emplace_back(cell, nowMs);
    }

    // The cells no edit has touched for quietMs, in the order of their first edit; they are taken out.
    std::vector<std::uint32_t> Due(std::uint64_t nowMs) {
        std::vector<std::uint32_t> due;
        for (const auto& [cell, last] : pending_)
            if (nowMs >= last && nowMs - last >= quietMs_) due.push_back(cell);
        std::erase_if(pending_, [&](const auto& row) { return std::find(due.begin(), due.end(), row.first) != due.end(); });
        return due;
    }

    void Clear() noexcept { pending_.clear(); }
    bool Empty() const noexcept { return pending_.empty(); }
    std::size_t Size() const noexcept { return pending_.size(); }

private:
    std::uint64_t quietMs_;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> pending_;  // cell, its last edit
};

}  // namespace fobj::pipeline
