// Faster Objects FO4: the culler's shaders and their constants, ported from our Skyrim plugin (src/Occlusion.h, namespaces Reduce,
// Audit and Boxes; stereo left out). Engine free. Everything they read is the main depth after DrawWorld::DeferredPrePass, whose
// values are viewport depth: Fallout 4 renders the world into [depthMin, 1] and the first person into [0, depthMin], so a raw value
// at or below depthMin is the first person (it occludes nothing) and the rest is mapped back to NDC depth first.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace fobj::cull::reduce {

// Reduces the rendered area of the depth texture (Sizes.xy, anchored at the top left) to one farthest depth per grid texel
// (Sizes.zw), so the grid always spans the viewport, NDC -1..1. Depths nearer than the exemption count as far: they never hide
// anything. So do texels touching an excluded rectangle (NDC x0, y0, x1, y1, y up): the screen bounds of actors and doors, which
// must not hide what stands behind them once they move.
inline constexpr std::uint32_t kMaxExcluded = 128;
inline constexpr char kShader[] = R"(
Texture2D<float> Depth : register(t0);
RWTexture2D<float> Grid : register(u0);
cbuffer Params : register(b0) { uint4 Sizes; float4 Options; float4 Excluded[128]; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= Sizes.z || id.y >= Sizes.w) return;
    uint count = min((uint)Options.z, 128u);
    if (count > 0) {
        float4 t = float4(id.x * 2.0 / Sizes.z - 1, 1 - (id.y + 1) * 2.0 / Sizes.w, (id.x + 1) * 2.0 / Sizes.z - 1, 1 - id.y * 2.0 / Sizes.w);
        for (uint i = 0; i < count; ++i) {
            float4 r = Excluded[i];
            if (r.x <= t.z && r.z >= t.x && r.y <= t.w && r.w >= t.y) { Grid[id.xy] = 1; return; }
        }
    }
    uint x0 = id.x * Sizes.x / Sizes.z, x1 = max(x0 + 1, (id.x + 1) * Sizes.x / Sizes.z);
    uint y0 = id.y * Sizes.y / Sizes.w, y1 = max(y0 + 1, (id.y + 1) * Sizes.y / Sizes.w);
    float farthest = 0;
    for (uint y = y0; y < y1; ++y)
        for (uint x = x0; x < x1; ++x) {
            float d = Depth.Load(int3(x, y, 0));
            if (Options.y > 0.5) d = 1 - d;
            d = d <= Options.w ? 1 : saturate((d - Options.w) / (1 - Options.w));
            if (d < Options.x) d = 1;
            farthest = max(farthest, d);
        }
    Grid[id.xy] = farthest;
}
)";

// kShader's constant buffer: Sizes = rendered width and height, grid width and height; Options = near-exemption NDC depth,
// reversed-depth flag, number of excluded rectangles, the viewport's depth minimum; Excluded = those rectangles.
struct alignas(16) Params {
    std::uint32_t sizes[4];
    float options[4];
    float excluded[kMaxExcluded][4];
};
static_assert(sizeof(Params) == 32 + 16 * kMaxExcluded);

// The part of the depth texture that this frame's world pass rendered.
struct Area {
    std::uint32_t width{0}, height{0};
    bool partial{false};  // dynamic resolution: smaller than the texture
    bool clamped{false};  // a ratio above 1 was clamped to the texture
};

