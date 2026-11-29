// Faster Objects FO4: iFeedMode, engine free (see Feed.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/Feed.h"

#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <numeric>

namespace fobj::cull::feed {

bool MakePlanes(const Mat4d& worldToClip, const std::array<float, 3>& eye, Planes& out) noexcept {
    out = Planes{};
    out.eye = eye;
    const auto& m = worldToClip.m;
    // Rows of clip = m * p: inside when w + x >= 0, w - x >= 0, w + y >= 0, w - y >= 0, z >= 0, w - z >= 0.
    const double rows[6][4] = {
        {m[3][0] + m[0][0], m[3][1] + m[0][1], m[3][2] + m[0][2], m[3][3] + m[0][3]},
        {m[3][0] - m[0][0], m[3][1] - m[0][1], m[3][2] - m[0][2], m[3][3] - m[0][3]},
        {m[3][0] + m[1][0], m[3][1] + m[1][1], m[3][2] + m[1][2], m[3][3] + m[1][3]},
        {m[3][0] - m[1][0], m[3][1] - m[1][1], m[3][2] - m[1][2], m[3][3] - m[1][3]},
        {m[2][0], m[2][1], m[2][2], m[2][3]},
        {m[3][0] - m[2][0], m[3][1] - m[2][1], m[3][2] - m[2][2], m[3][3] - m[2][3]},
    };
    for (int k = 0; k < 6; ++k) {
        const double length = std::sqrt(rows[k][0] * rows[k][0] + rows[k][1] * rows[k][1] + rows[k][2] * rows[k][2]);
        if (!(length > 0.0) || !std::isfinite(length) || !std::isfinite(rows[k][3])) {
            out = Planes{};
            out.eye = eye;
            out.all = true;
            return false;
        }
        // In world space: n . p + d. Relative to the eye: n . (p - eye) + (d + n . eye), computed in double so a far-out eye keeps its precision.
        const double nx = rows[k][0] / length, ny = rows[k][1] / length, nz = rows[k][2] / length, d = rows[k][3] / length;
        out.nx[k] = static_cast<float>(nx);
        out.ny[k] = static_cast<float>(ny);
        out.nz[k] = static_cast<float>(nz);
        out.d[k] = static_cast<float>(d + nx * eye[0] + ny * eye[1] + nz * eye[2]);
    }
    return true;
}

Planes Widened(const Planes& planes, float by) noexcept {
    Planes out = planes;
    for (int k = 0; k < 6; ++k) out.d[k] += by;
    return out;
}

Planes ShadowPlanes(const Planes& view, float side, float farDistance) noexcept {
    Planes out = Widened(view, side);
    // Relative to the eye the far plane is n . p + d with n against the view direction and d its distance: d is where it stands.
    if (!out.all && std::isfinite(farDistance) && farDistance + side < out.d[kFarPlane]) out.d[kFarPlane] = farDistance + side;
    return out;
}

bool SphereTouches(const Planes& planes, const float center[3], float radius, float slack) noexcept {
    if (planes.all) return true;
    const float px = center[0] - planes.eye[0], py = center[1] - planes.eye[1], pz = center[2] - planes.eye[2], reach = -(radius + slack);
    for (int k = 0; k < 6; ++k)
        if (!(planes.nx[k] * px + planes.ny[k] * py + planes.nz[k] * pz + planes.d[k] >= reach)) return false;
    return true;
}

bool SphereInside(const Planes& planes, const float center[3], float radius, float slack) noexcept {
    if (planes.all) return true;
    const float px = center[0] - planes.eye[0], py = center[1] - planes.eye[1], pz = center[2] - planes.eye[2], reach = radius + slack;
    for (int k = 0; k < 6; ++k)
        if (!(planes.nx[k] * px + planes.ny[k] * py + planes.nz[k] * pz + planes.d[k] >= reach)) return false;
    return true;
}

bool BoxTouches(const Planes& planes, const float lo[3], const float hi[3], float slack) noexcept {
    if (planes.all) return true;
    for (int k = 0; k < 3; ++k)
        if (!(lo[k] <= hi[k])) return true;  // not a box (NaN, inverted): never left out
    // The corner farthest along each plane's normal decides.
    const float x0 = lo[0] - planes.eye[0], y0 = lo[1] - planes.eye[1], z0 = lo[2] - planes.eye[2];
    const float x1 = hi[0] - planes.eye[0], y1 = hi[1] - planes.eye[1], z1 = hi[2] - planes.eye[2];
    for (int k = 0; k < 6; ++k) {
        const float px = planes.nx[k] >= 0.f ? x1 : x0, py = planes.ny[k] >= 0.f ? y1 : y0, pz = planes.nz[k] >= 0.f ? z1 : z0;
        if (planes.nx[k] * px + planes.ny[k] * py + planes.nz[k] * pz + planes.d[k] < -slack) return false;
    }
    return true;
}

namespace {
float AxisGap(float p, float lo, float hi) noexcept { return p < lo ? lo - p : p > hi ? p - hi : 0.f; }

// How far a sweep moves a point along a plane's normal at most: both ways |n . dir|, down the light only max(0, n . dir).
float Along(const Planes& planes, int k, const Sweep& sweep, float length) noexcept {
    const float dot = planes.nx[k] * sweep.dir[0] + planes.ny[k] * sweep.dir[1] + planes.nz[k] * sweep.dir[2];
    return (sweep.oneWay ? std::max(0.f, dot) : std::abs(dot)) * length;
}
}  // namespace

bool BoxWithin(const std::array<float, 3>& point, const float lo[3], const float hi[3], float range) noexcept {
    for (int k = 0; k < 3; ++k)
        if (!(lo[k] <= hi[k])) return true;
    const float dx = AxisGap(point[0], lo[0], hi[0]), dy = AxisGap(point[1], lo[1], hi[1]), dz = AxisGap(point[2], lo[2], hi[2]);
    return dx * dx + dy * dy + dz * dz <= range * range;
}

bool BoxWithinColumn(const std::array<float, 3>& point, const float lo[3], const float hi[3], float range) noexcept {
    for (int k = 0; k < 2; ++k)
        if (!(lo[k] <= hi[k])) return true;
    const float dx = AxisGap(point[0], lo[0], hi[0]), dy = AxisGap(point[1], lo[1], hi[1]);
    return dx * dx + dy * dy <= range * range;
}

bool UnitDirection(const float in[3], float out[3]) noexcept {
    if (!in || !std::isfinite(in[0]) || !std::isfinite(in[1]) || !std::isfinite(in[2])) return false;
    const float length = std::sqrt(in[0] * in[0] + in[1] * in[1] + in[2] * in[2]);
    if (!(length > 0.5f && length < 2.f)) return false;
    for (int k = 0; k < 3; ++k) out[k] = in[k] / length;
    return true;
}

bool MakeSweep(const float light[3], Sweep& out) noexcept {
    float unit[3];
    if (!UnitDirection(light, unit)) return false;
    const float sign = unit[2] > 0.f ? -1.f : 1.f;
    for (int k = 0; k < 3; ++k) out.dir[k] = unit[k] * sign;
    out.sinElevation = -out.dir[2];
    out.oneWay = out.sinElevation >= kFlatSun;
    return true;
}

float SweepLength(const Sweep& sweep, float height, float relief, float maxLength) noexcept {
    const float rise = std::max(sweep.sinElevation, kFlatSun);
    const float length = (std::max(height, 0.f) + relief) / rise;
    return std::isfinite(length) ? std::min(length, maxLength) : maxLength;
}

bool SphereSweepTouches(const Planes& planes, const float center[3], float radius, const Sweep& sweep, float length, float slack) noexcept {
    if (planes.all) return true;
    const float px = center[0] - planes.eye[0], py = center[1] - planes.eye[1], pz = center[2] - planes.eye[2], reach = -(radius + slack);
    for (int k = 0; k < 6; ++k)
        if (!(planes.nx[k] * px + planes.ny[k] * py + planes.nz[k] * pz + planes.d[k] + Along(planes, k, sweep, length) >= reach)) return false;
    return true;
}

bool BoxSweepTouches(const Planes& planes, const float lo[3], const float hi[3], const Sweep& sweep, float length, float slack) noexcept {
    if (planes.all) return true;
    for (int k = 0; k < 3; ++k)
        if (!(lo[k] <= hi[k])) return true;
    const float x0 = lo[0] - planes.eye[0], y0 = lo[1] - planes.eye[1], z0 = lo[2] - planes.eye[2];
    const float x1 = hi[0] - planes.eye[0], y1 = hi[1] - planes.eye[1], z1 = hi[2] - planes.eye[2];
    for (int k = 0; k < 6; ++k) {
        const float px = planes.nx[k] >= 0.f ? x1 : x0, py = planes.ny[k] >= 0.f ? y1 : y0, pz = planes.nz[k] >= 0.f ? z1 : z0;
        if (planes.nx[k] * px + planes.ny[k] * py + planes.nz[k] * pz + planes.d[k] + Along(planes, k, sweep, length) < -slack) return false;
    }
    return true;
}

bool SphereSweepTouches(const Planes& planes, const float center[3], float radius, const float dir[3], float length, float slack) noexcept {
    Sweep both;
    for (int k = 0; k < 3; ++k) both.dir[k] = dir[k];
    both.oneWay = false;
    return SphereSweepTouches(planes, center, radius, both, length, slack);
}

bool BoxSweepTouches(const Planes& planes, const float lo[3], const float hi[3], const float dir[3], float length, float slack) noexcept {
    Sweep both;
    for (int k = 0; k < 3; ++k) both.dir[k] = dir[k];
    both.oneWay = false;
    return BoxSweepTouches(planes, lo, hi, both, length, slack);
}

void IdIndex::Build(const std::vector<std::uint32_t>& ids) {
    std::size_t size = 64;
    while (size < ids.size() * 2) size <<= 1;
    slots_.assign(size, Slot{});
    mask_ = size - 1;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::uint32_t id = ids[i];
        if (id == 0) continue;
        std::size_t at = Hash(id) & mask_;
        while (slots_[at].id != 0 && slots_[at].id != id) at = (at + 1) & mask_;
        if (slots_[at].id == 0) slots_[at] = Slot{id, static_cast<std::int32_t>(i)};
    }
}

