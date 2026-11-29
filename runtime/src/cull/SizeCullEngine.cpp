// Faster Objects FO4: size culling's game side (see SizeCullEngine.h). Evidence for every offset and for the order of the frame: Ghidra Combined, program
// Fallout4_OG_1_10_163.exe (PDB-named), read-only headless dumps of 17-18 Nov 2026 (build\notes-backup-20261115\sizecull-impl, ghidra-notes.txt there).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/SizeCullEngine.h"

#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Log.h"
#include "cull/Seat.h"
#include "cull/SizeCull.h"
#include "plugin/Engine.h"

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <string>

namespace fobj::cull::sizecull {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto relaxed = std::memory_order_relaxed;

// ---- engine layout, OG 1.10.163 --------------------------------------------------------------------------------------------------------
namespace layout {
// BSGeometry (the program's type, len 0x160): flags +0x108 (bit 11 always draw, Seat.h), shader property +0x138, skin instance +0x140, geometry type +0x158.
constexpr std::size_t kFlags = 0x108, kShaderProperty = 0x138, kSkinInstance = 0x140, kGeometryType = 0x158;
// BSMultiStreamInstanceTriShape: both constructors write 10 to the type (0x141CC2FD0, 0x141CC31D0). The grass manager makes them (LoadGrassType), and so do
// the distant tree blocks (BGSDistantTreeBlock::Attach); only the ones with BSGrassShaderProperty are tested.
constexpr std::uint8_t kTypeMultiStream = 10;
// BSShaderProperty::flags (+0x30, 64 bits; EShaderPropertyFlag): kLODLandscape 0x200000000, kLODObjects 0x400000000.
constexpr std::size_t kShaderFlags = 0x30;
constexpr std::uint64_t kFlagLodLandscape = 0x200000000ull, kFlagLodObjects = 0x400000000ull;
// The shape's InstanceGroup pointers: BSTArray data +0x170, size +0x180 (QGroupCount, CullGroups, OnVisible, ShowGroup, BSBatchRenderer::Draw's type 10 case).
constexpr std::size_t kGroupsData = 0x170, kGroupsSize = 0x180;
// BSMultiStreamInstanceTriShape::InstanceGroup, a BSMultiBoundAABB (its constructors 0x141CC5110, 0x141CC51D0): centre +0x20 and half extents +0x30, the
// box WithinPlanes tests against the walk's world planes; +0x50 visible in the current walk (CullGroups and OnVisible write it; BSBatchRenderer::Draw issues one
// DrawInstancedTriShape per group with it set, at draw time); +0x51 hidden by previs (ShowGroup, UpdateGrassVisibility), which CullGroups and OnVisible honour.
constexpr std::size_t kGroupCenter = 0x20, kGroupExtent = 0x30, kGroupVisible = 0x50, kGroupPrevisHidden = 0x51;
// BSGraphics::State: the back buffer's width and height (GetBackBufferAspectRatio 0x140840A40 reads +0x78 and +0x7C), the output resolution.
constexpr std::size_t kStateBackBufferWidth = 0x78, kStateBackBufferHeight = 0x7C;
}  // namespace layout

template <class T>
T Read(const void* object, std::size_t offset) noexcept {
    T value;
    std::memcpy(&value, static_cast<const std::byte*>(object) + offset, sizeof(T));
    return value;
}

// ---- per-thread counts, summed once a frame (as the seat's: a shared counter costs tens of nanoseconds with several culling threads at once) ----
enum Count : std::uint32_t {
    kLodTested, kLodSkipped, kGroupsTested, kGroupsSkipped, kGrassShapes, kShapesSkipped, kHeld, kNear, kUnprojectable, kMemoryFull, kListFull,
    kGrassUnder, kLodUnder = kGrassUnder + kHistogramPixels.size(), kTicks = kLodUnder + kHistogramPixels.size(),
    // the diagnosis (sampled frames): a count per Reason, per type byte bin, per shader flag bit
    kReasons, kTypes = kReasons + static_cast<std::uint32_t>(Reason::Count), kShaderBits = kTypes + kTypeBins, kCounts = kShaderBits + 64
};
struct alignas(64) Tally {
    std::array<std::atomic<std::uint32_t>, kCounts> count{};
};
constexpr std::uint32_t kTallies = 64;
// A grass shape's groups looked at in one call; a shape with more is kept whole and its groups beyond these untested.
constexpr std::uint32_t kMaxGroups = 4096;

struct State {
    Mode mode{Mode::Off};
    float grassPixels{0.f}, lodPixels{0.f}, ratio{1.f}, minDistance{0.f};
    bool armed{false}, groupStage{false};
    const std::byte* graphicsState{nullptr};
    const void* waterRtti{nullptr};
    const void* skyRtti{nullptr};
    const void* grassRtti{nullptr};
    // The frame: written on the main thread before `live` opens, read by the culling threads after.
    SizeView view;
    alignas(64) std::atomic<bool> live{false};
    std::atomic<bool> sampling{false};
    std::atomic<std::uint32_t> frame{0};
    SkipMemory memory;
    ClearList cleared;
    std::array<Tally, kTallies> tallies{};
    std::atomic<std::uint32_t> tallyThreads{0};
    // The diagnosis: the first classes seen (culling threads), and the totals and the next log (main thread).
    FirstSeen<8> geometryClasses, shaderClasses;
    FirstSeen<4> multiStreamRttis;
    Diagnosis diagnosis;
    std::uint32_t nextReport{70};
    // Main thread.
    bool sampledLast{false};
    std::uint64_t tscStart{0};
    Clock::time_point clockStart{};
    std::uint64_t ticksPending{0};
};

State& S() {
    static auto* state = new State;  // never destroyed: culling threads may read it until the process ends
    return *state;
}

Tally& OwnTally() {
    thread_local Tally* own = &S().tallies[S().tallyThreads.fetch_add(1, relaxed) % kTallies];
    return *own;
}
void Bump(std::uint32_t c, std::uint32_t n = 1) noexcept {
    if (!n) return;
    auto& v = OwnTally().count[c];
    v.store(v.load(relaxed) + n, relaxed);
}
std::uint32_t Take(std::uint32_t c) noexcept {
    auto& s = S();
    const std::uint32_t used = std::min(s.tallyThreads.load(relaxed), kTallies);
    std::uint32_t sum = 0;
    for (std::uint32_t i = 0; i < used; ++i) sum += s.tallies[i].count[c].exchange(0, relaxed);
    return sum;
}

void TakeCounts() noexcept {
    auto& s = S();
    static constexpr std::array<std::pair<std::uint32_t, Counter>, kGrassUnder> kPlain{{
        {kLodTested, Counter::SizeCullLodTested}, {kLodSkipped, Counter::SizeCullLodSkipped}, {kGroupsTested, Counter::SizeCullGroupsTested},
        {kGroupsSkipped, Counter::SizeCullGroupsSkipped}, {kGrassShapes, Counter::SizeCullGrassShapesTested}, {kShapesSkipped, Counter::SizeCullShapesSkipped},
        {kHeld, Counter::SizeCullHeld}, {kNear, Counter::SizeCullNearKept}, {kUnprojectable, Counter::SizeCullUnprojectable}, {kMemoryFull, Counter::SizeCullMemoryFull},
        {kListFull, Counter::SizeCullListFull},
    }};
    for (const auto& [count, counter] : kPlain)
        if (const auto value = Take(count)) Stats().Add(counter, value);
    static constexpr std::array<Counter, kHistogramPixels.size()> kGrass{Counter::SizeCullGrassUnder2, Counter::SizeCullGrassUnder4, Counter::SizeCullGrassUnder8,
                                                                         Counter::SizeCullGrassUnder16, Counter::SizeCullGrassUnder32};
    static constexpr std::array<Counter, kHistogramPixels.size()> kLod{Counter::SizeCullLodUnder2, Counter::SizeCullLodUnder4, Counter::SizeCullLodUnder8,
                                                                       Counter::SizeCullLodUnder16, Counter::SizeCullLodUnder32};
    for (std::uint32_t i = 0; i < kHistogramPixels.size(); ++i) {
        if (const auto value = Take(kGrassUnder + i)) Stats().Add(kGrass[i], value);
        if (const auto value = Take(kLodUnder + i)) Stats().Add(kLod[i], value);
    }
    // The diagnosis: counters, totals for its log line, written after 70, 700 and 7000 sampled frames.
    static constexpr std::array<Counter, static_cast<std::size_t>(Reason::Count)> kReasonCounters{
        Counter::SizeCullDiagSeen, Counter::SizeCullDiagOrdered, Counter::SizeCullDiagNoProperty, Counter::SizeCullDiagAlwaysDraw, Counter::SizeCullDiagSkinned,
        Counter::SizeCullDiagExcludedShader, Counter::SizeCullDiagInstanced, Counter::SizeCullDiagInstancedNotGrass, Counter::SizeCullDiagLodObjects,
        Counter::SizeCullDiagLodLandscape, Counter::SizeCullDiagNeither, Counter::SizeCullDiagInstancedAlwaysDraw};
    for (std::uint32_t i = 0; i < kReasonCounters.size(); ++i) {
        if (const auto value = Take(kReasons + i)) {
            Stats().Add(kReasonCounters[i], value);
            s.diagnosis.reasons[i] += value;
        }
    }
    for (std::uint32_t i = 0; i < kTypeBins; ++i) s.diagnosis.types[i] += Take(kTypes + i);
    for (std::uint32_t i = 0; i < 64; ++i) s.diagnosis.shaderBits[i] += Take(kShaderBits + i);
    if (s.sampledLast && ++s.diagnosis.frames >= s.nextReport && s.nextReport <= 7000) {
        s.nextReport *= 10;
        s.diagnosis.geometryClasses = s.geometryClasses.Values();
        s.diagnosis.shaderClasses = s.shaderClasses.Values();
        s.diagnosis.multiStreamRttis = s.multiStreamRttis.Values();
        s.diagnosis.grassRtti = reinterpret_cast<std::uintptr_t>(s.grassRtti);
        Log().Info("{}", DiagnosisText(s.diagnosis, engine::CurrentContext().base));
    }
    // Last frame's time in the test, when it was a sampled one: kept in ticks until the clock's rate is known (a second after the first frame).
    const std::uint64_t ticks = Take(kTicks);
    if (s.sampledLast) {
        s.ticksPending += ticks;
        Stats().Add(Counter::SizeCullSampledFrames);
    }
    const auto now = Clock::now();
    const std::uint64_t tsc = __rdtsc();
    if (!s.tscStart) {
        s.tscStart = tsc;
        s.clockStart = now;
    }
    const double seconds = std::chrono::duration<double>(now - s.clockStart).count();
    if (s.ticksPending && seconds >= 1.0) {
        const double ticksPerMicro = static_cast<double>(tsc - s.tscStart) / (seconds * 1e6);
        if (ticksPerMicro > 0.0) {
            const auto micros = static_cast<std::uint64_t>(static_cast<double>(s.ticksPending) / ticksPerMicro);
            if (micros) Stats().Add(Counter::SizeCullMicros, micros);
            s.ticksPending -= std::min(s.ticksPending, static_cast<std::uint64_t>(static_cast<double>(micros) * ticksPerMicro));
        }
    }
}

void Histogram(std::uint32_t first, float pixels) noexcept {
    for (std::uint32_t i = 0; i < kHistogramPixels.size(); ++i)
        if (pixels < kHistogramPixels[i]) Bump(first + i);
}

// One sphere against a threshold, with the band. True: it goes this frame (iMode=2 only; iMode=1 counts it in the histogram).
bool Small(const State& s, const void* object, const float center[3], float radius, float threshold, std::uint32_t histogram, std::uint32_t frame) noexcept {
    const auto measured = MeasureSphere(s.view, center, radius);
    if (measured.what == Measure::Near) {
        Bump(kNear);
        return false;
    }
    if (measured.what == Measure::Unprojectable) {
        Bump(kUnprojectable);
        return false;
    }
    if (measured.what != Measure::Sized) return false;
    if (s.mode == Mode::CountOnly) {
        Histogram(histogram, measured.pixels);
        return false;
    }
    const auto decision = Decide(measured.pixels, threshold, s.ratio, s.memory.Skipped(object, frame));
    if (decision.held) Bump(kHeld);
    return decision.skip;
}

void Remember(State& s, const void* object, std::uint32_t frame) noexcept {
    if (!s.memory.Remember(object, frame)) Bump(kMemoryFull);
}

// A group's sphere: the centre of its world box, the length of its half extents.
float GroupSphere(const std::byte* group, float center[3]) noexcept {
    float extent[3];
    std::memcpy(center, group + layout::kGroupCenter, 12);
    std::memcpy(extent, group + layout::kGroupExtent, 12);
    return std::sqrt(extent[0] * extent[0] + extent[1] * extent[1] + extent[2] * extent[2]);
}

// A plain object-LOD shape, at AddP1: kept or not, whole.
bool KeepLod(State& s, const void* geometry, const void* bound, std::uint32_t frame) noexcept {
    float center[3], radius;
    std::memcpy(center, bound, 12);
    std::memcpy(&radius, static_cast<const std::byte*>(bound) + 12, 4);
    Bump(kLodTested);
    if (!Small(s, geometry, center, radius, s.lodPixels, kLodUnder, frame)) return true;
    Remember(s, geometry, frame);
    Bump(kLodSkipped);
    return false;
}

// A grass shape, at AddP1: its walk has not tested its groups yet (CullGroups will, before it registers the shape), so the candidates are the groups previs leaves
// (+0x51 clear). When every one of them is small the shape is not added at all: no group byte is touched, and the walk spends nothing on it. Otherwise it is
// added, and its groups are measured once the walk has found them visible (KeepGroups). Without that second stage (its hook not in), iMode=1's histogram is
// taken here.
bool KeepGrass(State& s, std::byte* geometry, std::uint32_t frame) noexcept {
    auto* const* groups = Read<std::byte* const*>(geometry, layout::kGroupsData);
    const auto size = Read<std::uint32_t>(geometry, layout::kGroupsSize);
    if (!groups || !size) return true;
    Bump(kGrassShapes);
    if (size > kMaxGroups || (s.mode == Mode::CountOnly && s.groupStage)) return true;
    std::uint32_t candidates = 0;
    for (std::uint32_t i = 0; i < size; ++i) {
        const std::byte* group = groups[i];
        if (!group || Read<std::uint8_t>(group, layout::kGroupPrevisHidden)) continue;
        ++candidates;
        float center[3];
        const float radius = GroupSphere(group, center);
        if (!Small(s, group, center, radius, s.grassPixels, kGrassUnder, frame) && s.mode == Mode::Skip) {
            // One group big enough: the shape stays, and its visible groups are looked at after the walk tested them.
            if (!s.groupStage) Bump(kGroupsTested, candidates);
            return true;
        }
    }
    if (!candidates || s.mode != Mode::Skip) {
        Bump(kGroupsTested, candidates);
        return true;
    }
    for (std::uint32_t i = 0; i < size; ++i)
        if (groups[i] && !Read<std::uint8_t>(groups[i], layout::kGroupPrevisHidden)) Remember(s, groups[i], frame);
    Bump(kGroupsTested, candidates);
    Bump(kGroupsSkipped, candidates);
    Bump(kShapesSkipped);
    return false;
}

// The diagnosis of one shape (sampled frames): each fact counted, its type byte, every set bit of its shader's flags, and the first classes seen. Only plain
// reads of what KeepShape read already, and of the two vtable pointers.
void Diagnose(State& s, const std::byte* g, const ShapeFacts& facts, std::uint8_t type, const std::byte* property, std::uint64_t shaderFlags, bool classAsked,
              const void* rtti) noexcept {
    const auto reasons = Reasons(facts, property != nullptr, classAsked);
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Reason::Count); ++i)
        if (reasons >> i & 1u) Bump(kReasons + i);
    Bump(kTypes + TypeBin(type));
    s.geometryClasses.Note(Read<std::uintptr_t>(g, 0) << 8 | type);
    if (!property) return;
    s.shaderClasses.Note(Read<std::uintptr_t>(property, 0));
    for (std::uint64_t bits = shaderFlags; bits;) {
        unsigned long bit = 0;
        _BitScanForward64(&bit, bits);
        Bump(kShaderBits + bit);
        bits &= bits - 1;
    }
    if (facts.instanced && rtti) s.multiStreamRttis.Note(reinterpret_cast<std::uintptr_t>(rtti));
}

