// Faster Objects FO4: iFeedMode, engine free: what the previs feed (CullEngine.cpp) hands the engine in place of, or on top of, Umbra's answer.
//
// The engine draws previs's part of the scene from id lists (BSPreCulledObjects::PreCulledIDA for the main view, PreCulledShadowIDA for the sun,
// PreCulledRainIDA for the rain occlusion map) that AddToCullingGroup resolves through its id map, and from arenas of dynamic object records that the
// dynamic query fills. Everything it adds from those lists is marked visible in the main view's culler (BSCuller::Add with previs on): the main list must
// be frustum tight. So:
//   - StaticSet: every id in the engine's id map with its node's world bound, read at the safe point, rows grouped by a coarse grid so a frustum test
//     takes or drops a whole group at once. An id without a usable bound is never left out.
//   - SelectMain: the ids whose sphere touches the view frustum (with slack), a chunk the table hides left out. Unknown stays: wrong data draws.
//   - SelectCasters: the sun's static casters, what can throw a shadow into the view before the shadow distance, swept down along the light for as far as
//     its own height (and the ground's relief) can carry a shadow. SelectColumn: the rain's list. Their own passes frustum-test what they get.
//   - Planes, BoxTouches, the sweeps: the frustum and range tests the dynamic objects' query gets in place of Umbra's occlusion buffer.
//   - IdLog: ids the engine registers after the set was read, from any thread; the frame keeps them unseen.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/Culler.h"
#include "cull/HiZ.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fobj::cull::feed {

// The slack every frustum test of the feed adds around a bound: the camera a frame's lists were made for is the one that draws, so this only covers
// float rounding and a bound that grew since the set was read.
inline constexpr float kSlack = 32.f;
// The sun: casters go to its lists when their shadow can land within kShadowSide of the view frustum and before the shadow distance. A shadow runs down
// along the light for at most (the caster's height + the relief below it) / sin(sun elevation), never beyond the shadow distance + kShadowReach; statics
// get kStaticRelief (terrain, roofs, cliffs), dynamic objects kDynamicRelief (they stand on what is under them). Below kFlatSun (about 3 degrees) the
// light is taken as level and swept both ways.
inline constexpr float kShadowReach = 4096.f;
inline constexpr float kShadowSide = 256.f;
inline constexpr float kStaticRelief = 2048.f;
inline constexpr float kDynamicRelief = 512.f;
inline constexpr float kFlatSun = 0.05f;
// The grid the static set groups its rows by (world units in x and y).
inline constexpr float kGroupSize = 2048.f;

// The view frustum as six planes relative to the eye: inside when n . (p - eye) + d >= 0, n of unit length. Order: left, right, bottom, top, near, far.
struct Planes {
    std::array<float, 3> eye{};
    float nx[6]{}, ny[6]{}, nz[6]{}, d[6]{};
    bool all{false};  // no frustum (the camera had none): everything touches
};
inline constexpr int kFarPlane = 5;
// From a camera's worldToClip (D3D clip: -w <= x, y <= w, 0 <= z <= w). False when a plane is degenerate; `out` then lets everything through.
bool MakePlanes(const Mat4d& worldToClip, const std::array<float, 3>& eye, Planes& out) noexcept;
// The same planes pushed outward by `by` units (the near plane too, so a band behind the eye counts).
Planes Widened(const Planes& planes, float by) noexcept;
// The sun's planes: widened by `side`, the far plane moved to `farDistance` (+ side) from the eye.
Planes ShadowPlanes(const Planes& view, float side, float farDistance) noexcept;
// A world sphere, its radius grown by `slack`. Conservative: it may touch past a corner.
bool SphereTouches(const Planes& planes, const float center[3], float radius, float slack) noexcept;
// A world sphere wholly inside every plane by `slack`.
bool SphereInside(const Planes& planes, const float center[3], float radius, float slack) noexcept;
// A world box: false only when it lies wholly outside one plane by more than `slack`.
bool BoxTouches(const Planes& planes, const float lo[3], const float hi[3], float slack) noexcept;
// A world box within `range` of a point (3D), or in the plane (x and y only).
bool BoxWithin(const std::array<float, 3>& point, const float lo[3], const float hi[3], float range) noexcept;
bool BoxWithinColumn(const std::array<float, 3>& point, const float lo[3], const float hi[3], float range) noexcept;
// A light direction as the engine hands it to Umbra: finite and near unit length, made unit; false for anything else (then no sweep is trusted).
bool UnitDirection(const float in[3], float out[3]) noexcept;

