// Faster Objects FO4: the lab driver's mailbox, engine free (the game side is src/plugin/LabDriver.cpp). LAB ONLY: it speaks the bench
// probe's protocol (DTLBenchFO4; the harness's census_run.Runner.command) for a runtime the probe refuses (VR 1.2.72), so the existing
// harness drives that game unchanged. Nothing here runs unless DTL_BENCH_DIR is set and [Lab] bLabDriver=1.
//   <dir>\commands.cmd: line 1 a sequence number above the last one, then console lines ('#' and empty lines skipped, at most 64 lines of
//     at most 2048 bytes). '@status' asks for the state only; any other '@' directive is the probe's own and fails the batch here.
//   <dir>\<n>.ack.json: {"sequence":n,"executed":k,"requested":m,"error":"...","state":{...}}; the harness takes executed == requested and
//     an empty error as success. "loading menu still open after 40 s" is the probe's answer to a batch a load held back: the harness waits on.
//   <dir>\ready.json: {"ok":true,"driver":"FasterObjectsFO4","pid":...} once this driver answers. A probe that answers itself (its
//     probe-loaded.json, or a ready.json with ok true from another driver) keeps this one out.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fobj::mailbox {

inline constexpr std::size_t kMaxLines = 64, kMaxLineBytes = 2048, kMaxFileBytes = 256 * 1024;
inline constexpr std::string_view kDriverName = "RuntimeBaker";
inline constexpr std::string_view kLoadingError = "loading menu still open after 40 s";

struct Batch {
    std::uint64_t sequence{0};
    bool valid{true};  // false: an ack with an error is due, nothing runs
    std::vector<std::string> lines;
};
// The file's text: a batch when its sequence is above `last`; nothing when the file holds no new batch (an old or unreadable header).
std::optional<Batch> ParseBatch(std::string_view text, std::uint64_t last);
// The sequence the file holds (line 1), or 0: what an earlier run left is never run.
std::uint64_t SequenceOf(std::string_view text) noexcept;

enum class LineKind : std::uint8_t { Status, Console, Directive };
LineKind Classify(std::string_view line) noexcept;
// A console line that moves the player to another cell or world (coc, cow and their long names).
bool MovesPlayer(std::string_view line) noexcept;

// What the harness reads of the game, under the probe's names.
struct State {
    bool mainMenu{false}, loading{false}, console{false};
    bool menusRead{false};  // main_menu, loading and console come from the UI's menus (else from the load phases)
    bool player{false}, player3d{false}, cellAttached{false};
    std::uint32_t cell{0};
    bool hasPosition{false};
    float position[3]{}, angles[3]{};
    std::uint64_t tickMs{0};
    std::uint32_t thread{0};
};
// The player stands with 3D in an attached cell, and no main menu or load is up: the probe's world_ready.
constexpr bool WorldReady(const State& s) noexcept { return s.player && s.player3d && s.cell != 0 && s.cellAttached && !s.mainMenu && !s.loading; }
std::string StateJson(const State& state);
std::string AckJson(std::uint64_t sequence, std::size_t executed, std::size_t requested, std::string_view error, std::string_view stateJson);
std::string ErrorAckJson(std::uint64_t sequence, std::string_view error);
std::string ReadyJson(std::uint32_t pid, std::string_view runtime);

// Another driver answers this mailbox: the probe's probe-loaded.json says ok, or ready.json says ok and names no driver or another one.
// Empty or unparsable texts say nothing.
bool OtherDriverAnswers(std::string_view probeLoaded, std::string_view ready) noexcept;

// After a line that moves the player, the console runs it later (the engine's command queue): until the player stands ready in another
// cell, or in the same one after the world was not ready in between (a coc into the cell the player is in), and kSettleMs more, the
// state says loading. A move that never arrives ends after kTimeoutMs.
class MoveWatch {
public:
    static constexpr std::uint64_t kSettleMs = 2000, kTimeoutMs = 120000;
    void Start(std::uint32_t fromCell, std::uint64_t nowMs) noexcept;
    // The state as read (its loading from the menus or phases); true while the move still counts as loading.
    bool Update(const State& state, std::uint64_t nowMs) noexcept;
    bool Active() const noexcept { return active_; }

private:
    bool active_{false}, gap_{false}, arrived_{false};
    std::uint32_t from_{0};
    std::uint64_t start_{0}, arrivedAt_{0};
};

}  // namespace fobj::mailbox
