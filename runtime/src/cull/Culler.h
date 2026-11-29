// Faster Objects FO4: what plugs into the cull seat. BSCullingGroup::AddP1FadeNode is called on culling job threads for every fade node
// that passed the frustum, after BSFadeNode::OnVisible has done its fade bookkeeping; returning without calling the original leaves the
// whole node out of that group. The seat (CullEngine.cpp) handles the main camera check, the whitelist, moving references, the visible
// table, the counters and the audit; a culler only answers for one candidate.
//   iCullMode 1: SphereCuller (CullEngine.cpp), a reprojected Hi-Z grid.
//   iCullMode 2: BoxCuller (CullEngine.cpp), the GPU box test.
//   iCullMode 3: a culler registered with RegisterCuller(3, ...) before kPostPostLoad: a table lookup by chunk id (VisTables.h).
// With previs off a chunk's shapes split into pieces only after this seat, so a culler can keep or drop a whole chunk, never a piece.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/HiZ.h"

#include <array>
#include <cstdint>
#include <span>

namespace fobj::cull {

// A precombined chunk: one fade node in the cell's LOADED_CELL_DATA::preCombined array (cell+0xD0 -> +0xC0).
//   cell:  the owning TESObjectCELL's form id as loaded (the high byte follows the load order).
//   index: zero-based position among the array's bit-14 fade nodes, counted in array order exactly as
//          TESObjectCELL::RegisterCombinedObjectVisibility counts them. It is the low 14 bits of the engine's previs id
//          0xFD000000 | (((X & 31) << 5 | (Y & 31)) << 14) | index (X, Y: exterior grid, 0 for interiors).
struct ChunkId {
    std::uint32_t cell{0};
    std::uint32_t index{0};
    friend constexpr bool operator==(const ChunkId&, const ChunkId&) = default;
};

struct Bound {
    float center[3]{};
    float radius{0.f};
};

// Untested: the culler has no opinion (no table entry, no grid); the node is kept and remembered as nothing.
enum class Verdict : std::uint8_t { Untested, Visible, Hidden };

// One fade node of the main view. Everything here is valid for the length of the call only. `chunk` is null for a fade node that is not
// a precombined chunk (a reference's root). A candidate is a chunk or a static reference's root: actors, doors, always-draw nodes and
// nodes with neither an owner nor a chunk id (LOD blocks, anything else the engine attaches) never get here.
struct FadeCandidate {
    const void* node{nullptr};
    Bound bound;
    const ChunkId* chunk{nullptr};
};

// One mesh of a fade node the seat opened (Needs().meshes), before its ordered-group state: skinned meshes, always-draw meshes and those
// from the node's first BSOrderedNode group on never get here. `geometry` is a BSGeometry.
struct MeshCandidate {
    const void* geometry{nullptr};
    Bound bound;
    const ChunkId* chunk{nullptr};  // of the fade node that holds it
};

// The main view's camera for this frame, built in double from its pose.
struct FrameView {
    std::uint32_t frame{0};  // counts frames the seat saw, starting at 1
    std::array<float, 3> eye{};
    Mat4d worldToClip{};
    Frustum frustum{};
    DepthModel depth{};
    bool reversedDepth{false};
    float depthMin{0.f};  // the world's viewport depth minimum (Shaders.h)
    bool previsOn{false};
    // The camera has stayed within half a pixel since `epoch` began. For a culler with depth work.
    bool still{false};
    std::uint32_t epoch{0};
};

// The depth of this frame's world pass, right after DrawWorld::DeferredPrePass. D3D objects, not held; render thread, for the call.
struct DepthPass {
    void* device{nullptr};            // ID3D11Device*
    void* context{nullptr};           // ID3D11DeviceContext*
    void* depthView{nullptr};         // ID3D11ShaderResourceView*: our own view of the main depth
    std::uint32_t areaWidth{0}, areaHeight{0};  // the rendered area
};

// What the seat found in the attached cells at the safe point, as plain data (Needs().scene). Every attached cell has a row. A cell's chunks are
// chunks[firstChunk + chunk index]: the live world bounds of its bit-14 fade nodes, the same index ChunkId holds.
struct SceneCell {
    std::uint32_t cell{0};
    bool registered{false};  // LOADED_CELL_DATA::combinedObjectsRegistered: its chunks are complete (never set for a cell without any)
    std::uint32_t firstChunk{0}, chunks{0};
    // Not registered, and none to wait for: no preCombined and no ExtraCombinedRefs. A wiped cell: its references stand on their own, with their own 3D.
    bool noCombinedArt{false};
    bool refsLoaded{false};  // LOADED_CELL_DATA::refsFullyLoaded
};
struct SceneScan {
    std::span<const SceneCell> cells;
    std::span<const Bound> chunks;
};

class ICuller {
public:
    struct Needs {
        bool chunksOnly{false};        // only chunks are candidates (no static reference roots)
        bool meshes{false};            // the seat calls TestMesh for the meshes of a kept candidate
        bool depth{false};             // AfterDepth is called, and the cost gates apply: this culler's work costs something
        std::uint32_t visibleRetest{0};  // a candidate found Visible is not asked again for 1 to this many frames; below 2: asked every frame
        bool scene{false};             // OnScene is called
        std::uint32_t hiddenRetest{0};  // with visibleRetest: a candidate found Hidden is not asked again for 1 to this many frames while the camera stands still; below 2: asked every frame
    };
    virtual ~ICuller() = default;
    virtual const char* Name() const noexcept = 0;
    virtual Needs GetNeeds() const noexcept = 0;
    // Main thread, before the frame's culling jobs, in frames the gates let through. False: nothing is asked this frame. May throw: the seat turns the
    // culler off for the session (as for AfterDepth).
    virtual bool BeginFrame(const FrameView& view) = 0;
    // Culling job threads, many at once, read only as far as the seat is concerned. Must not touch engine objects beyond the candidate.
    virtual Verdict TestFade(const FadeCandidate& candidate) noexcept = 0;
    virtual Verdict TestMesh(const MeshCandidate&) noexcept { return Verdict::Untested; }
    // Render thread, right after the world pass, in frames BeginFrame said yes to and DepthDue holds for.
    virtual void AfterDepth(const FrameView&, const DepthPass&) {}
    // Main thread, after BeginFrame: does this frame's depth matter to it? No: no depth is touched for it this frame.
    virtual bool DepthDue() const noexcept { return true; }
    // Main thread, at load start: forget everything (nothing may be dereferenced).
    virtual void Reset() noexcept {}
    // Main thread, once per frame the culler sat out (the gates, previs on, a load): results it holds grow old.
    virtual void SkipFrame() noexcept {}
    // Main thread, at the safe point, when a cell attached or detached and every 16 safe points otherwise (Needs().scene). No culling job runs. May throw, as
    // BeginFrame may: the seat turns the culler off for the session.
    virtual void OnScene(const SceneScan&) {}
    // Main thread, at the safe point: a precombined reference of this cell moved, turned or was disabled (seen only while the reference hooks are in: bRuntimeChanges,
    // bMoreObjectTypes). May throw.
    virtual void OnCellChanged(std::uint32_t) {}
    // Any thread, between two safe points: would BeginFrame answer for a camera at `eye`? For a caller that decides before the frame (iFeedMode skips previs's
    // query on a yes, and still asks BeginFrame when the frame comes). False: no promise.
    virtual bool Covers(const std::array<float, 3>&) const noexcept { return false; }
};

}  // namespace fobj::cull