void StaticSet::Clear() noexcept {
    ids.clear();
    x.clear();
    y.clear();
    z.clear();
    r.clear();
    chunk.clear();
    node.clear();
    groups.clear();
    unknownBounds = chunks = expanded = 0;
    index_.Clear();
}

void StaticSet::Reserve(std::size_t count) {
    ids.reserve(count);
    x.reserve(count);
    y.reserve(count);
    z.reserve(count);
    r.reserve(count);
    chunk.reserve(count);
    node.reserve(count);
}

void StaticSet::Add(std::uint32_t id, const Bound& bound, const ChunkId* chunkId, const void* engineNode) {
    const bool known = bound.radius > 0.f && std::isfinite(bound.radius) && std::isfinite(bound.center[0]) && std::isfinite(bound.center[1]) && std::isfinite(bound.center[2]);
    ids.push_back(id);
    x.push_back(known ? bound.center[0] : 0.f);
    y.push_back(known ? bound.center[1] : 0.f);
    z.push_back(known ? bound.center[2] : 0.f);
    r.push_back(known ? bound.radius : -1.f);
    chunk.push_back(chunkId ? *chunkId : ChunkId{});
    node.push_back(engineNode);
    if (!known) ++unknownBounds;
    if (chunkId && chunkId->cell != 0) ++chunks;
    const std::uint32_t high = id >> 24;
    if (high != 0 && high != 0xFD) ++expanded;
}