// How a shadow travels: down along the light (the sun and the moon stand above the horizon, so whichever way the engine's vector points, shadows fall
// down it), or both ways when the light is level.
struct Sweep {
    float dir[3]{0.f, 0.f, -1.f};
    float sinElevation{1.f};
    bool oneWay{true};
};
// From the engine's light vector: false when it is no unit vector.
bool MakeSweep(const float light[3], Sweep& out) noexcept;
// How far a shadow can run from something `height` tall with `relief` below it, at most `maxLength`.
float SweepLength(const Sweep& sweep, float height, float relief, float maxLength) noexcept;
// A sphere or box swept along `sweep` for `length`: does the sweep touch the planes? Conservative as the plain tests.
bool SphereSweepTouches(const Planes& planes, const float center[3], float radius, const Sweep& sweep, float length, float slack) noexcept;
bool BoxSweepTouches(const Planes& planes, const float lo[3], const float hi[3], const Sweep& sweep, float length, float slack) noexcept;
// The same swept both ways along a unit `dir` (the earlier form).
bool SphereSweepTouches(const Planes& planes, const float center[3], float radius, const float dir[3], float length, float slack) noexcept;
bool BoxSweepTouches(const Planes& planes, const float lo[3], const float hi[3], const float dir[3], float length, float slack) noexcept;

// Open addressing, id -> index, at most half full. Ids are compared whole; 0 is never stored (the engine's map has no id 0 that means anything).
class IdIndex {
public:
    void Build(const std::vector<std::uint32_t>& ids);
    std::int32_t Find(std::uint32_t id) const noexcept {
        if (slots_.empty() || id == 0) return -1;
        for (std::size_t at = Hash(id) & mask_;; at = (at + 1) & mask_) {
            const auto& slot = slots_[at];
            if (slot.id == id) return slot.index;
            if (slot.id == 0) return -1;
        }
    }
    void Clear() noexcept {
        slots_.clear();
        mask_ = 0;
    }

private:
    struct Slot {
        std::uint32_t id{0};
        std::int32_t index{-1};
    };
    static std::size_t Hash(std::uint32_t id) noexcept { return static_cast<std::size_t>((std::uint64_t{id} * 0x9E3779B97F4A7C15ull) >> 40); }
    std::vector<Slot> slots_;
    std::size_t mask_{0};
};

class StaticSet {
public:
    // Rows [first, first + count) lie in one grid cell; the sphere holds every one of them. Rows without a bound form a group of their own (r < 0).
    struct Group {
        float x{0.f}, y{0.f}, z{0.f}, r{-1.f};
        std::uint32_t first{0}, count{0};
    };
    void Clear() noexcept;
    void Reserve(std::size_t count);
    // A bound with a radius of zero, NaN or below, or a centre that is not finite, is kept as unknown. chunk: null when the id is no chunk the scan knows.
    // node: the engine's node, kept only to tell an unchanged row at the next read (never followed here).
    void Add(std::uint32_t id, const Bound& bound, const ChunkId* chunk, const void* node = nullptr);
    // After the last Add: rows put into groups by grid cell (linear: a counting sort over the cells seen), the index built. A repeated id keeps one row (the
    // engine's map holds each once; this only guards the index). Rows move: an index into the set means something only after Seal, and placed[k] is the
    // row the k-th Add went to.
    void Seal();
    std::size_t Size() const noexcept { return ids.size(); }
    bool Contains(std::uint32_t id) const noexcept { return index_.Find(id) >= 0; }
    std::int32_t Find(std::uint32_t id) const noexcept { return index_.Find(id); }
    bool IsChunk(std::size_t i) const noexcept { return chunk[i].cell != 0; }
    Bound BoundOf(std::size_t i) const noexcept { return Bound{{x[i], y[i], z[i]}, r[i]}; }