// Dynamic resolution renders the world into the top-left widthRatio x heightRatio of full-size targets; the rest of the depth keeps
// its far clear value. The area is the texture's own size times the ratios, rounded up: a partly covered column or row belongs to
// the area, and one column past it holds the cleared far depth, which only makes the grid farther. A ratio that is not a finite
// number in (0, 1] (above 1 is clamped), or an area below 1/8 of the texture, is unusable: skip the frame.
inline bool RenderedArea(std::uint32_t textureWidth, std::uint32_t textureHeight, float widthRatio, float heightRatio, Area& area) {
    area = Area{};
    if (!textureWidth || !textureHeight || !std::isfinite(widthRatio) || !std::isfinite(heightRatio) || !(widthRatio > 0.f) || !(heightRatio > 0.f)) return false;
    const auto side = [&](std::uint32_t size, float ratio) {
        if (ratio >= 1.f) {
            area.clamped |= ratio > 1.f + 1e-4f;
            return size;
        }
        const double scaled = std::ceil(double(size) * double(ratio) - 1e-3);
        return static_cast<std::uint32_t>(std::clamp(scaled, 1.0, double(size)));
    };
    area.width = side(textureWidth, widthRatio);
    area.height = side(textureHeight, heightRatio);
    area.partial = area.width < textureWidth || area.height < textureHeight;
    return std::uint64_t(area.width) * 8 >= textureWidth && std::uint64_t(area.height) * 8 >= textureHeight;
}

inline Params MakeParams(const Area& area, std::uint32_t gridWidth, std::uint32_t gridHeight, float nearExemptNdc, bool reversed, float depthMin) {
    return Params{{area.width, area.height, gridWidth, gridHeight}, {nearExemptNdc, reversed ? 1.f : 0.f, 0.f, depthMin}, {}};
}

// Adds one excluded rectangle; rectangles wholly off screen are dropped. False when the list is full.
inline bool Exclude(Params& params, const float rect[4]) {
    if (rect[2] < -1.f || rect[0] > 1.f || rect[3] < -1.f || rect[1] > 1.f) return true;
    const auto count = static_cast<std::uint32_t>(params.options[2]);
    if (count >= kMaxExcluded) return false;
    for (int k = 0; k < 4; ++k) params.excluded[count][k] = rect[k];
    params.options[2] = static_cast<float>(count + 1);
    return true;
}

}  // namespace fobj::cull::reduce

// The false-cull self-check: on an audit frame every sphere a culler hid is drawn against that same frame's depth, each pixel's view
// ray is intersected with the sphere, and where the sphere's front lies in front of the depth there the cull was wrong: the sphere
// (and with it, possibly, the object) was in view. It says "possibly": the sphere is larger than the object.
namespace fobj::cull::audit {

// Spheres per audit frame; a sphere with at least kMinPixels pixels in front of the depth is a false cull, kMargin the share of view
// depth (plus a unit) it must be in front by, above the depth buffer's precision at 20,000 units.
inline constexpr std::uint32_t kMaxSpheres = 4096, kMinPixels = 2;
inline constexpr float kMargin = 0.002f;
enum Culler : std::uint8_t { kSphereFade, kSphereMesh, kBox, kTable, kCullers };
// Each instance is one sphere (centre relative to the eye of the frame's culling camera, radius), drawn as its bounding cube (both
// faces); the pixel shader adds one to the sphere's count where its ray meets the sphere in front of the depth (standard depth after
// Model.z's flip: view depth = Model.y / (z - Model.x)). Area: the rendered area's width and height in pixels and their reciprocals;
// FromClip inverts ToClip; Range.x: the viewport's depth minimum. A first-person pixel stands in front of everything: not a false cull.
inline constexpr char kShader[] = R"(
StructuredBuffer<float4> Spheres : register(t0);
Texture2D<float> Depth : register(t0);
cbuffer Params : register(b0) { row_major float4x4 ToClip; row_major float4x4 FromClip; float4 Area; float4 Model; float4 Range; };
RWByteAddressBuffer Visible : register(u0);
struct Fragment { float4 position : SV_Position; nointerpolation float4 sphere : SPHERE; nointerpolation uint index : INDEX; };
static const uint kIndex[36] = { 0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5 };
Fragment vs(uint id : SV_VertexID, uint sphere : SV_InstanceID) {
    uint c = kIndex[id];
    float4 s = Spheres[sphere];
    float3 corner = s.xyz + s.w * float3((c & 1) ? 1 : -1, (c & 2) ? 1 : -1, (c & 4) ? 1 : -1);
    Fragment f;
    f.position = mul(ToClip, float4(corner, 1));
    f.sphere = s;
    f.index = sphere;
    return f;
}
void ps(Fragment f) {
    uint2 p = uint2(f.position.xy);
    float d = Depth.Load(int3(p, 0));
    if (Model.z > 0.5) d = 1 - d;
    if (d <= Range.x) return;
    d = saturate((d - Range.x) / (1 - Range.x));
    float2 ndc = float2((p.x + 0.5) * Area.z * 2 - 1, 1 - (p.y + 0.5) * Area.w * 2);
    float4 a = mul(FromClip, float4(ndc, 0, 1)), b = mul(FromClip, float4(ndc, 1, 1));
    float3 o = a.xyz / a.w, dir = normalize(b.xyz / b.w - o), oc = o - f.sphere.xyz;
    float half_b = dot(oc, dir), disc = half_b * half_b - (dot(oc, oc) - f.sphere.w * f.sphere.w);
    if (disc < 0) return;
    float w = mul(ToClip, float4(o + dir * max(0, -half_b - sqrt(disc)), 1)).w;
    float scene = d < 1 ? Model.y / (d - Model.x) : 3.0e38;
    if (w < scene * (1 - Model.w) - 1) Visible.InterlockedAdd(f.index * 4, 1);
}
)";
struct alignas(16) Params {
    float toClip[4][4];
    float fromClip[4][4];
    float area[4];
    float model[4];
    float range[4];
};
static_assert(sizeof(Params) == 176);