namespace {
template <class T>
void Gather(std::vector<T>& values, std::vector<T>& spare, const std::vector<std::uint32_t>& order) {
    spare.resize(order.size());
    for (std::size_t k = 0; k < order.size(); ++k) spare[k] = values[order[k]];
    values.swap(spare);
}
std::uint32_t GridCell(float v) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(std::clamp(std::floor(v / kGroupSize), -1.0e6f, 1.0e6f)) + 0x40000000);
}
}  // namespace

void StaticSet::Seal() {
    const std::size_t n = ids.size();
    // Each row's grid cell as a bucket, through a small open-addressing table of the cells seen (a loaded area spans a few hundred); rows without a bound share
    // one cell that sorts last.
    constexpr std::uint64_t kNoCell = ~std::uint64_t{0};
    constexpr std::uint32_t kEmpty = ~0u;
    std::vector<std::uint64_t> cells;
    std::vector<std::uint32_t> table(1024, kEmpty);
    std::size_t mask = table.size() - 1;
    const auto mix = [](std::uint64_t cell) { return static_cast<std::size_t>((cell * 0x9E3779B97F4A7C15ull) >> 32); };
    const auto place = [&](std::uint32_t bucket) {
        std::size_t at = mix(cells[bucket]) & mask;
        while (table[at] != kEmpty) at = (at + 1) & mask;
        table[at] = bucket;
    };
    rowBucket_.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t cell = r[i] >= 0.f ? (std::uint64_t{GridCell(x[i])} << 32) | GridCell(y[i]) : kNoCell;
        std::size_t at = mix(cell) & mask;
        while (table[at] != kEmpty && cells[table[at]] != cell) at = (at + 1) & mask;
        if (table[at] == kEmpty) {
            table[at] = static_cast<std::uint32_t>(cells.size());
            cells.push_back(cell);
            if (cells.size() * 2 > table.size()) {
                table.assign(table.size() * 2, kEmpty);
                mask = table.size() - 1;
                for (std::uint32_t b = 0; b < cells.size(); ++b) place(b);
            }
            rowBucket_[i] = static_cast<std::uint32_t>(cells.size() - 1);
        } else {
            rowBucket_[i] = table[at];
        }
    }
    // The buckets in the order of their cells, then a counting sort: rows of one cell together, in the order they came.
    std::vector<std::uint32_t> byCell(cells.size()), offset(cells.size() + 1, 0);
    std::iota(byCell.begin(), byCell.end(), 0u);
    std::ranges::sort(byCell, {}, [&](std::uint32_t b) { return cells[b]; });
    std::vector<std::uint32_t> rank(cells.size());
    for (std::uint32_t k = 0; k < byCell.size(); ++k) rank[byCell[k]] = k;
    for (std::size_t i = 0; i < n; ++i) ++offset[rank[rowBucket_[i]] + 1];
    for (std::size_t k = 0; k < cells.size(); ++k) offset[k + 1] += offset[k];
    std::vector<std::uint32_t> cellStart(offset.begin(), offset.end());
    order_.resize(n);
    placed.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t row = offset[rank[rowBucket_[i]]]++;
        order_[row] = static_cast<std::uint32_t>(i);
        placed[i] = row;
    }
    Gather(ids, spareIds_, order_);
    Gather(x, spareX_, order_);
    Gather(y, spareY_, order_);
    Gather(z, spareZ_, order_);
    Gather(r, spareR_, order_);
    Gather(chunk, spareChunk_, order_);
    Gather(node, spareNode_, order_);
    // One group per cell: a sphere around the cell's rows' spheres.
    groups.clear();
    groups.reserve(cells.size());
    for (std::size_t k = 0; k < cells.size(); ++k) {
        const std::size_t first = cellStart[k], end = cellStart[k + 1];
        if (first == end) continue;
        Group group;
        group.first = static_cast<std::uint32_t>(first);
        group.count = static_cast<std::uint32_t>(end - first);
        if (r[first] >= 0.f) {
            double cx = 0.0, cy = 0.0, cz = 0.0;
            for (std::size_t i = first; i < end; ++i) {
                cx += x[i];
                cy += y[i];
                cz += z[i];
            }
            const double count = static_cast<double>(end - first);
            group.x = static_cast<float>(cx / count);
            group.y = static_cast<float>(cy / count);
            group.z = static_cast<float>(cz / count);
            float radius = 0.f;
            for (std::size_t i = first; i < end; ++i) {
                const float dx = x[i] - group.x, dy = y[i] - group.y, dz = z[i] - group.z;
                radius = std::max(radius, std::sqrt(dx * dx + dy * dy + dz * dz) + r[i]);
            }
            group.r = radius * 1.0001f + 1.f;  // float rounding: the group holds every row
        }
        groups.push_back(group);
    }
    index_.Build(ids);
}

