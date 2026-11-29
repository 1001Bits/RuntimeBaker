// Faster Objects FO4: the cull seat's rules, engine free. Offsets and flag values are in CullEngine.cpp, which feeds these from the game.
//
// AddP1FadeNode hands AddP1 three bits of each flattened geometry entry (set by DoBuildGeomArray::Recurse and
// BSFadeNode::ComputeGeomArray): 4 the first mesh of a BSOrderedNode group, 0x10 every mesh from the first such group to the end of the
// node's list, 8 the first mesh after an ordered group (or its last member when the group ends the list). AddP1 turns 4 and 8 into pending
// begin/end state on the culling batch that the next BSCuller::Add picks up, so dropping a flagged mesh would move that state onto another
// mesh. A mesh with any of the three stays.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/Culler.h"
#include "cull/Shaders.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace fobj::cull {

inline constexpr std::uint64_t kNodeAppCulled = 0x1;       // NiAVObject flags (+0x108): hidden
inline constexpr std::uint64_t kNodeAlwaysDraw = 0x800;    // BSCuller::Add treats it as visible without a frustum test
inline constexpr std::uint64_t kNodeFadeNode = 0x4000;     // bit 14: AsFadeNode is worth asking

// Who a fade node belongs to, read from its userData (the reference TESObjectREFR::Set3D stores there) and the reference's form types.
enum class Owner : std::uint8_t {
    None,    // no reference: a chunk, an object LOD block, anything else the engine attaches itself
    Static,  // a reference placed in the world that is neither an actor nor a door
    Door,
    Actor,
    Other,   // any other kind of reference (projectiles, hazards): never a candidate, not cut out of the depth
};

// Water, sky, clouds and LOD are never culled by us (Skyrim lessons 23 and 24). Nodes without an owner are candidates only as chunks, which
// keeps LOD blocks and terrain out; water and sky meshes inside a candidate are looked for once a test says hidden.
struct FadeFacts {
    std::uint64_t flags{0};
    float radius{0.f};
    Owner owner{Owner::None};
    bool isChunk{false};
};

// Moving references are cut out of the depth (they must not keep hiding what stands behind them), and are never candidates themselves.
constexpr bool IsMover(Owner owner) noexcept { return owner == Owner::Actor || owner == Owner::Door; }

// Is this node a candidate at all? A radius of zero, NaN or below means no usable bound.
constexpr bool FadeCandidateAllowed(const FadeFacts& f, bool chunksOnly) noexcept {
    if ((f.flags & kNodeAlwaysDraw) != 0 || !(f.radius > 0.f)) return false;
    if (IsMover(f.owner)) return false;
    return f.isChunk || (!chunksOnly && f.owner == Owner::Static);
}

struct MeshFacts {
    std::uint64_t flags{0};
    bool orderedGroupStart{false};
    bool fromFirstOrderedGroup{false};
    bool orderedGroupEnd{false};
    bool skinned{false};
    float radius{0.f};
};

constexpr bool MeshMayBeCulled(const MeshFacts& m) noexcept {
    return (m.flags & kNodeAlwaysDraw) == 0 && !m.orderedGroupStart && !m.fromFirstOrderedGroup && !m.orderedGroupEnd && !m.skinned && m.radius > 0.f;
}

// The chunk table: fade node pointer -> ChunkId, read only once published. Built at the safe point from the attached cells' preCombined
// arrays, looked up on culling threads. Pointers are compared, never followed. Open addressing, power-of-two size, at most half full.
class ChunkTable {
public:
    struct Entry {
        const void* node{nullptr};
        ChunkId id;
    };
    ChunkTable() = default;
    explicit ChunkTable(std::span<const Entry> entries) {
        std::size_t size = 64;
        while (size < entries.size() * 2) size <<= 1;
        slots_.assign(size, Entry{});
        mask_ = size - 1;
        for (const auto& entry : entries) {
            if (!entry.node) continue;
            std::size_t at = Hash(entry.node) & mask_;
            while (slots_[at].node && slots_[at].node != entry.node) at = (at + 1) & mask_;
            if (!slots_[at].node) ++count_;
            slots_[at] = entry;
        }
    }
    const ChunkId* Find(const void* node) const noexcept {
        if (slots_.empty()) return nullptr;
        for (std::size_t at = Hash(node) & mask_;; at = (at + 1) & mask_) {
            const auto& slot = slots_[at];
            if (!slot.node) return nullptr;
            if (slot.node == node) return &slot.id;
        }
    }
    std::size_t Size() const noexcept { return count_; }

private:
    static std::size_t Hash(const void* node) noexcept {
        return static_cast<std::size_t>(((reinterpret_cast<std::uintptr_t>(node) >> 4) * 0x9E3779B97F4A7C15ull) >> 32);
    }
    std::vector<Entry> slots_;
    std::size_t mask_{0}, count_{0};
};