    std::vector<std::uint32_t> ids;
    std::vector<float> x, y, z, r;  // r < 0: no bound known
    std::vector<ChunkId> chunk;     // cell 0: not a chunk the table can answer for
    std::vector<const void*> node;
    std::vector<Group> groups;
    std::vector<std::uint32_t> placed;
    std::uint32_t unknownBounds{0}, chunks{0}, expanded{0};  // expanded: ids AddToCullingGroup looks up in every file (high byte neither 0 nor 0xFD)

private:
    IdIndex index_;
    // Seal's own room, kept from one read to the next so a read allocates nothing once the set has its size.
    std::vector<std::uint32_t> spareIds_, rowBucket_, order_;
    std::vector<float> spareX_, spareY_, spareZ_, spareR_;
    std::vector<ChunkId> spareChunk_;
    std::vector<const void*> spareNode_;
};

struct MainCounts {
    std::uint32_t fed{0}, hidden{0}, outside{0}, unknown{0}, expanded{0};
};
// The main list. `hidden(i)`: does the table hide row i (asked for every row with a bound inside the frustum: a chunk, or a reference the table may name)?
// Appends to `out`. A group whose sphere is out is dropped whole, one wholly inside is taken without a test per row.
template <class Hidden>
MainCounts SelectMain(const StaticSet& set, const Planes& planes, float slack, Hidden&& hidden, std::vector<std::uint32_t>& out) {
    MainCounts counts;
    const float ex = planes.eye[0], ey = planes.eye[1], ez = planes.eye[2];
    const auto take = [&](std::size_t i, bool unknown) {
        if (unknown) ++counts.unknown;
        else if (hidden(i)) {
            ++counts.hidden;
            return;
        }
        const std::uint32_t id = set.ids[i];
        const std::uint32_t high = id >> 24;
        if (high != 0 && high != 0xFD) ++counts.expanded;
        out.push_back(id);
        ++counts.fed;
    };
    for (const auto& group : set.groups) {
        const std::size_t end = std::size_t(group.first) + group.count;
        if (group.r < 0.f || planes.all) {
            for (std::size_t i = group.first; i < end; ++i) take(i, set.r[i] < 0.f);
            continue;
        }
        const float center[3] = {group.x, group.y, group.z};
        if (!SphereTouches(planes, center, group.r, slack)) {
            counts.outside += group.count;
            continue;
        }
        if (SphereInside(planes, center, group.r, -slack)) {
            for (std::size_t i = group.first; i < end; ++i) take(i, false);
            continue;
        }
        for (std::size_t i = group.first; i < end; ++i) {
            const float px = set.x[i] - ex, py = set.y[i] - ey, pz = set.z[i] - ez, reach = -(set.r[i] + slack);
            bool inside = true;
            for (int k = 0; k < 6 && inside; ++k) inside = planes.nx[k] * px + planes.ny[k] * py + planes.nz[k] * pz + planes.d[k] >= reach;
            if (inside) take(i, false);
            else ++counts.outside;
        }
    }
    return counts;
}
// Rows within `range` of the eye (a sphere touching the ball), or in the plane; unknown bounds always. Appends ids; returns how many.
std::uint32_t SelectSphere(const StaticSet& set, const std::array<float, 3>& eye, float range, std::vector<std::uint32_t>& out);
std::uint32_t SelectColumn(const StaticSet& set, const std::array<float, 3>& eye, float range, std::vector<std::uint32_t>& out);
// The sun's casters: rows whose sphere, swept along the light as far as its height and `relief` carry a shadow (at most `maxLength`), touches the shadow
// planes; unknown bounds always. minRatio > 0: a row whose radius is below minRatio times its distance from the eye casts no shadow worth drawing.
std::uint32_t SelectCasters(const StaticSet& set, const Planes& shadowPlanes, const Sweep& sweep, float relief, float maxLength, float minRatio, std::vector<std::uint32_t>& out);

// AddToCullingGroup and its shadow and rain twins look an id of neither Fallout4.esm nor a chunk up in every file, its own high byte replaced: two such ids differing only there would each
// add both nodes. One of them stays (`scratch` keeps the frame from allocating).
void DropExpandedTwins(std::vector<std::uint32_t>& ids, std::vector<std::uint32_t>& scratch);