std::uint32_t SelectSphere(const StaticSet& set, const std::array<float, 3>& eye, float range, std::vector<std::uint32_t>& out) {
    std::uint32_t added = 0;
    for (std::size_t i = 0; i < set.Size(); ++i) {
        const float radius = set.r[i];
        if (radius >= 0.f) {
            const float dx = set.x[i] - eye[0], dy = set.y[i] - eye[1], dz = set.z[i] - eye[2], reach = range + radius;
            if (!(dx * dx + dy * dy + dz * dz <= reach * reach)) continue;
        }
        out.push_back(set.ids[i]);
        ++added;
    }
    return added;
}

std::uint32_t SelectCasters(const StaticSet& set, const Planes& shadowPlanes, const Sweep& sweep, float relief, float maxLength, float minRatio, std::vector<std::uint32_t>& out) {
    std::uint32_t added = 0;
    const auto& eye = shadowPlanes.eye;
    for (const auto& group : set.groups) {
        const std::size_t end = std::size_t(group.first) + group.count;
        if (group.r >= 0.f && !shadowPlanes.all) {
            const float center[3] = {group.x, group.y, group.z};
            if (!SphereSweepTouches(shadowPlanes, center, group.r, sweep, SweepLength(sweep, 2.f * group.r, relief, maxLength), kSlack)) continue;
        }
        for (std::size_t i = group.first; i < end; ++i) {
            const float radius = set.r[i];
            if (radius >= 0.f) {
                const float center[3] = {set.x[i], set.y[i], set.z[i]};
                if (minRatio > 0.f) {
                    const float dx = center[0] - eye[0], dy = center[1] - eye[1], dz = center[2] - eye[2];
                    if (radius * radius < minRatio * minRatio * (dx * dx + dy * dy + dz * dz)) continue;
                }
                if (!SphereSweepTouches(shadowPlanes, center, radius, sweep, SweepLength(sweep, 2.f * radius, relief, maxLength), kSlack)) continue;
            }
            out.push_back(set.ids[i]);
            ++added;
        }
    }
    return added;
}