bool KeepShape(void* geometry, const void* bound, bool sampled) noexcept {
    auto& s = S();
    const auto* g = static_cast<const std::byte*>(geometry);
    ShapeFacts facts;
    facts.flags = Read<std::uint64_t>(g, layout::kFlags);
    facts.skinned = Read<const void*>(g, layout::kSkinInstance) != nullptr;
    const auto type = Read<std::uint8_t>(g, layout::kGeometryType);
    facts.instanced = type == layout::kTypeMultiStream;
    const auto* property = Read<const std::byte*>(g, layout::kShaderProperty);
    if (!property) {
        if (sampled) Diagnose(s, g, facts, type, nullptr, 0, false, nullptr);
        return true;
    }
    const auto flags = Read<std::uint64_t>(property, layout::kShaderFlags);
    facts.lodObjects = (flags & layout::kFlagLodObjects) != 0;
    facts.lodLandscape = (flags & layout::kFlagLodLandscape) != 0;
    // The shader's class, one virtual call (NiObject::GetRTTI), only for what could be tested: a multistream shape (grass or a distant tree block) or object
    // LOD (never water or sky, whatever their flags say).
    const bool classAsked = facts.instanced || (facts.lodObjects && !facts.lodLandscape);
    const void* rtti = nullptr;
    if (classAsked) {
        using GetRtti = const void* (*)(const void*);
        rtti = Read<GetRtti>(Read<const std::byte*>(property, 0), 0x10)(property);
        facts.grass = facts.instanced && s.grassRtti && rtti == s.grassRtti;
        facts.excludedShader = rtti == s.waterRtti || rtti == s.skyRtti;
    }
    if (sampled) Diagnose(s, g, facts, type, property, flags, classAsked, rtti);
    const std::uint32_t frame = s.frame.load(relaxed);
    switch (Classify(facts)) {
    case Kind::LodShape: return KeepLod(s, geometry, bound, frame);
    case Kind::GrassGroups: return KeepGrass(s, static_cast<std::byte*>(geometry), frame);
    default: return true;
    }
}

