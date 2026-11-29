// Faster Objects FO4: size culling, engine free (the game side is SizeCullEngine.cpp). Grass groups and object-LOD shapes of the main view whose bounding
// sphere covers fewer than N pixels at the output resolution are left out of the frame. Our own design (17 Nov 2026): it decides during the main camera's
// culling walk, before the engine registers anything, from the exact major axis of the ellipse a sphere projects to.
//   Pixels: 2 f r sqrt(d^2 - r^2) / (z^2 - r^2), the ellipse's major axis (f: pixels per unit of view tangent, d: the eye's distance to the centre,
//     z: the centre's view depth, r: the radius). Valid while the whole sphere lies beyond the near plane (z - r > near). Never smaller than the
//     sphere's on-screen extent in any direction, so the test can only keep too much. The offline test holds it to the projected silhouette.
//   Quick keep: the major axis is at least 2 f r / d, so (2 f r)^2 >= (T d)^2 proves a sphere large without a root or the view depth.
//   Decide: below N pixels goes; one that went in the frame before stays out until N * ratio, so an object at the edge does not flicker.
//   SkipMemory: what went in the frame before, lock free (one 64-bit word a slot, two slots an object; an entry older than a frame counts as free).
//   ClearList: the engine bytes cleared this frame, set back once the world pass has returned.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/HiZ.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace fobj::cull::sizecull {

// iMode: 0 nothing is hooked, 1 everything is measured and counted and nothing is hidden, 2 small objects are left out.
enum class Mode : std::uint8_t { Off = 0, CountOnly = 1, Skip = 2 };

// The histogram's bins, in output pixels: a tested object under each of these is counted in that bin and every larger one.
inline constexpr std::array<float, 5> kHistogramPixels{2.f, 4.f, 8.f, 16.f, 32.f};

// The main view of one frame as the test needs it, in double: world coordinates reach hundreds of thousands of units.
struct SizeView {
    double eye[3]{};
    double depthRow[4]{};      // row 3 of worldToClip scaled to unit length: a point's view depth is depthRow . (p, 1)
    double focal{0.0};         // pixels per unit of view tangent at the output resolution (the larger of the two axes)
    double nearPlane{0.0};
    double minDistanceSq{0.0}; // nothing whose centre is nearer than fMinDistance goes
    double quickKeep{0.0};     // 4 f^2 / T^2 for the largest pixel count anything is asked about: r^2 * quickKeep >= d^2 proves a sphere larger
};

// False for an orthographic or degenerate view, or no output size: nothing is measured that frame. quickKeepPixels: the largest size anything is
// compared with this frame (the largest threshold times the ratio, or the histogram's top bin).
bool MakeView(const Mat4d& worldToClip, const std::array<float, 3>& eye, const Frustum& frustum, std::uint32_t width, std::uint32_t height, float minDistance,
              float quickKeepPixels, SizeView& out) noexcept;

// The major axis in pixels; 0 when the sphere reaches the near plane or behind the eye (unprojectable).
double ProjectedPixels(const SizeView& view, const float center[3], float radius) noexcept;

enum class Measure : std::uint8_t {
    Near,           // the centre is nearer than fMinDistance: kept
    Large,          // the quick bound proves it at least quickKeepPixels: kept
    Unprojectable,  // it reaches the near plane: kept
    Sized,          // pixels holds its size
};
struct Measured {
    Measure what{Measure::Unprojectable};
    float pixels{0.f};
};
// In the order that keeps the common cases cheap: the distance, the quick bound, then the view depth and the exact size.
Measured MeasureSphere(const SizeView& view, const float center[3], float radius) noexcept;

// threshold: N pixels, 0 or less never skips. skippedBefore: it went in the frame before. held: it goes only because of the band above N.
struct Decision {
    bool skip{false};
    bool held{false};
};
constexpr Decision Decide(float pixels, float threshold, float ratio, bool skippedBefore) noexcept {
    if (!(threshold > 0.f) || !(pixels >= 0.f)) return {};
    if (pixels < threshold) return {true, false};
    if (skippedBefore && pixels < threshold * ratio) return {true, true};
    return {};
}

// What a shape is to the size test. GrassGroups: an instanced shape of the grass manager, tested group by group, always-draw flag or not (the grass manager's
// shapes carry it; the test reads the groups, never the shape's bound). LodShape: a plain object-LOD shape, tested whole. Everything else is never tested
// (terrain LOD, water, sky, effects, skinned geometry, other always-draw geometry, ordered-group state, other instanced shapes such as precombine instancing
// and debris).
enum class Kind : std::uint8_t { NotTested, LodShape, GrassGroups };
struct ShapeFacts {
    std::uint64_t flags{0};      // NiAVObject flags
    bool ordered{false};         // any of AddP1's three ordered-group arguments (Seat.h)
    bool skinned{false};
    bool instanced{false};       // the geometry type of an instanced shape
    bool grass{false};           // instanced and made by the grass manager (its shader's class)
    bool lodObjects{false};      // the shader property's LOD-objects flag
    bool lodLandscape{false};    // the shader property's LOD-landscape flag: terrain LOD, a hole would show
    bool excludedShader{false};  // water, sky, effects
};
Kind Classify(const ShapeFacts& facts) noexcept;

