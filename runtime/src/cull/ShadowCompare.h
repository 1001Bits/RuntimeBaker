// Faster Objects FO4: bVisShadowCompare: what a table would hide against what previs really left, with previs on and driving the frame and the table hiding nothing. Engine free.
//
// Previs's result is the engine's own: DrawWorld::DoUmbraQuery runs before DrawWorld::MainAccum and fills BSPreCulledObjects::PreCulledIDA, the list AddToCullingGroup feeds to the main
// view, and PreCulledShadowIDA, the list AddToShadowCullingGroup feeds to the sun. An id's high byte 0xFD marks a chunk (PrevisIdOfChunk). A chunk in the list is one previs shows; a chunk
// not in it is one previs hides. Previs's query is a tight frustum, so it also "hides" whatever is out of view: the groups are reported for all covered chunks and for those in the view
// frustum alone, and only the latter says anything about occlusion.
//
// The four groups, for the chunks the table covers this frame:
//   bothHide    both hide it
//   previsOnly  previs hides it, the table shows it: what the table is missing
//   tableOnly   the table hides it, previs shows it: a likely false cull, or previs being generous
//   bothShow    both show it
// The sun's list is held against the same answer. The table answers for the main camera, so "tableOnly" there means only that the sun's list holds a chunk the main view would not draw.
//
// All of it goes out as text at the end of the counter file (Counters::SetExtraLines), so nothing here exists unless the mode is on.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/Culler.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fobj::cull {

// A chunk as this mode needs it, read at the safe point: the engine's id for it, ours, and its bound. No pointer into the scene: a cell can leave between two scans.
struct ShadowChunk {
    std::uint32_t previsId{0};
    ChunkId id;
    Bound bound;
};

class ShadowCompare {
public:
    enum Group : std::uint32_t { kBothHide, kPrevisOnly, kTableOnly, kBothShow, kGroups };
    static constexpr std::size_t kWorstListed = 64;

    struct Four {
        std::array<std::uint64_t, kGroups> all{}, inView{};
    };
    struct Tally {
        std::uint64_t frames{0}, answered{0}, uncovered{0}, unknownIds{0};
        Four main, sun;
    };
    // A chunk of "table hides, previs shows".
    struct Worst {
        ChunkId id;
        std::uint64_t frames{0}, inViewFrames{0};
        Bound bound;
        std::array<float, 3> lastEye{};  // where the camera last stood when it happened in view, or at all if never
    };

    // sunAvailable: the sun's list can be read on this game version. historyLimit: per-second lines kept.
    ShadowCompare(bool sunAvailable, std::size_t historyLimit);

    // One frame. main, sun: the engine's lists as they stand, any ids.
    void Begin(std::span<const std::uint32_t> main, std::span<const std::uint32_t> sun, const std::array<float, 3>& eye);
    // Per chunk of the attached cells, when the table answers this frame. table: what it would do (Untested: it does not cover this chunk). inView: its bound touches the view frustum.
    void Chunk(const ShadowChunk& chunk, Verdict table, bool inView);
    void End(bool answered);
    // A frame with previs off: nothing to compare.
    void PrevisOff() noexcept { ++previsOff_; }
    // This frame's main list, after Begin: does it hold the id?
    bool MainShows(std::uint32_t previsId) const noexcept;

    // Once a second: closes the second's line.
    void Roll();
    // Totals, the worst chunks, then a line per second, newest first.
    std::string Text() const;

    const Tally& Total() const noexcept { return total_; }
    std::uint64_t PrevisOffFrames() const noexcept { return previsOff_; }
    std::vector<Worst> WorstChunks(std::size_t count) const;  // most frames in view first, then most frames

private:
    void Count(Four& four, bool shows, bool hides, bool inView) noexcept;

    bool sunAvailable_;
    std::size_t historyLimit_;
    std::vector<std::uint32_t> mainIds_, sunIds_;
    std::size_t chunkIds_{0}, matched_{0};
    std::array<float, 3> eye_{};
    Tally total_, second_;
    std::uint64_t previsOff_{0}, secondIndex_{0};
    std::unordered_map<std::uint64_t, Worst> worst_;
    std::deque<std::string> lines_;
};

// sVisPrevisDumpFile: what previs hid, chunk by chunk, once per listed camera position, for the offline count of which of a table's hidden chunks previs hides too.
// The bitsets run over the answering table's bits (NeighborRow order). A bit is set only for a chunk that is attached and the table answers for; the first bitset: previs left it
// out of its main list this frame; the second: its sphere is in the view frustum. Hex text: bit i is bit (i % 8) of byte (i / 8), two lower-case digits a byte.
class PrevisDump {
public:
    static constexpr float kRadius = 64.f;
    // Lines "name cell x y z yaw"; '#' starts a comment. Returns a warning per line it cannot read (that line is skipped).
    std::vector<std::string> Parse(std::string_view text);
    std::size_t Size() const noexcept { return positions_.size(); }
    std::size_t Written() const noexcept { return written_; }
    // The first listed position within kRadius of the eye not written yet; -1: none.
    std::int32_t Due(const std::array<float, 3>& eye) const noexcept;
    // One record: Start with the table's bit count, Mark per chunk, Finish with where it stood. Finish returns the two lines and marks the position written.
    void Start(std::uint32_t bits);
    void Mark(std::uint32_t bit, bool previsHid, bool inView) noexcept;
    std::array<std::string, 2> Finish(std::int32_t index, const std::array<float, 3>& eye, float yawDegrees, std::uint32_t tableCell);

private:
    struct Position {
        std::array<float, 3> eye{};
        bool written{false};
    };
    std::vector<Position> positions_;
    std::vector<std::uint8_t> hid_, inView_;
    std::uint32_t bits_{0};
    std::size_t written_{0};
};

}  // namespace fobj::cull
