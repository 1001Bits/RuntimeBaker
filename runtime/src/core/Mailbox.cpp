// Faster Objects FO4: the lab driver's mailbox (see Mailbox.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Mailbox.h"

#include "Json.h"

#include <charconv>
#include <cmath>
#include <format>

namespace fobj::mailbox {
namespace {
using bake::Json;
using bake::JsonQuote;

// Lines without their end ('\n', and a '\r' before it).
std::vector<std::string_view> Lines(std::string_view text) {
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.push_back(line);
        if (end == std::string_view::npos) break;
        text.remove_prefix(end + 1);
    }
    return out;
}

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool StartsWithWord(std::string_view line, std::string_view word) noexcept {
    if (line.size() < word.size()) return false;
    for (std::size_t i = 0; i < word.size(); ++i) {
        char c = line[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        if (c != word[i]) return false;
    }
    return line.size() == word.size() || line[word.size()] == ' ' || line[word.size()] == '\t';
}

std::string Triple(bool has, const float* v) {
    if (!has) return "null";
    for (int i = 0; i < 3; ++i)
        if (!std::isfinite(v[i])) return "null";
    return std::format("[{:.6f},{:.6f},{:.6f}]", v[0], v[1], v[2]);
}

// The object's member when the text parses as a JSON object.
std::optional<Json> Member(std::string_view text, std::string_view key) {
    if (text.empty()) return std::nullopt;
    try {
        const auto json = Json::Parse(text);
        if (!json.IsObject()) return std::nullopt;
        if (const auto* value = json.Get(key)) return *value;
    } catch (...) {
    }
    return std::nullopt;
}

}  // namespace

std::uint64_t SequenceOf(std::string_view text) noexcept {
    try {
        const auto lines = Lines(text);
        if (lines.empty()) return 0;
        std::uint64_t sequence = 0;
        const auto first = Trim(lines.front());
        const auto parsed = std::from_chars(first.data(), first.data() + first.size(), sequence);
        return parsed.ec == std::errc{} && parsed.ptr == first.data() + first.size() ? sequence : 0;
    } catch (...) {
        return 0;
    }
}

std::optional<Batch> ParseBatch(std::string_view text, std::uint64_t last) {
    if (text.empty() || text.size() > kMaxFileBytes) return std::nullopt;
    const auto sequence = SequenceOf(text);
    if (!sequence || sequence <= last) return std::nullopt;
    Batch batch;
    batch.sequence = sequence;
    const auto lines = Lines(text);
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const auto line = lines[i];
        if (Trim(line).empty() || line.front() == '#') continue;
        if (line.size() > kMaxLineBytes || batch.lines.size() >= kMaxLines || line.find('\0') != std::string_view::npos) {
            batch.valid = false;
            batch.lines.clear();
            break;
        }
        batch.lines.emplace_back(line);
    }
    return batch;
}

LineKind Classify(std::string_view line) noexcept {
    const auto trimmed = Trim(line);
    if (trimmed == "@status") return LineKind::Status;
    if (!trimmed.empty() && trimmed.front() == '@') return LineKind::Directive;
    return LineKind::Console;
}

bool MovesPlayer(std::string_view line) noexcept {
    const auto trimmed = Trim(line);
    for (const auto word : {"coc", "cow", "centeroncell", "centeronworld"})
        if (StartsWithWord(trimmed, word)) return true;
    return false;
}

std::string StateJson(const State& s) {
    return std::format("{{\"readable\":true,\"main_menu\":{},\"loading\":{},\"console\":{},\"menus_read\":{},\"player\":{},\"player_3d\":{},"
                       "\"world_ready\":{},\"cell_id\":{},\"cell_attached\":{},\"position\":{},\"angles_radians\":{},\"thread\":{},\"tick_ms\":{},"
                       "\"driver\":{}}}",
                       s.mainMenu, s.loading, s.console, s.menusRead, s.player, s.player3d, WorldReady(s), s.cell, s.cellAttached,
                       Triple(s.hasPosition, s.position), Triple(s.hasPosition, s.angles), s.thread, s.tickMs, JsonQuote(kDriverName));
}

std::string AckJson(std::uint64_t sequence, std::size_t executed, std::size_t requested, std::string_view error, std::string_view stateJson) {
    return std::format("{{\"sequence\":{},\"executed\":{},\"requested\":{},\"error\":{},\"state\":{}}}", sequence, executed, requested, JsonQuote(error),
                       stateJson.empty() ? std::string_view("null") : stateJson);
}

std::string ErrorAckJson(std::uint64_t sequence, std::string_view error) {
    return std::format("{{\"sequence\":{},\"error\":{}}}", sequence, JsonQuote(error));
}

std::string ReadyJson(std::uint32_t pid, std::string_view runtime) {
    return std::format("{{\"ok\":true,\"driver\":{},\"pid\":{},\"runtime\":{}}}", JsonQuote(kDriverName), pid, JsonQuote(runtime));
}

bool OtherDriverAnswers(std::string_view probeLoaded, std::string_view ready) noexcept {
    try {
        if (const auto ok = Member(probeLoaded, "ok"); ok && ok->IsBool() && ok->AsBool()) return true;
        const auto ok = Member(ready, "ok");
        if (!ok || !ok->IsBool() || !ok->AsBool()) return false;
        const auto driver = Member(ready, "driver");
        return !driver || !driver->IsString() || driver->AsString() != kDriverName;
    } catch (...) {
        return true;  // cannot tell: stay out
    }
}

void MoveWatch::Start(std::uint32_t fromCell, std::uint64_t nowMs) noexcept {
    active_ = true;
    gap_ = arrived_ = false;
    from_ = fromCell;
    start_ = nowMs;
    arrivedAt_ = 0;
}

bool MoveWatch::Update(const State& state, std::uint64_t nowMs) noexcept {
    if (!active_) return false;
    const bool ready = WorldReady(state);
    if (!ready) gap_ = true;
    const bool there = ready && (state.cell != from_ || gap_);
    if (!there) {
        arrived_ = false;
    } else if (!arrived_) {
        arrived_ = true;
        arrivedAt_ = nowMs;
    }
    if ((arrived_ && nowMs - arrivedAt_ >= kSettleMs) || nowMs - start_ >= kTimeoutMs) active_ = false;
    return active_;
}

}  // namespace fobj::mailbox