std::uint32_t SelectColumn(const StaticSet& set, const std::array<float, 3>& eye, float range, std::vector<std::uint32_t>& out) {
    std::uint32_t added = 0;
    for (std::size_t i = 0; i < set.Size(); ++i) {
        const float radius = set.r[i];
        if (radius >= 0.f) {
            const float dx = set.x[i] - eye[0], dy = set.y[i] - eye[1], reach = range + radius;
            if (!(dx * dx + dy * dy <= reach * reach)) continue;
        }
        out.push_back(set.ids[i]);
        ++added;
    }
    return added;
}

void DropExpandedTwins(std::vector<std::uint32_t>& ids, std::vector<std::uint32_t>& scratch) {
    constexpr std::uint32_t kLow = 0x00FFFFFFu;
    scratch.clear();
    std::size_t kept = 0;
    for (const auto id : ids) {
        const std::uint32_t high = id >> 24;
        if (high != 0 && high != 0xFD) scratch.push_back(id);
        else ids[kept++] = id;
    }
    if (scratch.size() > 1) {
        std::ranges::sort(scratch, {}, [](std::uint32_t id) { return id & kLow; });
        scratch.erase(std::unique(scratch.begin(), scratch.end(), [](std::uint32_t a, std::uint32_t b) { return (a & kLow) == (b & kLow); }), scratch.end());
    }
    ids.resize(kept);
    ids.insert(ids.end(), scratch.begin(), scratch.end());
}

bool TakeLogged(const IdLog& idLog, std::uint64_t from, const StaticSet& set, std::vector<std::uint32_t>& out, std::vector<std::uint32_t>& stale) {
    out.clear();
    stale.clear();
    const bool whole = idLog.Read(from, [&](std::uint32_t id, std::uintptr_t node) {
        if (id == 0) return;
        const std::int32_t row = set.Find(id);
        if (row < 0) out.push_back(id);
        else if ((reinterpret_cast<std::uintptr_t>(set.node[static_cast<std::size_t>(row)]) & IdLog::kNodeBits) != node) stale.push_back(id);
    });
    if (!whole) return false;
    const auto once = [](std::vector<std::uint32_t>& ids) {
        std::ranges::sort(ids);
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    };
    once(out);
    if (!stale.empty()) {
        once(stale);
        out.insert(out.end(), stale.begin(), stale.end());  // no id is in both: the set holds it or does not
    }
    return true;
}

void DropIds(std::vector<std::uint32_t>& ids, const std::vector<std::uint32_t>& drop) {
    if (drop.empty()) return;
    const std::uint32_t low = drop.front(), high = drop.back();
    std::erase_if(ids, [&](std::uint32_t id) { return id >= low && id <= high && std::binary_search(drop.begin(), drop.end(), id); });
}

