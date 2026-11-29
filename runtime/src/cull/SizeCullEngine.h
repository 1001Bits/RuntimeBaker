// Faster Objects FO4: size culling's game side; the rules are SizeCull.h. CullEngine.cpp owns the hooks and hands this file the main view's frame and calls:
//   DrawWorld::MainAccum entry (BeginFrame, main thread): the counts of the frame before, any byte still cleared set back, the frame's view at the output resolution.
//   BSCullingGroup::AddP1 of a group whose camera is the frame's main camera (Keep, culling job threads): an object-LOD shape under fLodPixels is not added, nor
//     a grass shape whose every group previs leaves is under fGrassPixels.
//   BSMultiStreamInstanceTriShape::CullGroups of the main camera's walk (KeepGroups, the thread that registers the walk's objects): it has just tested the groups
//     against the frustum (+0x50, per walk) and the shape is about to be registered; the visible groups under fGrassPixels get that byte cleared (the draw issues one
//     draw call per group with it set), or the shape is not registered when all of them are.
//   DrawWorld::DeferredPrePass return (EndWorldPass, main thread): every cleared byte back, before the lights' and shadows' walks.
// Nothing here writes a node flag (the FlagRegistry is not involved); the group bytes are the walk's own output, cleared and set back within the frame. Off by
// default, OG 1.10.163 only (the culler's addresses are mapped for no other runtime), and off while another plugin culls grass or culls by size.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Settings.h"
#include "cull/HiZ.h"

#include <array>
#include <cstddef>
#include <string_view>

namespace fobj::cull::sizecull {

// kPostLoad: what was asked for. otherSizeCuller: a plugin that culls grass or culls by size, by name, empty for none.
void Configure(const Settings& settings, std::string_view otherSizeCuller);
// After Configure: iMode is 1 or 2 on a runtime it supports, and nothing made it yield. CullEngine installs the hooks for it.
bool Wanted() noexcept;

// What the game side reads, resolved by CullEngine from its table-verified code sites.
struct Wiring {
    const std::byte* graphicsState{nullptr};  // BSGraphics::State: the output size
    const void* waterRtti{nullptr};           // BSWaterShaderProperty's and BSSkyShaderProperty's NiRTTI: never tested
    const void* skyRtti{nullptr};
    const void* grassRtti{nullptr};           // BSGrassShaderProperty's NiRTTI: the multistream shapes that are grass
    bool groupStage{false};                   // BSMultiStreamInstanceTriShape::CullGroups is hooked: KeepGroups gets the main walk's grass shapes
};
// kPostPostLoad, after CullEngine's hooks for it went in. False (logged): size culling stays off.
bool Arm(const Wiring& wiring) noexcept;
// The hooks are in and Arm held: the feature is live for the session (until a fault).
bool Armed() noexcept;

// Main thread, at DrawWorld::MainAccum's entry. camera: the main camera when this frame culls for it, null when it sits out (a load, a free camera); the view is
// the camera's (FrameView of the culler). True: AddP1 calls for this camera's groups may come to Keep this frame.
bool BeginFrame(const void* camera, const Mat4d& worldToClip, const std::array<float, 3>& eye, const Frustum& frustum) noexcept;
// Culling job threads: AddP1 for a group of the main camera. bound: AddP1's world bound (centre, radius); ordered: any of its three ordered-group arguments.
// False: the geometry stays out of this walk (AddP1 is not called).
bool Keep(void* geometry, const void* bound, bool ordered) noexcept;
// BSMultiStreamInstanceTriShape::CullGroups of the main camera's walk has returned true (it tested the shape's groups, +0x50; the shape is registered next): the
// visible groups under fGrassPixels have that byte cleared until EndWorldPass. False: every visible group is small, and the shape is not registered.
bool KeepGroups(void* shape) noexcept;
// Main thread, right after DrawWorld::DeferredPrePass returned: the frame's cleared bytes back.
void EndWorldPass() noexcept;
// Main thread, at load start: nothing remembered from before is used after it.
void Reset() noexcept;

}  // namespace fobj::cull::sizecull