// The walk has just tested a grass shape's groups for the main camera (+0x50) and is about to register the shape. When every visible group is small the shape is
// not registered (false) and no byte is written. Otherwise the small visible ones are cleared, each into the frame's list: every byte cleared belongs to a shape
// this walk registers, which the frame's draw (DeferredPrePass) reads, and EndWorldPass sets them back right after it.
bool KeepSmallGroups(State& s, std::byte* shape) noexcept {
    auto* const* groups = Read<std::byte* const*>(shape, layout::kGroupsData);
    const auto size = Read<std::uint32_t>(shape, layout::kGroupsSize);
    if (!groups || !size || size > kMaxGroups) return true;
    const std::uint32_t frame = s.frame.load(relaxed);
    thread_local std::array<std::uint64_t, kMaxGroups / 64> small{};
    std::uint32_t visible = 0, smallCount = 0;
    for (std::uint32_t i = 0; i < size; ++i) {
        auto& word = small[i / 64];
        if (i % 64 == 0) word = 0;
        const std::byte* group = groups[i];
        if (!group || !Read<std::uint8_t>(group, layout::kGroupVisible)) continue;
        ++visible;
        float center[3];
        const float radius = GroupSphere(group, center);
        if (Small(s, group, center, radius, s.grassPixels, kGrassUnder, frame)) {
            word |= std::uint64_t{1} << (i % 64);
            ++smallCount;
        }
    }
    Bump(kGroupsTested, visible);
    if (!smallCount) return true;
    const auto isSmall = [&](std::uint32_t i) { return (small[i / 64] >> (i % 64) & 1u) != 0; };
    if (smallCount == visible) {
        for (std::uint32_t i = 0; i < size; ++i)
            if (isSmall(i)) Remember(s, groups[i], frame);
        Bump(kGroupsSkipped, smallCount);
        Bump(kShapesSkipped);
        return false;
    }
    std::uint32_t skipped = 0;
    for (std::uint32_t i = 0; i < size; ++i) {
        if (!isSmall(i)) continue;
        const auto result = s.cleared.Clear(reinterpret_cast<std::uint8_t*>(groups[i] + layout::kGroupVisible));
        if (result == ClearList::Result::Full) {
            Bump(kListFull);
            break;
        }
        Remember(s, groups[i], frame);
        ++skipped;
    }
    Bump(kGroupsSkipped, skipped);
    return true;
}