void CallbackIds::Read(const std::byte* entries, std::uint32_t capacity, std::size_t stride, std::size_t nextAt) {
    Clear();
    if (!entries) return;
    for (std::uint32_t i = 0; i < capacity; ++i) {
        const auto* entry = entries + std::size_t(i) * stride;
        const void* next = nullptr;
        std::memcpy(&next, entry + nextAt, sizeof next);
        if (!next) continue;
        std::uint32_t id = 0;
        std::memcpy(&id, entry, sizeof id);
        ids_.push_back(id);
    }
    std::ranges::sort(ids_);
    ids_.erase(std::unique(ids_.begin(), ids_.end()), ids_.end());
    for (const auto id : ids_) filter_[Bit(id) >> 6] |= std::uint64_t{1} << (Bit(id) & 63u);
}

void CallbackIds::Clear() noexcept {
    ids_.clear();
    filter_ = {};
}

bool CallbackIds::Contains(std::uint32_t id) const noexcept {
    const auto bit = Bit(id);
    if (!((filter_[bit >> 6] >> (bit & 63u)) & 1u)) return false;
    return std::ranges::binary_search(ids_, id);
}

std::uint32_t CountNotFed(const std::vector<std::uint32_t>& list, const std::vector<std::uint32_t>& wanted) {
    constexpr std::uint32_t kLow = 0x00FFFFFFu;
    const auto expanded = [](std::uint32_t id) {
        const std::uint32_t high = id >> 24;
        return high != 0 && high != 0xFD;
    };
    std::uint32_t missing = 0;
    for (const auto id : wanted) {
        const bool twin = expanded(id);
        const bool in = std::ranges::any_of(list, [&](std::uint32_t other) { return other == id || (twin && expanded(other) && (other & kLow) == (id & kLow)); });
        if (!in) ++missing;
    }
    return missing;
}

const char* CellRunName(CellRun run) noexcept {
    switch (run) {
    case CellRun::Vanilla: return "vanilla";
    case CellRun::Feed: return "feed";
    case CellRun::Table: return "table";
    }
    return "?";
}

std::vector<std::string> CellPolicy::Parse(std::string_view text) {
    std::vector<std::string> warnings;
    runs_.clear();
    fallback_ = CellRun::Feed;
    const auto runOf = [](std::string_view word, CellRun& out) {
        if (word == "vanilla") out = CellRun::Vanilla;
        else if (word == "feed") out = CellRun::Feed;
        else if (word == "table") out = CellRun::Table;
        else return false;
        return true;
    };
    std::size_t lineNo = 0;
    while (!text.empty()) {
        const auto end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        ++lineNo;
        if (const auto hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        const auto trim = [](std::string_view v) {
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r')) v.remove_prefix(1);
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) v.remove_suffix(1);
            return v;
        };
        line = trim(line);
        if (line.empty()) continue;
        const auto space = line.find_first_of(" \t");
        const auto first = line.substr(0, space);
        const auto second = space == std::string_view::npos ? std::string_view{} : trim(line.substr(space));
        CellRun run{};
        if (!runOf(second, run)) {
            warnings.push_back(std::format("line {}: '{}' is no run (vanilla, feed or table)", lineNo, second));
            continue;
        }
        if (first == "default") {
            fallback_ = run;
            continue;
        }
        std::uint32_t cell = 0;
        bool ok = !first.empty() && first.size() <= 8;
        for (const char c : first) {
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0) ok = false;
            else cell = cell << 4 | static_cast<std::uint32_t>(digit);
        }
        if (!ok || cell == 0) {
            warnings.push_back(std::format("line {}: '{}' is no cell form id", lineNo, first));
            continue;
        }
        runs_.emplace_back(cell, run);
    }
    std::ranges::stable_sort(runs_, {}, &std::pair<std::uint32_t, CellRun>::first);
    // A cell named twice: the last line wins.
    std::vector<std::pair<std::uint32_t, CellRun>> unique;
    for (const auto& entry : runs_) {
        if (!unique.empty() && unique.back().first == entry.first) unique.back() = entry;
        else unique.push_back(entry);
    }
    runs_.swap(unique);
    return warnings;
}

bool CellPolicy::Names(std::uint32_t cell) const noexcept {
    const auto at = std::ranges::lower_bound(runs_, cell, {}, &std::pair<std::uint32_t, CellRun>::first);
    return at != runs_.end() && at->first == cell;
}

CellRun CellPolicy::For(std::uint32_t cell) const noexcept {
    const auto at = std::ranges::lower_bound(runs_, cell, {}, &std::pair<std::uint32_t, CellRun>::first);
    return at != runs_.end() && at->first == cell ? at->second : fallback_;
}

