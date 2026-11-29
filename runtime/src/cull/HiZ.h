// Faster Objects FO4: the hierarchical-depth (Hi-Z) occlusion test, ported from our Skyrim plugin (src/HiZ.*). Engine free.
// Conventions: clip = m * (x, y, z, 1) with rows as output components; NDC depth runs from 0 at the near plane to 1 at the far
// plane (a reversed projection is flipped before it gets here); grid row 0 is the top of the screen.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace fobj::cull {

struct Mat4 {
    float m[4][4]{};
    static Mat4 Identity();
};
Mat4 Multiply(const Mat4& a, const Mat4& b);
Mat4 Transpose(const Mat4& a);
bool Invert(const Mat4& in, Mat4& out);
// Local-to-world matrix of a rotation (rows of r), uniform scale and translation.
Mat4 FromTransform(const float r[3][3], float scale, const float t[3]);

// The same in double. World coordinates reach hundreds of thousands of units: a reprojection composed in float from two
// world-to-clip matrices there is off by 1e-4 to 1e-3 in NDC depth even for a camera standing still, which reads occluders
// several percent too near at 3,000 units and tens of percent at 20,000 (Skyrim, Fort Amol: rocks in clear view hidden).
// Matrices built from the camera pose in double and composed in double are rounded to float once, near the identity.
struct Mat4d {
    double m[4][4]{};
};
Mat4d ToDouble(const Mat4& a);
Mat4 ToFloat(const Mat4d& a);
Mat4d Multiply(const Mat4d& a, const Mat4d& b);
bool Invert(const Mat4d& in, Mat4d& out);
// Captured clip space to current clip space: current times the inverse of captured, in double, rounded once. False when
// captured cannot be inverted, an entry is not finite, or the two matrices are the same and the result is not the identity to
// 1e-6 (the reprojection is then not to be trusted: cull nothing).
bool Reprojection(const Mat4d& current, const Mat4d& captured, Mat4& out);
// worldToClip for points given relative to `origin` (point minus origin), in double and rounded once. For the eye as origin it
// is rotation and projection only, so float clip coordinates of eye-relative points keep their precision far from the origin.
Mat4 Relative(const Mat4d& worldToClip, const std::array<float, 3>& origin);

// Conservative NDC rectangle {x0, y0, x1, y1} (y up) covering a sphere seen through worldToClip. False when the sphere reaches
// within one unit of the eye or lies behind it; the rectangle may lie partly or wholly off screen.
bool ScreenRect(const Mat4& worldToClip, const float center[3], float radius, float rect[4]);
// The largest view depth (clip w) over a sphere: no point of it lies farther in front of the eye.
float FarthestW(const Mat4& worldToClip, const float center[3], float radius);

// A camera frustum as NiFrustum holds it (view tangents at unit distance, planes).
struct Frustum {
    float left{0}, right{0}, top{0}, bottom{0}, nearPlane{0}, farPlane{0};
    bool ortho{false};
};
// Local axes of the engine's cameras: X forward, Y up, Z right (standard D3D depth range from the frustum). False for an
// orthographic or degenerate frustum.
bool CameraToClip(const Frustum& frustum, Mat4d& cameraToClip);

// NDC depth as a function of view depth w: z = a + b / w (standard perspective, fitted once).
struct DepthModel {
    float a{1.f}, b{0.f};
    float Ndc(float w) const { return a + b / w; }
    float ViewDepth(float z) const { return b / (z - a); }  // valid for z < a
};

// Does a sphere touch the view frustum? In double, so far from the origin it holds. Conservative at the corners, as any sphere against planes.
bool SphereInFrustum(const Mat4d& worldToClip, const float center[3], float radius) noexcept;

// How far a world point at view depth `viewDepth` moves on screen, in pixels, from one view to the other: the worst of the centre and four points near the corners. It takes
// in position, rotation and field of view at once. Infinity when a view cannot be inverted or a point falls behind the other's eye.
float ViewShiftPixels(const Mat4d& from, const Mat4d& to, const DepthModel& model, float viewDepth, std::uint32_t width, std::uint32_t height);

// One depth grid read back from the GPU: per texel the farthest NDC depth of its block of pixels (1 = far plane, sky or no
// data), seen through `captured`, the capture's camera built in double.
struct Grid {
    std::uint32_t width{0}, height{0};
    std::vector<float> depth;
    Mat4d captured{};
};

class Pyramid {
public:
    // Reprojects grid into the camera `current` (texels nothing lands on count as far; after a camera move each texel takes the
    // farthest of its 3x3 neighbourhood) and builds max mips. Returns the number of source texels that landed.
    std::uint32_t Build(const Grid& grid, const Mat4d& current, const DepthModel& depth, const std::array<float, 3>& eye, float nearExempt);
    // True only when every texel covering the sphere's screen rectangle is nearer than the sphere's nearest point. Spheres near
    // the eye, crossing the near plane or off screen are never occluded.
    bool Occluded(const float center[3], float radius) const;
    // The farthest NDC depth at level-0 texel (x, y), or 1 outside the grid.
    float At(std::uint32_t x, std::uint32_t y) const {
        return ready_ && x < widths_[0] && y < heights_[0] ? levels_[0][std::size_t(y) * widths_[0] + x] : 1.f;
    }
    bool Ready() const { return ready_; }
    std::uint32_t Width() const { return ready_ ? widths_[0] : 0; }
    std::uint32_t Height() const { return ready_ ? heights_[0] : 0; }
    std::size_t LevelCount() const { return levels_.size(); }
    const std::vector<float>& Level(std::size_t i) const { return levels_[i]; }

private:
    float MaxOver(std::size_t level, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) const;
    Mat4 clip_;
    float rowNorm_[4]{};
    DepthModel depth_;
    std::array<float, 3> eye_{};
    float nearExempt_{64.f};
    // Storage is kept between builds: a pyramid is rebuilt every frame.
    std::vector<std::vector<float>> levels_;
    std::vector<float> scratch_;  // the 3x3 maximum's row pass
    std::vector<float> padded_;   // a moved view's landing grid, one texel wider on every side
    std::vector<std::uint32_t> widths_, heights_;
    bool ready_{false};
};

}  // namespace fobj::cull