// The output size: BSGraphics::State's back buffer (dynamic resolution renders a part of the target and leaves it as it is).
bool OutputSize(std::uint32_t& width, std::uint32_t& height) noexcept {
    const auto& s = S();
    if (!s.graphicsState) return false;
    width = Read<std::uint32_t>(s.graphicsState, layout::kStateBackBufferWidth);
    height = Read<std::uint32_t>(s.graphicsState, layout::kStateBackBufferHeight);
    return width >= 64 && height >= 64 && width <= 16384 && height <= 16384;
}

void Close(State& s) noexcept {
    s.live.store(false, std::memory_order_release);
    if (const auto restored = s.cleared.Restore()) Stats().Add(Counter::SizeCullBytesRestored, restored);
}

}  // namespace

void Configure(const Settings& settings, std::string_view otherSizeCuller) {
    auto& s = S();
    s.mode = static_cast<Mode>(std::clamp(settings.sizeCullMode, 0, 2));
    if (s.mode == Mode::Off) return;
    s.grassPixels = static_cast<float>(settings.sizeCullGrassPixels);
    s.lodPixels = static_cast<float>(settings.sizeCullLodPixels);
    s.ratio = static_cast<float>(std::max(1.0, settings.sizeCullRestoreRatio));
    s.minDistance = static_cast<float>(settings.sizeCullMinDistance);
    if (!otherSizeCuller.empty() && settings.yieldToOtherCullers) {
        Log().Warn("[SizeCull] {} culls grass or culls by size in this game: iMode={} stays off (bYieldToOtherCullers=1)", otherSizeCuller, settings.sizeCullMode);
        s.mode = Mode::Off;
        return;
    }
    const auto runtime = engine::CurrentContext().runtime;
    if (runtime != Runtime::OG_1_10_163) {
        Log().Info("[SizeCull] iMode={}: mapped for OG 1.10.163 only; off on {}", settings.sizeCullMode, RuntimeName(runtime));
        s.mode = Mode::Off;
        return;
    }
    if (!(s.grassPixels > 0.f) && !(s.lodPixels > 0.f)) {
        Log().Warn("[SizeCull] iMode={} with fGrassPixels=0 and fLodPixels=0 leaves nothing to test: off", settings.sizeCullMode);
        s.mode = Mode::Off;
    }
}