// The chunk index as RegisterCombinedObjectVisibility counts: walk the preCombined array in order, an entry counts when `isFadeNode` holds
// for it. (Engine free so the test can hold it to the engine's rule.)
template <class Node, class IsFadeNode, class Emit>
void CountChunks(std::span<Node* const> preCombined, std::uint32_t cell, IsFadeNode&& isFadeNode, Emit&& emit) {
    std::uint32_t index = 0;
    for (auto* node : preCombined) {
        if (!node || !isFadeNode(node)) continue;
        emit(ChunkTable::Entry{node, ChunkId{cell, index}});
        ++index;
    }
}

// The engine's own previs id for a chunk (RegisterCombinedObjectVisibility): for a table keyed from baked data.
constexpr std::uint32_t PrevisIdOfChunk(std::int32_t gridX, std::int32_t gridY, bool exterior, std::uint32_t index) noexcept {
    const auto low5 = [](std::int32_t v) { return static_cast<std::uint32_t>(v) & 31u; };
    const std::uint32_t cell = exterior ? (low5(gridX) << 5 | low5(gridY)) : 0u;
    return 0xFD000000u | (cell << 14) | (index & 0x3FFFu);
}

// A moving reference's world bound, widened for a pose that can trail by a frame. An actor's root bound can be far larger than its body
// (Skyrim: a Skeleton's 4,605 units, Wisps' 11,254 with their effects), which puts it at the eye from far away and empties the depth: above
// kMoverCap the reference's own position stands in with that radius.
inline constexpr float kMoverCap = 1024.f;
struct Mover {
    float center[3]{};
    float radius{0.f};
};
inline Mover MoverBound(const Bound& bound, const float position[3], bool actor) noexcept {
    Mover out;
    const float radius = bound.radius * 1.25f + 16.f;
    const bool capped = actor && radius > kMoverCap;
    for (int k = 0; k < 3; ++k) out.center[k] = capped ? position[k] : bound.center[k];
    out.radius = capped ? kMoverCap : radius;
    return out;
}

// This frame's moving references cut out of a reduction by their screen rectangles. One without a screen rectangle (its bounds hold the eye,
// or reach the camera plane) cannot be cut out by area: every depth nearer than the far side of its bounds counts as far instead, and the
// occluders beyond it still cull. False when more of them are visible than the list holds: no capture from this frame.
inline bool CutMovers(reduce::Params& params, std::span<const Mover> movers, const Mat4& worldToClip, const std::array<float, 3>& eye, float nearExempt, float eyeExempt, const DepthModel& depth) noexcept {
    float exempt = std::max(nearExempt, eyeExempt);
    for (const auto& m : movers) {
        float rect[4];
        if (!ScreenRect(worldToClip, m.center, m.radius, rect)) {
            // Wholly within the near exemption or behind the eye: its depths are already ignored, so nothing is widened for it.
            if (FarthestW(worldToClip, m.center, m.radius) <= nearExempt) continue;
            const float dx = m.center[0] - eye[0], dy = m.center[1] - eye[1], dz = m.center[2] - eye[2];
            exempt = std::max(exempt, std::sqrt(dx * dx + dy * dy + dz * dz) + m.radius);
            continue;
        }
        if (!reduce::Exclude(params, rect)) return false;
    }
    if (exempt > nearExempt) params.options[0] = depth.Ndc(exempt);
    return true;
}

// Moved far from the last capture, or no capture: nothing may be hidden. Used by both cullers to decide a result still applies.
inline bool EyeWithin(const std::array<float, 3>& a, const std::array<float, 3>& b, float distance) noexcept {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz <= distance * distance;
}

}  // namespace fobj::cull