bool PolicySwitch::Step(std::uint32_t cell, CellRun wanted, float insideBy) noexcept {
    if (sinceSwitch < 0xFFFFFFFFu) ++sinceSwitch;
    if (cell == 0) return false;
    if (!started) {
        started = true;
        active = candidate = wanted;
        candidateCell = cell;
        dwell = sinceSwitch = 0;
        return true;
    }
    if (cell != candidateCell || wanted != candidate) {
        candidateCell = cell;
        candidate = wanted;
        dwell = 0;
    } else if (dwell < 0xFFFFFFFFu) {
        ++dwell;
    }
    if (candidate == active || sinceSwitch < kHold) return false;
    if (!((dwell >= kDwell && insideBy >= kEdge) || dwell >= kLongDwell)) return false;
    active = candidate;
    sinceSwitch = 0;
    return true;
}

void FeedHistory::Push(const FeedSecond& sample) {
    last_ = sample;
    const double replaced = std::max(1u, sample.replaced), filtered = std::max(1u, sample.filtered), frames = std::max(1u, sample.frames);
    perFrame_[0] = sample.staticMs / replaced;
    perFrame_[1] = sample.dynamicMs / replaced;
    perFrame_[2] = sample.shadowMs / replaced;
    perFrame_[3] = sample.filterMs / filtered;
    perFrame_[4] = sample.setMs / frames;
    perFrame_[5] = sample.shadowStaticMs / replaced;
    perFrame_[6] = sample.shadowDynamicMs / replaced;
    const double answered = std::max(1u, sample.replaced + sample.filtered);
    lines_.push_front(std::format("cull.feed.history={} {} {} {} {} {} {:.3f} {:.3f} {:.3f} {:.3f} {:.3f} {:.0f} {:.0f} {:.3f} {:.3f} {} {} {}\n", sample.second, sample.frames, sample.replaced, sample.umbra,
                                  sample.filtered, sample.noAnswer, perFrame_[0], perFrame_[1], perFrame_[2], perFrame_[3], perFrame_[4], static_cast<double>(sample.fed) / answered,
                                  static_cast<double>(sample.hidden) / answered, perFrame_[5], perFrame_[6], sample.mainReused, sample.castersReused, sample.castersBuilt));
    while (lines_.size() > limit_) lines_.pop_back();
}

std::string FeedHistory::Text() const {
    const double replaced = std::max(1u, last_.replaced), answered = std::max(1u, last_.replaced + last_.filtered);
    std::string out = std::format(
        "cull.feed.frameMs.static={:.4f}\ncull.feed.frameMs.dynamic={:.4f}\ncull.feed.frameMs.shadow={:.4f}\ncull.feed.frameMs.shadowStatic={:.4f}\ncull.feed.frameMs.shadowDynamic={:.4f}\n"
        "cull.feed.frameMs.filter={:.4f}\ncull.feed.frameMs.set={:.4f}\n"
        "cull.feed.perSecond.frames={}\ncull.feed.perSecond.replaced={}\ncull.feed.perSecond.umbra={}\ncull.feed.perSecond.filtered={}\ncull.feed.perSecond.noAnswer={}\n"
        "cull.feed.perSecond.mainReused={}\ncull.feed.perSecond.castersReused={}\ncull.feed.perSecond.castersBuilt={}\n"
        "cull.feed.perFrame.fed={:.0f}\ncull.feed.perFrame.hidden={:.0f}\ncull.feed.perFrame.shadowIds={:.0f}\ncull.feed.perFrame.rainIds={:.0f}\n"
        "cull.feed.history.columns=second frames replaced umbra filtered noAnswer staticMs dynamicMs shadowMs filterMs setMs fedPerFrame hiddenPerFrame shadowStaticMs shadowDynamicMs "
        "mainReused castersReused castersBuilt\n",
        perFrame_[0], perFrame_[1], perFrame_[2], perFrame_[5], perFrame_[6], perFrame_[3], perFrame_[4], last_.frames, last_.replaced, last_.umbra, last_.filtered, last_.noAnswer, last_.mainReused,
        last_.castersReused, last_.castersBuilt, static_cast<double>(last_.fed) / answered, static_cast<double>(last_.hidden) / answered, static_cast<double>(last_.shadowIds) / replaced,
        static_cast<double>(last_.rainIds) / replaced);
    for (const auto& line : lines_) out += line;
    return out;
}

}  // namespace fobj::cull::feed
