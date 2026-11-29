// Faster Objects FO4: the culler's values per second, as text lines at the end of the plugin's counter file (Counters::SetExtraLines): the
// newest second's values by name, then one line per second, newest first, so a lab run keeps its whole history even when it copies the
// file only at the end (and the 64 KiB shared memory copy loses the oldest lines first). Engine free.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <format>
#include <string>

namespace fobj::cull {

struct SecondSample {
    std::uint64_t second{0};                  // seconds since the first active frame
    std::uint32_t frames{0};                  // frames the seat saw in this second
    std::uint32_t activeFrames{0};            // of those, frames the culler worked
    std::uint64_t tested{0}, hidden{0};       // fade nodes and meshes together
    std::uint64_t falseCulls{0};              // from the audit
    // Milliseconds per frame the culler worked. gridMs: the helper thread's build; testsMs: all culling threads' time in the seat, from every
    // 7th frame; readbackMs: the main thread before the frame's culling (reading results, handing work over), per frame of the second, worked
    // or not; captureMs: the main thread after the world pass (issuing the GPU work); gpuMs: the GPU's time for that work (timestamps, what has come back).
    double gridMs{0.0}, testsMs{0.0}, readbackMs{0.0}, captureMs{0.0}, gpuMs{0.0};
    // By who pays, per frame worked. mainMs: the main and render thread's own time per frame of the second, worked or not (the readback, the capture and the safe point's
    // scan, each once), what the 0.05 ms target is about. workerMs: the helper thread's grid builds. seatMs (the same as testsMs): the culling threads' whole path
    // through the hooks, inert calls included; they run in parallel while the main thread waits for them.
    double mainMs{0.0}, workerMs{0.0}, seatMs{0.0}, safePointMs{0.0};
    // What a rested frame still pays: the frames the gates or anything else kept the culler out of. Those frames have no grid, no readback, no capture and no GPU work; what is left is the
    // main thread's gates and the hooks' inert path on the culling threads.
    std::uint32_t restFrames{0};
    double restMainMs{0.0}, restSeatMs{0.0};
    double seatCalls{0.0}, restSeatCalls{0.0};  // calls through the hooks per frame, from the sampled frames
};

class SecondHistory {
public:
    explicit SecondHistory(std::size_t limit = 900) : limit_(limit) {}
    void SetLimit(std::size_t limit) { limit_ = limit; }
    void Push(const SecondSample& sample) {
        last_ = sample;
        lines_.push_front(std::format("cull.history={} {} {} {} {} {} {:.3f} {:.3f} {:.3f} {:.3f} {:.3f}\n", sample.second, sample.frames, sample.activeFrames, sample.tested, sample.hidden, sample.falseCulls,
                                      sample.gridMs, sample.testsMs, sample.readbackMs, sample.captureMs, sample.gpuMs));
        while (lines_.size() > limit_) lines_.pop_back();
    }
    std::string Text() const {
        std::string out = std::format(
            "cull.frameMs.main={:.4f}\ncull.frameMs.worker={:.4f}\ncull.frameMs.seat={:.4f}\ncull.frameMs.safePoint={:.4f}\ncull.frameMs.restMain={:.4f}\ncull.frameMs.restSeat={:.4f}\n"
            "cull.perSecond.restFrames={}\ncull.perFrame.seatCalls={:.0f}\ncull.perFrame.restSeatCalls={:.0f}\n",
            last_.mainMs, last_.workerMs, last_.seatMs, last_.safePointMs, last_.restMainMs, last_.restSeatMs, last_.restFrames, last_.seatCalls, last_.restSeatCalls);
        out += std::format(
            "cull.perSecond.frames={}\ncull.perSecond.activeFrames={}\ncull.perSecond.tested={}\ncull.perSecond.hidden={}\ncull.perSecond.falseCulls={}\n"
            "cull.frameMs.grid={:.3f}\ncull.frameMs.tests={:.3f}\ncull.frameMs.readback={:.3f}\ncull.frameMs.capture={:.3f}\ncull.frameMs.gpu={:.3f}\n"
            "cull.history.columns=second frames activeFrames tested hidden falseCulls gridMs testsMs readbackMs captureMs gpuMs\n",
            last_.frames, last_.activeFrames, last_.tested, last_.hidden, last_.falseCulls, last_.gridMs, last_.testsMs, last_.readbackMs, last_.captureMs, last_.gpuMs);
        for (const auto& line : lines_) out += line;
        return out;
    }
    std::size_t Size() const noexcept { return lines_.size(); }

private:
    std::size_t limit_;
    SecondSample last_;
    std::deque<std::string> lines_;
};

}  // namespace fobj::cull
