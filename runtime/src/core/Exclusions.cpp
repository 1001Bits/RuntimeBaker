// Faster Objects FO4: merge and cull exclusions.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Exclusions.h"

namespace fobj {
namespace {
constexpr Decision Refuse(Refusal reason) noexcept { return {false, reason}; }

// The never-touch classes shared by merging and culling (lessons 23, 24).
Decision NeverTouched(const MergeCandidate& c, const ExclusionPolicy& policy) noexcept {
    if (c.water || c.kind == ObjectKind::Water) return Refuse(Refusal::ExcludedWater);
    if (c.sky || c.cloud || c.kind == ObjectKind::Sky || c.kind == ObjectKind::Cloud) return Refuse(Refusal::ExcludedSky);
    if (c.lod || c.kind == ObjectKind::Lod) return Refuse(Refusal::ExcludedLod);
    if (c.distance > policy.farDistance) return Refuse(Refusal::ExcludedFar);
    return {};
}
}  // namespace

Decision CanMerge(const MergeCandidate& c, const ExclusionPolicy& policy) noexcept {
    if (const auto never = NeverTouched(c, policy); !never) return never;
    if (c.needsSorting || c.effectShader || c.kind == ObjectKind::Effect) return Refuse(Refusal::ExcludedSortedEffect);
    if (c.particles || c.billboard || c.hasLight || c.kind == ObjectKind::Light) return Refuse(Refusal::ExcludedOddMesh);
    if (c.animated || c.skinned || c.kind == ObjectKind::Actor) return Refuse(Refusal::ExcludedAnimated);
    switch (c.kind) {
    case ObjectKind::Static:
    case ObjectKind::StaticCollection:
        return {};
    case ObjectKind::MovableStatic:
    case ObjectKind::Activator:
    case ObjectKind::Door:
    case ObjectKind::Container:
    case ObjectKind::Furniture:
    case ObjectKind::Terminal:
    case ObjectKind::Tree:
    case ObjectKind::Flora:
        return policy.allowNonStatic ? Decision{} : Refuse(Refusal::ExcludedOddMesh);
    default:
        return Refuse(Refusal::ExcludedOddMesh);
    }
}

Decision CanCull(const MergeCandidate& c, const ExclusionPolicy& policy) noexcept {
    // Culling never touches water, sky, clouds, LOD or far objects; everything else is the culler's own decision.
    return NeverTouched(c, policy);
}

Decision CanHide(const MergeCandidate& c) noexcept {
    const bool staticTier = c.kind == ObjectKind::Static || c.kind == ObjectKind::StaticCollection;
    if (c.ownsCollision && !staticTier) return Refuse(Refusal::ExcludedCollisionOwner);
    return {};
}

Decision CanMergeTogether(const MergeCandidate& a, const MergeCandidate& b, const ExclusionPolicy& policy) noexcept {
    if (const auto da = CanMerge(a, policy); !da) return da;
    if (const auto db = CanMerge(b, policy); !db) return db;
    if (a.room != b.room) return Refuse(Refusal::CrossRoom);
    if (a.portal != b.portal) return Refuse(Refusal::CrossPortal);
    if (a.previsCluster != b.previsCluster) return Refuse(Refusal::CrossPrevisCluster);
    if ((a.forwardLit || b.forwardLit) && (a.forwardLit != b.forwardLit || a.lightSet != b.lightSet)) return Refuse(Refusal::LightSetMismatch);
    return {};
}

Decision Record(Decision decision) noexcept {
    if (!decision.allowed && decision.reason != Refusal::Count) Stats().Refuse(decision.reason);
    return decision;
}

}  // namespace fobj