// The exact check, for every culler: the same camera drawn with the culler on (the kept depth, Before) and with it off (Now). What the culler hid and should not have stands in
// Now in front of anything Before holds there. No sphere decides that, so it cannot read high the way a sphere larger than its object does.
//   vsAll, psMark, one full-screen triangle: a pixel whose surface in Now is nearer than the nearest of Before's 3x3 around it (by kMargin and a unit, as above) is marked in Changed
//     and counted once. The 3x3 is the tolerance for TAA's jitter: an edge that moved by up to a pixel still finds its own surface in Before. Sky is no surface, and a first-person
//     pixel in either buffer says nothing about the world behind it.
//   vs, ps, each hidden object's sphere as its cube, far faces only, so one fragment per pixel, with the eye inside it as well: a marked pixel whose surface in Now lies in this
//     sphere is laid to this object. The first sphere to claim a pixel also counts it once in kExactWrong, so overlapping spheres do not count it twice in the total.
// Counts: per sphere, then kExactAll (marked pixels) and kExactWrong (marked pixels claimed by a hidden object). 4096 in the shader is kMaxSpheres.
inline constexpr std::uint32_t kExactAll = kMaxSpheres, kExactWrong = kMaxSpheres + 1, kExactCounts = kMaxSpheres + 2;
static_assert(kMaxSpheres == 4096 && kExactAll * 4 == 16384 && kExactWrong * 4 == 16388);
inline constexpr char kExactShader[] = R"(
StructuredBuffer<float4> Spheres : register(t0);
Texture2D<float> Now : register(t0);
Texture2D<float> Before : register(t1);
cbuffer Params : register(b0) { row_major float4x4 ToClip; row_major float4x4 FromClip; float4 Area; float4 Model; float4 Range; };
RWByteAddressBuffer Counts : register(u0);
RWTexture2D<uint> Changed : register(u1);
static const float kSky = 3.0e38;
// View depth; below zero for a first-person pixel.
float ViewDepth(float raw) {
    if (Model.z > 0.5) raw = 1 - raw;
    if (raw <= Range.x) return -1;
    float d = saturate((raw - Range.x) / (1 - Range.x));
    return d < 1 ? Model.y / (d - Model.x) : kSky;
}
float4 vsAll(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
void psMark(float4 position : SV_Position) {
    int2 p = int2(position.xy);
    float now = ViewDepth(Now.Load(int3(p, 0)));
    if (now < 0 || now >= kSky) return;
    int2 last = int2(Area.xy) - 1;
    float before = kSky;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            float b = ViewDepth(Before.Load(int3(clamp(p + int2(x, y), int2(0, 0), last), 0)));
            if (b < 0) return;
            before = min(before, b);
        }
    }
    if (now < before * (1 - Model.w) - 1) {
        Changed[p] = 1;
        Counts.InterlockedAdd(16384, 1);
    }
}
struct Fragment { float4 position : SV_Position; nointerpolation float4 sphere : SPHERE; nointerpolation uint index : INDEX; };
static const uint kIndex[36] = { 0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5 };
Fragment vs(uint id : SV_VertexID, uint sphere : SV_InstanceID) {
    uint c = kIndex[id];
    float4 s = Spheres[sphere];
    float reach = s.w + 16;
    float3 corner = s.xyz + reach * float3((c & 1) ? 1 : -1, (c & 2) ? 1 : -1, (c & 4) ? 1 : -1);
    Fragment f;
    f.position = mul(ToClip, float4(corner, 1));
    f.sphere = s;
    f.index = sphere;
    return f;
}
void ps(Fragment f) {
    int2 p = int2(f.position.xy);
    if (Changed[p] == 0) return;
    float now = ViewDepth(Now.Load(int3(p, 0)));
    float2 ndc = float2((p.x + 0.5) * Area.z * 2 - 1, 1 - (p.y + 0.5) * Area.w * 2);
    float4 a = mul(FromClip, float4(ndc, 0, 1)), b = mul(FromClip, float4(ndc, 1, 1));
    float3 o = a.xyz / a.w, e = b.xyz / b.w;
    float wo = mul(ToClip, float4(o, 1)).w, we = mul(ToClip, float4(e, 1)).w;
    float3 v = o + (e - o) * ((now - wo) / (we - wo)) - f.sphere.xyz;
    float reach = f.sphere.w + 8 + now * Model.w * 2;
    if (dot(v, v) > reach * reach) return;
    Counts.InterlockedAdd(f.index * 4, 1);
    uint was;
    InterlockedCompareExchange(Changed[p], 1, 2, was);
    if (was == 1) Counts.InterlockedAdd(16388, 1);
}
)";

}  // namespace fobj::cull::audit

