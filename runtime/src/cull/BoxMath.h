// Faster Objects FO4: the box test's CPU side, engine free, ported from our Skyrim plugin (src/Occlusion.cpp): a mesh's box from its own
// vertices, a box in eye-relative form for this frame's test, and the table of hidden objects.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "cull/HiZ.h"
#include "cull/Shaders.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace fobj::cull::boxes {

// The eye motion a result is eroded for, from how far the eye moved in the last frame: enough for the frames until the result's last use, at most the ceiling (fBoxMaxShift).
// Erosion exists only for motion, and it is costly: every texel within f S k / d of a depth step goes far, 13 to 65 texels at S = 16 for steps at 1500 to 300 units, and the first
// in-game factory view holds about 955 objects on the 960 x 540 target, so silhouettes lie about 22 texels apart. A result is used only while the eye stays within the S it was eroded
// for, so a smaller S can only lose culling when the eye speeds up, never hide more than the proof allows. The floor covers a camera that sways slightly at rest.
inline constexpr float kMinBoxShift = 1.f, kShiftFrames = 6.f;
inline float ShiftForMotion(float movedLastFrame, float ceiling) noexcept {
    if (!(ceiling > 0.f)) return 0.f;
    const float wanted = movedLastFrame > 0.f ? std::max(kMinBoxShift, movedLastFrame * kShiftFrames) : kMinBoxShift;
    return std::min(wanted, ceiling);
}

float HalfToFloat(std::uint16_t h) noexcept;
// Whether a layout holds full-precision positions (float x, y, z) or half: by the flag, or by the room the position takes up to the next
// attribute (or the vertex's end). The flag alone is not enough: the engine keeps loaded meshes in full precision without it (Skyrim: read
// as half they were garbage, and 757 of 798 boxes were refused). desc: BSGraphics::VertexDesc (FO4: stride in dwords in the low four bits,
// attribute offsets in dwords in the nibbles above, flags from bit 44).
bool FullPrecision(std::uint64_t desc) noexcept;
inline std::uint32_t Stride(std::uint64_t desc) noexcept { return static_cast<std::uint32_t>(desc & 0xF) * 4; }
// Interleaved vertices of a layout: their box, refused when a vertex is not finite or lies outside the model bound (centre, radius) by
// more than 1% and a unit.
bool BoxFromVertices(const std::uint8_t* data, std::uint32_t vertices, std::uint64_t desc, const float center[3], float radius, float lo[3], float hi[3]) noexcept;
// A box far smaller than its bound sphere is no mesh's: refused (the sphere holds the box's half diagonal).
bool BoxPlausible(const float lo[3], const float hi[3], float radius) noexcept;

// Fallout 4 keeps a rotation with the local axes as its rows (NiTransform::operator*: world = t + s * (x * row0 + y * row1 + z * row2)). r comes out with them as its
// columns, as MakeEyeBox and the camera matrices take it.
inline void AxesFromRows(const float rows[3][3], float r[3][3]) noexcept {
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i][j] = rows[j][i];
}

// This frame's camera for registering boxes.
struct BoxCamera {
    Mat4 toClip;                // for points relative to `eye` (Relative in HiZ.h)
    std::array<float, 3> eye{};
    float nearest{0.f};         // the larger of the near plane and the near exemption
    float texel{0.f};           // TexelSpan for this frame's camera and depth target
};

// A mesh's box relative to this frame's eye for this frame's test, grown by 2 units and 0.2% of its distance from the eye (depth precision,
// the downsampled target), and every half extent at least one texel of the depth target at that distance. False, not tested: a corner at
// the near plane or within the near exemption, or a corner within 2% of the screen edge (its unseen part could turn into view before the
// result is used). r: the world rotation (column k = the mesh's axis k in the world).
bool MakeEyeBox(const float lo[3], const float hi[3], const float r[3][3], float scale, const float origin[3], const BoxCamera& camera, Box& out) noexcept;

// A registered object and the world bound it had then: a result applies only while that bound is unchanged. `epoch` is the frame's, written
// last, so a snapshot takes only slots written this frame.
struct BoxKey {
    const void* object{nullptr};
    float center[3]{};
    float radius{0.f};
    std::uint32_t epoch{0};
};

// The hidden objects of one result, by object (open addressing; a null object marks an empty entry).
class HiddenTable {
public:
    // keys[i] is hidden when visible[i] is 0. Slots without an object are ignored.
    void Build(std::span<const BoxKey> keys, const std::uint32_t* visible);
    // Hidden in this result and unchanged since: the same world bound, bit for bit (recomputed each frame from the same transforms; a moved,
    // swaying or rescaled object differs and is drawn). Changed: hidden in this result, but its bound differs now.
    enum class Lookup : std::uint8_t { NotHidden, Hidden, Changed };
    Lookup Find(const void* object, const float center[3], float radius) const noexcept;
    bool Hidden(const void* object, const float center[3], float radius) const noexcept { return Find(object, center, radius) == Lookup::Hidden; }
    std::uint32_t Count() const noexcept { return hidden_; }     // of those drawn, how many no fragment of passed
    std::uint32_t Objects() const noexcept { return objects_; }  // how many were drawn

private:
    std::vector<BoxKey> entries_;
    std::uint32_t mask_{0}, hidden_{0}, objects_{0};
};

}  // namespace fobj::cull::boxes