bool Wanted() noexcept { return S().mode != Mode::Off; }

bool Arm(const Wiring& wiring) noexcept {
    auto& s = S();
    if (s.mode == Mode::Off) return false;
    if (!wiring.graphicsState || !wiring.waterRtti || !wiring.skyRtti) {
        Log().Warn("[SizeCull] what it reads (the renderer's state, the water and sky shaders' classes) is not mapped on this game version: off");
        s.mode = Mode::Off;
        return false;
    }
    s.graphicsState = wiring.graphicsState;
    s.waterRtti = wiring.waterRtti;
    s.skyRtti = wiring.skyRtti;
    s.grassRtti = wiring.grassRtti;
    // Without the grass shader's class nothing is grass (a null class matches no shader): object LOD only.
    s.groupStage = wiring.groupStage && s.grassRtti;
    if (!s.grassRtti) Log().Warn("[SizeCull] BSGrassShaderProperty's class is not mapped on this game version: grass is not tested, object LOD is");
    s.armed = true;
    Stats().SetFeatureEnabled(Feature::SizeCull, true);
    if (s.mode == Mode::Skip) Stats().SetFeatureActivity(Feature::SizeCull, {Counter::SizeCullLodSkipped, Counter::SizeCullGroupsSkipped});
    else Stats().SetFeatureActivity(Feature::SizeCull, {Counter::SizeCullLodTested, Counter::SizeCullGroupsTested});
    std::uint32_t width = 0, height = 0;
    Log().Info("[SizeCull] on, iMode={} ({}): grass groups under {} px, object LOD under {} px at the output resolution, back at {}x, nothing nearer than {} units; "
               "grass {}{}",
               static_cast<int>(s.mode), s.mode == Mode::Skip ? "skip" : "count only", s.grassPixels, s.lodPixels, s.ratio, s.minDistance,
               !s.grassRtti ? "not tested" : s.groupStage ? "by group and by whole shape" : "by whole shape only (the group stage's hook is not in)",
               OutputSize(width, height) ? std::format("; output {}x{}", width, height) : std::string());
    return true;
}