// The GPU box test. Skyrim VR's own depth-buffer culling tests each geometry's box against the prepass depth and hid 3-5 times as many
// draws as the sphere test of the Hi-Z grid (Skyrim, not Fallout 4). The boxes come from each mesh's own vertices (BoxMath.h). After the
// world pass the depth is reduced to a depth target of farthest depths (kFillShader), eroded for the eye's motion (kErodeShader), and
// every box the main view registered this frame is drawn against it with the depth test on (kBoxShader): a box any of whose fragments
// passes is visible. The results are read back a frame or two later without stalling.
namespace fobj::cull::boxes {

inline constexpr std::uint32_t kMaxBoxes = 16384;
// One box relative to the eye of the frame's culling camera: the centre and its three half-extent axes (w unused). Relative, because a
// world-space float projection far from the origin is off by about 0.15% in depth, close to a box's own growth. An empty slot is all
// zeros and rasterizes nothing, so it reads as hidden and is ignored (it names no object).
struct alignas(16) Box {
    float center[4];
    float axis[3][4];
};
static_assert(sizeof(Box) == 64);
// False for a slot that holds no box: an axis of zero length (a slot taken but not yet written, or an empty one) draws nothing, which
// reads as hidden.
inline bool Solid(const Box& box) {
    for (const auto& axis : box.axis)
        if (axis[0] == 0.f && axis[1] == 0.f && axis[2] == 0.f) return false;
    return true;
}
// The depth target: one farthest standard depth per texel of the depth's rendered area (Sizes.xy) reduced to the target (Sizes.zw), with
// reduce::kShader's near exemption, reversed depth, depth range and excluded rectangles (reduce::Params), written as SV_Depth by one
// full-screen triangle (vs, ps).
inline constexpr char kFillShader[] = R"(
Texture2D<float> Depth : register(t0);
cbuffer Params : register(b0) { uint4 Sizes; float4 Options; float4 Excluded[128]; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float ps(float4 position : SV_Position) : SV_Depth {
    uint2 t = uint2(position.xy);
    uint count = min((uint)Options.z, 128u);
    if (count > 0) {
        float4 own = float4(t.x * 2.0 / Sizes.z - 1, 1 - (t.y + 1) * 2.0 / Sizes.w, (t.x + 1) * 2.0 / Sizes.z - 1, 1 - t.y * 2.0 / Sizes.w);
        for (uint i = 0; i < count; ++i) {
            float4 r = Excluded[i];
            if (r.x <= own.z && r.z >= own.x && r.y <= own.w && r.w >= own.y) return 1;
        }
    }
    uint x0 = t.x * Sizes.x / Sizes.z, x1 = max(x0 + 1, (t.x + 1) * Sizes.x / Sizes.z);
    uint y0 = t.y * Sizes.y / Sizes.w, y1 = max(y0 + 1, (t.y + 1) * Sizes.y / Sizes.w);
    float farthest = 0;
    for (uint y = y0; y < y1; ++y)
        for (uint x = x0; x < x1; ++x) {
            float d = Depth.Load(int3(x, y, 0));
            if (Options.y > 0.5) d = 1 - d;
            d = d <= Options.w ? 1 : saturate((d - Options.w) / (1 - Options.w));
            if (d < Options.x) d = 1;
            farthest = max(farthest, d);
        }
    return farthest;
}
)";
// Each instance is one box (36 vertices, both faces drawn); a fragment that passes the early depth test marks its box visible. Standard
// depth: the clip matrix is the main camera's standard projection for points relative to the eye the boxes are given relative to
// (Relative in HiZ.h).
inline constexpr char kBoxShader[] = R"(
struct Box { float4 center; float4 axis[3]; };
StructuredBuffer<Box> Boxes : register(t0);
cbuffer Params : register(b0) { row_major float4x4 ToClip; uint4 Count; };
RWByteAddressBuffer Visible : register(u0);
struct Fragment { float4 position : SV_Position; nointerpolation uint box : BOX; };
static const uint kIndex[36] = { 0,2,1, 1,2,3, 4,5,6, 5,7,6, 0,1,4, 1,5,4, 2,6,3, 3,6,7, 0,4,2, 2,4,6, 1,3,5, 3,7,5 };
Fragment vs(uint id : SV_VertexID, uint box : SV_InstanceID) {
    uint c = kIndex[id];
    float3 s = float3((c & 1) ? 1 : -1, (c & 2) ? 1 : -1, (c & 4) ? 1 : -1);
    Box b = Boxes[box];
    float3 at = b.center.xyz + s.x * b.axis[0].xyz + s.y * b.axis[1].xyz + s.z * b.axis[2].xyz;
    Fragment f;
    f.position = mul(ToClip, float4(at, 1));
    f.box = box;
    return f;
}
[earlydepthstencil] void ps(Fragment f) { Visible.Store(f.box * 4, 1); }
)";
struct alignas(16) BoxParams {
    float toClip[4][4];
    std::uint32_t count[4];
};
static_assert(sizeof(BoxParams) == 80);

