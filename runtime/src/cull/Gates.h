// Faster Objects FO4: the culler's cost gates, ported from our Skyrim plugin. Measured in Skyrim only; nothing here has been
// measured in Fallout 4 yet. Engine free.
// - FramePacer: Hi-Z pays only while frames are slow enough. Uncapped Skyrim interiors at about 300 fps (3.4 ms) lost 1.5-3% with
//   it, exteriors at 5.9-9.5 ms gained 6-16%.
// - YieldGate: Hi-Z pays only when it hides enough. A Whiterun view hiding 4 of 2,424 objects was 3.7% slower than without it.
// - VerdictCache: what is known about an object already, read in place of testing it.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>

namespace fobj::cull {

// The smoothed frame time switches the culler on at minFrameMs and off below 90% of that; 0 keeps it always on.
struct FramePacer {
    float minFrameMs{0.f};
    double frameMs{0.0};
    bool on{true};
    // Once per frame with the interval since the previous frame (0: unknown); true when the culler works this frame.
    bool Step(double intervalMs) {
        if (intervalMs > 0.0 && intervalMs < 250.0) frameMs = frameMs > 0.0 ? frameMs * 0.9 + intervalMs * 0.1 : intervalMs;
        if (!(minFrameMs > 0.f)) {
            on = true;
            return true;
        }
        if (on && frameMs < minFrameMs * 0.9) on = false;
        else if (!on && frameMs >= minFrameMs) on = true;
        return on;
    }
};

// After lowFrames frames that hid less than minYield of what they tested (with at least minTests tests), only burst frames of
// every interval test; a testing frame that hides enough brings every frame back.
struct YieldGate {
    float minYield{0.f};
    std::uint32_t interval{32}, burst{4}, lowFrames{120}, minTests{64};
    std::uint32_t low{0}, frame{0};
    bool probing{false};
    // Once per frame with the previous frame's counts; true when this frame tests.
    bool Step(std::uint32_t tested, std::uint32_t culled) {
        if (!(minYield > 0.f) || interval < 2 || burst < 1) return true;
        if (tested >= minTests) {
            const bool poor = static_cast<float>(culled) < minYield * static_cast<float>(tested);
            if (!probing) {
                low = poor ? low + 1 : 0;
                if (low >= lowFrames) {
                    probing = true;
                    frame = 0;
                }
            } else if (!poor) {
                probing = false;
                low = 0;
            }
        }
        if (!probing) return true;
        return (frame++ % interval) < burst;
    }
    // What the next Step answers when the frame before it tested nothing (so its counts change nothing): the seat goes into the code ahead of a burst.
    bool WouldTestNext() const noexcept {
        if (!(minYield > 0.f) || interval < 2 || burst < 1 || !probing) return true;
        return (frame % interval) < burst;
    }
};

// The exact audit's order of frames. An audit frame draws with the culler on and its depth is kept. If the camera still holds, the next frame draws with the culler off and is
// compared against it (Compare). The one after that, off as well, is compared against the Compare frame (Control): nothing is hidden in either, so what it counts is the check's own
// noise (TAA beyond its tolerance, wind, anything moving). A camera that moved ends the round; Take hands out a frame once, so a frame that cannot use it loses it.
class ExactSchedule {
public:
    enum class Frame : std::uint8_t { Normal, Compare, Control };
    void AuditFrameKept() noexcept { next_ = Frame::Compare; }
    void CompareFrameKept() noexcept { next_ = Frame::Control; }
    Frame Take() noexcept {
        const Frame frame = next_;
        next_ = Frame::Normal;
        return frame;
    }

private:
    Frame next_{Frame::Normal};
};

// What the seat knows about an object without testing it: one lock-free read of a table that stays in the L2 cache, tens of nanoseconds, in place of the object's owner, its bound test
// and their cache misses. One 64-bit word per slot (key, frame until which it holds, kind), relaxed atomics, 2^14 slots (128 KiB). A key collision or two culling threads writing one
// slot only repeat a test or lose a remembered one; only a Hidden read can hide anything, and that key takes in the object, its bound and the view.
//   Visible: tested again every `interval` frames exactly, at a fixed phase per object, so the tests spread evenly over the frames. (First in-game runs: a period of 1 + hash % 8 per
//     object tested 34% of the objects each frame where 12.5% was asked for, an eighth of them every single frame.) Drawing a visible object is always correct, so this can only cost
//     culling for those frames.
//   NotCandidate: never tested at all (no owner and no chunk, always-draw, skinned, in an ordered group). Drawn, so equally safe.
//   Settled: a fade node found visible whose meshes were all visible or no candidates: the engine adds it whole until the entry runs out (every `interval` frames, as Visible),
//     and then it and its meshes are looked at again. Drawn, so equally safe.
//   Hidden: holds only for the same bound and the same view epoch, which ends as soon as the camera moves. It is what the next test would answer unless an occluder goes away while the
//     camera stands still, and it is asked again every `interval` frames, on top of the grid's own delay of a few frames.
class VerdictCache {
public:
    enum class Cached : std::uint8_t { None, Visible, Hidden, NotCandidate, Settled };
    explicit VerdictCache(std::uint32_t slotsLog2 = 14) : slots_(new std::atomic<std::uint64_t>[std::size_t(1) << slotsLog2]()), shift_(64 - slotsLog2) {}
    // bound: 16 bytes, a world bound (centre, radius).
    // Two slots per object (index and index ^ 1): with one, two objects sharing a slot evicted each other and both were tested
    // every frame (about 6% of 1024 objects in 16384 slots, which broke the one-in-`interval` test rate).
    Cached Look(const void* object, const void* bound, std::uint32_t frame, std::uint32_t epoch) const noexcept {
        const std::uint64_t h = Hash(object);
        const std::size_t first = static_cast<std::size_t>(h >> shift_);
        for (const std::size_t index : {first, first ^ 1u}) {
            const std::uint64_t entry = slots_[index].load(std::memory_order_relaxed);
            if (Remaining(entry, frame) <= 0) continue;
            const auto key = static_cast<std::uint32_t>(entry >> 32);
            const std::uint32_t kind = static_cast<std::uint32_t>(entry) & 3u;
            if (kind == kKindHidden) {
                if (key == HiddenKey(h, bound, epoch)) return Cached::Hidden;
                continue;
            }
            if (kind == kKindNone) continue;
            if (key == PlainKey(h)) return kind == kKindVisible ? Cached::Visible : Cached::NotCandidate;
            if (kind == kKindNotCandidate && key == SettledKey(h)) return Cached::Settled;
        }
        return Cached::None;
    }
    void Visible(const void* object, std::uint32_t frame, std::uint32_t interval) noexcept { Plain(object, frame, interval, kKindVisible); }
    void NotCandidate(const void* object, std::uint32_t frame, std::uint32_t interval) noexcept { Plain(object, frame, interval, kKindNotCandidate); }
    void Settled(const void* object, std::uint32_t frame, std::uint32_t interval) noexcept {
        if (interval < 2) return;
        const std::uint64_t h = Hash(object);
        const std::uint32_t key = SettledKey(h);
        Place(h, frame, key, std::uint64_t(key) << 32 | Until(h, frame, interval) << 2 | kKindNotCandidate);
    }
    void Hidden(const void* object, const void* bound, std::uint32_t frame, std::uint32_t interval, std::uint32_t epoch) noexcept {
        if (interval < 2) return;
        const std::uint64_t h = Hash(object);
        const std::uint32_t key = HiddenKey(h, bound, epoch);
        Place(h, frame, key, std::uint64_t(key) << 32 | Until(h, frame, interval) << 2 | kKindHidden);
    }

private:
    static constexpr std::uint32_t kKindNone = 0, kKindVisible = 1, kKindHidden = 2, kKindNotCandidate = 3;
    static std::uint32_t PlainKey(std::uint64_t h) noexcept { return static_cast<std::uint32_t>(h) | 1u; }
    static std::uint32_t SettledKey(std::uint64_t h) noexcept { return PlainKey(h) ^ 2u; }
    // Frames left before the entry runs out; 0 or less means free.
    static std::int32_t Remaining(std::uint64_t entry, std::uint32_t frame) noexcept {
        return static_cast<std::int32_t>((static_cast<std::uint32_t>(entry) & ~3u) - (frame << 2));
    }
    void Plain(const void* object, std::uint32_t frame, std::uint32_t interval, std::uint32_t kind) noexcept {
        if (interval < 2) return;
        const std::uint64_t h = Hash(object);
        Place(h, frame, PlainKey(h), std::uint64_t(PlainKey(h)) << 32 | Until(h, frame, interval) << 2 | kind);
    }
    // The object's own slot first (its plain key or the key being stored), then a free one, then the one running out sooner.
    void Place(std::uint64_t h, std::uint32_t frame, std::uint32_t key, std::uint64_t value) noexcept {
        const std::size_t first = static_cast<std::size_t>(h >> shift_), second = first ^ 1u;
        const std::uint64_t a = slots_[first].load(std::memory_order_relaxed), b = slots_[second].load(std::memory_order_relaxed);
        const auto owns = [&](std::uint64_t entry) {
            const auto stored = static_cast<std::uint32_t>(entry >> 32);
            return (static_cast<std::uint32_t>(entry) & 3u) != kKindNone && (stored == key || stored == PlainKey(h) || stored == SettledKey(h));
        };
        std::size_t target;
        if (owns(a)) target = first;
        else if (owns(b)) target = second;
        else if (Remaining(a, frame) <= 0) target = first;
        else if (Remaining(b, frame) <= 0) target = second;
        else target = Remaining(a, frame) <= Remaining(b, frame) ? first : second;
        slots_[target].store(value, std::memory_order_relaxed);
    }
    // The next frame of this object's phase: always 1 to `interval` frames away, exactly `interval` for an object tested on its phase.
    static std::uint32_t Until(std::uint64_t h, std::uint32_t frame, std::uint32_t interval) noexcept {
        const auto phase = static_cast<std::uint32_t>((h >> 40) % interval);
        return (frame + (interval - (frame + phase) % interval)) & 0x3FFFFFFFu;
    }
    static std::uint32_t HiddenKey(std::uint64_t h, const void* bound, std::uint32_t epoch) noexcept {
        std::uint32_t v[4];
        std::memcpy(v, bound, sizeof v);
        const std::uint64_t mixed = h ^ (std::uint64_t(v[0]) * 0x9E3779B97F4A7C15ull) ^ (std::uint64_t(v[1]) * 0xC2B2AE3D27D4EB4Full) ^ (std::uint64_t(v[2]) * 0x165667B19E3779F9ull) ^
                                    (std::uint64_t(v[3]) * 0xFF51AFD7ED558CCDull) ^ (std::uint64_t(epoch) * 0xC4CEB9FE1A85EC53ull);
        return static_cast<std::uint32_t>(mixed >> 32) | 1u;
    }
    static std::uint64_t Hash(const void* object) noexcept {
        std::uint64_t h = reinterpret_cast<std::uintptr_t>(object);
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdull;
        h ^= h >> 33;
        h *= 0xc4ceb9fe1a85ec53ull;
        h ^= h >> 33;
        return h;
    }
    std::unique_ptr<std::atomic<std::uint64_t>[]> slots_;
    std::uint32_t shift_;
};

}  // namespace fobj::cull