bool Armed() noexcept { return S().armed; }

bool BeginFrame(const void* camera, const Mat4d& worldToClip, const std::array<float, 3>& eye, const Frustum& frustum) noexcept {
    auto& s = S();
    if (!s.armed) return false;
    bool on = false;
    Guarded("size cull frame", Feature::SizeCull, [&] {
        // Whatever the frame before left cleared (its world pass did not return through us) goes back first.
        Close(s);
        TakeCounts();
        Stats().Add(Counter::SizeCullFrames);
        const std::uint32_t frame = s.frame.load(relaxed) + 1;
        const bool sampled = frame % 7 == 0;
        s.sampledLast = false;
        std::uint32_t width = 0, height = 0;
        const float quickKeep = s.mode == Mode::CountOnly ? kHistogramPixels.back() : std::max(s.grassPixels, s.lodPixels) * s.ratio;
        if (!camera || !Faults().Ok(Feature::SizeCull) || !OutputSize(width, height) ||
            !MakeView(worldToClip, eye, frustum, width, height, s.minDistance, quickKeep, s.view)) {
            Stats().Add(Counter::SizeCullFramesIdle);
            return;
        }
        s.sampledLast = sampled;
        s.frame.store(frame, relaxed);
        s.sampling.store(sampled, relaxed);
        Stats().Add(Counter::SizeCullFramesActive);
        s.live.store(true, std::memory_order_release);
        on = true;
    });
    return on;
}

