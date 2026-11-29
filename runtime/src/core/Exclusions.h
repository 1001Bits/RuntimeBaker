// Faster Objects FO4: what the merge and cull logic must never touch (stub policy API, tested in the self test).
// Lessons:
// - section 6 item 23: sky, clouds, LOD and far objects are never merged or culled by us (Skyrim 1.0.2 clouds and LOD
//   vanished);
// - section 6 item 24: water is never merged or culled by us (open bug "Broken water");
// - section 6 item 21: never merge across rooms, portals or previs clusters; forward-lit shapes merge only with shapes
//   lit by the same lights (Skyrim 1.0.1 light leak through walls); report 2: merges across room groups made Blue Palace
//   and Dragonsreach worse;
// - report 1.1 torchfire-crash: odd meshes (particles, billboards, controllers, skinned, extra lights) are refused;
// - report 1.6 camera-collision-fix and checklist 9: a non-STAT object that owns collision is never hidden;
// - effect shaders and alpha-blended shapes that need back-to-front sorting are not merged (their order would change).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Counters.h"

#include <cstdint>

namespace fobj {

enum class ObjectKind : std::uint8_t {
    Static, StaticCollection, MovableStatic, Activator, Door, Container, Furniture, Terminal, Tree, Flora, Light, Water, Sky, Cloud,
    Lod, Actor, Effect, Other
};

// What the scanner knows about one shape (or reference) and where it sits.
struct MergeCandidate {
    ObjectKind kind{ObjectKind::Static};
    bool water{false};         // water type, water shader, or a water plane
    bool sky{false};           // sky, sun, moons, stars
    bool cloud{false};         // cloud layers
    bool lod{false};           // object/terrain LOD, distant LOD (BSMultiBoundNode LOD, *_lod.nif)
    double distance{0};        // from the cell's loaded area (units), for far objects
    bool needsSorting{false};  // alpha blending, refraction or an effect shader drawn back to front
    bool effectShader{false};  // BSEffectShaderProperty
    bool animated{false};      // controllers, an animation graph, havok-driven parts
    bool skinned{false};
    bool particles{false};
    bool billboard{false};
    bool hasLight{false};      // carries a light (torches, lamps with NiLight)
    bool ownsCollision{false};
    std::uint32_t room{0};           // room/portal-bound group (0: none)
    std::uint32_t portal{0};         // portal side (0: none)
    std::uint32_t previsCluster{0};  // the previs cluster/tome it belongs to (0: none)
    bool forwardLit{false};          // drawn in the forward pass with a per-object light list
    std::uint64_t lightSet{0};       // hash of the lights that reach it (forwardLit only)
};

struct ExclusionPolicy {
    double farDistance{4096.0 * 3};  // beyond this from the loaded area an object counts as far (never merged or culled)
    bool allowNonStatic{false};      // ACTI/DOOR/... tier (design component 5); off until measured
};

struct Decision {
    bool allowed{true};
    Refusal reason{Refusal::Count};  // Count: allowed
    explicit operator bool() const noexcept { return allowed; }
};

// Pure decisions (no counting): the self test calls them directly.
Decision CanMerge(const MergeCandidate& c, const ExclusionPolicy& policy) noexcept;
Decision CanCull(const MergeCandidate& c, const ExclusionPolicy& policy) noexcept;
// Hiding a source once our merged copy draws it (app-cull): never for a collision owner outside the STAT tier.
Decision CanHide(const MergeCandidate& c) noexcept;
// Two candidates in one merged chunk: both must be mergeable, in the same room, portal side and previs cluster, and
// forward-lit shapes must share their light set.
Decision CanMergeTogether(const MergeCandidate& a, const MergeCandidate& b, const ExclusionPolicy& policy) noexcept;
// Counts a refusal (refused.* counters) and passes the decision through.
Decision Record(Decision decision) noexcept;

}  // namespace fobj