// The diagnosis (one frame in seven): every fact of a shape Keep is handed, counted on its own and not only the one that decides Classify, so a run whose
// tested counts stay at 0 names the test no shape passes. ExcludedShader and InstancedNotGrass are known only where the shader's class was asked for (a
// multistream shape, or the LOD-objects flag without LOD landscape): no extra virtual call is made for the diagnosis.
// InstancedAlwaysDraw: multistream and always draw at once (z2-sizecount: every grass shape; the next run shows it equal to instanced).
enum class Reason : std::uint8_t {
    Seen, Ordered, NoProperty, AlwaysDraw, Skinned, ExcludedShader, Instanced, InstancedNotGrass, LodObjects, LodLandscape, Neither, InstancedAlwaysDraw, Count
};
std::string_view Name(Reason reason) noexcept;
constexpr std::uint32_t Bit(Reason reason) noexcept { return std::uint32_t{1} << static_cast<int>(reason); }
// The reasons that hold, a bit each. hasProperty false: no shader property, so nothing of the shader is known. classAsked: the shader's class was read.
std::uint32_t Reasons(const ShapeFacts& facts, bool hasProperty, bool classAsked) noexcept;
// The geometry type byte's histogram bin: the value up to 14, 15 for anything larger.
inline constexpr std::uint32_t kTypeBins = 16;
constexpr std::uint32_t TypeBin(std::uint8_t type) noexcept { return type < kTypeBins - 1 ? type : kTypeBins - 1; }

// The first distinct non-zero values seen, lock free (a class's vtable, a shader's NiRTTI). A full set keeps what it has; two threads racing for one slot
// only cost a value.
template <std::size_t N>
class FirstSeen {
public:
    void Note(std::uint64_t value) noexcept {
        if (!value) return;
        for (auto& slot : slots_) {
            std::uint64_t held = slot.load(std::memory_order_relaxed);
            if (held == value) return;
            if (held == 0) {
                if (slot.compare_exchange_strong(held, value, std::memory_order_relaxed) || held == value) return;
            }
        }
    }
    std::array<std::uint64_t, N> Values() const noexcept {
        std::array<std::uint64_t, N> out{};
        for (std::size_t i = 0; i < N; ++i) out[i] = slots_[i].load(std::memory_order_relaxed);
        return out;
    }

private:
    std::array<std::atomic<std::uint64_t>, N> slots_{};
};

// What the diagnosis has seen so far, for its log line.
struct Diagnosis {
    std::uint32_t frames{0};                                                  // sampled frames counted
    std::array<std::uint64_t, static_cast<std::size_t>(Reason::Count)> reasons{};
    std::array<std::uint64_t, kTypeBins> types{};                             // shapes per geometry type byte bin
    std::array<std::uint64_t, 64> shaderBits{};                               // shapes with a shader property per set bit of its flags
    std::array<std::uint64_t, 8> geometryClasses{};                           // vtable << 8 | type byte, first distinct
    std::array<std::uint64_t, 8> shaderClasses{};                             // the shader property's vtable, first distinct
    std::array<std::uint64_t, 4> multiStreamRttis{};                          // the NiRTTI of multistream shapes' shaders, first distinct
    std::uint64_t grassRtti{0};
};
// One log line: the counts, the type bins and flag bits that occur, the classes as offsets from `base` (the game's image base; an address below it as is).
std::string DiagnosisText(const Diagnosis& diagnosis, std::uintptr_t base);

// The objects (group or shape pointers) that went in the frame before. 2^15 slots of {key, frame}; an object takes slot i or i ^ 1. A slot whose
// entry is older than the frame before is free, so nothing is purged and nothing is locked. Two threads writing one slot only lose a memory, and then the
// strict threshold applies: the band is a comfort, never a rule anything depends on.
class SkipMemory {
public:
    static constexpr std::uint32_t kSlotsLog2 = 15;
    SkipMemory() : slots_(new std::atomic<std::uint64_t>[std::size_t(1) << kSlotsLog2]()) {}
    // It went in `frame` - 1 (or earlier in `frame`).
    bool Skipped(const void* object, std::uint32_t frame) const noexcept;
    // It went in `frame`. False when both of its slots hold other objects' entries of this frame or the one before (counted by the caller).
    bool Remember(const void* object, std::uint32_t frame) noexcept;
    void Clear() noexcept;

private:
    static std::uint64_t Hash(const void* object) noexcept;
    static bool Fresh(std::uint64_t entry, std::uint32_t frame) noexcept {
        return (entry >> 32) != 0 && frame - static_cast<std::uint32_t>(entry) <= 1u;
    }
    std::unique_ptr<std::atomic<std::uint64_t>[]> slots_;
};

// The engine bytes this frame cleared, each with what it held, set back in one pass after the walk. Any number of threads clear; one restores, once
// every clear of the frame has returned (the engine's job wait orders them). A full list clears nothing more (counted by the caller).
class ClearList {
public:
    explicit ClearList(std::uint32_t capacity = 16384) : entries_(new Entry[capacity]), capacity_(capacity) {}
    enum class Result : std::uint8_t { Cleared, AlreadyClear, Full };
    Result Clear(std::uint8_t* at) noexcept;
    // Every byte back to what it held, newest first; how many.
    std::uint32_t Restore() noexcept;
    std::uint32_t Size() const noexcept { return std::min(next_.load(std::memory_order_relaxed), capacity_); }
    std::uint32_t Capacity() const noexcept { return capacity_; }

private:
    struct Entry {
        std::uint8_t* at{nullptr};
        std::uint8_t was{0};
    };
    std::unique_ptr<Entry[]> entries_;
    std::uint32_t capacity_;
    std::atomic<std::uint32_t> next_{0};
};

}  // namespace fobj::cull::sizecull