bool Keep(void* geometry, const void* bound, bool ordered) noexcept {
    auto& s = S();
    if (!geometry || !bound || !s.live.load(std::memory_order_acquire)) return true;
    const bool timed = s.sampling.load(relaxed);
    if (ordered) {
        // Never tested; the diagnosis counts it (ordered-group state is a shape's place in a draw order, it says nothing of what the shape is).
        if (timed) {
            Bump(kReasons + static_cast<std::uint32_t>(Reason::Seen));
            Bump(kReasons + static_cast<std::uint32_t>(Reason::Ordered));
        }
        return true;
    }
    const std::uint64_t begin = timed ? __rdtsc() : 0;
    const bool keep = KeepShape(geometry, bound, timed);
    if (timed) Bump(kTicks, static_cast<std::uint32_t>(std::min<std::uint64_t>(__rdtsc() - begin, 0xFFFFFFFFu)));
    return keep || s.mode != Mode::Skip;
}

bool KeepGroups(void* shape) noexcept {
    auto& s = S();
    if (!shape || !s.groupStage || !s.grassRtti || !s.live.load(std::memory_order_acquire)) return true;
    const auto* g = static_cast<const std::byte*>(shape);
    if (Read<std::uint8_t>(g, layout::kGeometryType) != layout::kTypeMultiStream) return true;
    const auto* property = Read<const std::byte*>(g, layout::kShaderProperty);
    if (!property) return true;
    bool keep = true;
    const bool timed = s.sampling.load(relaxed);
    const std::uint64_t begin = timed ? __rdtsc() : 0;
    using GetRtti = const void* (*)(const void*);
    if (Read<GetRtti>(Read<const std::byte*>(property, 0), 0x10)(property) == s.grassRtti) {
        ShapeFacts facts;
        facts.flags = Read<std::uint64_t>(g, layout::kFlags);
        facts.skinned = Read<const void*>(g, layout::kSkinInstance) != nullptr;
        facts.instanced = facts.grass = true;
        if (Classify(facts) == Kind::GrassGroups) keep = KeepSmallGroups(s, static_cast<std::byte*>(shape));
    }
    if (timed) Bump(kTicks, static_cast<std::uint32_t>(std::min<std::uint64_t>(__rdtsc() - begin, 0xFFFFFFFFu)));
    return keep || s.mode != Mode::Skip;
}

void EndWorldPass() noexcept {
    auto& s = S();
    if (!s.armed) return;
    Guarded("size cull world pass", Feature::SizeCull, [&] { Close(s); });
}

void Reset() noexcept {
    auto& s = S();
    if (!s.armed) return;
    Close(s);
    s.memory.Clear();
}

}  // namespace fobj::cull::sizecull