// Motion erosion. A result drawn from eye E is used while the eye stays within S of E (fBoxMaxShift) for up to 4 frames, and moving
// uncovers what lay behind an occluder's edge: through the gaps between the planks of stairs and bridges, ground went missing while
// walking and came back when standing still or with the box test off (Skyrim). So before the boxes are drawn, every texel of the depth
// target that an eye within S of E might see past an edge counts as far:
//  - A cliff is a texel nearer than one of its eight neighbours by more than kCliffRatio in view depth (or than a far one), or by enough
//    that the two shift against each other by over a texel for an eye moved by S (f S k (1/d - 1/d_n) > 1, k as below at the texel), or
//    on the border of the target (nothing is known beyond it). Its depth goes into a mip chain of the nearest cliff per block (edges, down).
//  - A texel t is exposed when a cliff n lies within f S k / d_n + 2 texels of it: d_n is the cliff's view depth, f the target's texels per
//    unit of view tangent, k = sqrt(1 + a^2) with a = ((|tangent at t| + 3 / f) z0 + S) / (z0 - S), and z0 the nearest view depth a
//    registered box reaches (the near plane or the near exemption, at least 2S: MotionShift). The search (expose) runs per level-1 texel
//    and writes 1 where it finds one; apply makes those far.
// The proof that no box an eye within S sees is hidden is in the Skyrim plugin's Occlusion.h, with its one assumption: a step of less
// than 6.25% in view depth is one continuous surface, or a background that continues behind the nearer one (the occluders themselves
// stay put, as moving references are cut out of the target and a geometry whose bound changed gets no result).
inline constexpr char kErodeShader[] = R"(
Texture2D<float> Input : register(t0);
RWTexture2D<float> Output : register(u0);
cbuffer Params : register(b0) { uint4 Sizes; float4 Model; float4 Frustum; float4 Reach; };
float View(float z) { return z < 1 ? Model.y / (z - Model.x) : 3.0e38; }
[numthreads(8, 8, 1)]
void edges(uint3 id : SV_DispatchThreadID) {
    int2 size = int2(Sizes.xy), at = int2(id.xy);
    if (at.x >= size.x || at.y >= size.y) return;
    float z = Input.Load(int3(at, 0)), cliff = 1;
    if (z < 1) {
        float d = View(z), limit = d * Reach.w;
        // f S k at this texel, with expose's bound on a.
        float2 tangent = float2(Frustum.x + (at.x + 0.5) * (Frustum.y - Frustum.x) / size.x, Frustum.z - (at.y + 0.5) * (Frustum.z - Frustum.w) / size.y);
        float a = ((length(tangent) + 3 / Reach.x) * Reach.z + Reach.y) / (Reach.z - Reach.y);
        float shift = Reach.x * Reach.y * sqrt(1 + a * a);
        for (int dy = -1; dy <= 1; ++dy)
            for (int dx = -1; dx <= 1; ++dx) {
                int2 p = at + int2(dx, dy);
                float n = p.x < 0 || p.y < 0 || p.x >= size.x || p.y >= size.y ? 1 : Input.Load(int3(p, 0));
                if (n >= 1 || View(n) > limit || shift * (1 / d - 1 / View(n)) > 1) cliff = z;
            }
    }
    Output[at] = cliff;
}
[numthreads(8, 8, 1)]
void down(uint3 id : SV_DispatchThreadID) {
    uint w, h, sw, sh, levels;
    Output.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    Input.GetDimensions(0, sw, sh, levels);
    uint x1 = id.x + 1 == w ? sw - 1 : 2 * id.x + 1, y1 = id.y + 1 == h ? sh - 1 : 2 * id.y + 1;
    float m = 1;
    for (uint y = 2 * id.y; y <= y1; ++y)
        for (uint x = 2 * id.x; x <= x1; ++x) m = min(m, Input.Load(int3(x, y, 0)));
    Output[id.xy] = m;
}
[numthreads(8, 8, 1)]
void expose(uint3 id : SV_DispatchThreadID) {
    uint tw, th, levels, mw, mh;
    Input.GetDimensions(0, tw, th, levels);
    Output.GetDimensions(mw, mh);
    if (id.x >= mw || id.y >= mh) return;
    int w = (int)tw, h = (int)th;
    int2 lo = int2(id.xy) * 2, hi = int2(id.x + 1 == mw ? w - 1 : lo.x + 1, id.y + 1 == mh ? h - 1 : lo.y + 1);
    float reach = 0;
    for (uint c = 0; c < 4; ++c) {
        float2 at = float2((c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y) + 0.5;
        float2 tangent = float2(Frustum.x + at.x * (Frustum.y - Frustum.x) / w, Frustum.z - at.y * (Frustum.z - Frustum.w) / h);
        float a = ((length(tangent) + 3 / Reach.x) * Reach.z + Reach.y) / (Reach.z - Reach.y);
        reach = max(reach, Reach.x * Reach.y * sqrt(1 + a * a));
    }
    float exposed = 0;
    for (uint level = 1; level < levels && exposed == 0; ++level) {
        uint lwu, lhu, unused;
        Input.GetDimensions(level, lwu, lhu, unused);
        int lw = (int)lwu, lh = (int)lhu, size = 1 << level;
        float annulus = level == 1 ? 0 : (float)size;
        if (annulus > 2 && reach < Reach.z * (annulus - 2)) break;
        int2 at = min(lo >> level, int2(lw - 1, lh - 1));
        for (int by = max(at.y - 2, 0); by <= min(at.y + 2, lh - 1); ++by)
            for (int bx = max(at.x - 2, 0); bx <= min(at.x + 2, lw - 1); ++bx) {
                float m = Input.Load(int3(bx, by, level));
                if (!(m < 1)) continue;
                int2 b0 = int2(bx, by) * size, b1 = int2(bx == lw - 1 ? w - 1 : b0.x + size - 1, by == lh - 1 ? h - 1 : b0.y + size - 1);
                float2 gap = (float2)max(max(b0 - hi, lo - b1), 0);
                if (View(m) * (max(length(gap), annulus) - 2) < reach) exposed = 1;
            }
    }
    Output[id.xy] = exposed;
}
float apply(float4 position : SV_Position) : SV_Depth {
    uint mw, mh;
    Input.GetDimensions(mw, mh);
    uint2 at = min(uint2(position.xy) / 2, uint2(mw - 1, mh - 1));
    if (Input.Load(int3(at, 0)) < 0.5) discard;
    return 1;
}
)";
// kErodeShader's constant buffer: Sizes = target width, height and mip levels; Model = depth model a, b (NDC depth a + b / w); Frustum =
// view tangents left, right, top, bottom; Reach = target texels per unit of tangent f, the shift S, the nearest box depth z0, kCliffRatio.
struct alignas(16) ErodeParams {
    std::uint32_t sizes[4];
    float model[4];
    float frustum[4];
    float reach[4];
};
static_assert(sizeof(ErodeParams) == 64);
inline constexpr float kCliffRatio = 1.0625f;
// Levels of a full mip chain down to 1x1.
inline std::uint32_t Levels(std::uint32_t width, std::uint32_t height) {
    std::uint32_t levels = 1;
    for (std::uint32_t side = std::max(width, height); side > 1; side >>= 1) ++levels;
    return levels;
}
// The shift a result is eroded for and then trusted with: fBoxMaxShift, at most half the nearest depth a box reaches (the bound on a
// needs z0 >= 2S); 0, no motion at all, for anything but a positive number.
inline float MotionShift(float shift, float nearest) { return shift > 0.f && nearest > 0.f ? std::min(shift, 0.5f * nearest) : 0.f; }
inline ErodeParams MakeErodeParams(std::uint32_t width, std::uint32_t height, float a, float b, float left, float right, float top, float bottom, float shift, float nearest) {
    const float f = std::max(float(width) / (right - left), float(height) / (top - bottom));
    return ErodeParams{{width, height, Levels(width, height), 0}, {a, b, 0.f, 0.f}, {left, right, top, bottom}, {f, MotionShift(shift, nearest), nearest, kCliffRatio}};
}
// The depth target's side for a rendered side and the downsample factor (rounded up).
inline std::uint32_t TargetSide(std::uint32_t side, std::uint32_t factor) { return factor ? std::max(1u, (side + factor - 1) / factor) : side; }
// A texel of the depth target in world units per unit of view distance, for a view frustum spanning spanX x spanY at unit distance
// (tangents). A box thinner than two texels on screen can fall between texel centres and draw no fragment at all, which reads as hidden:
// every half extent is made at least distance x TexelSpan, so the box holds a sphere two texels across and always rasterizes.
inline float TexelSpan(float spanX, float spanY, std::uint32_t width, std::uint32_t height) {
    return width && height ? std::max(spanX / float(width), spanY / float(height)) : 0.f;
}

}  // namespace fobj::cull::boxes