// The ids BSPreCulledObjects keeps a visibility callback for (AddVisibilityCallBackForID). In OG only TESObjectLAND registers one, beside its id map row (Attach3D
// 0x1403A18F0 and SetFormID 0x14039CF00: the land's id, or its cell's, mapped to the cell's land node, a callback UpdateGrassVisibility for the cell; og-e dump of
// 9 Nov 2026). AddToCullingGroup marks an id of its list visible (TrackVisibility) only when the id map gives it a node, and CallVisibilityCallbacks then tells every
// callback whether its id was marked. So a landscape row the main list leaves out loses its land (the node is not drawn: the LOD terrain shows) and its grass.
class CallbackIds {
public:
    // From the engine's scatter table: `capacity` entries of `stride` bytes from `entries`, an entry's id at +0 and its chain's next at `nextAt` (null: a free slot).
    void Read(const std::byte* entries, std::uint32_t capacity, std::size_t stride, std::size_t nextAt);
    void Clear() noexcept;
    bool Contains(std::uint32_t id) const noexcept;
    std::size_t Size() const noexcept { return ids_.size(); }
    const std::vector<std::uint32_t>& Ids() const noexcept { return ids_; }

private:
    static std::uint32_t Bit(std::uint32_t id) noexcept { return (id * 0x9E3779B1u) >> 24; }
    std::vector<std::uint32_t> ids_;  // sorted, each once
    std::array<std::uint64_t, 4> filter_{};
};
// How many of `wanted` the list leaves out. An id AddToCullingGroup looks up in every file (high byte neither 0 nor 0xFD) is in when the list holds any such id with
// its low 24 bits (DropExpandedTwins may have kept the other one; the engine finds both).
std::uint32_t CountNotFed(const std::vector<std::uint32_t>& list, const std::vector<std::uint32_t>& wanted);
// May the feed answer, as far as the landscape goes: with exterior cells attached, only while the set holds landscape rows (they always go in). Without any, the ground
// would reach the engine by a way the feed does not know, and Umbra answers instead.
constexpr bool TerrainOk(bool setRead, bool exteriorAttached, std::size_t landRows) noexcept { return !setRead || !exteriorAttached || landRows != 0; }

// Ids registered after the set was read, each with the node the engine mapped it to. Any thread pushes (after the engine's own call returned, so a pushed id is in
// its map): two stores, no lock. The frame reads the ones pushed since the set's mark. A slot holds its sequence beside the id, and the node's word the low 16 bits
// of the same sequence above the pointer's 48: an overwritten or half-written slot is seen, never misread.
class IdLog {
public:
    static constexpr std::uint32_t kSlots = 8192;
    // What is kept of a node's address (all of a user-mode pointer). A logged node is only ever compared, never followed.
    static constexpr std::uint64_t kNodeBits = (std::uint64_t{1} << 48) - 1;
    void Push(std::uint32_t id, const void* node = nullptr) noexcept {
        const std::uint64_t seq = head_.fetch_add(1, std::memory_order_acq_rel);
        const std::uint64_t at = seq & (kSlots - 1);
        // The node first: the id's word is the one a reader waits for.
        nodes_[at].store(((seq + 1) << 48) | (reinterpret_cast<std::uintptr_t>(node) & kNodeBits), std::memory_order_release);
        slots_[at].store((seq + 1) << 32 | id, std::memory_order_release);
    }
    std::uint64_t Head() const noexcept { return head_.load(std::memory_order_acquire); }
    // Every id pushed in [from, Head()) with its node's address (the kNodeBits of it): each(id, node). False, having called `each` for some, when any of them is
    // gone or not written yet: the caller must read the map.
    template <class Each>
    bool Read(std::uint64_t from, Each&& each) const noexcept {
        const std::uint64_t to = Head();
        if (to - from > kSlots) return false;
        for (std::uint64_t seq = from; seq < to; ++seq) {
            const std::uint64_t at = seq & (kSlots - 1);
            std::uint64_t value = 0;
            // A writer between its fetch_add and its store: a few instructions.
            for (int spin = 0; spin < 4096; ++spin) {
                value = slots_[at].load(std::memory_order_acquire);
                if ((value >> 32) == ((seq + 1) & 0xFFFFFFFFull)) break;
            }
            if ((value >> 32) != ((seq + 1) & 0xFFFFFFFFull)) return false;
            // The node's word was written before the id's, so it is this push's, unless the ring came round meanwhile: then it carries another sequence, or the
            // id's word has changed.
            const std::uint64_t node = nodes_[at].load(std::memory_order_acquire);
            if ((node >> 48) != ((seq + 1) & 0xFFFFull) || slots_[at].load(std::memory_order_acquire) != value) return false;
            each(static_cast<std::uint32_t>(value), static_cast<std::uintptr_t>(node & kNodeBits));
        }
        return true;
    }

private:
    std::atomic<std::uint64_t> head_{0};
    std::unique_ptr<std::atomic<std::uint64_t>[]> slots_{new std::atomic<std::uint64_t>[kSlots]()};
    std::unique_ptr<std::atomic<std::uint64_t>[]> nodes_{new std::atomic<std::uint64_t>[kSlots]()};
};
// What of the log goes into every list whatever the planes and the table say, each id once, into `out`: the ids pushed since `from` that the set does not hold, and
// those it holds with another node than one logged for them (`stale` as well, sorted). The engine has mapped such an id to a new node since the set was read: its
// row is the old node's, with the old bound and the old table bit, so the id is fed unculled until the set is read again, and by no row (DropIds). An id logged
// with its row's own node is the set's to answer. False as IdLog::Read: the caller must read the map.
bool TakeLogged(const IdLog& idLog, std::uint64_t from, const StaticSet& set, std::vector<std::uint32_t>& out, std::vector<std::uint32_t>& stale);
// Takes every id of `drop` (sorted, each once) out of `ids`; the rest keeps its order.
void DropIds(std::vector<std::uint32_t>& ids, const std::vector<std::uint32_t>& drop);

