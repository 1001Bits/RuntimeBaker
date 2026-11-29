// Faster Objects FO4: bVisShadowCompare (see ShadowCompare.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/ShadowCompare.h"

#include <algorithm>
#include <charconv>
#include <format>

namespace fobj::cull {
namespace {

constexpr std::uint32_t kChunkIdByte = 0xFDu;

// Sorted and without repeats: a list holds an id once per query job's result at most, but nothing here depends on it.
void TakeIds(std::vector<std::uint32_t>& out, std::span<const std::uint32_t> ids) {
    out.assign(ids.begin(), ids.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

std::string FourText(const char* name, const ShadowCompare::Four& four) {
    return std::format("cull.shadow.{0}.bothHide={1}\ncull.shadow.{0}.previsOnly={2}\ncull.shadow.{0}.tableOnly={3}\ncull.shadow.{0}.bothShow={4}\n"
                       "cull.shadow.{0}.view.bothHide={5}\ncull.shadow.{0}.view.previsOnly={6}\ncull.shadow.{0}.view.tableOnly={7}\ncull.shadow.{0}.view.bothShow={8}\n",
                       name, four.all[ShadowCompare::kBothHide], four.all[ShadowCompare::kPrevisOnly], four.all[ShadowCompare::kTableOnly], four.all[ShadowCompare::kBothShow], four.inView[ShadowCompare::kBothHide],
                       four.inView[ShadowCompare::kPrevisOnly], four.inView[ShadowCompare::kTableOnly], four.inView[ShadowCompare::kBothShow]);
}

std::string FourColumns(const ShadowCompare::Four& four) {
    return std::format("{} {} {} {} {} {} {} {}", four.all[ShadowCompare::kBothHide], four.all[ShadowCompare::kPrevisOnly], four.all[ShadowCompare::kTableOnly], four.all[ShadowCompare::kBothShow], four.inView[ShadowCompare::kBothHide],
                       four.inView[ShadowCompare::kPrevisOnly], four.inView[ShadowCompare::kTableOnly], four.inView[ShadowCompare::kBothShow]);
}

}  // namespace

ShadowCompare::ShadowCompare(bool sunAvailable, std::size_t historyLimit) : sunAvailable_(sunAvailable), historyLimit_(historyLimit) {}

void ShadowCompare::Begin(std::span<const std::uint32_t> main, std::span<const std::uint32_t> sun, const std::array<float, 3>& eye) {
    TakeIds(mainIds_, main);
    TakeIds(sunIds_, sun);
    chunkIds_ = static_cast<std::size_t>(std::count_if(mainIds_.begin(), mainIds_.end(), [](std::uint32_t id) { return id >> 24 == kChunkIdByte; }));
    matched_ = 0;
    eye_ = eye;
}

bool ShadowCompare::MainShows(std::uint32_t previsId) const noexcept { return std::binary_search(mainIds_.begin(), mainIds_.end(), previsId); }

void ShadowCompare::Count(Four& four, bool shows, bool hides, bool inView) noexcept {
    const Group group = hides ? (shows ? kTableOnly : kBothHide) : (shows ? kBothShow : kPrevisOnly);
    ++four.all[group];
    if (inView) ++four.inView[group];
}

void ShadowCompare::Chunk(const ShadowChunk& chunk, Verdict table, bool inView) {
    const bool mainShows = std::binary_search(mainIds_.begin(), mainIds_.end(), chunk.previsId);
    if (mainShows) ++matched_;
    if (table == Verdict::Untested) {
        ++total_.uncovered;
        ++second_.uncovered;
        return;
    }
    const bool hides = table == Verdict::Hidden;
    Count(total_.main, mainShows, hides, inView);
    Count(second_.main, mainShows, hides, inView);
    if (sunAvailable_) {
        const bool sunShows = std::binary_search(sunIds_.begin(), sunIds_.end(), chunk.previsId);
        Count(total_.sun, sunShows, hides, inView);
        Count(second_.sun, sunShows, hides, inView);
    }
    if (hides && mainShows) {
        auto& worst = worst_[(std::uint64_t{chunk.id.cell} << 32) | chunk.id.index];
        worst.id = chunk.id;
        worst.bound = chunk.bound;
        ++worst.frames;
        if (inView) ++worst.inViewFrames;
        if (inView || !worst.inViewFrames) worst.lastEye = eye_;
    }
}

void ShadowCompare::End(bool answered) {
    ++total_.frames;
    ++second_.frames;
    if (!answered) return;
    ++total_.answered;
    ++second_.answered;
    // Chunk ids in the engine's list that no attached cell's chunk accounts for: the check on the id mapping itself.
    const std::uint64_t unknown = chunkIds_ > matched_ ? chunkIds_ - matched_ : 0;
    total_.unknownIds += unknown;
    second_.unknownIds += unknown;
}

void ShadowCompare::Roll() {
    if (historyLimit_) {
        std::string line = std::format("cull.shadow.history={} {:.0f} {:.0f} {:.0f} {} {} {} {} {}", secondIndex_, eye_[0], eye_[1], eye_[2], second_.frames, second_.answered, second_.uncovered, second_.unknownIds, FourColumns(second_.main));
        if (sunAvailable_) line += " " + FourColumns(second_.sun);
        line += "\n";
        lines_.push_front(std::move(line));
        while (lines_.size() > historyLimit_) lines_.pop_back();
    }
    ++secondIndex_;
    second_ = Tally{};
}

std::vector<std::string> PrevisDump::Parse(std::string_view text) {
    std::vector<std::string> warnings;
    positions_.clear();
    written_ = 0;
    std::size_t lineNo = 0;
    while (!text.empty()) {
        const auto end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        ++lineNo;
        if (const auto comment = line.find('#'); comment != std::string_view::npos) line = line.substr(0, comment);
        std::vector<std::string_view> tokens;
        std::size_t at = 0;
        while (at < line.size()) {
            while (at < line.size() && (line[at] == ' ' || line[at] == '\t' || line[at] == '\r')) ++at;
            const std::size_t first = at;
            while (at < line.size() && line[at] != ' ' && line[at] != '\t' && line[at] != '\r') ++at;
            if (at > first) tokens.push_back(line.substr(first, at - first));
        }
        if (tokens.empty()) continue;
        Position position;
        bool good = tokens.size() >= 6;
        for (std::size_t k = 0; good && k < 3; ++k) {
            const auto& token = tokens[2 + k];
            const auto parsed = std::from_chars(token.data(), token.data() + token.size(), position.eye[k]);
            good = parsed.ec == std::errc{} && parsed.ptr == token.data() + token.size();
        }
        if (!good) {
            warnings.push_back(std::format("line {}: not 'name cell x y z yaw'", lineNo));
            continue;
        }
        positions_.push_back(position);
    }
    return warnings;
}

std::int32_t PrevisDump::Due(const std::array<float, 3>& eye) const noexcept {
    for (std::size_t i = 0; i < positions_.size(); ++i) {
        if (positions_[i].written) continue;
        const float dx = positions_[i].eye[0] - eye[0], dy = positions_[i].eye[1] - eye[1], dz = positions_[i].eye[2] - eye[2];
        if (dx * dx + dy * dy + dz * dz <= kRadius * kRadius) return static_cast<std::int32_t>(i);
    }
    return -1;
}

void PrevisDump::Start(std::uint32_t bits) {
    bits_ = bits;
    hid_.assign((std::size_t{bits} + 7) / 8, 0);
    inView_.assign(hid_.size(), 0);
}

void PrevisDump::Mark(std::uint32_t bit, bool previsHid, bool inView) noexcept {
    if (bit >= bits_) return;
    const auto mask = static_cast<std::uint8_t>(1u << (bit & 7u));
    if (previsHid) hid_[bit >> 3] |= mask;
    if (inView) inView_[bit >> 3] |= mask;
}

std::array<std::string, 2> PrevisDump::Finish(std::int32_t index, const std::array<float, 3>& eye, float yawDegrees, std::uint32_t tableCell) {
    const auto hex = [](const std::vector<std::uint8_t>& bytes) {
        static constexpr char kDigits[] = "0123456789abcdef";
        std::string text;
        text.reserve(bytes.size() * 2);
        for (const auto byte : bytes) {
            text += kDigits[byte >> 4];
            text += kDigits[byte & 15u];
        }
        return text;
    };
    if (index >= 0 && static_cast<std::size_t>(index) < positions_.size() && !positions_[static_cast<std::size_t>(index)].written) {
        positions_[static_cast<std::size_t>(index)].written = true;
        ++written_;
    }
    return {std::format("cull.shadow.previsDump={} {:.1f} {:.1f} {:.1f} {:.1f} {:08X} {} {}", index, eye[0], eye[1], eye[2], yawDegrees, tableCell, bits_, hex(hid_)),
            std::format("cull.shadow.previsDumpInView={} {}", index, hex(inView_))};
}

std::vector<ShadowCompare::Worst> ShadowCompare::WorstChunks(std::size_t count) const {
    std::vector<Worst> all;
    all.reserve(worst_.size());
    for (const auto& [key, worst] : worst_) all.push_back(worst);
    const auto first = [](const Worst& a, const Worst& b) {
        if (a.inViewFrames != b.inViewFrames) return a.inViewFrames > b.inViewFrames;
        if (a.frames != b.frames) return a.frames > b.frames;
        return a.id.cell != b.id.cell ? a.id.cell < b.id.cell : a.id.index < b.id.index;
    };
    const auto keep = std::min(count, all.size());
    std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(keep), all.end(), first);
    all.resize(keep);
    return all;
}

std::string ShadowCompare::Text() const {
    std::string out = std::format("cull.shadow.frames={}\ncull.shadow.framesAnswered={}\ncull.shadow.framesPrevisOff={}\ncull.shadow.chunkFramesUncovered={}\ncull.shadow.unknownIds={}\ncull.shadow.tableOnlyChunks={}\n", total_.frames, total_.answered, previsOff_,
                                  total_.uncovered, total_.unknownIds, worst_.size());
    out += FourText("main", total_.main);
    if (sunAvailable_) out += FourText("sun", total_.sun);
    out += "cull.shadow.worst.columns=cell index frames inViewFrames x y z radius lastEyeX lastEyeY lastEyeZ\n";
    for (const auto& worst : WorstChunks(kWorstListed)) {
        out += std::format("cull.shadow.worst={:08X} {} {} {} {:.0f} {:.0f} {:.0f} {:.0f} {:.0f} {:.0f} {:.0f}\n", worst.id.cell, worst.id.index, worst.frames, worst.inViewFrames, worst.bound.center[0], worst.bound.center[1], worst.bound.center[2], worst.bound.radius,
                           worst.lastEye[0], worst.lastEye[1], worst.lastEye[2]);
    }
    out += "cull.shadow.history.columns=second eyeX eyeY eyeZ frames answered uncovered unknownIds mainBothHide mainPrevisOnly mainTableOnly mainBothShow mainViewBothHide mainViewPrevisOnly mainViewTableOnly mainViewBothShow";
    if (sunAvailable_) out += " sunBothHide sunPrevisOnly sunTableOnly sunBothShow sunViewBothHide sunViewPrevisOnly sunViewTableOnly sunViewBothShow";
    out += "\n";
    for (const auto& line : lines_) out += line;
    return out;
}

}  // namespace fobj::cull