// sCellPolicyFile: what each camera cell runs. Vanilla: previs as the game has it; Feed: iFeedMode=2's answer where a table covers the camera; Table: previs off,
// the table culls at the seat.
enum class CellRun : std::uint8_t { Vanilla, Feed, Table };
const char* CellRunName(CellRun run) noexcept;
class CellPolicy {
public:
    // Lines "<cell form id, hex> <vanilla|feed|table>" and "default <run>"; '#' starts a comment. Returns a warning per line it cannot read (that line is skipped).
    std::vector<std::string> Parse(std::string_view text);
    CellRun For(std::uint32_t cell) const noexcept;
    bool Names(std::uint32_t cell) const noexcept;
    CellRun Default() const noexcept { return fallback_; }
    std::size_t Size() const noexcept { return runs_.size(); }

private:
    std::vector<std::pair<std::uint32_t, CellRun>> runs_;  // sorted by cell
    CellRun fallback_{CellRun::Feed};
};
// Switch-over that cannot flap at a cell edge: a new run takes over only once the camera has stood in the cell that wants it for kDwell frames and at least kEdge units
// inside it (an interior has no edge), or for kLongDwell frames anywhere in it; and never sooner than kHold frames after the last switch. A camera in no known cell
// changes nothing.
struct PolicySwitch {
    static constexpr std::uint32_t kDwell = 60, kLongDwell = 600, kHold = 120;
    static constexpr float kEdge = 384.f;
    CellRun active{CellRun::Vanilla};
    bool started{false};
    std::uint32_t candidateCell{0}, dwell{0}, sinceSwitch{0};
    CellRun candidate{CellRun::Vanilla};
    // Once a frame. True when `active` changed (the first known cell sets it at once).
    bool Step(std::uint32_t cell, CellRun wanted, float insideBy) noexcept;
};

// Per second: what the feed did and what it cost, as text at the end of the counter file.
struct FeedSecond {
    std::uint64_t second{0};
    std::uint32_t frames{0}, replaced{0}, umbra{0}, filtered{0}, noAnswer{0};
    // Summed; Push turns them into per-frame values. shadowMs = shadowStaticMs + shadowDynamicMs (+ the rain).
    double staticMs{0.0}, dynamicMs{0.0}, shadowMs{0.0}, filterMs{0.0}, setMs{0.0}, shadowStaticMs{0.0}, shadowDynamicMs{0.0};
    std::uint64_t fed{0}, hidden{0}, shadowIds{0}, rainIds{0};
    std::uint32_t mainReused{0}, castersReused{0}, castersBuilt{0};
};
class FeedHistory {
public:
    explicit FeedHistory(std::size_t limit = 900) : limit_(limit) {}
    void SetLimit(std::size_t limit) { limit_ = limit; }
    void Push(const FeedSecond& sample);
    std::string Text() const;

private:
    std::size_t limit_;
    FeedSecond last_;
    double perFrame_[7]{};
    std::deque<std::string> lines_;
};

}  // namespace fobj::cull::feed
