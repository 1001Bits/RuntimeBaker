// Faster Objects FO4: self test of the culler's engine-free parts (src/cull). No game needed. Exit code 0 = pass.
//   FasterObjectsFO4CullTest                     all tests; the D3D11 passes run on a software (WARP) device
//   FasterObjectsFO4CullTest --no-gpu            without the software device (the shaders are still compiled)
//   FasterObjectsFO4CullTest --check-ini <file>  reads an INI as the plugin would, prints its [Cull] values, fails on any warning
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/CodeGate.h"
#include "core/Counters.h"
#include "core/Hooks.h"
#include "core/Settings.h"
#include "cull/BoxMath.h"
#include "cull/Culler.h"
#include "cull/CullStats.h"
#include "cull/Feed.h"
#include "cull/Gates.h"
#include "cull/GpuPasses.h"
#include "cull/HiZ.h"
#include "cull/Seat.h"
#include "cull/ShadowCompare.h"
#include "cull/Shaders.h"
#include "cull/SizeCull.h"
#include "cull/VisTables.h"

#include <Windows.h>
#include <d3d11.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace fobj;
using namespace fobj::cull;

namespace {
int g_failures = 0, g_checks = 0;
void Check(bool ok, std::string_view what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %.*s\n", static_cast<int>(what.size()), what.data());
    }
}
bool Close(double a, double b, double tolerance) { return std::abs(a - b) <= tolerance; }

// ---- a test camera: engine conventions (local X forward, Y up, Z right; rotation columns are the axes) ----------------------------------------
struct Camera {
    Frustum frustum{-0.7f, 0.7f, 0.4f, -0.4f, 15.f, 200000.f, false};
    std::array<float, 3> eye{};
    // Rotation columns forward, up, right.
    double forward[3]{1, 0, 0}, up[3]{0, 0, 1}, right[3]{0, -1, 0};
    Mat4d World() const {
        Mat4d w;
        for (int i = 0; i < 3; ++i) {
            w.m[i][0] = forward[i];
            w.m[i][1] = up[i];
            w.m[i][2] = right[i];
            w.m[i][3] = eye[static_cast<std::size_t>(i)];
        }
        w.m[3][3] = 1.0;
        return w;
    }
    Mat4d WorldToClip() const {
        Mat4d cameraToClip, inverse;
        CameraToClip(frustum, cameraToClip);
        Invert(World(), inverse);
        return Multiply(cameraToClip, inverse);
    }
    DepthModel Depth() const {
        Mat4d cameraToClip;
        CameraToClip(frustum, cameraToClip);
        return DepthModel{static_cast<float>(cameraToClip.m[2][0]), static_cast<float>(cameraToClip.m[2][3])};
    }
    // The world point at view depth d, at NDC (x, y).
    std::array<double, 3> PointAt(double ndcX, double ndcY, double d) const {
        const double tx = (ndcX + 1) * 0.5 * (frustum.right - frustum.left) + frustum.left;
        const double ty = (ndcY + 1) * 0.5 * (frustum.top - frustum.bottom) + frustum.bottom;
        std::array<double, 3> out;
        for (int i = 0; i < 3; ++i) out[static_cast<std::size_t>(i)] = eye[static_cast<std::size_t>(i)] + forward[i] * d + up[i] * ty * d + right[i] * tx * d;
        return out;
    }
};

// A wall perpendicular to the view at view depth `wall`, covering NDC x in [x0, x1] and all of y; sky elsewhere.
Grid WallGrid(const Camera& camera, std::uint32_t w, std::uint32_t h, double wall, double x0, double x1) {
    Grid grid;
    grid.width = w;
    grid.height = h;
    grid.captured = camera.WorldToClip();
    grid.depth.assign(std::size_t(w) * h, 1.f);
    const float ndc = camera.Depth().Ndc(static_cast<float>(wall));
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const double left = x * 2.0 / w - 1, rightEdge = (x + 1) * 2.0 / w - 1;
            if (left >= x0 && rightEdge <= x1) grid.depth[std::size_t(y) * w + x] = ndc;
        }
    return grid;
}

void TestMath() {
    Mat4 a = Mat4::Identity();
    a.m[0][3] = 5.f;
    Mat4 inverse;
    Check(Invert(a, inverse) && Close(inverse.m[0][3], -5.f, 1e-6), "Invert of a translation");
    const auto product = Multiply(a, inverse);
    bool identity = true;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) identity = identity && Close(product.m[r][c], r == c ? 1.0 : 0.0, 1e-6);
    Check(identity, "M * inverse(M) is the identity");
    Mat4 singular;
    Check(!Invert(singular, inverse), "a singular matrix does not invert");
    // The depth model is the matrix's.
    Camera camera;
    const auto clip = camera.WorldToClip();
    const auto depth = camera.Depth();
    const auto point = camera.PointAt(0.3, -0.2, 3000.0);
    double out[4]{};
    for (int r = 0; r < 4; ++r) out[r] = clip.m[r][0] * point[0] + clip.m[r][1] * point[1] + clip.m[r][2] * point[2] + clip.m[r][3];
    Check(Close(out[3], 3000.0, 1e-6), "clip w is the view depth");
    Check(Close(out[0] / out[3], 0.3, 1e-9) && Close(out[1] / out[3], -0.2, 1e-9), "clip x and y are the NDC point");
    Check(Close(out[2] / out[3], depth.Ndc(3000.f), 1e-6), "the depth model gives NDC depth");
    Check(Close(depth.ViewDepth(depth.Ndc(3000.f)), 3000.0, 1.0), "ViewDepth inverts Ndc");
    Mat4d cameraToClip;
    Frustum ortho = camera.frustum;
    ortho.ortho = true;
    Check(!CameraToClip(ortho, cameraToClip), "an orthographic frustum gives no projection");
    Frustum flat = camera.frustum;
    flat.farPlane = flat.nearPlane;
    Check(!CameraToClip(flat, cameraToClip), "a degenerate frustum gives no projection");
    // Screen rectangles and the far side.
    Mat4 floatClip = ToFloat(clip);
    const float center[3] = {static_cast<float>(point[0]), static_cast<float>(point[1]), static_cast<float>(point[2])};
    float rect[4];
    Check(ScreenRect(floatClip, center, 50.f, rect) && rect[0] < 0.3f && rect[2] > 0.3f && rect[1] < -0.2f && rect[3] > -0.2f, "a sphere's rectangle holds its centre");
    const float atEye[3] = {camera.eye[0], camera.eye[1], camera.eye[2]};
    Check(!ScreenRect(floatClip, atEye, 50.f, rect), "a sphere at the eye has no rectangle");
    Check(Close(FarthestW(floatClip, center, 50.f), 3050.f, 0.5f), "FarthestW");
    // Reprojection: identical matrices give the identity; a far-from-origin camera too, composed in double.
    Mat4 reprojection;
    Check(Reprojection(clip, clip, reprojection) && Close(reprojection.m[0][0], 1.0, 1e-6) && Close(reprojection.m[2][3], 0.0, 1e-6), "still camera: identity");
    Camera distant = camera;
    distant.eye = {98000.f, -18500.f, 5000.f};
    const auto farClip = distant.WorldToClip();
    Check(Reprojection(farClip, farClip, reprojection), "still camera far from the origin passes the identity check");
    // Relative matrix: the eye maps to clip x = y = w = 0.
    const auto relative = Relative(farClip, distant.eye);
    Check(Close(relative.m[3][3], 0.f, 1e-3) && Close(relative.m[0][3], 0.f, 1e-3) && Close(relative.m[1][3], 0.f, 1e-3), "Relative(eye): no translation left");
}

void TestPyramid() {
    Camera camera;
    camera.eye = {100.f, 200.f, 300.f};
    auto grid = WallGrid(camera, 128, 64, 1000.0, -1.0, 0.0);  // a wall on the left half of the screen at 1000 units, sky on the right
    Pyramid pyramid;
    const auto clip = camera.WorldToClip();
    const auto landed = pyramid.Build(grid, clip, camera.Depth(), camera.eye, 64.f);
    Check(pyramid.Ready() && landed == 64u * 64u, "every wall texel lands, once");
    Check(pyramid.Width() == 128 && pyramid.Height() == 64 && pyramid.LevelCount() == 8, "pyramid sizes");
    const auto test = [&](const Pyramid& p, double x, double y, double d, float radius) {
        const auto point = camera.PointAt(x, y, d);
        const float c[3] = {static_cast<float>(point[0]), static_cast<float>(point[1]), static_cast<float>(point[2])};
        return p.Occluded(c, radius);
    };
    Check(test(pyramid, -0.5, 0.0, 2000.0, 50.f), "behind the wall: hidden");
    Check(!test(pyramid, 0.5, 0.0, 2000.0, 50.f), "beside the wall: not hidden");
    Check(!test(pyramid, -0.5, 0.0, 500.0, 50.f), "in front of the wall: not hidden");
    Check(!test(pyramid, -0.5, 0.0, 1030.0, 50.f), "its near side in front of the wall: not hidden");
    Check(!test(pyramid, -0.02, 0.0, 2000.0, 100.f), "straddling the wall's edge: not hidden");
    Check(!test(pyramid, -0.5, 0.0, 2000.0, 5000.f), "a sphere reaching the near plane: not hidden");
    Check(!test(pyramid, -3.0, 0.0, 2000.0, 50.f), "off screen: not hidden");
    // Behind the eye.
    const float behind[3] = {camera.eye[0] - 1000.f, camera.eye[1], camera.eye[2]};
    Check(!pyramid.Occluded(behind, 50.f), "behind the eye: not hidden");
    const float negative = -1.f;
    const auto point = camera.PointAt(-0.5, 0, 2000);
    const float c[3] = {static_cast<float>(point[0]), static_cast<float>(point[1]), static_cast<float>(point[2])};
    Check(!pyramid.Occluded(c, negative), "a negative radius: not hidden");
    Check(!pyramid.Occluded(c, std::nanf("")), "a NaN radius: not hidden");
    // A sphere covering many texels reads a coarser level and must still hold the farthest.
    Check(test(pyramid, -0.5, 0.0, 5000.0, 1000.f), "a large sphere wholly behind the wall: hidden");
    Check(!test(pyramid, -0.1, 0.0, 5000.0, 1000.f), "a large sphere over the wall's edge: not hidden");
    // Max mips: level 1 at the edge is far.
    Check(pyramid.Level(1)[std::size_t(10) * 64 + 31] < 1.f && pyramid.Level(1)[std::size_t(10) * 64 + 32] == 1.f, "level 1 keeps the edge");
    // A moved camera: the same wall from a little to the right. What a moved eye sees past the edge is not hidden.
    Camera moved = camera;
    moved.eye = {camera.eye[0], camera.eye[1] - 16.f, camera.eye[2]};  // right is -Y
    Pyramid after;
    const auto movedClip = moved.WorldToClip();
    after.Build(grid, movedClip, moved.Depth(), moved.eye, 64.f);
    const auto wallEdge = camera.PointAt(0.0, 0.0, 1000.0);
    {
        // A point just past the wall's edge from the moved eye, far behind it: visible from there.
        const double dx = wallEdge[0] - moved.eye[0], dy = wallEdge[1] - moved.eye[1], dz = wallEdge[2] - moved.eye[2];
        const double scale = 4.0;
        float visible[3] = {static_cast<float>(moved.eye[0] + dx * scale), static_cast<float>(moved.eye[1] + dy * scale - 20.0), static_cast<float>(moved.eye[2] + dz * scale)};
        Check(!after.Occluded(visible, 10.f), "seen past the edge after moving: not hidden");
    }
    {
        const auto hiddenPoint = camera.PointAt(-0.5, 0.0, 2000.0);
        const float hidden[3] = {static_cast<float>(hiddenPoint[0]), static_cast<float>(hiddenPoint[1]), static_cast<float>(hiddenPoint[2])};
        Check(after.Occluded(hidden, 50.f), "well behind the wall after moving: still hidden");
    }
    // Empty and broken grids.
    Grid empty;
    Pyramid none;
    Check(none.Build(empty, clip, camera.Depth(), camera.eye, 64.f) == 0 && !none.Ready(), "an empty grid builds nothing");
    Grid bad = grid;
    bad.depth.resize(10);
    Check(none.Build(bad, clip, camera.Depth(), camera.eye, 64.f) == 0 && !none.Ready(), "a grid of the wrong size builds nothing");
    Grid singular = grid;
    singular.captured = Mat4d{};
    Check(none.Build(singular, clip, camera.Depth(), camera.eye, 64.f) == 0 && !none.Ready(), "a singular capture builds nothing");
    // NaN and out-of-range depths occlude nothing.
    Grid dirty = grid;
    for (auto& v : dirty.depth) v = std::numeric_limits<float>::quiet_NaN();
    Pyramid sky;
    Check(sky.Build(dirty, clip, camera.Depth(), camera.eye, 64.f) == 0 && !test(sky, -0.5, 0.0, 2000.0, 50.f), "NaN depth hides nothing");
    // The near exemption.
    auto closeWall = WallGrid(camera, 128, 64, 1000.0, -1.0, 1.0);
    Pyramid exempt;
    exempt.Build(closeWall, clip, camera.Depth(), camera.eye, 3000.f);
    Check(!test(exempt, 0.0, 0.0, 2000.0, 50.f), "within the near exemption: not hidden");

    // Far from the origin: the same scene gives the same answers. (Float matrices composed there hid rocks in clear view in Skyrim.)
    Camera distant = camera;
    distant.eye = {98000.f, -18500.f, 5000.f};
    auto farGrid = WallGrid(distant, 128, 64, 3000.0, -1.0, 1.0);
    Pyramid farPyramid;
    farPyramid.Build(farGrid, distant.WorldToClip(), distant.Depth(), distant.eye, 64.f);
    const auto farTest = [&](double d, float radius) {
        const auto p = distant.PointAt(0.1, 0.1, d);
        const float q[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
        return farPyramid.Occluded(q, radius);
    };
    Check(farTest(3200.0, 100.f), "far from the origin: behind the wall, hidden");
    Check(!farTest(3090.0, 100.f), "far from the origin: its near side at the wall, not hidden");
    Check(!farTest(2500.0, 100.f), "far from the origin: in front of the wall, not hidden");
    // A random check: nothing whose nearest point lies in front of the depth under its rectangle is ever hidden.
    std::mt19937 random(12345);
    std::uniform_real_distribution<double> ndc(-0.95, 0.95), distance(100.0, 20000.0), radius(1.0, 400.0);
    int mistakes = 0;
    for (int i = 0; i < 20000; ++i) {
        const double x = ndc(random), y = ndc(random), d = distance(random);
        const auto r = static_cast<float>(radius(random));
        const auto p = camera.PointAt(x, y, d);
        const float q[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
        if (pyramid.Occluded(q, r)) {
            // Hidden: all of it must lie beyond the wall, and on the wall's side of the screen.
            const auto m = ToFloat(clip);
            float rect[4];
            const bool placed = ScreenRect(m, q, r, rect);
            if (!placed || rect[2] > 0.0f + 2.f / 128.f || d - r <= 1000.0) ++mistakes;
        }
    }
    Check(mistakes == 0, "random spheres: none hidden unless wholly behind the wall");
}

void TestGates() {
    FramePacer pacer;
    pacer.minFrameMs = 0.f;
    Check(pacer.Step(2.0), "no threshold: always on");
    pacer.minFrameMs = 5.f;
    pacer.frameMs = 0.0;
    pacer.on = true;
    for (int i = 0; i < 100; ++i) pacer.Step(3.0);
    Check(!pacer.on, "fast frames rest the culler");
    for (int i = 0; i < 100; ++i) pacer.Step(10.0);
    Check(pacer.on, "slow frames bring it back");
    const auto before = pacer.frameMs;
    pacer.Step(10000.0);
    Check(pacer.frameMs == before, "a long stall does not count");
    pacer.Step(0.0);
    Check(pacer.frameMs == before, "an unknown interval does not count");

    YieldGate gate;
    gate.minYield = 0.05f;
    int testing = 0;
    for (int i = 0; i < 119; ++i) testing += gate.Step(1000, 1) ? 1 : 0;
    Check(testing == 119 && !gate.probing, "low yield: still every frame until 120");
    gate.Step(1000, 1);
    Check(gate.probing, "after 120 low frames it probes");
    testing = 0;
    for (int i = 0; i < 64; ++i) testing += gate.Step(1000, 1) ? 1 : 0;
    Check(testing == 8, "probing: 4 frames of every 32");
    gate.Step(1000, 500);
    Check(!gate.probing, "a probe that hides enough brings every frame back");
    YieldGate few;
    few.minYield = 0.05f;
    for (int i = 0; i < 500; ++i) few.Step(10, 0);
    Check(!few.probing, "too few tests never count as low");
    YieldGate off;
    Check(off.Step(1000, 0), "no minimum: always testing");
    Check(off.WouldTestNext(), "no minimum: the next frame always tests");
    // The seat goes into the code ahead of a probe burst: the gate says which frame tests next.
    YieldGate ahead;
    ahead.minYield = 0.05f;
    for (int i = 0; i < 120; ++i) ahead.Step(1000, 1);
    int agree = 0, bursts = 0;
    for (int i = 0; i < 64; ++i) {
        const bool predicted = ahead.WouldTestNext();
        const bool tested = ahead.Step(0, 0);
        agree += predicted == tested ? 1 : 0;
        bursts += tested ? 1 : 0;
    }
    Check(ahead.probing && agree == 64 && bursts == 8, "probing: the next burst frame is known a frame ahead");

    VerdictCache cache;
    using Cached = VerdictCache::Cached;
    int object = 0;
    const float bound[4] = {1.f, 2.f, 3.f, 4.f}, movedBound[4] = {1.f, 2.f, 3.5f, 4.f};
    Check(cache.Look(&object, bound, 100, 1) == Cached::None, "unknown object: tested");
    cache.Visible(&object, 100, 8);
    Check(cache.Look(&object, bound, 100, 1) == Cached::Visible, "just found visible: skipped");
    Check(cache.Look(&object, movedBound, 100, 9) == Cached::Visible, "visible holds whatever the camera does: drawing is always correct");
    Check(cache.Look(&object, bound, 110, 1) == Cached::None, "after the interval: tested again");
    cache.Visible(&object, 100, 1);  // an interval below 2 stores nothing
    int other = 0;
    Check(cache.Look(&other, bound, 100, 1) == Cached::None, "another object: tested");
    cache.Hidden(&other, bound, 100, 4, 7);
    Check(cache.Look(&other, bound, 100, 7) == Cached::Hidden, "just found hidden, the same view: reused");
    Check(cache.Look(&other, bound, 100, 8) == Cached::None, "hidden, the camera moved: tested again");
    Check(cache.Look(&other, movedBound, 100, 7) == Cached::None, "hidden, the object moved: tested again");
    Check(cache.Look(&other, bound, 105, 7) == Cached::None, "hidden, after the interval: tested again");
    int never = 0;
    cache.NotCandidate(&never, 100, 8);
    Check(cache.Look(&never, bound, 100, 1) == Cached::NotCandidate, "not a candidate: remembered");
    Check(cache.Look(&never, bound, 110, 1) == Cached::None, "and looked at again in a while");
    int settledNode = 0;
    cache.Visible(&settledNode, 200, 8);
    cache.Settled(&settledNode, 200, 8);
    Check(cache.Look(&settledNode, bound, 200, 1) == Cached::Settled, "a visible node whose meshes all hold: settled, in place of its visible entry");
    Check(cache.Look(&settledNode, movedBound, 200, 9) == Cached::Settled, "settled holds whatever the camera does, as visible does");
    Check(cache.Look(&settledNode, bound, 210, 1) == Cached::None, "and is looked at again after the interval");
    Check(cache.Look(&never, bound, 100, 1) == Cached::NotCandidate, "a plain no-candidate is no settled node");
    cache.Settled(&settledNode, 200, 1);  // an interval below 2 stores nothing
    Check(cache.Look(&settledNode, bound, 210, 1) == Cached::None, "nothing settled without an interval");
    {
        // The first in-game runs: a period of 1 to 8 frames per object tested 34% of them a frame. Exactly one test in 8 frames each now, give or take table collisions.
        VerdictCache rate;
        std::vector<int> objects(1024);
        std::uint64_t tests = 0;
        for (std::uint32_t frame = 1000; frame < 1000 + 8 * 8; ++frame) {
            for (auto& entry : objects) {
                if (rate.Look(&entry, bound, frame, 1) == Cached::None) {
                    ++tests;
                    rate.Visible(&entry, frame, 8);
                }
            }
        }
        // Over 8 cycles, the first of them aligning each object to its phase.
        const double perFrame = static_cast<double>(tests) / (8.0 * 8.0) / static_cast<double>(objects.size());
        Check(perFrame < 0.16, "visible objects: an eighth of them tested each frame");
    }
    // Spread: the phases differ.
    std::vector<int> objects(1000);
    std::map<int, int> untilCounts;
    for (auto& o : objects) {
        cache.Visible(&o, 0, 8);
        int until = 0;
        while (until < 16 && cache.Look(&o, bound, static_cast<std::uint32_t>(until), 1) == Cached::Visible) ++until;
        ++untilCounts[until];
    }
    Check(untilCounts.size() >= 7, "re-tests spread over frames");
}

void TestSeatRules() {
    FadeFacts f;
    f.radius = 100.f;
    f.owner = Owner::Static;
    Check(FadeCandidateAllowed(f, false), "a static reference's root is a candidate");
    Check(!FadeCandidateAllowed(f, true), "chunksOnly: a static reference is not");
    f.owner = Owner::None;
    Check(!FadeCandidateAllowed(f, false), "no owner and no chunk id (LOD blocks): never a candidate");
    f.isChunk = true;
    Check(FadeCandidateAllowed(f, false) && FadeCandidateAllowed(f, true), "a chunk is a candidate");
    f.flags = kNodeAlwaysDraw;
    Check(!FadeCandidateAllowed(f, false), "always draw: never a candidate");
    f.flags = 0;
    f.radius = 0.f;
    Check(!FadeCandidateAllowed(f, false), "no bound: never a candidate");
    f.radius = std::nanf("");
    Check(!FadeCandidateAllowed(f, false), "a NaN bound: never a candidate");
    f.radius = 100.f;
    f.owner = Owner::Actor;
    f.isChunk = false;
    Check(!FadeCandidateAllowed(f, false) && IsMover(f.owner), "an actor: never a candidate, cut out of the depth");
    f.owner = Owner::Door;
    Check(!FadeCandidateAllowed(f, false) && IsMover(f.owner), "a door: never a candidate, cut out of the depth");
    f.owner = Owner::Other;
    Check(!FadeCandidateAllowed(f, false) && !IsMover(f.owner), "a projectile: not a candidate, not cut out");

    MeshFacts m;
    m.radius = 10.f;
    Check(MeshMayBeCulled(m), "a plain mesh may be culled");
    auto each = m;
    each.orderedGroupStart = true;
    Check(!MeshMayBeCulled(each), "ordered group start stays");
    each = m;
    each.fromFirstOrderedGroup = true;
    Check(!MeshMayBeCulled(each), "from the first ordered group on stays");
    each = m;
    each.orderedGroupEnd = true;
    Check(!MeshMayBeCulled(each), "ordered group end stays");
    each = m;
    each.skinned = true;
    Check(!MeshMayBeCulled(each), "skinned stays");
    each = m;
    each.flags = kNodeAlwaysDraw;
    Check(!MeshMayBeCulled(each), "always draw stays");
    each = m;
    each.radius = 0.f;
    Check(!MeshMayBeCulled(each), "no bound stays");

    // The chunk table.
    std::vector<int> nodes(3000);
    std::vector<ChunkTable::Entry> entries;
    for (std::size_t i = 0; i < nodes.size(); ++i) entries.push_back({&nodes[i], ChunkId{0x12345u, static_cast<std::uint32_t>(i)}});
    ChunkTable table(entries);
    Check(table.Size() == nodes.size(), "chunk table size");
    bool found = true;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto* id = table.Find(&nodes[i]);
        found = found && id && id->cell == 0x12345u && id->index == i;
    }
    Check(found, "every chunk found with its id");
    int stranger = 0;
    Check(table.Find(&stranger) == nullptr && table.Find(nullptr) == nullptr, "an ordinary fade node has no chunk id");
    ChunkTable none;
    Check(none.Find(&stranger) == nullptr && none.Size() == 0, "an empty table finds nothing");

    // The index as the engine counts it: fade nodes only, in array order; roots and the physics node have none.
    struct FakeNode {
        std::uint32_t flags;
    };
    FakeNode root{0}, physics{0}, fade0{0x4000}, fade1{0x4000}, root2{0}, fade2{0x4000};
    const FakeNode* const array[] = {&root, &fade0, &physics, &fade1, nullptr, &root2, &fade2};
    std::vector<ChunkTable::Entry> counted;
    CountChunks<const FakeNode>(std::span<const FakeNode* const>(array), 0x0001F2A3u, [](const FakeNode* n) { return (n->flags & 0x4000) != 0; }, [&](const ChunkTable::Entry& e) { counted.push_back(e); });
    Check(counted.size() == 3 && counted[0].node == &fade0 && counted[0].id == ChunkId{0x0001F2A3u, 0} && counted[1].node == &fade1 && counted[1].id.index == 1 && counted[2].node == &fade2 && counted[2].id.index == 2,
          "chunk index: bit-14 fade nodes counted in array order");
    Check(PrevisIdOfChunk(-13, 7, true, 5) == (0xFD000000u | (((static_cast<std::uint32_t>(-13) & 31u) << 5 | 7u) << 14) | 5u), "previs id of an exterior chunk");
    Check(PrevisIdOfChunk(4, 4, false, 16383) == (0xFD000000u | 16383u), "previs id of an interior chunk");

    // Movers.
    Bound big;
    big.center[0] = 1000.f;
    big.radius = 4605.f;
    const float position[3] = {10.f, 20.f, 30.f};
    const auto capped = MoverBound(big, position, true);
    Check(capped.radius == kMoverCap && capped.center[0] == 10.f && capped.center[2] == 30.f, "an actor's huge bound: its position and the cap stand in");
    const auto door = MoverBound(big, position, false);
    Check(door.radius > kMoverCap && door.center[0] == 1000.f, "a door keeps its bound");
    Bound modest;
    modest.center[1] = 5.f;
    modest.radius = 80.f;
    const auto widened = MoverBound(modest, position, true);
    Check(Close(widened.radius, 116.f, 0.01) && widened.center[1] == 5.f, "an actor's bound is widened for a trailing pose");

    Camera camera;
    const auto clip = ToFloat(camera.WorldToClip());
    const auto depth = camera.Depth();
    reduce::Area area;
    area.width = 1920;
    area.height = 1080;
    auto params = reduce::MakeParams(area, 128, 64, depth.Ndc(64.f), false, 0.01f);
    Check(params.options[3] == 0.01f && params.options[2] == 0.f, "reduce parameters");
    const auto point = camera.PointAt(0.0, 0.0, 2000.0);
    Mover ahead;
    for (std::size_t k = 0; k < 3; ++k) ahead.center[k] = static_cast<float>(point[k]);
    ahead.radius = 100.f;
    Check(CutMovers(params, std::span<const Mover>(&ahead, 1), clip, camera.eye, 64.f, 0.f, depth) && params.options[2] == 1.f, "a mover in view: one rectangle cut out");
    Check(params.excluded[0][0] < 0.f && params.excluded[0][2] > 0.f && params.options[0] == depth.Ndc(64.f), "the rectangle holds it, the exemption stays");
    // At the eye: no rectangle, the exemption widens to its far side.
    auto atEye = reduce::MakeParams(area, 128, 64, depth.Ndc(64.f), false, 0.f);
    Mover close;
    close.center[0] = camera.eye[0] + 50.f;
    close.center[1] = camera.eye[1];
    close.center[2] = camera.eye[2];
    close.radius = 200.f;
    Check(CutMovers(atEye, std::span<const Mover>(&close, 1), clip, camera.eye, 64.f, 0.f, depth) && atEye.options[2] == 0.f && Close(atEye.options[0], depth.Ndc(250.f), 1e-5), "a mover at the eye widens the near exemption");
    // More than the list holds: no capture.
    std::vector<Mover> many(reduce::kMaxExcluded + 1, ahead);
    auto full = reduce::MakeParams(area, 128, 64, depth.Ndc(64.f), false, 0.f);
    Check(!CutMovers(full, many, clip, camera.eye, 64.f, 0.f, depth), "too many movers: no capture");
    // Off screen rectangles take no room.
    auto off = reduce::MakeParams(area, 128, 64, depth.Ndc(64.f), false, 0.f);
    const float gone[4] = {2.f, 2.f, 3.f, 3.f};
    Check(reduce::Exclude(off, gone) && off.options[2] == 0.f, "an off-screen rectangle takes no room");

    const std::array<float, 3> a{0.f, 0.f, 0.f}, b{0.f, 3.f, 4.f};
    Check(EyeWithin(a, b, 5.f) && !EyeWithin(a, b, 4.9f), "EyeWithin");

    // Rendered areas.
    reduce::Area out;
    Check(reduce::RenderedArea(1920, 1080, 1.f, 1.f, out) && out.width == 1920 && !out.partial, "full resolution");
    Check(reduce::RenderedArea(1920, 1080, 0.5f, 0.5f, out) && out.width == 960 && out.height == 540 && out.partial, "half resolution");
    Check(reduce::RenderedArea(1920, 1080, 1.5f, 1.f, out) && out.width == 1920 && out.clamped, "a ratio above 1 is clamped");
    Check(!reduce::RenderedArea(1920, 1080, 0.05f, 1.f, out), "below 1/8: unusable");
    Check(!reduce::RenderedArea(1920, 1080, std::nanf(""), 1.f, out), "NaN ratio: unusable");
    Check(!reduce::RenderedArea(0, 1080, 1.f, 1.f, out), "no texture: unusable");

    // Box helpers.
    Check(boxes::Levels(1, 1) == 1 && boxes::Levels(960, 540) == 10, "mip levels");
    Check(boxes::MotionShift(16.f, 64.f) == 16.f && boxes::MotionShift(64.f, 64.f) == 32.f && boxes::MotionShift(0.f, 64.f) == 0.f && boxes::MotionShift(-1.f, 64.f) == 0.f, "motion shift");
    Check(boxes::TargetSide(1920, 2) == 960 && boxes::TargetSide(1921, 2) == 961 && boxes::TargetSide(1, 8) == 1, "target sides");
}

// A little vertex layout: position at 0, then room up to the stride (dwords), flags from bit 44.
std::uint64_t Desc(std::uint32_t strideDwords, std::uint32_t flags, std::uint32_t uvOffsetDwords = 0) {
    std::uint64_t desc = strideDwords;
    if (flags & 2) desc |= std::uint64_t(uvOffsetDwords) << (4 * 1 + 4);
    desc |= std::uint64_t(flags) << 44;
    return desc;
}

std::uint16_t FloatToHalf(float value) {
    std::uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const int exponent = static_cast<int>((bits >> 23) & 0xFF) - 127 + 15;
    if (exponent <= 0) return static_cast<std::uint16_t>(sign);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exponent) << 10) | ((bits >> 13) & 0x3FFu));
}

void TestBoxMath() {
    using namespace boxes;
    Check(HalfToFloat(0) == 0.f && HalfToFloat(0x3C00) == 1.f && HalfToFloat(0xC000) == -2.f, "half to float");
    Check(HalfToFloat(0x0001) > 0.f && HalfToFloat(0x7C00) == std::numeric_limits<float>::infinity(), "half subnormal and infinity");
    // Full precision: a stride of 32 with the UV at 16 bytes, no flag (as loaded meshes are in Skyrim).
    const auto fullDesc = Desc(8, 0x1 | 0x2, 4);
    Check(FullPrecision(fullDesc), "room for three floats: full precision");
    const auto halfDesc = Desc(5, 0x1 | 0x2, 2);
    Check(!FullPrecision(halfDesc), "room for half floats only: half precision");
    Check(FullPrecision(Desc(5, 0x1 | 0x2 | 0x400, 2)), "the flag means full precision");
    // Boxes from full-precision vertices.
    struct FullVertex {
        float p[3];
        float pad[5];
    };
    const FullVertex fulls[] = {{{-10, 0, 5}, {}}, {{10, 2, 5}, {}}, {{0, -4, -5}, {}}};
    const float center[3] = {0, 0, 0};
    float lo[3], hi[3];
    Check(BoxFromVertices(reinterpret_cast<const std::uint8_t*>(fulls), 3, fullDesc, center, 12.f, lo, hi) && lo[0] == -10.f && hi[0] == 10.f && lo[1] == -4.f && hi[1] == 2.f && lo[2] == -5.f && hi[2] == 5.f, "box from full precision vertices");
    Check(BoxPlausible(lo, hi, 12.f), "a box near its sphere is plausible");
    const float tiny[3] = {0.1f, 0.1f, 0.1f}, zero[3] = {0, 0, 0};
    Check(!BoxPlausible(zero, tiny, 100.f), "a box far smaller than its sphere is not");
    // Half precision.
    struct HalfVertex {
        std::uint16_t p[3];
        std::uint16_t pad[7];
    };
    const HalfVertex halves[] = {{{FloatToHalf(-1.f), FloatToHalf(2.f), FloatToHalf(4.f)}, {}}, {{FloatToHalf(3.f), FloatToHalf(-2.f), FloatToHalf(0.5f)}, {}}};
    Check(BoxFromVertices(reinterpret_cast<const std::uint8_t*>(halves), 2, halfDesc, center, 8.f, lo, hi) && lo[0] == -1.f && hi[0] == 3.f && lo[2] == .5f && hi[2] == 4.f, "box from half precision vertices");
    // Refusals.
    Check(!BoxFromVertices(reinterpret_cast<const std::uint8_t*>(fulls), 3, fullDesc, center, 5.f, lo, hi), "a vertex outside the bound: refused");
    FullVertex nan = fulls[0];
    nan.p[1] = std::nanf("");
    Check(!BoxFromVertices(reinterpret_cast<const std::uint8_t*>(&nan), 1, fullDesc, center, 100.f, lo, hi), "a NaN vertex: refused");
    Check(!BoxFromVertices(nullptr, 3, fullDesc, center, 100.f, lo, hi) && !BoxFromVertices(reinterpret_cast<const std::uint8_t*>(fulls), 0, fullDesc, center, 100.f, lo, hi), "no vertices: refused");
    Check(!BoxFromVertices(reinterpret_cast<const std::uint8_t*>(fulls), 3, Desc(8, 0x2, 4), center, 100.f, lo, hi), "a layout without positions: refused");

    // Boxes for the frame.
    Camera camera;
    camera.eye = {1000.f, 2000.f, 300.f};
    BoxCamera boxCamera;
    boxCamera.eye = camera.eye;
    boxCamera.toClip = Relative(camera.WorldToClip(), camera.eye);
    boxCamera.nearest = 64.f;
    boxCamera.texel = TexelSpan(camera.frustum.right - camera.frustum.left, camera.frustum.top - camera.frustum.bottom, 960, 540);
    const float identity[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const float boxLo[3] = {-10, -10, -10}, boxHi[3] = {10, 10, 10};
    auto place = [&](double x, double y, double d, float scale, const float r[3][3], Box& box) {
        const auto p = camera.PointAt(x, y, d);
        const float origin[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
        return MakeEyeBox(boxLo, boxHi, r, scale, origin, boxCamera, box);
    };
    Box box{};
    Check(place(0.0, 0.0, 2000.0, 1.f, identity, box), "a box in view is tested");
    Check(Solid(box) && Close(box.center[0], 2000.f, 0.1), "its centre is eye relative");
    Check(box.axis[0][0] > 10.f && Close(box.axis[0][0], 10.f + 2.f + 0.002f * 2000.f, 0.5), "its half extents are grown by 2 units and 0.2%");
    Check(!place(0.0, 0.0, 30.0, 1.f, identity, box), "at the near exemption: not tested");
    Check(!place(0.99, 0.0, 2000.0, 1.f, identity, box), "at the screen edge: not tested");
    Check(!place(1.5, 0.0, 2000.0, 1.f, identity, box), "off screen: not tested");
    // A far small box is at least a texel.
    const float tinyLo[3] = {-0.1f, -0.1f, -0.1f}, tinyHi[3] = {0.1f, 0.1f, 0.1f};
    const auto farPoint = camera.PointAt(0.0, 0.0, 100000.0);
    const float farOrigin[3] = {static_cast<float>(farPoint[0]), static_cast<float>(farPoint[1]), static_cast<float>(farPoint[2])};
    Box farBox{};
    Check(MakeEyeBox(tinyLo, tinyHi, identity, 1.f, farOrigin, boxCamera, farBox) && farBox.axis[0][0] >= 100000.f * boxCamera.texel * 0.99f, "a far tiny box holds a texel");
    // Rotation and scale: a rotated, scaled box's axes.
    const float yaw[3][3] = {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}};  // column 0 = world +Y
    Check(place(0.0, 0.0, 2000.0, 2.f, yaw, box) && box.axis[0][1] > 20.f && Close(box.axis[0][0], 0.f, 1e-3), "rotation and scale reach the axes");
    // The engine's layout: rows in memory are the local axes. A mesh whose local X points along world +Y (row 0 = (0,1,0)), rotated about Z.
    {
        const float rows[3][3] = {{0, 1, 0}, {-1, 0, 0}, {0, 0, 1}};
        float axes[3][3];
        AxesFromRows(rows, axes);
        Check(axes[1][0] == 1.f && axes[0][1] == -1.f && axes[2][2] == 1.f, "rows in memory become the columns MakeEyeBox takes");
        // world = t + s * (x * row0 + y * row1 + z * row2) for a box off-centre in x: its centre moves along world +Y.
        const float offLo[3] = {90, -5, -5}, offHi[3] = {110, 5, 5};
        const auto at = camera.PointAt(0.0, 0.0, 2000.0);
        const float origin[3] = {static_cast<float>(at[0]), static_cast<float>(at[1]), static_cast<float>(at[2])};
        Box off{};
        Check(MakeEyeBox(offLo, offHi, axes, 2.f, origin, boxCamera, off) && Close(off.center[1], at[1] - camera.eye[1] + 200.0, 0.01), "a rotated, scaled box's centre follows the engine's transform");
    }
    // Far from the origin the box keeps its size and its eye-relative centre.
    Camera distant = camera;
    distant.eye = {98000.f, -18500.f, 5000.f};
    BoxCamera farCamera = boxCamera;
    farCamera.eye = distant.eye;
    farCamera.toClip = Relative(distant.WorldToClip(), distant.eye);
    const auto farAhead = distant.PointAt(0.0, 0.0, 2000.0);
    const float farAheadOrigin[3] = {static_cast<float>(farAhead[0]), static_cast<float>(farAhead[1]), static_cast<float>(farAhead[2])};
    Box farBox2{};
    Check(MakeEyeBox(boxLo, boxHi, identity, 1.f, farAheadOrigin, farCamera, farBox2) && Close(farBox2.center[0], 2000.f, 0.02), "far from the origin the centre stays exact");

    // The hidden table.
    int a = 0, b = 0, c = 0;
    std::vector<BoxKey> keys(4);
    keys[0].object = &a;
    keys[0].center[0] = 1.f;
    keys[0].radius = 5.f;
    keys[1].object = &b;
    keys[1].center[0] = 2.f;
    keys[1].radius = 6.f;
    keys[3].object = &c;
    const std::uint32_t visible[4] = {0, 1, 0, 0};
    HiddenTable table;
    table.Build(keys, visible);
    Check(table.Count() == 2, "hidden count: an empty slot is not hidden");
    const float ca[3] = {1.f, 0.f, 0.f}, cb[3] = {2.f, 0.f, 0.f};
    Check(table.Hidden(&a, ca, 5.f), "hidden with the same bound");
    Check(!table.Hidden(&a, cb, 5.f) && !table.Hidden(&a, ca, 5.5f), "a bound that changed: drawn");
    Check(!table.Hidden(&b, cb, 6.f), "visible: drawn");
    int d = 0;
    Check(!table.Hidden(&d, ca, 5.f), "unknown: drawn");
    HiddenTable none;
    Check(!none.Hidden(&a, ca, 5.f), "an empty table hides nothing");
    // Many hidden entries probe correctly.
    std::vector<int> objects(5000);
    std::vector<BoxKey> manyKeys(objects.size());
    std::vector<std::uint32_t> zeros(objects.size(), 0);
    for (std::size_t i = 0; i < objects.size(); ++i) {
        manyKeys[i].object = &objects[i];
        manyKeys[i].radius = static_cast<float>(i);
    }
    HiddenTable large;
    large.Build(manyKeys, zeros.data());
    bool all = true;
    const float origin3[3] = {0, 0, 0};
    for (std::size_t i = 0; i < objects.size(); ++i) all = all && large.Hidden(&objects[i], origin3, static_cast<float>(i));
    Check(all && large.Count() == objects.size(), "a large table finds every hidden object");

    // The mesh box cache.
    MeshBoxCache cache;
    MeshBoxCache::Key key;
    int shape = 0, buffer = 0;
    key.shape = &shape;
    key.vertexBuffer = &buffer;
    key.desc = fullDesc;
    key.bytes = 96;
    key.bound[3] = 12.f;
    float clo[3], chi[3];
    Check(cache.Look(key, clo, chi) == MeshBoxCache::Source::Request, "first look: the caller reads the vertices");
    Check(cache.Look(key, clo, chi) == MeshBoxCache::Source::Waiting, "second look: waiting");
    const float stored[3] = {1.f, 2.f, 3.f}, storedHi[3] = {4.f, 5.f, 6.f};
    cache.Store(key, true, stored, storedHi);
    Check(cache.Look(key, clo, chi) == MeshBoxCache::Source::Have && clo[1] == 2.f && chi[2] == 6.f, "stored: the box");
    auto otherKey = key;
    otherKey.bytes = 128;
    Check(cache.Look(otherKey, clo, chi) == MeshBoxCache::Source::Request, "same shape, other contents: read again");
    cache.Store(otherKey, false, stored, storedHi);
    Check(cache.Look(otherKey, clo, chi) == MeshBoxCache::Source::Invalid, "refused vertices: no box, not asked again");
    auto thirdKey = key;
    thirdKey.desc = 1;
    Check(cache.Look(thirdKey, clo, chi) == MeshBoxCache::Source::Request, "another layout: read again");
    cache.Forget(thirdKey);
    Check(cache.Look(thirdKey, clo, chi) == MeshBoxCache::Source::Request, "a dropped read is asked again");
}

// How much motion a box result is eroded for, and what the table says of an object whose bound changed.
void TestBoxShift() {
    Check(boxes::ShiftForMotion(0.f, 16.f) == boxes::kMinBoxShift, "shift: a still eye asks for the floor");
    Check(boxes::ShiftForMotion(1.f, 16.f) == boxes::kShiftFrames, "shift: a moving eye, for the frames until the result's last use");
    Check(boxes::ShiftForMotion(100.f, 16.f) == 16.f, "shift: never more than fBoxMaxShift");
    Check(boxes::ShiftForMotion(0.f, 0.5f) == 0.5f, "shift: a ceiling below the floor holds too");
    Check(boxes::ShiftForMotion(5.f, 0.f) == 0.f, "shift: fBoxMaxShift=0 means no erosion, as before");
    Check(boxes::ShiftForMotion(std::numeric_limits<float>::quiet_NaN(), 16.f) == boxes::kMinBoxShift, "shift: an eye without a position asks for the floor");
    int objects[2]{};
    const boxes::BoxKey keys[] = {{&objects[0], {1.f, 2.f, 3.f}, 4.f, 0}, {&objects[1], {5.f, 6.f, 7.f}, 8.f, 0}, {nullptr, {}, 0.f, 0}};
    const std::uint32_t visible[] = {0, 1, 0};
    boxes::HiddenTable table;
    table.Build(keys, visible);
    Check(table.Objects() == 2 && table.Count() == 1, "table: two drawn, one failed, an empty slot neither");
    using Lookup = boxes::HiddenTable::Lookup;
    const float same[3] = {1.f, 2.f, 3.f}, other[3] = {1.f, 2.f, 3.5f};
    Check(table.Find(&objects[0], same, 4.f) == Lookup::Hidden && table.Hidden(&objects[0], same, 4.f), "table: failed and unchanged: hidden");
    Check(table.Find(&objects[0], other, 4.f) == Lookup::Changed && !table.Hidden(&objects[0], other, 4.f), "table: failed, its bound changed since: told apart, and not hidden");
    Check(table.Find(&objects[1], same, 8.f) == Lookup::NotHidden, "table: passed: not hidden");
}

void TestStats() {
    SecondHistory history(3);
    for (std::uint64_t i = 0; i < 5; ++i) {
        SecondSample sample;
        sample.second = i;
        sample.frames = 60;
        sample.activeFrames = 58;
        sample.tested = 1000 + i;
        sample.hidden = 100;
        sample.falseCulls = 2;
        sample.gridMs = 0.125;
        sample.testsMs = 0.25;
        sample.readbackMs = 0.0625;
        sample.captureMs = 0.03125;
        sample.gpuMs = 0.5;
        history.Push(sample);
    }
    const auto text = history.Text();
    Check(history.Size() == 3, "history keeps its limit");
    Check(text.find("cull.perSecond.tested=1004\n") != std::string::npos && text.find("cull.perSecond.hidden=100\n") != std::string::npos && text.find("cull.perSecond.falseCulls=2\n") != std::string::npos, "the newest second by name");
    Check(text.find("cull.frameMs.grid=0.125\n") != std::string::npos && text.find("cull.frameMs.tests=0.250\n") != std::string::npos && text.find("cull.frameMs.readback=0.062\n") != std::string::npos, "costs per frame by name");
    const auto newest = text.find("cull.history=4 60 58 1004 100 2 0.125 0.250 0.062 0.031 0.500\n"), older = text.find("cull.history=3 ");
    Check(newest != std::string::npos && older != std::string::npos && newest < older, "per-second lines, newest first");
    Check(text.find("cull.history=1 ") == std::string::npos, "the oldest lines go");
    Check(text.find("cull.history.columns=") != std::string::npos, "the columns are named");
    Check(text.find("cull.frameMs.main=") != std::string::npos && text.find("cull.frameMs.worker=") != std::string::npos && text.find("cull.frameMs.seat=") != std::string::npos, "the costs by who pays are named");
    Check(text.find("cull.frameMs.restMain=") != std::string::npos && text.find("cull.frameMs.restSeat=") != std::string::npos && text.find("cull.perSecond.restFrames=") != std::string::npos, "what a rested frame pays is named");
}

// A culler as another agent would write one: a table lookup by chunk id.
class TableCuller final : public ICuller {
public:
    const char* Name() const noexcept override { return "table"; }
    Needs GetNeeds() const noexcept override {
        Needs needs;
        needs.chunksOnly = true;
        return needs;
    }
    bool BeginFrame(const FrameView& view) override {
        eye = view.eye;
        return true;
    }
    Verdict TestFade(const FadeCandidate& c) noexcept override {
        if (!c.chunk) return Verdict::Untested;
        return c.chunk->index % 2 ? Verdict::Hidden : Verdict::Visible;
    }
    std::array<float, 3> eye{};
};

void TestCullerInterface() {
    TableCuller table;
    ICuller& culler = table;
    Check(culler.GetNeeds().chunksOnly && !culler.GetNeeds().meshes && !culler.GetNeeds().depth, "a table culler asks for chunks only, no depth");
    FrameView view;
    view.eye = {1.f, 2.f, 3.f};
    Check(culler.BeginFrame(view) && table.eye[2] == 3.f, "it sees the frame's camera");
    FadeCandidate candidate;
    Check(culler.TestFade(candidate) == Verdict::Untested, "no chunk id: no opinion");
    const ChunkId hidden{0x100, 3}, shown{0x100, 4};
    candidate.chunk = &hidden;
    Check(culler.TestFade(candidate) == Verdict::Hidden, "a chunk the table hides");
    candidate.chunk = &shown;
    Check(culler.TestFade(candidate) == Verdict::Visible, "a chunk the table shows");
    MeshCandidate mesh;
    Check(culler.TestMesh(mesh) == Verdict::Untested, "the default mesh test has no opinion");
    culler.AfterDepth(view, DepthPass{});
    culler.Reset();
    culler.SkipFrame();
    culler.OnScene(SceneScan{});
    culler.OnCellChanged(0x100);
    Check(!culler.GetNeeds().scene, "a culler that does not ask for the scene gets none");
    FadeFacts facts;
    facts.radius = 10.f;
    facts.owner = Owner::Static;
    Check(!FadeCandidateAllowed(facts, culler.GetNeeds().chunksOnly), "with chunksOnly a reference's root never reaches it");
}

// When the exact audit compares at all.
void TestExactFrames() {
    using Frame = ExactSchedule::Frame;
    ExactSchedule schedule;
    Check(schedule.Take() == Frame::Normal, "exact: an ordinary frame by default");
    schedule.AuditFrameKept();
    Check(schedule.Take() == Frame::Compare, "exact: after an audit frame, the frame to compare");
    Check(schedule.Take() == Frame::Normal, "exact: handed out once: a frame that cannot use it loses it");
    schedule.AuditFrameKept();
    Check(schedule.Take() == Frame::Compare, "exact: a new round");
    schedule.CompareFrameKept();
    Check(schedule.Take() == Frame::Control, "exact: after the frame compared, its control");
    Check(schedule.Take() == Frame::Normal, "exact: and then the culler is back");

    Camera a;
    a.eye = {36864.f, -36864.f, 500.f};
    const auto model = a.Depth();
    constexpr std::uint32_t kW = 1920, kH = 1080;
    constexpr float kAt = 128.f;
    const auto shift = [&](const Camera& b) { return ViewShiftPixels(a.WorldToClip(), b.WorldToClip(), model, kAt, kW, kH); };
    Check(shift(a) < 1e-3f, "shift: the same camera does not move");
    Camera side = a;
    side.eye[1] += 1.f;
    Check(Close(shift(side), 1.0 / 128.0 * (2.0 / 1.4) * 960.0, 0.5), "shift: a unit sideways at 128 units");
    Camera tiny = a;
    tiny.eye[2] += 0.01f;
    Check(Close(shift(tiny), 0.01 / 128.0 * (2.0 / 0.8) * 540.0, 0.01), "shift: a hundredth of a unit up stays under a quarter pixel");
    Camera turned = a;
    const double yaw = 0.001;
    turned.forward[0] = std::cos(yaw);
    turned.forward[1] = std::sin(yaw);
    turned.right[0] = std::sin(yaw);
    turned.right[1] = -std::cos(yaw);
    const float turn = shift(turned);
    Check(turn > 1.f && turn < 3.f, "shift: a milliradian's turn is more than a pixel");
    Camera behind = a;
    behind.forward[0] = -1.0;
    behind.right[1] = 1.0;
    Check(std::isinf(shift(behind)), "shift: a camera that turned around: no comparison");
    Check(std::isinf(ViewShiftPixels(Mat4d{}, a.WorldToClip(), model, kAt, kW, kH)), "shift: a view that cannot be inverted: no comparison");
    Camera wider = a;
    wider.frustum.left = -0.8f;
    wider.frustum.right = 0.8f;
    Check(shift(wider) > 0.25f, "shift: another field of view counts too");
}

void TestSettings() {
    const Settings defaults;
    Check(defaults.cullMode == 0 && !defaults.forcePrevisOff && !defaults.cullAudit && !defaults.cullWithPrevis,
          "the culler is off by default (owner, 20 Nov: an opt-in measuring tool), as are previs forced off, the audit and culling where previs is on");
    Check(defaults.cullGridWidth == 128 && defaults.cullMinYield > 0.0, "gate settings keep their measured defaults");
    auto parsed = ParseSettings("[Cull]\niCullMode=2\nbForcePrevisOff=1\nbAudit=1\niGridWidth=256\nfMinFrameMs=0\n");
    Check(parsed.warnings.empty() && parsed.settings.cullMode == 2 && parsed.settings.forcePrevisOff && parsed.settings.cullAudit && parsed.settings.cullGridWidth == 256 && parsed.settings.cullMinFrameMs == 0.0, "the [Cull] section is read");
    auto bad = ParseSettings("[Cull]\niCullMode=7\n");
    Check(bad.settings.cullMode == 0 && bad.warnings.size() == 1, "a mode out of range keeps the default, with a warning");
    Check(ShippedIni().find("[Cull]") != std::string::npos && ShippedIni().find("iCullMode=0") != std::string::npos && ShippedIni().find("bForcePrevisOff=0") != std::string::npos,
          "the shipped INI holds the section: culler off, previs not forced off");
    Check(defaults.cullVisTableFolder.empty() && ShippedIni().find("sVisTableFolder=") != std::string::npos, "the table folder is empty by default, and in the shipped INI");
    auto tables = ParseSettings("[Cull]\niCullMode=3\nsVisTableFolder=C:\\tables\\final\n");
    Check(tables.warnings.empty() && tables.settings.cullMode == 3 && tables.settings.cullVisTableFolder == "C:\\tables\\final", "mode 3 and its folder are read");
    Check(defaults.cullHiddenRetest == 4 && defaults.cullStillEvery == 4 && defaults.cullMovingEvery == 2 && ShippedIni().find("iStillEvery=4") != std::string::npos, "the cost settings' defaults, and in the shipped INI");
    Check(defaults.cullGridWidth == 128 && defaults.cullMinYield == 0.01 && defaults.cullMinFrameMs == 5.0, "the shipping gates: a 128 x 64 grid, 1% yield, 5 ms");
    Check(!defaults.cullVisShadowCompare && ShippedIni().find("bVisShadowCompare=0") != std::string::npos, "the shadow compare is off by default, and in the shipped INI");
    Check(defaults.cullVisWipedCellsOcclude && ShippedIni().find("bVisWipedCellsOcclude=1") != std::string::npos, "wiped cells count as occluders by default, and in the shipped INI");
    Check(defaults.cullAuditMaxShift == 0.25 && ShippedIni().find("fAuditMaxShift=0.25") != std::string::npos, "the audit's camera limit is a quarter pixel by default, and in the shipped INI");
    auto shift = ParseSettings("[Cull]\nfAuditMaxShift=2\n");
    Check(shift.warnings.empty() && shift.settings.cullAuditMaxShift == 2.0, "the audit's camera limit is read");
    Check(defaults.cullFeedMode == 0 && ShippedIni().find("iFeedMode=0") != std::string::npos, "the previs feed is off by default, and in the shipped INI");
    Check(defaults.cullSeatHook == 1 && ShippedIni().find("iSeatHook=1") != std::string::npos, "the gated seat is the default, and in the shipped INI");
    auto feedMode = ParseSettings("[Cull]\niFeedMode=2\niSeatHook=0\n");
    Check(feedMode.warnings.empty() && feedMode.settings.cullFeedMode == 2 && feedMode.settings.cullSeatHook == 0, "the feed mode and the seat hook are read");
    Check(defaults.cullFeedShadowMinRatio == 0.0 && ShippedIni().find("fFeedShadowMinRatio=0") != std::string::npos, "the sun's size cut is off by default (as the game), and in the shipped INI");
    auto ratio = ParseSettings("[Cull]\nfFeedShadowMinRatio=0.002\n");
    auto badRatio = ParseSettings("[Cull]\nfFeedShadowMinRatio=0.5\n");
    Check(ratio.warnings.empty() && ratio.settings.cullFeedShadowMinRatio == 0.002 && badRatio.warnings.size() == 1 && badRatio.settings.cullFeedShadowMinRatio == 0.0,
          "the size cut is read, and one out of range keeps the default (off)");
    auto seatTwo = ParseSettings("[Cull]\niSeatHook=2\niFeedDynamicOcclusion=1\nsCellPolicyFile=C:\\lab\\policy.txt\n");
    Check(seatTwo.warnings.empty() && seatTwo.settings.cullSeatHook == 2 && seatTwo.settings.cullFeedDynamicOcclusion == 1 && seatTwo.settings.cullCellPolicyFile == "C:\\lab\\policy.txt",
          "iSeatHook=2, the dynamic objects' Hi-Z and the cell policy are read");
    Check(defaults.cullFeedDynamicOcclusion == 0 && defaults.cullCellPolicyFile.empty() && !defaults.cullFeedInteriors,
          "the dynamic objects' Hi-Z is off by default; no cell policy, and interiors keep previs");
    auto badFeed = ParseSettings("[Cull]\niFeedMode=3\n");
    Check(badFeed.settings.cullFeedMode == 0 && badFeed.warnings.size() == 1, "a feed mode out of range keeps the default, with a warning");
    // [SizeCull]: off by default (owner, 21 Nov), with the design's provisional thresholds for when it is switched on.
    Check(defaults.sizeCullMode == 0 && defaults.sizeCullGrassPixels == 8.0 && defaults.sizeCullLodPixels == 4.0 && defaults.sizeCullRestoreRatio == 1.2 && defaults.sizeCullMinDistance == 3000.0,
          "size culling is off by default, with grass 8 px, LOD 4 px, ratio 1.2 and 3000 units");
    const auto shipped = ShippedIni();
    const auto section = shipped.find("[SizeCull]");
    Check(section != std::string::npos && shipped.find("iMode=0", section) != std::string::npos && shipped.find("fGrassPixels=8", section) != std::string::npos &&
              shipped.find("fLodPixels=4", section) != std::string::npos && shipped.find("fRestoreRatio=1.2", section) != std::string::npos &&
              shipped.find("fMinDistance=3000", section) != std::string::npos,
          "the shipped INI holds [SizeCull], iMode=0");
    auto size = ParseSettings("[SizeCull]\niMode=1\nfGrassPixels=12\nfLodPixels=0\nfRestoreRatio=1.5\nfMinDistance=0\n");
    Check(size.warnings.empty() && size.settings.sizeCullMode == 1 && size.settings.sizeCullGrassPixels == 12.0 && size.settings.sizeCullLodPixels == 0.0 &&
              size.settings.sizeCullRestoreRatio == 1.5 && size.settings.sizeCullMinDistance == 0.0,
          "the [SizeCull] section is read");
    auto badSize = ParseSettings("[SizeCull]\niMode=3\nfGrassPixels=64\nfRestoreRatio=0.5\n");
    Check(badSize.warnings.size() == 3 && badSize.settings.sizeCullMode == 0 && badSize.settings.sizeCullGrassPixels == 8.0 && badSize.settings.sizeCullRestoreRatio == 1.2,
          "size values out of range keep their defaults, each with a warning");
    Check(ParseSettings("[Cull]\niMode=1\n").settings.sizeCullMode == 1, "iMode is only [SizeCull]'s (a wrong section is read with a note)");
}

// ---- [SizeCull]: the projected size, the band, the memory, the cleared bytes ----------------------------------------------------------------------
// The silhouette of a sphere seen from `eye` with a pinhole of focal f looking down +z: the contact circle of its tangent cone, projected. Its largest extent
// over 1440 directions is the ellipse's major axis to about 1e-5.
double SilhouetteDiameter(const double c[3], double r, double f, int points = 4096) {
    const double d2 = c[0] * c[0] + c[1] * c[1] + c[2] * c[2], d = std::sqrt(d2);
    const double scale = 1.0 - r * r / d2, rho = r * std::sqrt(d2 - r * r) / d;
    const double n[3] = {c[0] / d, c[1] / d, c[2] / d};
    double u[3] = {-n[1], n[0], 0.0};
    if (std::abs(n[2]) > 0.9) {
        u[0] = 1.0;
        u[1] = 0.0;
        u[2] = -n[0] / n[2];
    }
    const double ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    for (auto& x : u) x /= ul;
    const double v[3] = {n[1] * u[2] - n[2] * u[1], n[2] * u[0] - n[0] * u[2], n[0] * u[1] - n[1] * u[0]};
    std::vector<std::array<double, 2>> image(static_cast<std::size_t>(points));
    for (int i = 0; i < points; ++i) {
        const double t = 2.0 * 3.14159265358979323846 * i / points;
        double p[3];
        for (int k = 0; k < 3; ++k) p[k] = c[k] * scale + rho * (std::cos(t) * u[k] + std::sin(t) * v[k]);
        image[static_cast<std::size_t>(i)] = {f * p[0] / p[2], f * p[1] / p[2]};
    }
    double best = 0.0;
    for (int k = 0; k < 1440; ++k) {
        const double a = 3.14159265358979323846 * k / 1440, dx = std::cos(a), dy = std::sin(a);
        double lo = 1e300, hi = -1e300;
        for (const auto& q : image) {
            const double s = q[0] * dx + q[1] * dy;
            lo = std::min(lo, s);
            hi = std::max(hi, s);
        }
        best = std::max(best, hi - lo);
    }
    return best;
}

void TestSizeCull() {
    using namespace sizecull;
    // The closed form against the silhouette, at the centre of the view and off to the side (the cases of the design's check script, and two more).
    SizeView pinhole;
    pinhole.depthRow[2] = 1.0;
    pinhole.focal = 1000.0;
    pinhole.nearPlane = 1.0;
    const struct {
        double c[3], r;
    } spheres[] = {{{0, 0, 1000}, 50}, {{800, 0, 1000}, 50}, {{900, 500, 1000}, 100}, {{3000, 2000, 4000}, 300}, {{0, 0, 20000}, 30}, {{-1500, 900, 2500}, 400}, {{40, -30, 60000}, 250}};
    bool exact = true, bounded = true;
    for (const auto& s : spheres) {
        const float center[3] = {static_cast<float>(s.c[0]), static_cast<float>(s.c[1]), static_cast<float>(s.c[2])};
        const double closed = ProjectedPixels(pinhole, center, static_cast<float>(s.r));
        const double brute = SilhouetteDiameter(s.c, s.r, pinhole.focal);
        exact = exact && std::abs(closed / brute - 1.0) < 2e-4;
        const double d = std::sqrt(s.c[0] * s.c[0] + s.c[1] * s.c[1] + s.c[2] * s.c[2]);
        bounded = bounded && closed >= 2.0 * pinhole.focal * s.r / d;
    }
    Check(exact, "size: the closed form is the projected silhouette's major axis, at the centre and off to the side");
    Check(bounded, "size: the major axis is never below 2 f r / d (the quick keep's bound)");
    const float crossing[3] = {0.f, 0.f, 40.f};
    Check(ProjectedPixels(pinhole, crossing, 50.f) == 0.0, "size: a sphere reaching the near plane has no size");

    // Through a real view: the engine's camera conventions, the frustum's focal length, pixels at the output resolution.
    Camera camera;
    camera.eye = {12000.f, -3000.f, 800.f};
    const auto clip = camera.WorldToClip();
    // Square pixels: the frustum's aspect is 1.75, so 1890 x 1080.
    SizeView view;
    Check(MakeView(clip, camera.eye, camera.frustum, 1890, 1080, 3000.f, 32.f, view) && Close(view.focal, 1350.0, 1e-3) && Close(view.nearPlane, 15.0, 1e-9),
          "size: the view's focal length is the output height over the frustum's height");
    bool throughView = true;
    const std::array<std::array<double, 4>, 3> cases{{{0.0, 0.0, 9000.0, 60.0}, {0.6, -0.5, 5000.0, 30.0}, {-0.8, 0.7, 20000.0, 120.0}}};
    for (const auto& [x, y, depth, radius] : cases) {
        const auto at = camera.PointAt(x, y, depth);
        const float center[3] = {static_cast<float>(at[0]), static_cast<float>(at[1]), static_cast<float>(at[2])};
        // The same sphere in the camera's own frame (x right, y up, z forward) through a pinhole of the view's focal length.
        double local[3]{};
        for (int k = 0; k < 3; ++k) {
            const double rel = static_cast<double>(center[k]) - camera.eye[static_cast<std::size_t>(k)];
            local[0] += rel * camera.right[k];
            local[1] += rel * camera.up[k];
            local[2] += rel * camera.forward[k];
        }
        const double brute = SilhouetteDiameter(local, radius, view.focal);
        throughView = throughView && std::abs(ProjectedPixels(view, center, static_cast<float>(radius)) / brute - 1.0) < 2e-4;
    }
    Check(throughView, "size: through the engine's camera, pixels at the output resolution");
    SizeView wide;
    Check(MakeView(clip, camera.eye, camera.frustum, 1920, 1080, 3000.f, 32.f, wide) && wide.focal > view.focal, "size: pixels that are not square take the larger axis (more is kept)");
    Frustum ortho = camera.frustum;
    ortho.ortho = true;
    Check(!MakeView(clip, camera.eye, ortho, 1920, 1080, 3000.f, 32.f, wide) && !MakeView(clip, camera.eye, camera.frustum, 1920, 0, 3000.f, 32.f, wide),
          "size: no view for an orthographic camera (the local map) or without an output size");

    // The measure: distance first, then the quick bound, then the near plane, then the size; the quick bound never keeps anything below its size.
    const auto ahead = [&](double depth, double x = 0.0) {
        const auto p = camera.PointAt(x, 0.0, depth);
        return std::array<float, 3>{static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
    };
    Check(MeasureSphere(view, ahead(2000.0).data(), 1.f).what == Measure::Near, "size: nearer than fMinDistance is kept");
    Check(MeasureSphere(view, ahead(5000.0).data(), 500.f).what == Measure::Large, "size: a large sphere leaves at the quick bound");
    const auto distant = MeasureSphere(view, ahead(40000.0).data(), 20.f);
    Check(distant.what == Measure::Sized && Close(distant.pixels, ProjectedPixels(view, ahead(40000.0).data(), 20.f), 1e-3) && distant.pixels < 2.f, "size: a small far sphere is sized (20 units at 40,000: under 2 px)");
    Check(MeasureSphere(view, ahead(5000.0).data(), 0.f).what == Measure::Unprojectable && MeasureSphere(view, ahead(5000.0).data(), std::nanf("")).what == Measure::Unprojectable,
          "size: no bound is kept");
    SizeView close;
    MakeView(clip, camera.eye, camera.frustum, 1890, 1080, 0.f, 0.f, close);
    Check(MeasureSphere(close, ahead(20.0).data(), 10.f).what == Measure::Unprojectable, "size: a sphere at the near plane is kept");
    std::mt19937 random(7);
    std::uniform_real_distribution<double> unit(-1.0, 1.0), depthOf(3000.0, 150000.0), radiusOf(1.0, 600.0);
    bool quickSound = true, sizedSame = true;
    for (int i = 0; i < 20000; ++i) {
        const auto p = camera.PointAt(unit(random) * 1.5, unit(random) * 1.5, depthOf(random));
        const float center[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
        const auto radius = static_cast<float>(radiusOf(random));
        const auto m = MeasureSphere(view, center, radius);
        const double pixels = ProjectedPixels(view, center, radius);
        if (m.what == Measure::Large) quickSound = quickSound && pixels >= 32.0 * (1.0 - 1e-9);
        if (m.what == Measure::Sized) sizedSame = sizedSame && Close(m.pixels, pixels, std::max(1e-4, pixels * 1e-6));
    }
    Check(quickSound, "size: everything the quick bound keeps is at least its size");
    Check(sizedSame, "size: the measured size is the closed form");

    // The decision and its band.
    Check(Decide(3.f, 4.f, 1.2f, false).skip && !Decide(3.f, 4.f, 1.2f, false).held, "size: below the threshold goes");
    Check(!Decide(4.5f, 4.f, 1.2f, false).skip, "size: above it stays");
    Check(Decide(4.5f, 4.f, 1.2f, true).skip && Decide(4.5f, 4.f, 1.2f, true).held, "size: one that went stays out within the band");
    Check(!Decide(4.9f, 4.f, 1.2f, true).skip, "size: and comes back above it");
    Check(!Decide(0.5f, 0.f, 1.2f, true).skip && !Decide(std::nanf(""), 4.f, 1.2f, true).skip, "size: a threshold of 0 never skips, nor does a size that is no number");

    // What is tested.
    ShapeFacts lod;
    lod.lodObjects = true;
    Check(Classify(lod) == Kind::LodShape, "size: object LOD is tested whole");
    ShapeFacts terrain = lod;
    terrain.lodLandscape = true;
    Check(Classify(terrain) == Kind::NotTested, "size: terrain LOD never (a hole in the ground shows)");
    ShapeFacts grass;
    grass.instanced = grass.grass = true;
    Check(Classify(grass) == Kind::GrassGroups, "size: grass is tested group by group");
    ShapeFacts instanced;
    instanced.instanced = true;
    instanced.lodObjects = true;
    Check(Classify(instanced) == Kind::NotTested, "size: other instanced shapes never (precombine instancing, debris)");
    for (auto change : {+[](ShapeFacts& f) { f.ordered = true; }, +[](ShapeFacts& f) { f.skinned = true; }, +[](ShapeFacts& f) { f.excludedShader = true; }}) {
        ShapeFacts a = lod, b = grass;
        change(a);
        change(b);
        Check(Classify(a) == Kind::NotTested && Classify(b) == Kind::NotTested, "size: ordered-group state, skinned and water or sky are never tested");
    }
    // Always draw: the grass manager's shapes all carry it (z2-sizecount), and their groups are what is tested; any other always-draw shape is never tested.
    ShapeFacts drawnLod = lod, drawnGrass = grass, drawnTree = instanced;
    drawnLod.flags = drawnGrass.flags = drawnTree.flags = kNodeAlwaysDraw | 0x1;
    Check(Classify(drawnGrass) == Kind::GrassGroups, "size: grass with the always-draw flag is still tested group by group");
    Check(Classify(drawnLod) == Kind::NotTested && Classify(drawnTree) == Kind::NotTested, "size: other always-draw shapes are never tested");
    Check(Classify(ShapeFacts{}) == Kind::NotTested, "size: plain geometry is never tested");

    // The diagnosis: every fact on its own, so a run whose tested counts stay at 0 names the test no shape passes.
    const auto has = [](std::uint32_t mask, std::initializer_list<Reason> reasons) {
        std::uint32_t want = 0;
        for (const auto r : reasons) want |= Bit(r);
        return mask == want;
    };
    Check(has(Reasons(ShapeFacts{}, false, false), {Reason::Seen, Reason::NoProperty, Reason::Neither}), "size diag: no shader property, nothing of the shader known");
    Check(has(Reasons(lod, true, true), {Reason::Seen, Reason::LodObjects}), "size diag: object LOD");
    Check(has(Reasons(terrain, true, false), {Reason::Seen, Reason::LodObjects, Reason::LodLandscape}), "size diag: terrain LOD carries both flags");
    Check(has(Reasons(grass, true, true), {Reason::Seen, Reason::Instanced}), "size diag: grass: multistream, its shader is grass");
    Check(has(Reasons(drawnGrass, true, true), {Reason::Seen, Reason::Instanced, Reason::AlwaysDraw, Reason::InstancedAlwaysDraw}),
          "size diag: always-draw grass counts in the joint counter too");
    Check(has(Reasons(drawnLod, true, true), {Reason::Seen, Reason::AlwaysDraw, Reason::LodObjects}), "size diag: the joint counter needs a multistream shape");
    ShapeFacts tree;
    tree.instanced = true;
    Check(has(Reasons(tree, true, true), {Reason::Seen, Reason::Instanced, Reason::InstancedNotGrass}),
          "size diag: a multistream shape whose shader is not grass (a distant tree block), and it is no 'neither'");
    ShapeFacts unasked = tree;
    Check(has(Reasons(unasked, true, false), {Reason::Seen, Reason::Instanced}), "size diag: without its class asked for, not-grass is not claimed");
    ShapeFacts odd;
    odd.flags = kNodeAlwaysDraw;
    odd.skinned = odd.ordered = odd.excludedShader = odd.lodObjects = true;
    Check(has(Reasons(odd, true, true), {Reason::Seen, Reason::Ordered, Reason::AlwaysDraw, Reason::Skinned, Reason::ExcludedShader, Reason::LodObjects}),
          "size diag: every fact counted, not only the one that decides");
    Check(has(Reasons(odd, false, true), {Reason::Seen, Reason::Ordered, Reason::NoProperty, Reason::AlwaysDraw, Reason::Skinned, Reason::Neither}),
          "size diag: without a shader property its flags and class count for nothing");
    Check(TypeBin(0) == 0 && TypeBin(10) == 10 && TypeBin(14) == 14 && TypeBin(15) == 15 && TypeBin(200) == 15, "size diag: the type byte's bins");
    bool named = true;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(Reason::Count); ++i) named = named && Name(static_cast<Reason>(i)) != "?";
    Check(named && Name(Reason::InstancedNotGrass) == "instancedNotGrass" && Name(Reason::InstancedAlwaysDraw) == "instancedAlwaysDraw",
          "size diag: every reason has a name");
    FirstSeen<3> seen;
    for (const std::uint64_t v : {5ull, 0ull, 5ull, 7ull, 9ull, 11ull, 7ull}) seen.Note(v);
    const auto values = seen.Values();
    Check(values[0] == 5 && values[1] == 7 && values[2] == 9, "size diag: the first distinct values, zero and repeats left out, a full set keeps them");
    Diagnosis diagnosis;
    diagnosis.frames = 70;
    diagnosis.reasons[static_cast<std::size_t>(Reason::Seen)] = 1234;
    diagnosis.reasons[static_cast<std::size_t>(Reason::NoProperty)] = 1200;
    diagnosis.types[3] = 1100;
    diagnosis.types[TypeBin(255)] = 134;
    diagnosis.shaderBits[34] = 12;
    diagnosis.geometryClasses[0] = std::uint64_t{0x142E00000} << 8 | 3;
    diagnosis.shaderClasses[0] = 0x142F00010;
    diagnosis.multiStreamRttis[0] = 0x146722D90;
    diagnosis.grassRtti = 0x146722D90;
    const auto text = DiagnosisText(diagnosis, 0x140000000);
    const auto contains = [&](std::string_view part) { return text.find(part) != std::string::npos; };
    Check(contains("over 70 sampled frames") && contains("seen 1234") && contains("noProperty 1200") && contains("lodObjects 0") && contains("type byte 3:1100 >=15:134") &&
              contains("shader flag bits 34:12;") && contains("+2E00000/type 3") && contains("shader classes +2F00010;") && contains("multistream shader RTTIs +6722D90;") &&
              contains("grass RTTI +6722D90"),
          "size diag: the log line: counts, type bins and flag bits that occur, classes as offsets from the image base: " + text);
    Check(DiagnosisText(Diagnosis{}, 0x140000000).find("type byte none; shader flag bits none") != std::string::npos &&
              DiagnosisText(Diagnosis{}, 0x140000000).find("grass RTTI unmapped") != std::string::npos,
          "size diag: an empty diagnosis says so");

    // The memory: an object that went in frame 10 counts as gone in 10 and 11, not in 12; a full table remembers nothing more, and frees itself a frame later.
    SkipMemory memory;
    int a = 0, b = 0;
    Check(memory.Remember(&a, 10) && memory.Skipped(&a, 10) && memory.Skipped(&a, 11) && !memory.Skipped(&a, 12) && !memory.Skipped(&b, 11), "size: the memory holds for the frame after");
    Check(memory.Remember(&a, 11) && memory.Skipped(&a, 12), "size: remembered again, it holds on");
    std::vector<std::uintptr_t> objects(100000);
    for (std::size_t i = 0; i < objects.size(); ++i) objects[i] = 0x10000000u + i * 0x40u;
    std::size_t kept = 0;
    for (const auto o : objects)
        if (memory.Remember(reinterpret_cast<const void*>(o), 20)) ++kept;
    std::size_t readBack = 0;
    for (const auto o : objects) readBack += memory.Skipped(reinterpret_cast<const void*>(o), 21) ? 1 : 0;
    Check(kept <= (std::size_t(1) << SkipMemory::kSlotsLog2) && kept > 20000 && kept < objects.size() && readBack == kept,
          "size: a full table refuses the rest and never loses an object it took");
    std::size_t later = 0;
    for (std::size_t i = 0; i < 100; ++i) later += memory.Remember(reinterpret_cast<const void*>(objects[objects.size() - 1 - i]), 22) ? 1 : 0;
    Check(later == 100 && !memory.Skipped(reinterpret_cast<const void*>(objects[0]), 22), "size: entries older than the frame before are free again");
    memory.Clear();
    Check(!memory.Skipped(&a, 12), "size: cleared");

    // The cleared bytes: set back to what they held, a full list clears nothing more, a byte already clear is left alone, from many threads at once.
    std::vector<std::uint8_t> bytes(64, 1);
    bytes[5] = 0;
    bytes[6] = 7;
    ClearList list(16);
    Check(list.Clear(&bytes[1]) == ClearList::Result::Cleared && bytes[1] == 0 && list.Clear(&bytes[5]) == ClearList::Result::AlreadyClear &&
              list.Clear(&bytes[1]) == ClearList::Result::AlreadyClear && list.Clear(&bytes[6]) == ClearList::Result::Cleared && list.Size() == 2,
          "size: bytes are cleared once each");
    for (int i = 10; i < 30; ++i) list.Clear(&bytes[static_cast<std::size_t>(i)]);
    Check(list.Size() == 16 && bytes[23] == 0 && bytes[24] == 1 && bytes[29] == 1, "size: a full list clears nothing more");
    Check(list.Restore() == 16 && bytes[1] == 1 && bytes[6] == 7 && bytes[5] == 0 && bytes[23] == 1 && list.Size() == 0, "size: every byte goes back to what it held");
    std::vector<std::uint8_t> many(40000, 1);
    ClearList big;
    std::vector<std::thread> threads;
    std::atomic<std::uint32_t> full{0};
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            for (std::size_t i = static_cast<std::size_t>(t); i < many.size(); i += 4)
                if (big.Clear(&many[i]) == ClearList::Result::Full) full.fetch_add(1);
        });
    for (auto& thread : threads) thread.join();
    const auto cleared = std::count(many.begin(), many.end(), std::uint8_t{0});
    Check(static_cast<std::uint32_t>(cleared) == big.Capacity() && full.load() == many.size() - big.Capacity(), "size: four threads fill the list to its capacity and no further");
    Check(big.Restore() == big.Capacity() && std::count(many.begin(), many.end(), std::uint8_t{1}) == static_cast<std::ptrdiff_t>(many.size()), "size: and all of it goes back");
}

// ---- iCullMode 3 on real tables --------------------------------------------------------------------------------------------------------------
// The tables come from build\vistables\sweep (read only). Everything a test breaks is a copy in a scratch folder under %TEMP%.
namespace fs = std::filesystem;

using Snapshot = std::array<std::uint64_t, static_cast<std::size_t>(Counter::Count)>;
Snapshot TakeSnapshot() {
    Snapshot snapshot{};
    for (std::size_t i = 0; i < snapshot.size(); ++i) snapshot[i] = Stats().Get(static_cast<Counter>(i));
    return snapshot;
}
std::uint64_t Since(const Snapshot& snapshot, Counter counter) { return Stats().Get(counter) - snapshot[static_cast<std::size_t>(counter)]; }

fs::path BuildFolder() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return fs::path(path).parent_path().parent_path().parent_path();  // build\runtime-cull\Release\<exe>
}

struct RealSlot {
    std::int32_t index{-1};
    std::array<float, 3> eye{};
    std::uint32_t hidden{0};
};

struct FakeScene {
    std::vector<SceneCell> cells;
    std::vector<Bound> chunks;
    void Add(std::uint32_t cell, std::span<const Bound> bounds, bool registered = true) {
        cells.push_back(SceneCell{cell, registered, static_cast<std::uint32_t>(chunks.size()), registered ? static_cast<std::uint32_t>(bounds.size()) : 0u});
        if (registered) chunks.insert(chunks.end(), bounds.begin(), bounds.end());
    }
    // Attached, with no combined art at all: a wiped cell.
    void AddWiped(std::uint32_t cell, bool refsLoaded) {
        SceneCell row{cell, false, static_cast<std::uint32_t>(chunks.size()), 0u};
        row.noCombinedArt = true;
        row.refsLoaded = refsLoaded;
        cells.push_back(row);
    }
    SceneScan View() const { return SceneScan{cells, chunks}; }
};

// One real table with what it covers, as the bake left it.
struct Fixture {
    fs::path folder;
    std::uint32_t cell{0};
    std::unique_ptr<VisFiles> files;
    std::vector<vis::NeighborRow> rows;
    std::map<std::uint32_t, std::vector<Bound>> bounds;
    std::vector<RealSlot> slots;
    RealSlot best;  // hides the most
    std::size_t withoutTable{0};
    bool manifestsAgree{true}, bitsInOrder{true};

    const vis::TableView& View() const { return files->table; }
    FakeScene Scene(std::uint32_t without = 0) const {
        FakeScene scene;
        for (const auto& row : rows)
            if (row.cell != without) scene.Add(row.cell, bounds.at(row.cell));
        return scene;
    }
    VisTableCuller::Options Options() const {
        VisTableCuller::Options options;
        options.folder = folder;
        options.loadOrderHash = View().Header().loadOrderHash;
        return options;
    }
};

bool LoadFixture(Fixture& f, const fs::path& folder) {
    f.folder = folder;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(folder, error)) {
        if (entry.path().extension() == L".fvis") {
            f.cell = static_cast<std::uint32_t>(std::stoul(entry.path().stem().string(), nullptr, 16));
            break;
        }
    }
    if (!f.cell) return false;
    f.files = LoadVisFiles(folder, f.cell);
    if (f.files->tableRefused) return false;
    const auto& view = f.View();
    std::uint32_t nextBit = 0;
    for (std::uint32_t i = 0; i < view.NeighborCount(); ++i) {
        const auto& row = view.Neighbor(i);
        f.rows.push_back(row);
        f.bitsInOrder = f.bitsInOrder && row.firstBit == nextBit;
        nextBit += row.chunks;
        if (!fs::exists(folder / std::format("{:08X}.fvis", row.cell), error)) ++f.withoutTable;
        auto covered = LoadVisFiles(folder, row.cell);
        auto& bounds = f.bounds[row.cell];
        if (covered->manifestRefused) {
            f.manifestsAgree = false;
            continue;
        }
        const auto& header = covered->manifest.Header();
        f.manifestsAgree = f.manifestsAgree && header.cell == row.cell && header.chunkListHash == row.chunkListHash && header.chunkCount == row.chunks;
        for (std::uint32_t c = 0; c < header.chunkCount; ++c) {
            const auto& chunk = covered->manifest.Chunk(c);
            bounds.push_back(Bound{{chunk.x, chunk.y, chunk.z}, chunk.r});
        }
    }
    f.bitsInOrder = f.bitsInOrder && nextBit == view.Header().bits;

    // Every slot: a position it answers for, and what it hides, from the file's own rows.
    const auto& h = view.Header();
    const auto* base = reinterpret_cast<const unsigned char*>(f.files->tableBytes.data());
    const auto* columns = reinterpret_cast<const vis::ColumnRow*>(base + h.columnOffset);
    const auto* slotRows = reinterpret_cast<const vis::SlotRow*>(base + h.slotOffset);
    std::vector<std::uint64_t> words(view.SetWords());
    for (std::uint32_t y = 0; y < h.columnsY; ++y) {
        for (std::uint32_t x = 0; x < h.columnsX; ++x) {
            const auto& column = columns[y * h.columnsX + x];
            for (std::uint32_t i = 0; i < column.slotCount; ++i) {
                const auto index = static_cast<std::int32_t>(column.firstSlot + i);
                const auto& slot = slotRows[index];
                const float low = std::max(slot.zLow, static_cast<float>(slot.iz) * h.sizeZ), high = std::min(slot.zHigh, static_cast<float>(slot.iz + 1) * h.sizeZ);
                if (!(low < high)) continue;
                RealSlot real;
                real.index = index;
                real.eye = {h.originX + (static_cast<float>(x) + 0.5f) * h.sizeXY, h.originY + (static_cast<float>(y) + 0.5f) * h.sizeXY, (low + high) * 0.5f};
                view.DecodeSlot(index, words.data());
                for (const auto word : words) real.hidden += static_cast<std::uint32_t>(std::popcount(word));
                f.slots.push_back(real);
                if (real.hidden > f.best.hidden) f.best = real;
            }
        }
    }
    return true;
}

// The worker finishes, then a scene takes over what it read. `scans`: further looks at the same scene.
void Settle(VisTableCuller& culler, const FakeScene& scene, int scans = 1) {
    culler.OnScene(scene.View());
    for (int i = 0; i < 10000 && culler.Busy(); ++i) Sleep(1);
    culler.OnScene(scene.View());
    for (int i = 0; i < scans; ++i) culler.OnScene(scene.View());
}

FrameView FrameAt(const std::array<float, 3>& eye) {
    FrameView frame;
    frame.eye = eye;
    return frame;
}

Verdict Ask(VisTableCuller& culler, std::uint32_t cell, std::uint32_t index, const Bound& bound) {
    const ChunkId id{cell, index};
    FadeCandidate candidate;
    candidate.bound = bound;
    candidate.chunk = &id;
    return culler.TestFade(candidate);
}

// Every chunk of the table asked; how many answers differ from the reader's own decode of this slot (nullptr: expects no opinion at all).
std::uint32_t WrongAnswers(VisTableCuller& culler, const Fixture& f, const std::uint64_t* words, std::uint32_t skipCell = 0) {
    std::uint32_t wrong = 0;
    for (const auto& row : f.rows) {
        const auto& bounds = f.bounds.at(row.cell);
        for (std::uint32_t i = 0; i < row.chunks; ++i) {
            const auto want = !words || row.cell == skipCell ? Verdict::Untested : vis::IsHidden(words, row.firstBit + i) ? Verdict::Hidden : Verdict::Visible;
            if (Ask(culler, row.cell, i, bounds[i]) != want) ++wrong;
        }
    }
    return wrong;
}

std::vector<std::uint64_t> Decoded(const Fixture& f, std::int32_t slot) {
    std::vector<std::uint64_t> words(f.View().SetWords());
    f.View().DecodeSlot(slot, words.data());
    return words;
}

void TestVisAnswers(const Fixture& f) {
    const auto& view = f.View();
    const auto rows = f.rows.size();
    Check(view.Header().cell == f.cell && view.Header().version == vis::kFormatVersion && view.Header().bits > 0 && rows > 0, "a real table opens, hash and rows checked");
    Check(rows > 0 && f.rows[0].cell == f.cell, "its own cell comes first in its rows");
    Check(f.manifestsAgree, "every covered cell's manifest belongs to the table");
    Check(f.bitsInOrder, "the rows' bits follow each other and add up to the table's");
    Check(f.best.hidden > 0, "the real table hides something somewhere");

    bool found = !f.slots.empty();
    for (const auto& slot : f.slots) found = found && view.FindSlot(slot.eye[0], slot.eye[1], slot.eye[2]) == slot.index;
    Check(found, "every slot is found from a position inside it");

    const auto start = TakeSnapshot();
    VisTableCuller culler(f.Options());
    const auto needs = culler.GetNeeds();
    Check(needs.chunksOnly && needs.scene && !needs.meshes && !needs.depth && needs.visibleRetest == 0, "the culler asks for chunks and the scene, no meshes and no depth");
    Check(!culler.BeginFrame(FrameAt(f.best.eye)), "no answer before the first scene");
    Check(!culler.Covers(f.best.eye), "nothing covered before the first scene");
    Settle(culler, f.Scene());
    Check(culler.Covers(f.best.eye) && !culler.Covers({f.best.eye[0], f.best.eye[1], 1.0e7f}), "a live table covers a camera in one of its view cells, and nowhere else");
    Check(culler.LiveTables() == 1, "with all its cells attached and matching the table answers");
    Check(Since(start, Counter::CullVisTablesLoaded) == rows - f.withoutTable, "counted: tables read");
    Check(Since(start, Counter::CullVisManifestsLoaded) == rows, "counted: manifests read");
    Check(Since(start, Counter::CullVisCellsWithoutTable) == f.withoutTable, "counted: covered cells without a table of their own, once each");
    Check(Since(start, Counter::CullVisCellsVerified) == rows && Since(start, Counter::CullVisTablesLive) == 1, "counted: cells checked, the table live");
    Check(Since(start, Counter::CullVisRefusedBound) == 0 && Since(start, Counter::CullVisRefusedChunkCount) == 0 && Since(start, Counter::CullVisRefusedOccluderCell) == 0, "nothing else refused");
    culler.OnScene(f.Scene().View());
    Check(Since(start, Counter::CullVisCellsWithoutTable) == f.withoutTable, "another scene counts nothing again");

    // The answers against the reader's own decode, chunk by chunk.
    const auto bestWords = Decoded(f, f.best.index);
    Check(culler.BeginFrame(FrameAt(f.best.eye)), "a camera in a slot gets an answer");
    Check(WrongAnswers(culler, f, bestWords.data()) == 0, "every chunk is answered as the table says");
    culler.FlushCounts();
    Check(Since(start, Counter::CullVisLookups) == view.Header().bits, "counted: lookups");
    Check(Since(start, Counter::CullVisChunksHidden) == f.best.hidden, "counted: chunks hidden");
    Check(Since(start, Counter::CullVisFramesAnswered) == 1, "counted: a frame with an answer");

    // What has no answer draws.
    FadeCandidate none;
    Check(culler.TestFade(none) == Verdict::Untested, "no chunk id: no opinion");
    const Bound anywhere{{0.f, 0.f, 0.f}, 10.f};
    Check(Ask(culler, f.cell ^ 0x01000000u, 0, anywhere) == Verdict::Untested, "the form id is compared whole: another high byte is another cell");
    Check(Ask(culler, 0x00ABCDEFu, 0, anywhere) == Verdict::Untested, "a cell the table does not cover: no opinion");
    Check(Ask(culler, f.rows[0].cell, f.rows[0].chunks, anywhere) == Verdict::Untested, "an index past what the table knows: no opinion");

    // A hidden chunk whose live bound is not the manifest's stays.
    std::uint32_t hiddenRow = 0, hiddenChunk = 0;
    bool haveHidden = false;
    for (std::uint32_t r = 0; r < f.rows.size() && !haveHidden; ++r) {
        for (std::uint32_t i = 0; i < f.rows[r].chunks && !haveHidden; ++i) {
            if (vis::IsHidden(bestWords.data(), f.rows[r].firstBit + i)) {
                hiddenRow = r;
                hiddenChunk = i;
                haveHidden = true;
            }
        }
    }
    Check(haveHidden, "a hidden chunk to try");
    if (haveHidden) {
        const auto cell = f.rows[hiddenRow].cell;
        const auto right = f.bounds.at(cell)[hiddenChunk];
        const auto kept = TakeSnapshot();
        auto moved = right;
        moved.center[0] += 2.f * right.radius + 1000.f;
        Check(Ask(culler, cell, hiddenChunk, moved) == Verdict::Visible, "hidden by the table, but elsewhere in the game: it stays");
        auto larger = right;
        larger.radius = right.radius * 4.f + 1000.f;
        Check(Ask(culler, cell, hiddenChunk, larger) == Verdict::Visible, "hidden by the table, but another size in the game: it stays");
        auto nudged = right;
        nudged.center[2] += 1.f;
        Check(Ask(culler, cell, hiddenChunk, nudged) == Verdict::Hidden, "within the manifest's tolerance it goes");
        culler.FlushCounts();
        Check(Since(kept, Counter::CullVisBoundKept) == 2, "counted: kept for its bound");
    }

    // The camera, against what the file says.
    const auto noView = TakeSnapshot();
    const auto& h = view.Header();
    Check(!culler.BeginFrame(FrameAt({h.originX - 1000.f, h.originY - 1000.f, f.best.eye[2]})), "a camera outside the table's area: no answer");
    Check(WrongAnswers(culler, f, nullptr) == 0, "and no opinion on any chunk");
    Check(Since(noView, Counter::CullVisFramesNoTable) == 1, "counted: a frame without a table for the camera");
    const float notANumber = std::numeric_limits<float>::quiet_NaN();
    Check(!culler.BeginFrame(FrameAt({notANumber, notANumber, notANumber})), "a camera without a position: no answer");
    Check(!culler.BeginFrame(FrameAt({f.best.eye[0], f.best.eye[1], 1.0e7f})), "a camera far above the slots: no answer");
    bool triedRange = false, rangeHolds = true;
    {
        const auto* base = reinterpret_cast<const unsigned char*>(f.files->tableBytes.data());
        const auto* slotRows = reinterpret_cast<const vis::SlotRow*>(base + h.slotOffset);
        for (const auto& slot : f.slots) {
            const auto& row = slotRows[slot.index];
            const float above = row.zHigh + 1.f, below = row.zLow - 1.f;
            // Still in the slot's layer, outside the heights the bake sampled.
            if (std::floor(above / h.sizeZ) == static_cast<float>(row.iz)) {
                triedRange = true;
                rangeHolds = rangeHolds && view.FindSlot(slot.eye[0], slot.eye[1], above) < 0;
            }
            if (std::floor(below / h.sizeZ) == static_cast<float>(row.iz)) {
                triedRange = true;
                rangeHolds = rangeHolds && view.FindSlot(slot.eye[0], slot.eye[1], below) < 0;
            }
        }
    }
    if (triedRange) Check(rangeHolds, "the slot's height range is enforced: above or below it in the same layer there is no answer");
    else std::printf("NOTE: no slot of this table has room for a height range test\n");

    // Back in, and in another slot: decoded afresh.
    Check(culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data()) == 0, "back in the slot, the same answers");
    std::uint32_t slotsWrong = 0, slotsTried = 0;
    for (std::size_t i = 0; i < f.slots.size(); i += std::max<std::size_t>(1, f.slots.size() / 32)) {
        const auto words = Decoded(f, f.slots[i].index);
        ++slotsTried;
        if (!culler.BeginFrame(FrameAt(f.slots[i].eye)) || WrongAnswers(culler, f, words.data()) != 0) ++slotsWrong;
    }
    Check(slotsTried > 0 && slotsWrong == 0, "slot after slot, every chunk as the table says");

    culler.BeginFrame(FrameAt(f.best.eye));
    culler.SkipFrame();
    Check(WrongAnswers(culler, f, nullptr) == 0, "a frame the culler sits out has no opinion");

    // Many culling threads at once, read only.
    culler.BeginFrame(FrameAt(f.best.eye));
    culler.FlushCounts();
    const auto threaded = TakeSnapshot();
    std::atomic<std::uint64_t> hiddenSeen{0}, wrong{0};
    constexpr std::uint32_t kThreads = 4, kPasses = 25;
    std::vector<std::thread> threads;
    for (std::uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (std::uint32_t pass = 0; pass < kPasses; ++pass) {
                for (const auto& row : f.rows) {
                    const auto& bounds = f.bounds.at(row.cell);
                    for (std::uint32_t i = 0; i < row.chunks; ++i) {
                        const auto verdict = Ask(culler, row.cell, i, bounds[i]);
                        const bool hidden = vis::IsHidden(bestWords.data(), row.firstBit + i);
                        if (verdict != (hidden ? Verdict::Hidden : Verdict::Visible)) wrong.fetch_add(1, std::memory_order_relaxed);
                        if (verdict == Verdict::Hidden) hiddenSeen.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    culler.FlushCounts();
    Check(wrong.load() == 0 && hiddenSeen.load() == std::uint64_t{f.best.hidden} * kThreads * kPasses, "four threads at once get the same answers");
    Check(Since(threaded, Counter::CullVisChunksHidden) == std::uint64_t{f.best.hidden} * kThreads * kPasses, "and the per-thread counts add up");

    // fNearExempt.
    {
        auto options = f.Options();
        options.nearExempt = 1.0e7f;
        const auto nearStart = TakeSnapshot();
        VisTableCuller wide(std::move(options));
        Settle(wide, f.Scene());
        Check(wide.BeginFrame(FrameAt(f.best.eye)), "the near rule does not stop the table");
        std::uint32_t hiddenAnyway = 0;
        for (const auto& row : f.rows) {
            const auto& bounds = f.bounds.at(row.cell);
            for (std::uint32_t i = 0; i < row.chunks; ++i) hiddenAnyway += Ask(wide, row.cell, i, bounds[i]) == Verdict::Hidden;
        }
        wide.FlushCounts();
        Check(hiddenAnyway == 0, "nothing within the near distance is hidden");
        Check(Since(nearStart, Counter::CullVisNearKept) == f.best.hidden, "counted: kept for being near");
    }
}

// The cells as the game attaches them: a table answers only while every cell it counts on is there and checked.
void TestVisAttach(const Fixture& f) {
    const auto lastCell = f.rows.back().cell;
    const auto& lastBounds = f.bounds.at(lastCell);
    const auto bestWords = Decoded(f, f.best.index);
    // Well outside the same-chunk rule, for any radius.
    const auto movedAway = [](std::vector<Bound> bounds) {
        for (auto& bound : bounds) bound.center[0] += 2.f * bound.radius + 1000.f;
        return bounds;
    };
    {
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        Settle(culler, f.Scene(lastCell));
        Check(culler.LiveTables() == 0, "a covered cell with occluders not attached yet: the table waits");
        Check(!culler.BeginFrame(FrameAt(f.best.eye)), "and nothing is hidden");
        Check(WrongAnswers(culler, f, nullptr) == 0, "not one chunk");
        Check(Since(start, Counter::CullVisFramesWaiting) == 1, "counted: a frame waiting for cells");
        FakeScene unregistered = f.Scene(lastCell);
        unregistered.Add(lastCell, lastBounds, false);
        Settle(culler, unregistered);
        Check(culler.LiveTables() == 0, "attached, but its chunks not complete: still waiting");
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data()) == 0, "complete: the table answers");
        {
            // The shadow compare on the real table: its answer through TestFade, as the engine side does it. Previs shows nothing here, so all it hides is "both hide".
            ShadowCompare compare(false, 1);
            const std::array<float, 3> eye = f.best.eye;
            compare.Begin({}, {}, eye);
            for (const auto& row : f.rows) {
                const auto& bounds = f.bounds.at(row.cell);
                for (std::uint32_t i = 0; i < row.chunks; ++i) {
                    const ShadowChunk chunk{PrevisIdOfChunk(0, 0, false, i), ChunkId{row.cell, i}, bounds[i]};
                    FadeCandidate candidate;
                    candidate.bound = chunk.bound;
                    candidate.chunk = &chunk.id;
                    compare.Chunk(chunk, culler.TestFade(candidate), true);
                }
            }
            compare.End(true);
            Check(compare.Total().main.all[ShadowCompare::kBothHide] == f.best.hidden && compare.Total().main.all[ShadowCompare::kPrevisOnly] == f.View().Header().bits - f.best.hidden, "compare: on a real table the groups add up to what the table says");
        }
        Check(Since(start, Counter::CullVisRefusedBound) == 0 && Since(start, Counter::CullVisRefusedChunkCount) == 0, "waiting refuses nothing");
        culler.OnScene(f.Scene(lastCell).View());
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, nullptr) == 0, "the cell detaches: the table stops");
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)), "it attaches again, is read and checked again: the table answers");
    }
    {
        // Bounds that have not settled yet.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        auto noBounds = lastBounds;
        for (auto& bound : noBounds) bound = Bound{};
        FakeScene unsettled = f.Scene(lastCell);
        unsettled.Add(lastCell, noBounds);
        Settle(culler, unsettled, VisTableCuller::kBoundTries + 2);
        Check(culler.LiveTables() == 0 && Since(start, Counter::CullVisRefusedBound) == 0, "chunks without a world bound yet: it waits, and refuses nothing");
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1, "and answers once they have one");
    }
    {
        // A wrong bound right after the attach gets another look; it may settle.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        const auto wrong = movedAway(lastBounds);
        FakeScene moved = f.Scene(lastCell);
        moved.Add(lastCell, wrong);
        culler.OnScene(moved.View());
        for (int i = 0; i < 10000 && culler.Busy(); ++i) Sleep(1);
        culler.OnScene(moved.View());
        Check(culler.LiveTables() == 0, "wrong bounds on the first look: no answer");
        culler.OnScene(f.Scene().View());
        Check(culler.LiveTables() == 1 && Since(start, Counter::CullVisRefusedBound) == 0, "it settled on the next look: nothing refused");
    }
    {
        // It does not settle.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        const auto wrong = movedAway(lastBounds);
        FakeScene moved = f.Scene(lastCell);
        moved.Add(lastCell, wrong);
        Settle(culler, moved, VisTableCuller::kBoundTries + 1);
        Check(Since(start, Counter::CullVisRefusedBound) == 1, "its chunks elsewhere, look after look: the cell is refused, once");
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, nullptr) == 0, "and every table counting on it hides nothing");
        Check(Since(start, Counter::CullVisRefusedOccluderCell) == (f.rows.back().flags & 1u ? 1u : 0u), "counted: the table it turned off");
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 0 && Since(start, Counter::CullVisRefusedBound) == 1, "right again later: refused for the session, and not counted twice");
        culler.OnScene(f.Scene(lastCell).View());
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 0 && Since(start, Counter::CullVisRefusedBound) == 1, "over a detach and a new attach as well");
        culler.Reset();
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 0, "and over a load");
    }
    {
        // Within the tolerance.
        VisTableCuller culler(f.Options());
        auto nudged = lastBounds;
        nudged[0].center[0] += 1.f;
        nudged[0].radius -= 1.f;
        FakeScene noisy = f.Scene(lastCell);
        noisy.Add(lastCell, nudged);
        Settle(culler, noisy);
        Check(culler.LiveTables() == 1, "a unit off is float noise: the table answers");
    }
    {
        // Verified, then the art changes: no second look.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1, "a verified table");
        const auto wrong = movedAway(lastBounds);
        FakeScene moved = f.Scene(lastCell);
        moved.Add(lastCell, wrong);
        culler.OnScene(moved.View());
        Check(culler.LiveTables() == 0 && Since(start, Counter::CullVisRefusedBound) == 1, "its chunks move later: refused at the next scan");
    }
    {
        // The wrong number of chunks: an index would name another chunk.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        std::vector<Bound> fewer(lastBounds.begin(), lastBounds.end() - 1);
        FakeScene short_ = f.Scene(lastCell);
        short_.Add(lastCell, fewer);
        Settle(culler, short_, VisTableCuller::kBoundTries + 1);
        Check(Since(start, Counter::CullVisRefusedChunkCount) == 1 && culler.LiveTables() == 0, "one chunk fewer than the manifest: refused");
    }
    {
        // One odd chunk among many: the cell stands.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        auto oneOff = lastBounds;
        oneOff[0].center[0] += 2.f * oneOff[0].radius + 1000.f;
        FakeScene odd = f.Scene(lastCell);
        odd.Add(lastCell, oneOff);
        Settle(culler, odd, VisTableCuller::kBoundTries + 1);
        Check(culler.LiveTables() == 1 && Since(start, Counter::CullVisRefusedBound) == 0 && Since(start, Counter::CullVisChunksOutsideRule) == 1, "one chunk outside the rule: the cell stands, and it is counted");
    }
    {
        // The index one off, in the cell with the most chunks: what the rule is there to catch.
        std::uint32_t largest = f.rows.front().cell;
        for (const auto& row : f.rows)
            if (row.chunks > f.bounds.at(largest).size()) largest = row.cell;
        auto shifted = f.bounds.at(largest);
        std::rotate(shifted.begin(), shifted.begin() + 1, shifted.end());
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        FakeScene off = f.Scene(largest);
        off.Add(largest, shifted);
        Settle(culler, off, VisTableCuller::kBoundTries + 1);
        Check(Since(start, Counter::CullVisRefusedBound) == 1 && culler.LiveTables() == 0, "every chunk's index one off: the cell is refused");
    }
    {
        // A wiped cell: the bake's chunks do not exist, its references stand in.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        FakeScene wiped = f.Scene(lastCell);
        wiped.AddWiped(lastCell, true);
        Settle(culler, wiped);
        Check(culler.LiveTables() == 1 && Since(start, Counter::CullVisCellsWiped) == 1, "a wiped covered cell with its references loaded: the table answers");
        Check(Since(start, Counter::CullVisRefusedChunkCount) == 0 && Since(start, Counter::CullVisRefusedOccluderCell) == 0, "and nothing is refused");
        Check(culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data(), lastCell) == 0, "no opinion on that cell's chunks, the others answered as the table says");
        culler.OnScene(wiped.View());
        Check(Since(start, Counter::CullVisCellsWiped) == 1, "counted once");
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data()) == 0, "its art comes after all: checked, and answered for as usual");
    }
    {
        VisTableCuller culler(f.Options());
        FakeScene wiped = f.Scene(lastCell);
        wiped.AddWiped(lastCell, false);
        Settle(culler, wiped);
        Check(culler.LiveTables() == 0, "wiped, its references not reported loaded: the table waits");
        for (std::uint32_t i = 0; i < VisTableCuller::kWipedScans; ++i) culler.OnScene(wiped.View());
        Check(culler.LiveTables() == 1, "and answers once the wait is over");
    }
    {
        auto options = f.Options();
        options.wipedCellsOcclude = false;
        VisTableCuller culler(std::move(options));
        FakeScene wiped = f.Scene(lastCell);
        wiped.AddWiped(lastCell, true);
        Settle(culler, wiped, VisTableCuller::kWipedScans + 1);
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)), "with bVisWipedCellsOcclude=0 such a table never answers");
    }
    {
        // A script moved a precombined reference.
        const auto start = TakeSnapshot();
        VisTableCuller culler(f.Options());
        Settle(culler, f.Scene());
        Check(culler.BeginFrame(FrameAt(f.best.eye)), "a table answering");
        culler.OnCellChanged(lastCell);
        Check(WrongAnswers(culler, f, nullptr) == 0, "a reference in a covered cell changes: at once no opinion");
        culler.OnScene(f.Scene().View());
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)), "and the table is off");
        Check(Since(start, Counter::CullVisRefusedChanged) == 1, "counted: changed");
        culler.OnCellChanged(0x00ABCDEFu);
        culler.OnCellChanged(0x00ABCDEFu);
        Check(Since(start, Counter::CullVisRefusedChanged) == 2, "a cell not attached counts once as well");
    }
    {
        // A load.
        VisTableCuller culler(f.Options());
        Settle(culler, f.Scene());
        Check(culler.BeginFrame(FrameAt(f.best.eye)), "a table answering before a load");
        culler.Reset();
        Check(culler.LiveTables() == 0 && WrongAnswers(culler, f, nullptr) == 0 && !culler.BeginFrame(FrameAt(f.best.eye)), "at load start everything is forgotten");
        culler.OnScene(f.Scene().View());
        culler.Reset();  // what the worker is reading now belongs to the last session
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data()) == 0, "after a load the cells are read again and it answers");
    }
}

std::vector<unsigned char> ReadBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<unsigned char>(std::istreambuf_iterator<char>(file), {});
}
void WriteBytes(const fs::path& path, const std::vector<unsigned char>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}
// A real table with one row changed, and its hash made right again: what a real bake with that row would look like.
void PatchRow(const fs::path& path, std::size_t row, void (*change)(vis::NeighborRow&)) {
    auto bytes = ReadBytes(path);
    vis::TableHeader header;
    std::memcpy(&header, bytes.data(), sizeof header);
    vis::NeighborRow neighbor;
    const std::size_t at = header.neighborOffset + row * sizeof neighbor;
    std::memcpy(&neighbor, bytes.data() + at, sizeof neighbor);
    change(neighbor);
    std::memcpy(bytes.data() + at, &neighbor, sizeof neighbor);
    header.bodyHash = vis::Fnv1a64(bytes.data() + sizeof header, bytes.size() - sizeof header);
    std::memcpy(bytes.data(), &header, sizeof header);
    WriteBytes(path, bytes);
}

void TestVisBrokenFiles(const Fixture& f, const fs::path& scratch) {
    const auto table = std::format("{:08X}.fvis", f.cell);
    const auto lastCell = f.rows.back().cell;
    const auto lastManifest = std::format("{:08X}.fvim", lastCell);
    const auto bestWords = Decoded(f, f.best.index);
    int number = 0;
    const auto copy = [&] {
        const auto to = scratch / std::format("copy{}", ++number);
        std::error_code error;
        fs::create_directories(to, error);
        for (const auto& entry : fs::directory_iterator(f.folder, error)) {
            const auto extension = entry.path().extension();
            if (extension == L".fvis" || extension == L".fvim") fs::copy_file(entry.path(), to / entry.path().filename(), fs::copy_options::overwrite_existing, error);
        }
        return to;
    };
    const auto flipLast = [](const fs::path& path) {
        auto bytes = ReadBytes(path);
        bytes.back() = static_cast<unsigned char>(bytes.back() ^ 0x40);
        WriteBytes(path, bytes);
    };
    const auto truncate = [](const fs::path& path) {
        auto bytes = ReadBytes(path);
        bytes.resize(bytes.size() - 8);
        WriteBytes(path, bytes);
    };
    // A run on a copy: the table must not answer, the counter must say why, once.
    const auto refused = [&](const fs::path& folder, Counter why, std::string_view what) {
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.folder = folder;
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        culler.OnScene(f.Scene().View());
        Check(Since(start, why) == 1, std::format("{}: counted once", what));
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, nullptr) == 0, std::format("{}: nothing is hidden", what));
    };

    {
        const auto folder = copy();
        std::error_code error;
        fs::remove(folder / table, error);
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.folder = folder;
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        Check(Since(start, Counter::CullVisCellsWithoutTable) == f.withoutTable + 1 && culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)), "no table for the camera's cell: nothing is hidden");
        Check(Since(start, Counter::CullVisFramesNoTable) == 1, "counted: a frame without a table");
    }
    {
        const auto folder = copy();
        flipLast(folder / table);
        refused(folder, Counter::CullVisRefusedTableHash, "a table with a wrong byte");
    }
    {
        const auto folder = copy();
        truncate(folder / table);
        refused(folder, Counter::CullVisRefusedTableFormat, "a table cut short");
    }
    {
        const auto folder = copy();
        auto bytes = ReadBytes(folder / table);
        vis::TableHeader header;
        std::memcpy(&header, bytes.data(), sizeof header);
        ++header.version;
        std::memcpy(bytes.data(), &header, sizeof header);
        WriteBytes(folder / table, bytes);
        refused(folder, Counter::CullVisRefusedTableFormat, "a table of another format version");
    }
    {
        // The body hash does not cover the header: one header field changed, the body and its hash left alone. The reader itself must refuse what would send it
        // outside the file or the bitset (a bit count that wraps its word count, column counts whose product wraps the size check) and what no bake writes.
        const auto original = ReadBytes(f.folder / table);
        const auto opens = [&](void (*change)(vis::TableHeader&)) {
            std::vector<std::uint64_t> storage((original.size() + 7) / 8, 0);
            std::memcpy(storage.data(), original.data(), original.size());
            vis::TableHeader header;
            std::memcpy(&header, storage.data(), sizeof header);
            change(header);
            std::memcpy(storage.data(), &header, sizeof header);
            vis::TableView view;
            return view.Open(storage.data(), original.size());
        };
        Check(original.size() >= sizeof(vis::TableHeader) && opens([](vis::TableHeader&) {}), "the table opens with its header as baked");
        Check(!opens([](vis::TableHeader& h) {
            h.bits = 0xFFFFFFFFu;
            h.words = 0;
        }), "a header whose bit count would wrap to no words: refused");
        Check(!opens([](vis::TableHeader& h) {
            h.columnsX = 0x80000000u;
            h.columnsY = 0x40000000u;
        }), "a header whose columns would wrap the size check: refused");
        Check(!opens([](vis::TableHeader& h) { h.columnsX = vis::kMaxColumns + 1; }), "a header with more columns than any cell has: refused");
        Check(!opens([](vis::TableHeader& h) { h.columnsY = 0xFFFFFFFFu; }), "a header with a column count of all ones: refused");
        Check(!opens([](vis::TableHeader& h) { h.originX = std::numeric_limits<float>::quiet_NaN(); }) && !opens([](vis::TableHeader& h) { h.originY = std::numeric_limits<float>::infinity(); }),
              "a header whose origin is no number: refused");
        Check(!opens([](vis::TableHeader& h) { h.sizeXY = std::numeric_limits<float>::infinity(); }) && !opens([](vis::TableHeader& h) { h.sizeZ = std::numeric_limits<float>::infinity(); }) &&
                  !opens([](vis::TableHeader& h) { h.sizeXY = std::numeric_limits<float>::quiet_NaN(); }) && !opens([](vis::TableHeader& h) { h.sizeZ = -256.f; }),
              "a header whose view cell size is infinite, no number or negative: refused");
        Check(!opens([](vis::TableHeader& h) { h.slotCount = 0xFFFFFFFFu; }) && !opens([](vis::TableHeader& h) { h.keyframeCount = 0xFFFFFFFFu; }) &&
                  !opens([](vis::TableHeader& h) { h.flipCount = 0xFFFFFFFFu; }) && !opens([](vis::TableHeader& h) { h.neighborCount = 0xFFFFFFFFu; }),
              "a header with a row count far past the file: refused");
        // And through the culler: the file is refused as one that does not parse, and nothing is hidden.
        const auto folder = copy();
        auto bytes = ReadBytes(folder / table);
        vis::TableHeader header;
        std::memcpy(&header, bytes.data(), sizeof header);
        header.bits = 0xFFFFFFFFu;
        header.words = 0;
        std::memcpy(bytes.data(), &header, sizeof header);
        WriteBytes(folder / table, bytes);
        refused(folder, Counter::CullVisRefusedTableFormat, "a table whose header was changed under a right body hash");
    }
    {
        const auto folder = copy();
        std::error_code error;
        fs::copy_file(folder / table, folder / std::format("{:08X}.fvis", lastCell), fs::copy_options::overwrite_existing, error);
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.folder = folder;
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        Check(Since(start, Counter::CullVisRefusedWrongCell) == 1, "a file named for another cell than it holds: refused");
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data()) == 0, "the right table still answers");
    }
    {
        const auto folder = copy();
        std::error_code error;
        fs::remove(folder / lastManifest, error);
        refused(folder, Counter::CullVisRefusedNoManifest, "a covered cell without a manifest");
    }
    {
        const auto folder = copy();
        flipLast(folder / lastManifest);
        refused(folder, Counter::CullVisRefusedManifestHash, "a manifest with a wrong byte");
    }
    {
        const auto folder = copy();
        truncate(folder / lastManifest);
        refused(folder, Counter::CullVisRefusedManifestFormat, "a manifest cut short");
    }
    {
        const auto folder = copy();
        PatchRow(folder / table, f.rows.size() - 1, [](vis::NeighborRow& row) { row.chunkListHash ^= 1; });
        refused(folder, Counter::CullVisRefusedChunkList, "a manifest from another bake");
    }
    {
        // A covered cell whose occluders hid nothing: without its manifest only its own chunks draw.
        const auto folder = copy();
        PatchRow(folder / table, f.rows.size() - 1, [](vis::NeighborRow& row) { row.flags &= ~1u; });
        std::error_code error;
        fs::remove(folder / lastManifest, error);
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.folder = folder;
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        Check(Since(start, Counter::CullVisRefusedNoManifest) == 1 && Since(start, Counter::CullVisRefusedOccluderCell) == 0, "no manifest for a cell nothing depends on: that cell alone is refused");
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)), "the table answers for the others");
        Check(WrongAnswers(culler, f, bestWords.data(), lastCell) == 0, "and that cell hides nothing while the others are answered as the table says");
    }
    {
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.folder = scratch / L"no such folder";
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        // No table names them, so their missing manifests refuse nothing.
        Check(Since(start, Counter::CullVisCellsWithoutTable) == f.rows.size() && Since(start, Counter::CullVisRefusedNoManifest) == 0, "a table folder that does not exist: no cell has a table");
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, nullptr) == 0, "and nothing is hidden");
    }
}

// Form ids as loaded: the high byte is only right for the load order the bake saw.
void TestVisLoadOrder(const Fixture& f) {
    const auto bestWords = Decoded(f, f.best.index);
    const std::uint64_t baked = f.View().Header().loadOrderHash;
    {
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.loadOrderHash = baked ^ 1;
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        culler.OnScene(f.Scene().View());
        Check(Since(start, Counter::CullVisRefusedLoadOrder) == 1, "a table baked for another load order: refused, once");
        Check(culler.LiveTables() == 0 && !culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, nullptr) == 0, "and nothing is hidden");
    }
    {
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.loadOrderHash.reset();
        auto asked = std::make_shared<int>(0);
        options.plugins = [asked](std::string* why) {
            ++*asked;
            if (why) *why = "test";
            return std::vector<scan::PluginEntry>{};
        };
        VisTableCuller culler(std::move(options));
        culler.OnScene(SceneScan{});
        Check(*asked == 0, "before a cell has attached the load order is not asked for: the data is not loaded");
        Settle(culler, f.Scene());
        Check(*asked >= 2, "it is asked for again at each scan");
        Check(Since(start, Counter::CullVisRefusedLoadOrder) == 0 && culler.LiveTables() == 0, "this game's load order cannot be read yet: the table waits, refused for nothing");
        Check(!culler.BeginFrame(FrameAt(f.best.eye)) && Since(start, Counter::CullVisFramesWaiting) == 1, "and nothing is hidden meanwhile");
    }
    {
        const auto start = TakeSnapshot();
        auto options = f.Options();
        options.loadOrderHash.reset();
        options.plugins = [](std::string*) { return std::vector<scan::PluginEntry>{{"nosuchplugin.esm", fs::path(L"Z:\\no\\such\\plugin.esm")}}; };
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        Check(Since(start, Counter::CullVisRefusedLoadOrder) == 1 && culler.LiveTables() == 0, "a plugin file that cannot be read: refused");
    }

    // The real hash, from the plugin files the bake read, with the tool's own formula.
    const auto data = BuildFolder().parent_path() / L".runtime-tests" / L"labs" / L"fobj-og-base" / L"game" / L"Data";
    static constexpr const char* kOrder[] = {"Fallout4.esm", "DLCRobot.esm", "DLCworkshop01.esm", "DLCCoast.esm", "DLCworkshop02.esm", "DLCworkshop03.esm", "DLCNukaWorld.esm"};
    std::vector<scan::PluginEntry> plugins;
    std::error_code error;
    for (const char* name : kOrder) plugins.push_back({name, data / name});
    if (!fs::exists(data / "Fallout4.esm", error)) {
        std::printf("NOTE: no lab plugins at %s; the real load order hash was not checked\n", data.string().c_str());
        return;
    }
    const auto hash = VisLoadOrderHash(plugins);
    Check(hash.has_value() && *hash == baked, "the runtime's hash of the same plugin files is the bake's");
    auto swapped = plugins;
    std::swap(swapped[1], swapped[2]);
    const auto other = VisLoadOrderHash(swapped);
    Check(other.has_value() && *other != baked, "the same files in another order hash differently");
    std::vector<scan::PluginEntry> shorter(plugins.begin(), plugins.end() - 1);
    const auto fewer = VisLoadOrderHash(shorter);
    Check(fewer.has_value() && *fewer != baked, "one plugin fewer hashes differently");
    {
        auto options = f.Options();
        options.loadOrderHash.reset();
        options.plugins = [plugins](std::string*) { return plugins; };
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, bestWords.data()) == 0, "with the plugin files hashed on the worker the table answers");
    }
    {
        // What the first in-game runs needed: not readable at first, readable later.
        auto options = f.Options();
        options.loadOrderHash.reset();
        auto asked = std::make_shared<int>(0);
        options.plugins = [plugins, asked](std::string* why) -> std::vector<scan::PluginEntry> {
            if (++*asked < 3) {
                if (why) *why = "not yet";
                return {};
            }
            return plugins;
        };
        VisTableCuller culler(std::move(options));
        Settle(culler, f.Scene());
        Settle(culler, f.Scene());
        Check(*asked == 3 && culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)), "a load order not readable at first is read later, and the table answers");
    }
}

// The same-chunk rule, on pairs from the first in-game runs: the game rebuilds a chunk's bound from its instances, so it is never the file's.
void TestVisBoundRule() {
    struct Pair {
        vis::ManifestChunk row;
        Bound live;
    };
    const Pair real[] = {
        {{48691.7f, -24984.6f, -1693.5f, 493.4f}, {{48695.6f, -24971.0f, -1716.9f}, 532.0f}},
        {{34770.2f, -35844.8f, 888.7f, 404.6f}, {{34794.8f, -35829.4f, 948.9f}, 593.2f}},     // the largest radius ratio seen
        {{31754.6f, -41693.1f, 1068.0f, 1195.5f}, {{31608.8f, -41527.4f, 1137.8f}, 1243.9f}},  // the largest offset seen
        {{32403.0f, -24517.1f, 719.9f, 216.6f}, {{32403.8f, -24467.3f, 719.9f}, 203.8f}},      // the largest offset for its radius
        {{39102.9f, -32746.5f, 638.0f, 121.9f}, {{39102.8f, -32743.4f, 641.2f}, 119.6f}},
    };
    bool all = true;
    for (const auto& pair : real) all = all && LiveBoundFits(pair.row, pair.live);
    Check(all, "bound rule: real pairs of one chunk fit");
    const vis::ManifestChunk row{1000.f, 1000.f, 0.f, 200.f};
    Check(LiveBoundFits(row, Bound{{1000.f, 1000.f, 0.f}, 200.f}), "bound rule: the same bound fits");
    Check(!LiveBoundFits(row, Bound{{1500.f, 1000.f, 0.f}, 200.f}), "bound rule: another place does not");
    Check(!LiveBoundFits(row, Bound{{1000.f, 1000.f, 0.f}, 600.f}), "bound rule: another size does not");
    Check(!LiveBoundFits(row, Bound{{1000.f, 1000.f, 0.f}, 50.f}), "bound rule: nor a much smaller one");
    Check(OutsideAllowed(0) == 1 && OutsideAllowed(9) == 1 && OutsideAllowed(270) == 27, "a cell stands with a tenth of its chunks outside, at least one");
}

// The shadow compare: which group a chunk falls in, and what comes out of it.
void TestShadowCompare() {
    const auto id = [](std::uint32_t index) { return PrevisIdOfChunk(9, -9, true, index); };
    Check(id(5) == (0xFD000000u | (((9u & 31u) << 5 | (static_cast<std::uint32_t>(-9) & 31u)) << 14) | 5u), "compare: a chunk's id is the engine's");
    const auto chunk = [&](std::uint32_t index) { return ShadowChunk{id(index), ChunkId{0xE12Eu, index}, Bound{{10.f * static_cast<float>(index), 2.f, 3.f}, 50.f}}; };
    ShadowCompare compare(true, 3);
    // Previs shows 1 and 3 in the main view, and 3 for the sun; 0x00000123 is another kind of id, 7 a chunk no cell here has.
    const std::uint32_t mainIds[] = {id(3), 0x00000123u, id(1), id(7), id(1)}, sunIds[] = {id(3)};
    const std::array<float, 3> eye{100.f, 200.f, 300.f};
    compare.Begin(mainIds, sunIds, eye);
    compare.Chunk(chunk(0), Verdict::Hidden, true);    // both hide
    compare.Chunk(chunk(1), Verdict::Hidden, true);    // table hides, previs shows
    compare.Chunk(chunk(2), Verdict::Visible, false);  // previs hides, table shows, out of view
    compare.Chunk(chunk(3), Verdict::Visible, true);   // both show
    compare.Chunk(chunk(4), Verdict::Untested, true);  // not covered
    compare.End(true);
    const auto& total = compare.Total();
    using S = ShadowCompare;
    Check(total.main.all[S::kBothHide] == 1 && total.main.all[S::kTableOnly] == 1 && total.main.all[S::kPrevisOnly] == 1 && total.main.all[S::kBothShow] == 1, "compare: each main group holds its chunk");
    Check(total.main.inView[S::kBothHide] == 1 && total.main.inView[S::kTableOnly] == 1 && total.main.inView[S::kPrevisOnly] == 0 && total.main.inView[S::kBothShow] == 1, "compare: in view counts on its own");
    Check(total.sun.all[S::kBothHide] == 2 && total.sun.all[S::kPrevisOnly] == 1 && total.sun.all[S::kBothShow] == 1 && total.sun.all[S::kTableOnly] == 0, "compare: the sun's list against the same answer");
    Check(total.uncovered == 1, "compare: a chunk the table does not cover is in no group");
    Check(total.unknownIds == 1, "compare: an id no chunk accounts for shows; repeats and other kinds of id do not");
    Check(total.frames == 1 && total.answered == 1, "compare: the frame is counted");

    compare.Begin(mainIds, sunIds, eye);
    compare.End(false);
    compare.PrevisOff();
    Check(total.frames == 2 && total.answered == 1 && compare.PrevisOffFrames() == 1, "compare: frames without an answer, and with previs off");

    // The worst list: chunks of "table hides, previs shows", in view first.
    const std::array<float, 3> later{7.f, 8.f, 9.f};
    compare.Begin(mainIds, sunIds, later);
    compare.Chunk(chunk(3), Verdict::Hidden, false);
    compare.Chunk(chunk(1), Verdict::Hidden, true);
    compare.End(true);
    const auto worst = compare.WorstChunks(10);
    Check(worst.size() == 2 && worst[0].id.index == 1 && worst[0].frames == 2 && worst[0].inViewFrames == 2 && worst[1].id.index == 3 && worst[1].inViewFrames == 0, "compare: the worst list, in view first");
    Check(worst.size() == 2 && worst[0].lastEye[0] == 7.f && worst[0].bound.radius == 50.f, "compare: it says where the camera stood");
    Check(compare.WorstChunks(1).size() == 1, "compare: the list is capped");

    // The text: totals, the worst chunks, a line per second with the camera, newest first and capped.
    compare.Roll();
    compare.Begin(mainIds, sunIds, eye);
    compare.End(false);
    compare.Roll();
    compare.Roll();
    compare.Roll();
    const auto text = compare.Text();
    Check(text.find("cull.shadow.frames=4\n") != std::string::npos && text.find("cull.shadow.main.tableOnly=") != std::string::npos && text.find("cull.shadow.main.view.previsOnly=") != std::string::npos, "compare: the totals are named");
    Check(text.find("cull.shadow.sun.bothHide=") != std::string::npos, "compare: the sun is named");
    Check(text.find("cull.shadow.worst=0000E12E 1 2 2 ") != std::string::npos, "compare: a worst chunk by cell and index");
    Check(text.find("cull.shadow.history=3 ") < text.find("cull.shadow.history=2 ") && text.find("cull.shadow.history=0 ") == std::string::npos, "compare: seconds newest first, the oldest dropped at the limit");
    Check(text.find("cull.shadow.history=1 100 200 300 1 0 ") != std::string::npos, "compare: a second's line holds the camera and its frames");
    ShadowCompare noSun(false, 3);
    noSun.Begin(mainIds, {}, eye);
    noSun.Chunk(chunk(0), Verdict::Hidden, true);
    noSun.End(true);
    Check(noSun.Total().sun.all[S::kBothHide] == 0 && noSun.Text().find("cull.shadow.sun.") == std::string::npos, "compare: no sun list, no sun lines");

    // The frustum test, far from the origin as the world is.
    Camera camera;
    camera.eye = {36864.f, -36864.f, 500.f};
    const auto clip = camera.WorldToClip();
    const auto in = [&](double ndcX, double ndcY, double distance, float radius) {
        const auto p = camera.PointAt(ndcX, ndcY, distance);
        const float center[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
        return SphereInFrustum(clip, center, radius);
    };
    Check(in(0.0, 0.0, 1000.0, 10.f), "frustum: straight ahead");
    Check(!in(3.0, 0.0, 1000.0, 10.f) && !in(-3.0, 0.0, 1000.0, 10.f) && !in(0.0, 3.0, 1000.0, 10.f) && !in(0.0, -3.0, 1000.0, 10.f), "frustum: off every side");
    Check(in(1.2, 0.0, 1000.0, 400.f), "frustum: off the side, but its radius reaches in");
    const float behind[3] = {camera.eye[0] - 500.f, camera.eye[1], camera.eye[2]};
    Check(!SphereInFrustum(clip, behind, 100.f), "frustum: behind the eye");
    Check(SphereInFrustum(clip, behind, 600.f), "frustum: behind the eye, but holding it");
    const float beyond[3] = {camera.eye[0] + 500000.f, camera.eye[1], camera.eye[2]};
    Check(!SphereInFrustum(clip, beyond, 100.f), "frustum: past the far plane");

    // sVisPrevisDumpFile: the positions, once each within the radius, and the record over the table's bits.
    PrevisDump dump;
    const auto dumpWarnings = dump.Parse("# name cell x y z yaw\nr001-goodneighbor 0000E098 17586.0 -14385.0 621.0 109.9\r\nnot a position\nr009 0000E098 100.0 200.0 oops 90\n\nr017 0000E097 100.0 200.0 300.0 90.0 # note\n");
    Check(dumpWarnings.size() == 2 && dump.Size() == 2 && dump.Written() == 0, "previs dump: the positions read, a warning per bad line, comments and blank lines skipped");
    const std::array<float, 3> first{17586.f, -14385.f, 621.f}, second{100.f, 200.f, 300.f};
    Check(dump.Due({0.f, 0.f, 0.f}) == -1 && dump.Due({first[0] + 63.f, first[1], first[2]}) == 0 && dump.Due({first[0] + 65.f, first[1], first[2]}) == -1 && dump.Due(second) == 1,
          "previs dump: a position is due within its radius");
    dump.Start(12);
    dump.Mark(0, true, true);
    dump.Mark(9, true, false);
    dump.Mark(3, false, true);
    dump.Mark(12, true, true);  // past the table's bits: ignored
    const auto dumpLines = dump.Finish(1, second, 90.f, 0x0000E097u);
    Check(dumpLines[0] == "cull.shadow.previsDump=1 100.0 200.0 300.0 90.0 0000E097 12 0102" && dumpLines[1] == "cull.shadow.previsDumpInView=1 0900",
          "previs dump: the two lines, bit i in bit (i % 8) of byte (i / 8)");
    Check(dump.Written() == 1 && dump.Due(second) == -1 && dump.Due(first) == 0, "previs dump: once per position");
    ShadowCompare listed(false, 1);
    const std::uint32_t listedIds[] = {0xFD000002u, 0xFD000001u};
    listed.Begin(listedIds, {}, second);
    Check(listed.MainShows(0xFD000001u) && !listed.MainShows(0xFD000003u), "previs dump: the frame's main list is asked after Begin");
}

void TestVisTables() {
    TestVisBoundRule();
    TestShadowCompare();
    const auto sweep = BuildFolder() / L"vistables" / L"sweep";
    std::error_code error;
    if (!fs::is_directory(sweep, error)) {
        std::printf("NOTE: no sweep tables at %s; mode 3 was not run on real tables\n", sweep.string().c_str());
        return;
    }
    // Every table of the sweep opens, and its manifests belong to it.
    std::vector<fs::path> folders;
    for (const auto& entry : fs::directory_iterator(sweep, error)) {
        if (!entry.is_directory()) continue;
        bool hasTable = false;
        std::error_code inner;
        for (const auto& file : fs::directory_iterator(entry.path(), inner)) hasTable = hasTable || file.path().extension() == L".fvis";
        if (hasTable) folders.push_back(entry.path());
    }
    Check(!folders.empty(), "the sweep holds tables");
    const auto scratch = fs::temp_directory_path(error) / std::format("fobj-culltest-{}", GetCurrentProcessId());
    fs::create_directories(scratch, error);
    std::uint32_t done = 0;
    for (const auto& folder : folders) {
        Fixture f;
        const bool loaded = LoadFixture(f, folder);
        Check(loaded, std::format("{}: opens", folder.filename().string()));
        if (!loaded) continue;
        Check(f.manifestsAgree && f.bitsInOrder && f.best.hidden > 0, std::format("{}: manifests agree, and it hides something", folder.filename().string()));
        VisTableCuller culler(f.Options());
        Settle(culler, f.Scene());
        const auto words = Decoded(f, f.best.index);
        Check(culler.LiveTables() == 1 && culler.BeginFrame(FrameAt(f.best.eye)) && WrongAnswers(culler, f, words.data()) == 0, std::format("{}: answers as it says", folder.filename().string()));
        ++done;
    }
    // In depth on the settings closest to the bake's.
    Fixture f;
    auto chosen = sweep / L"z128-x256";
    if (!fs::is_directory(chosen, error) && !folders.empty()) chosen = folders.front();
    if (LoadFixture(f, chosen) && !f.rows.empty() && f.best.hidden > 0) {
        std::printf("vis tables: %u sweep folders; in depth on %s: cell %08X, %zu rows, %u bits, %zu slots, at most %u chunks hidden\n", done, chosen.filename().string().c_str(), f.cell, f.rows.size(),
                    f.View().Header().bits, f.slots.size(), f.best.hidden);
        TestVisAnswers(f);
        TestVisAttach(f);
        TestVisBrokenFiles(f, scratch);
        TestVisLoadOrder(f);
    } else {
        Check(false, "a table to test in depth");
    }
    fs::remove_all(scratch, error);
}

// ---- shaders and passes ---------------------------------------------------------------------------------------------------------------------
void TestShadersCompile() {
    struct Entry {
        const char* source;
        std::size_t size;
        const char* entry;
        const char* target;
    };
    const Entry entries[] = {
        {reduce::kShader, sizeof(reduce::kShader) - 1, "main", "cs_5_0"},
        {audit::kShader, sizeof(audit::kShader) - 1, "vs", "vs_5_0"},
        {audit::kShader, sizeof(audit::kShader) - 1, "ps", "ps_5_0"},
        {audit::kExactShader, sizeof(audit::kExactShader) - 1, "vsAll", "vs_5_0"},
        {audit::kExactShader, sizeof(audit::kExactShader) - 1, "psMark", "ps_5_0"},
        {audit::kExactShader, sizeof(audit::kExactShader) - 1, "vs", "vs_5_0"},
        {audit::kExactShader, sizeof(audit::kExactShader) - 1, "ps", "ps_5_0"},
        {boxes::kFillShader, sizeof(boxes::kFillShader) - 1, "vs", "vs_5_0"},
        {boxes::kFillShader, sizeof(boxes::kFillShader) - 1, "ps", "ps_5_0"},
        {boxes::kBoxShader, sizeof(boxes::kBoxShader) - 1, "vs", "vs_5_0"},
        {boxes::kBoxShader, sizeof(boxes::kBoxShader) - 1, "ps", "ps_5_0"},
        {boxes::kErodeShader, sizeof(boxes::kErodeShader) - 1, "edges", "cs_5_0"},
        {boxes::kErodeShader, sizeof(boxes::kErodeShader) - 1, "down", "cs_5_0"},
        {boxes::kErodeShader, sizeof(boxes::kErodeShader) - 1, "expose", "cs_5_0"},
        {boxes::kErodeShader, sizeof(boxes::kErodeShader) - 1, "apply", "ps_5_0"},
    };
    for (const auto& e : entries) {
        ID3DBlob* code{};
        std::string error;
        const bool ok = CompileShader(e.source, e.size, "CullTest", e.entry, e.target, &code, error);
        if (!ok) std::printf("%s\n", error.c_str());
        Check(ok && code, std::string("shader compiles: ") + e.entry + " " + e.target);
        if (code) code->Release();
    }
}

// A software device and a small scene. Standard depth, with the world in viewport depth [depthMin, 1] and the first person below it.
struct Device {
    ID3D11Device* device{};
    ID3D11DeviceContext* context{};
    bool Create() {
        const HMODULE library = LoadLibraryW(L"d3d11.dll");
        if (!library) return false;
        const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(library, "D3D11CreateDevice")));
        if (!create) return false;
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        return SUCCEEDED(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context));
    }
};

struct DepthImage {
    ID3D11Texture2D* texture{};
    ID3D11ShaderResourceView* view{};
    ID3D11DepthStencilView* dsv{};
};

DepthImage MakeDepth(ID3D11Device* device, std::uint32_t w, std::uint32_t h, const std::vector<float>& depth) {
    DepthImage image;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = depth.data();
    data.SysMemPitch = w * 4;
    device->CreateTexture2D(&desc, &data, &image.texture);
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DepthViewFormat(desc.Format);
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(image.texture, &view, &image.view);
    D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(image.texture, &dsv, &image.dsv);
    return image;
}

template <class Fn>
ReadResult WaitRead(ID3D11DeviceContext* context, Fn&& read) {
    for (int attempt = 0; attempt < 2000; ++attempt) {
        const auto result = read();
        if (result != ReadResult::NotYet) return result;
        context->Flush();
        Sleep(1);
    }
    return ReadResult::NotYet;
}

void TestPasses(ID3D11Device* device, ID3D11DeviceContext* context) {
    constexpr std::uint32_t kW = 512, kH = 256;
    constexpr float kDepthMin = 0.01f;
    Camera camera;
    camera.eye = {98000.f, -18500.f, 5000.f};  // far from the origin on purpose
    const auto depthModel = camera.Depth();
    const auto toViewport = [&](double view) { return kDepthMin + (1.f - kDepthMin) * depthModel.Ndc(static_cast<float>(view)); };
    // The scene: the left half is a wall at 2000 units, the right half sky; a first-person weapon in the bottom left corner.
    std::vector<float> depth(std::size_t(kW) * kH, 1.f);
    for (std::uint32_t y = 0; y < kH; ++y)
        for (std::uint32_t x = 0; x < kW / 2; ++x) depth[std::size_t(y) * kW + x] = toViewport(2000.0);
    for (std::uint32_t y = kH - 16; y < kH; ++y)
        for (std::uint32_t x = 0; x < 16; ++x) depth[std::size_t(y) * kW + x] = 0.005f;
    auto image = MakeDepth(device, kW, kH, depth);
    Check(image.texture && image.view && image.dsv, "test depth texture");
    reduce::Area area;
    Check(reduce::RenderedArea(kW, kH, 1.f, 1.f, area), "test area");
    std::string error;

    // ---- reduce ----
    constexpr std::uint32_t kGridW = 128, kGridH = 64;
    ReducePass reducePass;
    Check(!reducePass.Ready(), "a reduce pass is not ready before Init");
    Check(reducePass.Init(device, context, kGridW, kGridH, error) && reducePass.Ready(), "reduce pass: " + error);
    {
        // Init makes the shader first: a grid of no size fails after it, at the texture. Such a pass must not say Ready (its Run would hand null resources to D3D).
        ReducePass half;
        std::string why;
        Check(!half.Init(device, context, 0, 0, why) && !half.Ready() && !why.empty(), "a reduce pass whose Init failed half-way is not ready: " + why);
    }
    auto params = reduce::MakeParams(area, kGridW, kGridH, depthModel.Ndc(64.f), false, kDepthMin);
    // Bound output targets stay bound after the pass (the main depth is bound when the world pass returns).
    context->OMSetRenderTargets(0, nullptr, image.dsv);
    reducePass.Run(image.view, params, 0);
    ID3D11DepthStencilView* boundDsv{};
    context->OMGetRenderTargets(0, nullptr, &boundDsv);
    Check(boundDsv == image.dsv, "the depth target is bound again after the reduction");
    if (boundDsv) boundDsv->Release();
    ID3D11ShaderResourceView* boundSrv{};
    context->CSGetShaderResources(0, 1, &boundSrv);
    Check(boundSrv == nullptr, "the compute bindings are as found");
    if (boundSrv) boundSrv->Release();
    context->OMSetRenderTargets(0, nullptr, nullptr);
    std::vector<float> gridDepth;
    Check(WaitRead(context, [&] { return reducePass.TryRead(0, gridDepth); }) == ReadResult::Ready, "the grid reads back");
    if (gridDepth.size() == std::size_t(kGridW) * kGridH) {
        const auto at = [&](std::uint32_t x, std::uint32_t y) { return gridDepth[std::size_t(y) * kGridW + x]; };
        Check(Close(at(10, 10), depthModel.Ndc(2000.f), 1e-5), "wall texel: NDC depth (viewport range mapped back)");
        Check(at(100, 10) == 1.f, "sky texel: far");
        Check(at(0, kGridH - 1) == 1.f, "a texel holding first-person depth: far");
        Check(at(kGridW / 2 + 1, 10) == 1.f, "next to the wall: far");

        Grid grid;
        grid.width = kGridW;
        grid.height = kGridH;
        grid.depth = gridDepth;
        grid.captured = camera.WorldToClip();
        Pyramid pyramid;
        pyramid.Build(grid, camera.WorldToClip(), depthModel, camera.eye, 64.f);
        const auto behind = camera.PointAt(-0.5, 0.2, 3000.0), infront = camera.PointAt(-0.5, 0.2, 1500.0);
        const float b[3] = {static_cast<float>(behind[0]), static_cast<float>(behind[1]), static_cast<float>(behind[2])};
        const float f[3] = {static_cast<float>(infront[0]), static_cast<float>(infront[1]), static_cast<float>(infront[2])};
        Check(pyramid.Occluded(b, 100.f), "far from the origin, through the GPU: behind the wall, hidden");
        Check(!pyramid.Occluded(f, 100.f), "far from the origin, through the GPU: in front of the wall, drawn");
    } else {
        Check(false, "grid size");
    }
    // Excluded rectangles and the near exemption.
    auto cut = reduce::MakeParams(area, kGridW, kGridH, depthModel.Ndc(64.f), false, kDepthMin);
    const float rect[4] = {-1.f, -1.f, -0.5f, 1.f};
    reduce::Exclude(cut, rect);
    reducePass.Run(image.view, cut, 1);
    Check(WaitRead(context, [&] { return reducePass.TryRead(1, gridDepth); }) == ReadResult::Ready, "the second grid reads back");
    if (gridDepth.size() == std::size_t(kGridW) * kGridH) {
        Check(gridDepth[std::size_t(10) * kGridW + 10] == 1.f, "a texel touching a moving reference's rectangle: far");
        Check(Close(gridDepth[std::size_t(10) * kGridW + 40], depthModel.Ndc(2000.f), 1e-5), "outside the rectangle: the wall");
    }
    auto exemptAll = reduce::MakeParams(area, kGridW, kGridH, depthModel.Ndc(5000.f), false, kDepthMin);
    reducePass.Run(image.view, exemptAll, 2);
    Check(WaitRead(context, [&] { return reducePass.TryRead(2, gridDepth); }) == ReadResult::Ready, "the third grid reads back");
    if (!gridDepth.empty()) Check(gridDepth[std::size_t(10) * kGridW + 10] == 1.f, "a wall inside the near exemption: far");

    // ---- boxes ----
    BoxPass boxPass;
    Check(boxPass.Init(device, context, error), "box pass: " + error);
    const std::uint32_t tw = boxes::TargetSide(kW, 2), th = boxes::TargetSide(kH, 2);
    Check(boxPass.Target(tw, th) && boxPass.TargetWidth() == tw, "box depth target");
    Check(boxPass.Target(tw, th), "box depth target again: kept");
    boxes::BoxCamera boxCamera;
    boxCamera.eye = camera.eye;
    boxCamera.toClip = Relative(camera.WorldToClip(), camera.eye);
    boxCamera.nearest = 64.f;
    boxCamera.texel = boxes::TexelSpan(camera.frustum.right - camera.frustum.left, camera.frustum.top - camera.frustum.bottom, tw, th);
    const float identity[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const float lo[3] = {-30, -30, -30}, hi[3] = {30, 30, 30};
    std::vector<boxes::Box> list;
    const auto addBox = [&](double x, double y, double d) {
        const auto p = camera.PointAt(x, y, d);
        const float origin[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
        boxes::Box box{};
        const bool ok = boxes::MakeEyeBox(lo, hi, identity, 1.f, origin, boxCamera, box);
        Check(ok, "a test box is in view");
        list.push_back(box);
    };
    addBox(-0.5, 0.0, 4000.0);   // 0: well behind the wall: hidden
    addBox(-0.5, 0.0, 1500.0);   // 1: in front of the wall: visible
    addBox(0.5, 0.0, 4000.0);    // 2: in the sky: visible
    addBox(-0.02, 0.0, 4000.0);  // 3: behind the wall, at its edge: within reach of an eye moved 16 units: must stay visible with erosion
    list.push_back(boxes::Box{}); // 4: an empty slot: draws nothing, reads as hidden, names no object
    addBox(-0.02, 0.0, 2100.0);  // 5: as 3, closer to the wall
    const auto run = [&](float shift, std::uint32_t slot) {
        auto* upload = boxPass.BeginUpload();
        Check(upload != nullptr, "box upload maps");
        std::vector<std::uint32_t> visible;
        if (!upload) return visible;
        std::memcpy(upload, list.data(), list.size() * sizeof(boxes::Box));
        boxPass.EndUpload();
        auto fill = reduce::MakeParams(area, tw, th, depthModel.Ndc(64.f), false, kDepthMin);
        const auto erode = boxes::MakeErodeParams(tw, th, depthModel.a, depthModel.b, camera.frustum.left, camera.frustum.right, camera.frustum.top, camera.frustum.bottom, shift, 64.f);
        Check(boxPass.Draw(image.view, fill, erode, boxCamera.toClip, static_cast<std::uint32_t>(list.size()), slot), "the boxes draw");
        const std::uint32_t* data = nullptr;
        Check(WaitRead(context, [&] { return boxPass.TryRead(slot, data); }) == ReadResult::Ready, "the box results read back");
        if (data) {
            visible.assign(data, data + list.size());
            boxPass.EndRead(slot);
        }
        return visible;
    };
    {
        const auto plain = run(0.f, 0);
        Check(plain.size() == list.size() && !plain[0], "no erosion: behind the wall, hidden");
        Check(plain.size() == list.size() && plain[1] && plain[2], "no erosion: in front of the wall and in the sky, visible");
        Check(plain.size() == list.size() && !plain[4], "an empty slot rasterizes nothing");
        Check(plain.size() == list.size() && !plain[3], "no erosion: behind the wall at its edge, hidden (the erosion below is what shows it)");
    }
    {
        const auto eroded = run(16.f, 1);
        Check(eroded.size() == list.size() && !eroded[0], "erosion: well behind the wall, away from its edge, still hidden");
        Check(eroded.size() == list.size() && eroded[1] && eroded[2], "erosion: what was visible stays visible");
        Check(eroded.size() == list.size() && eroded[3] && eroded[5], "erosion: behind the wall at its edge: an eye within the shift may see it, visible");
    }
    {
        // The erosion only makes texels far: it never hides what the plain target shows, on random boxes.
        std::mt19937 random(7);
        std::uniform_real_distribution<double> ndc(-0.8, 0.8), distance(200.0, 8000.0);
        list.clear();
        while (list.size() < 300) {
            const auto p = camera.PointAt(ndc(random), ndc(random), distance(random));
            const float origin[3] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])};
            boxes::Box box{};
            if (boxes::MakeEyeBox(lo, hi, identity, 1.f, origin, boxCamera, box)) list.push_back(box);
        }
        const auto plain = run(0.f, 2);
        const auto eroded = run(16.f, 0);
        bool never = plain.size() == eroded.size();
        for (std::size_t i = 0; never && i < plain.size(); ++i) never = !plain[i] || eroded[i];
        Check(never, "erosion never hides what the plain target shows");
    }

    {
        // A dense scene, as the first in-game factory view: small things in front of a wall, their silhouettes a few texels apart. A box behind the wall, between two of them.
        std::vector<float> crowded = depth;
        for (std::uint32_t x = 0; x + 1 < kW / 2; x += 20)
            for (std::uint32_t y = 0; y < kH; ++y) {
                crowded[std::size_t(y) * kW + x] = toViewport(1000.0);
                crowded[std::size_t(y) * kW + x + 1] = toViewport(1000.0);
            }
        auto crowdedImage = MakeDepth(device, kW, kH, crowded);
        const float tinyLo[3] = {-10, -10, -10}, tinyHi[3] = {10, 10, 10};
        const auto at = camera.PointAt(66.5 / 128.0 - 1.0, 0.0, 4000.0);
        const float origin[3] = {static_cast<float>(at[0]), static_cast<float>(at[1]), static_cast<float>(at[2])};
        boxes::Box behind{};
        Check(boxes::MakeEyeBox(tinyLo, tinyHi, identity, 1.f, origin, boxCamera, behind), "the box behind the crowded wall is in view");
        const auto visibleWith = [&](float shift, std::uint32_t slot, bool sample) {
            auto* upload = boxPass.BeginUpload();
            Check(upload != nullptr, "box upload maps");
            if (!upload) return true;
            upload[0] = behind;
            boxPass.EndUpload();
            auto fill = reduce::MakeParams(area, tw, th, depthModel.Ndc(64.f), false, kDepthMin);
            const auto erode = boxes::MakeErodeParams(tw, th, depthModel.a, depthModel.b, camera.frustum.left, camera.frustum.right, camera.frustum.top, camera.frustum.bottom, shift, 64.f);
            Check(boxPass.Draw(crowdedImage.view, fill, erode, boxCamera.toClip, 1, slot, sample), "the box draws");
            const std::uint32_t* data = nullptr;
            bool passed = true;
            if (WaitRead(context, [&] { return boxPass.TryRead(slot, data); }) == ReadResult::Ready && data) {
                passed = data[0] != 0;
                boxPass.EndRead(slot);
            }
            return passed;
        };
        Check(!visibleWith(0.f, 0, false), "crowded: without erosion the box is hidden");
        Check(visibleWith(16.f, 1, false), "crowded: eroded for 16 units, every texel is within reach of an edge and nothing is hidden: the first in-game runs");
        Check(!visibleWith(boxes::ShiftForMotion(0.f, 16.f), 2, false), "crowded: eroded for a still camera it stays hidden");

        // The sample says so directly.
        BoxPass::Sample wide, narrow;
        Check(visibleWith(16.f, 0, true) && boxPass.SamplePending(), "a sampled frame keeps its sample");
        Check(WaitRead(context, [&] { return boxPass.TryReadSample(1, wide); }) == ReadResult::Ready && !boxPass.SamplePending(), "the sample reads back");
        Check(!visibleWith(boxes::kMinBoxShift, 1, true), "a sampled frame draws the same result");
        Check(WaitRead(context, [&] { return boxPass.TryReadSample(1, narrow); }) == ReadResult::Ready, "the second sample reads back");
        Check(wide.plainVisible == 0 && narrow.plainVisible == 0, "sample: before erosion the box failed, in both");
        Check(wide.farShare > 0.4f && wide.farShare < 0.6f && wide.farShare == narrow.farShare, "sample: the sky half of the target is far before erosion, in both");
        Check(wide.exposedShare > narrow.exposedShare && narrow.exposedShare > 0.f, "sample: the wider shift exposes more of the target");
        crowdedImage.dsv->Release();
        crowdedImage.view->Release();
        crowdedImage.texture->Release();
    }

    // ---- the audit ----
    AuditPass auditPass;
    Check(auditPass.Init(device, context, error), "audit pass: " + error);
    audit::Params auditParams{};
    const auto toClip = Relative(camera.WorldToClip(), camera.eye);
    Mat4 fromClip;
    Check(Invert(toClip, fromClip), "the audit's inverse");
    std::memcpy(auditParams.toClip, toClip.m, sizeof(auditParams.toClip));
    std::memcpy(auditParams.fromClip, fromClip.m, sizeof(auditParams.fromClip));
    auditParams.area[0] = float(kW);
    auditParams.area[1] = float(kH);
    auditParams.area[2] = 1.f / float(kW);
    auditParams.area[3] = 1.f / float(kH);
    auditParams.model[0] = depthModel.a;
    auditParams.model[1] = depthModel.b;
    auditParams.model[3] = audit::kMargin;
    auditParams.range[0] = kDepthMin;
    std::vector<std::array<float, 4>> spheres;
    const auto addSphere = [&](double x, double y, double d, float radius) {
        const auto p = camera.PointAt(x, y, d);
        spheres.push_back({static_cast<float>(p[0] - camera.eye[0]), static_cast<float>(p[1] - camera.eye[1]), static_cast<float>(p[2] - camera.eye[2]), radius});
    };
    addSphere(-0.5, 0.0, 4000.0, 100.f);    // 0: wholly behind the wall: no pixels, a true cull
    addSphere(-0.5, 0.0, 1500.0, 100.f);    // 1: in front of the wall: a false cull if it was hidden
    addSphere(0.5, 0.0, 4000.0, 100.f);     // 2: in the sky: a false cull
    addSphere(-0.98, -0.95, 4000.0, 30.f);  // 3: behind the first-person weapon, inside the wall: a true cull
    auto* upload = auditPass.BeginSpheres();
    Check(upload != nullptr, "audit spheres map");
    if (upload) {
        std::memcpy(upload, spheres.data(), spheres.size() * 16);
        auditPass.EndSpheres();
        auditPass.Draw(image.view, auditParams, kW, kH, static_cast<std::uint32_t>(spheres.size()), 0);
        const std::uint32_t* counts = nullptr;
        Check(WaitRead(context, [&] { return auditPass.TryRead(0, counts); }) == ReadResult::Ready, "the audit reads back");
        if (counts) {
            Check(counts[0] < audit::kMinPixels, "audit: wholly behind the wall, no false cull");
            Check(counts[1] >= audit::kMinPixels, "audit: in front of the wall, a false cull");
            Check(counts[2] >= audit::kMinPixels, "audit: in the sky, a false cull");
            Check(counts[3] < audit::kMinPixels, "audit: first-person pixels are no false cull");
            auditPass.EndRead(0);
        }
    }

    // ---- the exact check ----
    // Pixel counts, exact: `depth` above is the frame with the culler on, a chunk the culler hid shows up as a patch in the frame with it off.
    ExactPass exactPass;
    Check(exactPass.Init(device, context, error), "exact pass: " + error);
    Check(exactPass.Ready(), "the exact pass is ready");
    struct ExactResult {
        std::vector<std::uint32_t> perSphere;
        std::uint32_t all{~0u}, wrong{~0u};
        bool bindingsKept{false};
    };
    auto marker = MakeDepth(device, kW, kH, depth);
    std::uint32_t exactSlot = 0;
    const auto exactCompare = [&](const std::vector<float>& before, const std::vector<float>& now, const std::vector<std::array<float, 4>>& hidden, const audit::Params& params) {
        ExactResult result;
        auto keptImage = MakeDepth(device, kW, kH, before);
        auto nowImage = MakeDepth(device, kW, kH, now);
        D3D11_TEXTURE2D_DESC desc{};
        keptImage.texture->GetDesc(&desc);
        // Each while bound for output, as the main depth is when the world pass returns.
        context->OMSetRenderTargets(0, nullptr, keptImage.dsv);
        const bool kept = exactPass.Keep(keptImage.texture, desc);
        context->OMSetRenderTargets(0, nullptr, nowImage.dsv);
        auto* upload = kept ? exactPass.BeginSpheres() : nullptr;
        if (upload) {
            if (!hidden.empty()) std::memcpy(upload, hidden.data(), hidden.size() * 16);
            exactPass.EndSpheres();
            const auto slot = exactSlot++ % kReadbackSlots;
            context->PSSetShaderResources(1, 1, &marker.view);
            exactPass.Compare(nowImage.view, params, kW, kH, static_cast<std::uint32_t>(hidden.size()), slot);
            ID3D11ShaderResourceView* slotOne{};
            ID3D11DepthStencilView* boundDepth{};
            context->PSGetShaderResources(1, 1, &slotOne);
            context->OMGetRenderTargets(0, nullptr, &boundDepth);
            result.bindingsKept = slotOne == marker.view && boundDepth == nowImage.dsv;
            if (slotOne) slotOne->Release();
            if (boundDepth) boundDepth->Release();
            ID3D11ShaderResourceView* const noView = nullptr;
            context->PSSetShaderResources(1, 1, &noView);
            context->OMSetRenderTargets(0, nullptr, nullptr);
            const std::uint32_t* counts = nullptr;
            if (WaitRead(context, [&] { return exactPass.TryRead(slot, counts); }) == ReadResult::Ready && counts) {
                result.perSphere.assign(counts, counts + hidden.size());
                result.all = counts[audit::kExactAll];
                result.wrong = counts[audit::kExactWrong];
                exactPass.EndRead(slot);
            }
        } else {
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        for (auto* image : {&keptImage, &nowImage}) {
            image->dsv->Release();
            image->view->Release();
            image->texture->Release();
        }
        return result;
    };
    const auto withRaw = [&](std::vector<float> image, std::uint32_t x0, std::uint32_t y0, std::uint32_t w, std::uint32_t h, float raw) {
        for (std::uint32_t y = y0; y < y0 + h; ++y)
            for (std::uint32_t x = x0; x < x0 + w; ++x) image[std::size_t(y) * kW + x] = raw;
        return image;
    };
    const auto withPatch = [&](const std::vector<float>& image, std::uint32_t x0, std::uint32_t y0, std::uint32_t w, std::uint32_t h, double view) {
        return withRaw(image, x0, y0, w, h, toViewport(view));
    };
    const auto sphereAt = [&](double pixelX, double pixelY, double view, float radius) -> std::array<float, 4> {
        const auto p = camera.PointAt(pixelX / kW * 2 - 1, 1 - pixelY / kH * 2, view);
        return {static_cast<float>(p[0] - camera.eye[0]), static_cast<float>(p[1] - camera.eye[1]), static_cast<float>(p[2] - camera.eye[2]), radius};
    };
    // A chunk the culler hid: 20 x 20 pixels at 1500 units, in front of the wall.
    const auto hiddenChunk = withPatch(depth, 60, 100, 20, 20, 1500.0);
    const std::vector<std::array<float, 4>> around{
        sphereAt(70, 110, 1500.0, 200.f),  // 0: the chunk's own sphere
        sphereAt(70, 110, 4000.0, 100.f),  // 1: over the same pixels on screen, but far behind what shows there
        sphereAt(70, 110, 1550.0, 200.f),  // 2: overlaps the first: the pixels lie in both
        sphereAt(200, 60, 2000.0, 100.f),  // 3: elsewhere on the wall, nothing changed there
    };
    {
        const auto same = exactCompare(depth, depth, around, auditParams);
        Check(same.all == 0 && same.wrong == 0 && same.perSphere == std::vector<std::uint32_t>(around.size(), 0u), "exact: two equal frames count nothing");
        Check(same.bindingsKept, "exact: the bound depth and the pixel stage's slot 1 are as found");
    }
    {
        const auto r = exactCompare(depth, hiddenChunk, around, auditParams);
        Check(r.all == 400, "exact: every pixel of what the culler hid is counted, and only those");
        Check(r.wrong == 400, "exact: and laid to a hidden object, each pixel once though two spheres hold it");
        Check(r.perSphere.size() == 4 && r.perSphere[0] == 400, "exact: the object itself gets exactly its pixels (one fragment per pixel)");
        Check(r.perSphere.size() == 4 && r.perSphere[1] == 0, "exact: a sphere over the same pixels but elsewhere in depth gets none");
        Check(r.perSphere.size() == 4 && r.perSphere[2] == 400, "exact: an overlapping sphere is responsible as well");
        Check(r.perSphere.size() == 4 && r.perSphere[3] == 0, "exact: a sphere where nothing changed gets none");
    }
    {
        // Something new outside every hidden sphere: changed, but no hidden object's doing.
        const auto r = exactCompare(depth, withPatch(hiddenChunk, 400, 60, 10, 10, 3000.0), around, auditParams);
        Check(r.all == 500 && r.wrong == 400, "exact: a change outside every hidden sphere counts in all pixels only");
    }
    {
        // The eye inside the object's cube: the cube's far faces still cover the screen.
        const std::vector<std::array<float, 4>> holding{sphereAt(256, 128, 100.0, 5000.f)};
        const auto r = exactCompare(depth, hiddenChunk, holding, auditParams);
        Check(r.perSphere.size() == 1 && r.perSphere[0] == 400 && r.wrong == 400, "exact: an object with the eye inside its sphere gets exactly its pixels");
    }
    {
        // TAA: the wall's edge moves. Up to a pixel is the same surface; beyond that it counts.
        const auto one = exactCompare(depth, withPatch(depth, kW / 2, 0, 1, kH, 2000.0), around, auditParams);
        Check(one.all == 0, "exact: an edge a pixel further out is jitter, not a false cull");
        const auto two = exactCompare(depth, withPatch(depth, kW / 2, 0, 2, kH, 2000.0), around, auditParams);
        Check(two.all == kH, "exact: two pixels further out, the outer column counts");
        const auto back = exactCompare(depth, withRaw(depth, kW / 2 - 3, 0, 3, kH, 1.f), around, auditParams);
        Check(back.all == 0, "exact: an edge moving in shows sky, which is no surface");
    }
    {
        Check(exactCompare(hiddenChunk, depth, around, auditParams).all == 0, "exact: a surface that went away counts nothing: only what the culler removed from the frame with it on");
        Check(exactCompare(depth, withRaw(depth, 300, 100, 10, 10, 0.005f), around, auditParams).all == 0, "exact: a first-person pixel in the frame with the culler off counts nothing");
        Check(exactCompare(depth, withPatch(depth, 16, kH - 16, 4, 16, 1500.0), around, auditParams).all == 3 * 16, "exact: nor one beside a first-person pixel of the kept frame");
    }
    {
        auto reversed = auditParams;
        reversed.model[2] = 1.f;
        const auto flip = [](std::vector<float> image) {
            for (auto& value : image) value = 1.f - value;
            return image;
        };
        const auto r = exactCompare(flip(depth), flip(hiddenChunk), around, reversed);
        Check(r.all == 400 && r.wrong == 400 && r.perSphere.size() == 4 && r.perSphere[0] == 400 && r.perSphere[1] == 0, "exact: reversed depth counts the same");
    }
    {
        // A depth of another shape: the kept copy follows it.
        auto smaller = MakeDepth(device, kW / 2, kH / 2, std::vector<float>(std::size_t(kW / 2) * (kH / 2), 1.f));
        D3D11_TEXTURE2D_DESC bigger{}, small_{};
        marker.texture->GetDesc(&bigger);
        smaller.texture->GetDesc(&small_);
        Check(exactPass.Holds(bigger) && !exactPass.Holds(small_), "exact: it knows the shape it holds");
        Check(exactPass.Keep(smaller.texture, small_) && exactPass.Holds(small_) && !exactPass.Holds(bigger), "exact: a new shape is kept in a new copy");
        const auto r = exactCompare(depth, hiddenChunk, around, auditParams);
        Check(r.all == 400, "exact: and back to the first shape it still counts");
    }

    // ---- vertex reads ----
    struct FullVertex {
        float p[3];
        float pad[5];
    };
    const FullVertex vertices[] = {{{-10, 0, 5}, {}}, {{10, 2, 5}, {}}, {{0, -4, -5}, {}}};
    D3D11_BUFFER_DESC bufferDesc{};
    bufferDesc.ByteWidth = sizeof(vertices) + 64;
    bufferDesc.Usage = D3D11_USAGE_DEFAULT;
    bufferDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    std::vector<std::uint8_t> bytes(bufferDesc.ByteWidth, 0);
    std::memcpy(bytes.data() + 64, vertices, sizeof(vertices));
    D3D11_SUBRESOURCE_DATA initial{};
    initial.pSysMem = bytes.data();
    ID3D11Buffer* buffer{};
    Check(SUCCEEDED(device->CreateBuffer(&bufferDesc, &initial, &buffer)), "test vertex buffer");
    VertexReads reads;
    MeshBoxCache cache;
    Check(reads.Init(device, context), "vertex reads");
    MeshBoxCache::Key key;
    int shape = 0;
    key.shape = &shape;
    key.vertexBuffer = &shape;
    key.desc = Desc(8, 0x1 | 0x2, 4);
    key.bytes = sizeof(vertices);
    key.bound[3] = 12.f;
    float boxLo[3], boxHi[3];
    Check(cache.Look(key, boxLo, boxHi) == MeshBoxCache::Source::Request, "vertex reads: requested");
    VertexReads::Request request;
    request.key = key;
    request.buffer = buffer;
    request.offset = 64;
    Check(reads.Queue(request), "vertex reads: queued");
    bool have = false;
    for (int attempt = 0; attempt < 2000 && !have; ++attempt) {
        reads.Step(true, cache);
        have = cache.Look(key, boxLo, boxHi) == MeshBoxCache::Source::Have;
        context->Flush();
        Sleep(1);
    }
    Check(have && boxLo[0] == -10.f && boxHi[0] == 10.f && boxLo[1] == -4.f && boxHi[2] == 5.f && reads.BoxesMade() == 1, "vertex reads: the GPU copy gives the box, from the buffer's offset");
    // A bound the vertices do not fit: refused, once.
    auto refused = key;
    int shape2 = 0;
    refused.shape = &shape2;
    refused.bound[3] = 1.f;
    Check(cache.Look(refused, boxLo, boxHi) == MeshBoxCache::Source::Request, "vertex reads: second mesh requested");
    request.key = refused;
    reads.Queue(request);
    auto source = MeshBoxCache::Source::Waiting;
    for (int attempt = 0; attempt < 2000 && source == MeshBoxCache::Source::Waiting; ++attempt) {
        reads.Step(true, cache);
        source = cache.Look(refused, boxLo, boxHi);
        context->Flush();
        Sleep(1);
    }
    Check(source == MeshBoxCache::Source::Invalid && reads.BoxesInvalid() == 1, "vertex reads: vertices outside the bound give no box");
    // A range the buffer does not hold.
    auto outside = key;
    int shape3 = 0;
    outside.shape = &shape3;
    outside.bytes = 1 << 20;
    cache.Look(outside, boxLo, boxHi);
    request.key = outside;
    reads.Queue(request);
    reads.Step(true, cache);
    Check(cache.Look(outside, boxLo, boxHi) == MeshBoxCache::Source::Invalid, "vertex reads: a range outside the buffer gives no box, and no copy");
    // The box test off: the queue empties, its meshes asked again.
    auto later = key;
    int shape4 = 0;
    later.shape = &shape4;
    cache.Look(later, boxLo, boxHi);
    request.key = later;
    reads.Queue(request);
    reads.Step(false, cache);
    Check(cache.Look(later, boxLo, boxHi) == MeshBoxCache::Source::Request, "vertex reads: dropped with the box test off, asked again later");
    reads.Step(false, cache);
    // A full queue keeps no reference.
    buffer->AddRef();
    const ULONG before = buffer->Release();
    int overflowShape = 0;
    auto overflowKey = key;
    overflowKey.shape = &overflowShape;
    request.key = overflowKey;
    int queued = 0;
    while (reads.Queue(request)) ++queued;
    Check(queued == static_cast<int>(VertexReads::kMaxRequests), "vertex reads: the queue has a limit");
    reads.Step(false, cache);
    buffer->AddRef();
    Check(buffer->Release() == before, "vertex reads: every reference is released");
    buffer->Release();

    // ---- the pipeline guard ----
    {
        ID3D11RasterizerState* raster{};
        D3D11_RASTERIZER_DESC rasterDesc{};
        rasterDesc.FillMode = D3D11_FILL_SOLID;
        rasterDesc.CullMode = D3D11_CULL_BACK;
        device->CreateRasterizerState(&rasterDesc, &raster);
        context->RSSetState(raster);
        const D3D11_VIEWPORT viewport{1.f, 2.f, 30.f, 40.f, 0.01f, 1.f};
        context->RSSetViewports(1, &viewport);
        context->OMSetRenderTargets(0, nullptr, image.dsv);
        std::memcpy(boxPass.BeginUpload(), list.data(), sizeof(boxes::Box));
        boxPass.EndUpload();
        auto fill = reduce::MakeParams(area, tw, th, depthModel.Ndc(64.f), false, kDepthMin);
        // The target the box pass reads is another texture, as in the game's case once its own view is used: unbind the main depth first there.
        context->OMSetRenderTargets(0, nullptr, nullptr);
        ID3D11Texture2D* otherTexture{};
        auto otherDesc = D3D11_TEXTURE2D_DESC{};
        image.texture->GetDesc(&otherDesc);
        device->CreateTexture2D(&otherDesc, nullptr, &otherTexture);
        D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = DXGI_FORMAT_D32_FLOAT;
        dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        ID3D11DepthStencilView* otherDsv{};
        device->CreateDepthStencilView(otherTexture, &dsv, &otherDsv);
        context->OMSetRenderTargets(0, nullptr, otherDsv);
        const auto erode = boxes::MakeErodeParams(tw, th, depthModel.a, depthModel.b, camera.frustum.left, camera.frustum.right, camera.frustum.top, camera.frustum.bottom, 16.f, 64.f);
        boxPass.Draw(image.view, fill, erode, boxCamera.toClip, 1, 0);
        ID3D11RasterizerState* boundRaster{};
        context->RSGetState(&boundRaster);
        D3D11_VIEWPORT boundViewport{};
        UINT viewports = 1;
        context->RSGetViewports(&viewports, &boundViewport);
        ID3D11DepthStencilView* restored{};
        context->OMGetRenderTargets(0, nullptr, &restored);
        Check(boundRaster == raster, "the box pass leaves the rasterizer state as found");
        Check(viewports == 1 && boundViewport.Width == 30.f && boundViewport.MinDepth == 0.01f, "the box pass leaves the viewport as found");
        Check(restored == otherDsv, "the box pass leaves the depth target as found");
        ID3D11ComputeShader* boundCompute{};
        context->CSGetShader(&boundCompute, nullptr, nullptr);
        Check(boundCompute == nullptr, "the erosion leaves the compute shader as found");
        if (boundRaster) boundRaster->Release();
        if (restored) restored->Release();
        if (boundCompute) boundCompute->Release();
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->RSSetState(nullptr);
        otherDsv->Release();
        otherTexture->Release();
        raster->Release();
    }

    // ---- the GPU timer ----
    {
        GpuTimer timer;
        double ms = 0.0, total = 0.0;
        std::uint32_t spans = 0, totalSpans = 0;
        for (int i = 0; i < 40 && !totalSpans; ++i) {
            timer.Begin(device, context);
            reducePass.Run(image.view, params, 0);
            timer.End(context);
            context->Flush();
            Sleep(5);
            timer.Take(context, ms, spans);
            total += ms;
            totalSpans += spans;
        }
        Check(totalSpans > 0 && total >= 0.0, "the GPU timer gets its spans back without waiting");
    }
}

// ---- iFeedMode's engine-free parts -------------------------------------------------------------------------------------------------------------
void TestFeed() {
    Camera camera;
    camera.eye = {36864.f, -36864.f, 500.f};
    const auto clip = camera.WorldToClip();
    feed::Planes planes;
    Check(feed::MakePlanes(clip, camera.eye, planes) && !planes.all, "the frustum's planes from a camera");
    // Against the double-precision sphere test of the shadow compare: never out where it is in (one unit of slack covers float rounding), never in where it is out by more.
    std::mt19937 random(5);
    std::uniform_real_distribution<float> spread(-30000.f, 30000.f), height(-3000.f, 3000.f), radius(1.f, 2000.f);
    int lost = 0, extra = 0, inside = 0, boxLost = 0;
    for (int i = 0; i < 20000; ++i) {
        const float c[3] = {camera.eye[0] + spread(random), camera.eye[1] + spread(random), camera.eye[2] + height(random)};
        const float r = radius(random);
        const bool exact = SphereInFrustum(clip, c, r);
        inside += exact;
        if (exact && !feed::SphereTouches(planes, c, r, 1.f)) ++lost;
        if (feed::SphereTouches(planes, c, r, 0.f) && !SphereInFrustum(clip, c, r + 1.f)) ++extra;
        const float lo[3] = {c[0] - r, c[1] - r, c[2] - r}, hi[3] = {c[0] + r, c[1] + r, c[2] + r};
        if (exact && !feed::BoxTouches(planes, lo, hi, 1.f)) ++boxLost;
    }
    Check(inside > 1000 && inside < 19000, "the random spheres fall both inside and outside the frustum");
    Check(lost == 0 && boxLost == 0, "the feed's sphere and box tests never leave out what the exact test keeps");
    Check(extra == 0, "and keep nothing the exact test leaves out by more than the slack");
    // Behind the eye, beside it, past the far plane.
    const auto behind = camera.PointAt(0.0, 0.0, -500.0);
    const float behindC[3] = {static_cast<float>(behind[0]), static_cast<float>(behind[1]), static_cast<float>(behind[2])};
    Check(!feed::SphereTouches(planes, behindC, 100.f, feed::kSlack), "a sphere behind the eye is out");
    Check(feed::SphereTouches(feed::Widened(planes, 1024.f), behindC, 100.f, feed::kSlack), "and within a widened frustum's reach");
    Check(feed::SphereTouches(planes, behindC, 600.f, feed::kSlack), "a sphere around the eye is in");
    const float boxLo[3] = {behindC[0] - 50.f, behindC[1] - 50.f, behindC[2] - 50.f}, boxHi[3] = {behindC[0] + 50.f, behindC[1] + 50.f, behindC[2] + 50.f};
    Check(!feed::BoxTouches(planes, boxLo, boxHi, feed::kSlack), "a box behind the eye is out");
    const float nanBox[3] = {std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f};
    Check(feed::BoxTouches(planes, nanBox, boxHi, feed::kSlack) && feed::BoxWithin(camera.eye, nanBox, boxHi, 1.f), "a box that is no box is never left out");
    feed::Planes none;
    none.all = true;
    Check(feed::SphereTouches(none, behindC, 1.f, 0.f) && feed::BoxTouches(none, boxLo, boxHi, 0.f), "no frustum: everything touches");
    // Sweeps along a light: whichever way it points, what it can carry into the view.
    const float forward[3] = {1.f, 0.f, 0.f}, upward[3] = {0.f, 0.f, 1.f}, tooShort[3] = {0.1f, 0.f, 0.f};
    float unit[3];
    Check(feed::UnitDirection(forward, unit) && unit[0] == 1.f && unit[1] == 0.f, "a unit direction is trusted");
    Check(!feed::UnitDirection(tooShort, unit) && !feed::UnitDirection(nanBox, unit) && !feed::UnitDirection(nullptr, unit), "anything else is not");
    Check(feed::SphereSweepTouches(planes, behindC, 100.f, forward, 1000.f, feed::kSlack) && !feed::SphereSweepTouches(planes, behindC, 100.f, upward, 1000.f, feed::kSlack),
          "a sphere behind the eye swept along the view reaches it, swept up and down it does not");
    Check(feed::BoxSweepTouches(planes, boxLo, boxHi, forward, 1000.f, feed::kSlack) && !feed::BoxSweepTouches(planes, boxLo, boxHi, upward, 1000.f, feed::kSlack), "the same for a box");
    Check(feed::BoxSweepTouches(planes, nanBox, boxHi, upward, 1.f, 0.f) && feed::SphereSweepTouches(none, behindC, 1.f, upward, 1.f, 0.f), "no box or no frustum: never left out");
    // Ranges.
    const float nearLo[3] = {camera.eye[0] + 900.f, camera.eye[1], camera.eye[2] + 5000.f}, nearHi[3] = {camera.eye[0] + 1000.f, camera.eye[1] + 10.f, camera.eye[2] + 5100.f};
    Check(!feed::BoxWithin(camera.eye, nearLo, nearHi, 2000.f) && feed::BoxWithinColumn(camera.eye, nearLo, nearHi, 1000.f), "a roof high overhead: out of a 3D range, in the rain's column");
    Check(!feed::BoxWithinColumn(camera.eye, nearLo, nearHi, 899.f) && feed::BoxWithin(camera.eye, nearLo, nearHi, 6000.f), "ranges measure to the box's nearest point");

    // The static set and the main list.
    feed::StaticSet set;
    const auto at = [&](double ndcX, double ndcY, double d) {
        const auto p = camera.PointAt(ndcX, ndcY, d);
        return Bound{{static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])}, 50.f};
    };
    const ChunkId chunkA{0x0000E12Eu, 3}, chunkB{0x0000E12Eu, 4};
    set.Add(0xFD000003u, at(0.0, 0.0, 3000.0), &chunkA);   // a chunk in view, the table hides it
    set.Add(0xFD000004u, at(0.5, 0.0, 3000.0), &chunkB);   // a chunk in view, the table shows it
    set.Add(0x0001F2A3u, at(0.0, 0.0, 4000.0), nullptr);   // a reference in view
    set.Add(0x0001F2A4u, at(0.0, 0.0, -4000.0), nullptr);  // behind the eye
    set.Add(0x05000801u, at(-0.5, 0.5, 2000.0), nullptr);  // a plugin's reference in view: AddToCullingGroup looks it up in every file
    set.Add(0x0001F2A5u, Bound{{0.f, 0.f, 0.f}, 0.f}, nullptr);  // no bound yet
    set.Add(0x0001F2A6u, Bound{{std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f}, 10.f}, nullptr);
    set.Seal();
    Check(set.Size() == 7 && set.unknownBounds == 2 && set.chunks == 2 && set.expanded == 1, "the set counts unknown bounds, chunks and ids looked up in every file");
    Check(set.Contains(0x0001F2A3u) && set.Find(0xFD000004u) >= 0 && set.ids[static_cast<std::size_t>(set.Find(0xFD000004u))] == 0xFD000004u && !set.Contains(0x0001F2A7u) &&
              !set.Contains(0u),
          "the set's index");
    Check(set.placed.size() == 7 && set.ids[set.placed[1]] == 0xFD000004u && set.ids[set.placed[6]] == 0x0001F2A6u && set.chunk[set.placed[0]].index == 3,
          "placed: where each row went");
    {
        // Groups: rows of one grid cell together, every row in exactly one group, a group's sphere holding its rows, rows without a bound last.
        std::size_t covered = 0;
        bool holds = true, ordered = true;
        for (std::size_t g = 0; g < set.groups.size(); ++g) {
            const auto& group = set.groups[g];
            covered += group.count;
            if (g + 1 < set.groups.size()) ordered = ordered && group.first + group.count == set.groups[g + 1].first;
            for (std::size_t i = group.first; i < std::size_t(group.first) + group.count; ++i) {
                if (group.r < 0.f) {
                    holds = holds && set.r[i] < 0.f;
                    continue;
                }
                const float dx = set.x[i] - group.x, dy = set.y[i] - group.y, dz = set.z[i] - group.z;
                holds = holds && set.r[i] >= 0.f && std::sqrt(dx * dx + dy * dy + dz * dz) + set.r[i] <= group.r;
            }
        }
        Check(covered == set.Size() && ordered && holds && set.groups.back().r < 0.f, "the set's groups");
    }
    std::vector<std::uint32_t> out;
    std::vector<std::size_t> asked;
    const auto counts = feed::SelectMain(set, planes, feed::kSlack, [&](std::size_t i) {
        asked.push_back(i);
        return set.chunk[i].index == 3;
    }, out);
    Check(asked.size() == 4, "every row in view with a bound is asked of the table (chunks and references), unknown bounds never");
    Check(counts.fed == 5 && counts.hidden == 1 && counts.outside == 1 && counts.unknown == 2 && counts.expanded == 1, "the main list's counts");
    Check(std::ranges::find(out, 0xFD000003u) == out.end() && std::ranges::find(out, 0xFD000004u) != out.end() && std::ranges::find(out, 0x0001F2A4u) == out.end() &&
              std::ranges::find(out, 0x0001F2A5u) != out.end() && std::ranges::find(out, 0x0001F2A6u) != out.end(),
          "a hidden chunk and what is behind the eye stay out; unknown bounds go in");
    out.clear();
    Check(feed::SelectMain(set, none, 0.f, [](std::size_t) { return false; }, out).fed == 7, "no frustum: every id goes in");
    out.clear();
    Check(feed::SelectSphere(set, camera.eye, 3100.f, out) == 4 && std::ranges::find(out, 0xFD000003u) != out.end() && std::ranges::find(out, 0xFD000004u) == out.end() && std::ranges::find(out, 0x0001F2A3u) == out.end(), "the sun's range: within 3,100 units of the bound, unknown bounds always");
    out.clear();
    Check(feed::SelectColumn(set, camera.eye, 100000.f, out) == 7, "the rain's column takes all within its range");
    out.clear();
    feed::Sweep down;
    Check(feed::MakeSweep(upward, down) && down.dir[2] == -1.f && down.sinElevation == 1.f && down.oneWay, "a light pointing up: shadows fall down it all the same");
    Check(feed::SelectCasters(set, planes, down, feed::kStaticRelief, 100000.f, 0.f, out) == 6 && std::ranges::find(out, 0x0001F2A4u) == out.end(),
          "the sun's casters: what a sweep down the light brings into the view; behind the eye under a vertical sun stays out");
    out.clear();
    Check(feed::SelectCasters(set, feed::ShadowPlanes(planes, 0.f, 3100.f), down, feed::kStaticRelief, 100000.f, 0.f, out) == 5 && std::ranges::find(out, 0x0001F2A3u) == out.end(),
          "and only before the shadow distance");
    out.clear();
    Check(feed::SelectCasters(set, planes, down, feed::kStaticRelief, 100000.f, 0.02f, out) == 3 && std::ranges::find(out, 0x05000801u) != out.end() &&
              std::ranges::find(out, 0x0001F2A5u) != out.end(),
          "the size cut: small for their distance throw no shadow; unknown bounds always stay");
    // The sweep: down the light only, as far as the caster's height and the relief below carry it.
    feed::Sweep tilted, level;
    const float tiltedLight[3] = {0.6f, 0.f, -0.8f}, levelLight[3] = {0.f, 1.f, 0.f};
    Check(feed::MakeSweep(tiltedLight, tilted) && Close(tilted.dir[2], -0.8, 1e-6) && Close(tilted.sinElevation, 0.8, 1e-6) && tilted.oneWay, "a light pointing down is taken as it is");
    Check(feed::MakeSweep(levelLight, level) && !level.oneWay && !feed::MakeSweep(tooShort, level), "a level light sweeps both ways; no unit vector, no sweep");
    feed::Sweep half;
    half.sinElevation = 0.5f;
    Check(Close(feed::SweepLength(half, 100.f, 900.f, 100000.f), 2000.0, 1e-3) && feed::SweepLength(half, 100.f, 900.f, 1500.f) == 1500.f &&
              Close(feed::SweepLength(level, 100.f, 900.f, 100000.f), 1000.0 / feed::kFlatSun, 1e-1),
          "a shadow's length: height and relief over the sun's rise, at most the cap, a level sun at the flat floor");
    const auto overhead = camera.PointAt(0.0, 0.0, 3000.0), underfoot = camera.PointAt(0.0, 0.0, 3000.0);
    const float above[3] = {static_cast<float>(overhead[0]), static_cast<float>(overhead[1]), static_cast<float>(overhead[2]) + 3000.f};
    const float below[3] = {static_cast<float>(underfoot[0]), static_cast<float>(underfoot[1]), static_cast<float>(underfoot[2]) - 3000.f};
    const float reach = feed::SweepLength(down, 100.f, feed::kStaticRelief, 100000.f);
    Check(!feed::SphereTouches(planes, above, 50.f, feed::kSlack) && feed::SphereSweepTouches(planes, above, 50.f, down, reach, feed::kSlack) &&
              !feed::SphereSweepTouches(planes, above, 50.f, down, feed::SweepLength(down, 100.f, 0.f, 100000.f), feed::kSlack),
          "above the view: its shadow falls into it with the relief below, not without");
    Check(!feed::SphereSweepTouches(planes, below, 50.f, down, reach, feed::kSlack) && feed::SphereSweepTouches(planes, below, 50.f, upward, reach, feed::kSlack),
          "below the view: a shadow down the light never comes up into it (the both-ways sweep would take it)");
    const float boxAboveLo[3] = {above[0] - 50.f, above[1] - 50.f, above[2] - 50.f}, boxAboveHi[3] = {above[0] + 50.f, above[1] + 50.f, above[2] + 50.f};
    const float boxBelowLo[3] = {below[0] - 50.f, below[1] - 50.f, below[2] - 50.f}, boxBelowHi[3] = {below[0] + 50.f, below[1] + 50.f, below[2] + 50.f};
    Check(feed::BoxSweepTouches(planes, boxAboveLo, boxAboveHi, down, reach, feed::kSlack) && !feed::BoxSweepTouches(planes, boxBelowLo, boxBelowHi, down, reach, feed::kSlack),
          "the same for boxes");
    // The sun's planes: the far plane at the shadow distance, the sides out by the margin.
    const auto farPoint = camera.PointAt(0.0, 0.0, 5000.0), sidePoint = camera.PointAt(1.0, 0.0, 2000.0);
    const float farC[3] = {static_cast<float>(farPoint[0]), static_cast<float>(farPoint[1]), static_cast<float>(farPoint[2])};
    const float sideC[3] = {static_cast<float>(sidePoint[0]), static_cast<float>(sidePoint[1]) - 200.f, static_cast<float>(sidePoint[2])};
    Check(feed::SphereTouches(planes, farC, 10.f, 0.f) && !feed::SphereTouches(feed::ShadowPlanes(planes, 0.f, 3000.f), farC, 10.f, 0.f) &&
              feed::SphereTouches(feed::ShadowPlanes(planes, 0.f, 6000.f), farC, 10.f, 0.f),
          "the shadow distance is the sun's far plane");
    Check(!feed::SphereTouches(planes, sideC, 10.f, 0.f) && feed::SphereTouches(feed::ShadowPlanes(planes, feed::kShadowSide, 3000.f), sideC, 10.f, 0.f),
          "and kShadowSide beside the view counts");
    set.Clear();
    Check(set.Size() == 0 && !set.Contains(0x0001F2A3u) && set.unknownBounds == 0, "a cleared set holds nothing");
    {
        // The grouped main list against every row tested on its own: the same ids, whatever groups were taken or dropped whole.
        feed::StaticSet many;
        std::mt19937 rows(11);
        std::uniform_real_distribution<float> place(-40000.f, 40000.f), rise(-2000.f, 2000.f), size(1.f, 600.f);
        for (std::uint32_t i = 0; i < 6000; ++i)
            many.Add(0x00100000u + i, Bound{{camera.eye[0] + place(rows), camera.eye[1] + place(rows), camera.eye[2] + rise(rows)}, i % 97 == 0 ? 0.f : size(rows)}, nullptr);
        many.Seal();
        std::vector<std::uint32_t> grouped, single;
        const auto manyCounts = feed::SelectMain(many, planes, feed::kSlack, [](std::size_t) { return false; }, grouped);
        for (std::size_t i = 0; i < many.Size(); ++i) {
            const float c[3] = {many.x[i], many.y[i], many.z[i]};
            if (many.r[i] < 0.f || feed::SphereTouches(planes, c, many.r[i], feed::kSlack)) single.push_back(many.ids[i]);
        }
        std::ranges::sort(grouped);
        std::ranges::sort(single);
        Check(grouped == single && manyCounts.fed + manyCounts.outside == many.Size() && many.groups.size() > 50, "the grouped main list is every row's own test");
        // The same set read again: placed tells each row where it went.
        bool placedRight = true;
        for (std::uint32_t k = 0; k < 6000; ++k) placedRight = placedRight && many.ids[many.placed[k]] == 0x00100000u + k;
        Check(placedRight, "placed holds for a large set");
    }

    // The per-cell policy and its switch.
    feed::CellPolicy policy;
    const auto warnings = policy.Parse("# lab policy\n0000E098 table\n0000dd1c feed # a comment\ndefault vanilla\nzz feed\n0000E099 fast\n0000E098 vanilla\n");
    Check(warnings.size() == 2 && policy.Size() == 2 && policy.For(0x0000E098u) == feed::CellRun::Vanilla && policy.For(0x0000DD1Cu) == feed::CellRun::Feed &&
              policy.For(0x12345u) == feed::CellRun::Vanilla && policy.Default() == feed::CellRun::Vanilla,
          "the policy file: cells, a default, the last line for a cell twice, a warning per bad line");
    feed::CellPolicy empty;
    Check(empty.Parse("").empty() && empty.For(0x0000E098u) == feed::CellRun::Feed, "no policy: the feed everywhere");
    feed::PolicySwitch flip;
    Check(!flip.Step(0, feed::CellRun::Table, 1000.f) && !flip.started, "no known cell: nothing starts");
    Check(flip.Step(0x10u, feed::CellRun::Feed, 10.f) && flip.active == feed::CellRun::Feed, "the first known cell sets the run at once");
    // At an edge: the camera goes back and forth over it, a few units inside each cell, for far longer than the dwell: no switch until the long dwell in one cell.
    int switches = 0;
    for (std::uint32_t frame = 0; frame < 2000; ++frame) {
        const bool other = (frame / 40) % 2 == 1;
        switches += flip.Step(other ? 0x11u : 0x10u, other ? feed::CellRun::Table : feed::CellRun::Feed, 20.f) ? 1 : 0;
    }
    Check(switches == 0 && flip.active == feed::CellRun::Feed, "back and forth over a cell edge: no flapping");
    for (std::uint32_t frame = 0; frame < feed::PolicySwitch::kDwell + 1; ++frame) switches += flip.Step(0x11u, feed::CellRun::Table, 500.f) ? 1 : 0;
    Check(switches == 1 && flip.active == feed::CellRun::Table, "well inside the next cell for the dwell: one switch");
    for (std::uint32_t frame = 0; frame < feed::PolicySwitch::kDwell + 1; ++frame) switches += flip.Step(0x10u, feed::CellRun::Feed, 500.f) ? 1 : 0;
    Check(switches == 1, "and not back before the hold");
    for (std::uint32_t frame = 0; frame < feed::PolicySwitch::kHold; ++frame) switches += flip.Step(0x10u, feed::CellRun::Feed, 500.f) ? 1 : 0;
    Check(switches == 2 && flip.active == feed::CellRun::Feed, "after the hold it may");
    for (std::uint32_t frame = 0; frame < feed::PolicySwitch::kLongDwell + 1; ++frame) switches += flip.Step(0x12u, feed::CellRun::Vanilla, 10.f) ? 1 : 0;
    Check(switches == 3 && flip.active == feed::CellRun::Vanilla, "near an edge for the long dwell: it switches all the same");
    Check(!flip.Step(0, feed::CellRun::Table, 1000.f) && flip.active == feed::CellRun::Vanilla, "a camera in no known cell keeps the run");

    // Ids the engine looks up in every file: one of each low 24 bits stays; chunks and Fallout4.esm's ids are left alone.
    std::vector<std::uint32_t> twins{0xFD000801u, 0x05000801u, 0x00000801u, 0x06000801u, 0x05000802u}, twinScratch;
    feed::DropExpandedTwins(twins, twinScratch);
    const auto twinCount = std::ranges::count(twins, 0x05000801u) + std::ranges::count(twins, 0x06000801u);
    Check(twins.size() == 4 && twinCount == 1 && std::ranges::count(twins, 0xFD000801u) == 1 && std::ranges::count(twins, 0x00000801u) == 1 && std::ranges::count(twins, 0x05000802u) == 1,
          "two ids the engine would expand onto each other become one");

    // The visibility callbacks: their ids from a scatter table laid out as the engine's (0x20 bytes an entry, its chain's next at +0x18, a free slot's next null).
    {
        struct CallbackEntry {
            std::uint32_t id{0}, pad{0};
            std::uint64_t function{0}, argument{0};
            const void* next{nullptr};
        };
        static_assert(sizeof(CallbackEntry) == 0x20 && offsetof(CallbackEntry, next) == 0x18);
        std::array<CallbackEntry, 8> table{};
        const void* chainEnd = &table;  // the engine's sentinel: anything not null
        table[1] = {0x0000ABCDu, 0, 1, 2, chainEnd};
        table[3] = {0x0100BEEFu, 0, 1, 2, &table[6]};
        table[6] = {0x00001234u, 0, 1, 2, chainEnd};
        table[5] = {0x77777777u, 0, 1, 2, nullptr};  // a free slot keeps an old id
        feed::CallbackIds callbacks;
        callbacks.Read(reinterpret_cast<const std::byte*>(table.data()), static_cast<std::uint32_t>(table.size()), sizeof(CallbackEntry), offsetof(CallbackEntry, next));
        Check(callbacks.Size() == 3 && callbacks.Ids().front() == 0x00001234u && callbacks.Contains(0x0000ABCDu) && callbacks.Contains(0x0100BEEFu) &&
                  !callbacks.Contains(0x77777777u) && !callbacks.Contains(0u),
              "the callback ids: the slots in use, sorted; a free slot's old id is none of them");
        callbacks.Read(nullptr, 0, sizeof(CallbackEntry), offsetof(CallbackEntry, next));
        Check(callbacks.Size() == 0 && !callbacks.Contains(0x0000ABCDu), "an empty map: no callback ids");
        // Many ids: the filter never answers no for an id in the set, and the answer is the set's.
        std::vector<CallbackEntry> large(4096);
        std::mt19937 draw(23);
        std::vector<std::uint32_t> inSet;
        for (std::size_t i = 0; i < large.size(); i += 3) {
            large[i].id = draw();
            large[i].next = chainEnd;
            inSet.push_back(large[i].id);
        }
        callbacks.Read(reinterpret_cast<const std::byte*>(large.data()), static_cast<std::uint32_t>(large.size()), sizeof(CallbackEntry), offsetof(CallbackEntry, next));
        std::ranges::sort(inSet);
        bool exact = callbacks.Size() == static_cast<std::size_t>(std::unique(inSet.begin(), inSet.end()) - inSet.begin());
        for (const auto& entry : large)
            if (entry.next) exact = exact && callbacks.Contains(entry.id);
        for (int i = 0; i < 20000; ++i) {
            const std::uint32_t id = draw();
            exact = exact && callbacks.Contains(id) == std::binary_search(inSet.begin(), inSet.end(), id);
        }
        Check(exact, "the callback ids' filter: exact against the sorted ids");
        // What a list feeds of them: an id the engine looks up in every file is fed through its twin; Fallout4.esm's ids and chunks are no one's twins.
        const std::vector<std::uint32_t> list{0xFD000001u, 0x0000ABCDu, 0x0200BEEFu};
        Check(feed::CountNotFed(list, {0x0000ABCDu, 0x0100BEEFu, 0x00001234u}) == 1 && feed::CountNotFed(list, {0x0000BEEFu, 0x05000001u}) == 2 &&
                  feed::CountNotFed({}, {0x0000ABCDu}) == 1 && feed::CountNotFed(list, {}) == 0,
              "the landscape not fed: twins count as fed, others do not");
        // A landscape row goes in as an unknown bound (ReadStaticSet): fed even where its node's bound would be behind the eye.
        feed::StaticSet ground;
        ground.Add(0x0000ABCDu, Bound{{0.f, 0.f, 0.f}, 0.f}, nullptr);
        ground.Add(0x0001F2B0u, at(0.0, 0.0, -4000.0), nullptr);
        ground.Seal();
        std::vector<std::uint32_t> fed;
        const auto groundCounts = feed::SelectMain(ground, planes, feed::kSlack, [](std::size_t) { return false; }, fed);
        Check(fed.size() == 1 && fed[0] == 0x0000ABCDu && groundCounts.unknown == 1 && feed::CountNotFed(fed, {0x0000ABCDu}) == 0,
              "a landscape row is fed whatever the view; what is behind the eye is not");
        Check(feed::TerrainOk(true, true, 25) && !feed::TerrainOk(true, true, 0) && feed::TerrainOk(true, false, 0) && feed::TerrainOk(false, true, 0),
              "exteriors: the feed answers only with landscape rows in the set; interiors and an unread set do not ask");
    }

    // The id index keeps the first of a repeated id.
    feed::IdIndex index;
    index.Build({7u, 9u, 7u, 0u, 11u});
    Check(index.Find(7u) == 0 && index.Find(9u) == 1 && index.Find(11u) == 4 && index.Find(0u) == -1 && index.Find(8u) == -1, "the id index");

    // The id log: from a mark, across threads, and when it runs out.
    feed::IdLog idLog;
    const auto mark = idLog.Head();
    std::vector<std::thread> writers;
    for (std::uint32_t t = 0; t < 4; ++t)
        writers.emplace_back([&idLog, t] {
            for (std::uint32_t i = 0; i < 1000; ++i) idLog.Push(t * 1000 + i + 1);
        });
    for (auto& writer : writers) writer.join();
    std::vector<std::uint32_t> seen;
    Check(idLog.Read(mark, [&](std::uint32_t id, std::uintptr_t) { seen.push_back(id); }) && seen.size() == 4000, "four threads' ids all read back");
    std::ranges::sort(seen);
    Check(std::adjacent_find(seen.begin(), seen.end()) == seen.end() && seen.front() == 1 && seen.back() == 4000, "each once");
    const auto later = idLog.Head();
    for (std::uint32_t i = 0; i < feed::IdLog::kSlots + 5; ++i) idLog.Push(i + 1);
    std::uint32_t called = 0;
    Check(!idLog.Read(later, [&](std::uint32_t, std::uintptr_t) { ++called; }) && called == 0, "a log that ran out says so: the set is read again");
    const auto fresh = idLog.Head();
    idLog.Push(42u);
    seen.clear();
    Check(idLog.Read(fresh, [&](std::uint32_t id, std::uintptr_t) { seen.push_back(id); }) && seen.size() == 1 && seen[0] == 42u, "and reads again from a newer mark");
    {
        // Each id with the node the engine mapped it to: from several threads no id is ever read with another push's node.
        feed::IdLog pairs;
        const auto pairMark = pairs.Head();
        const auto nodeOf = [](std::uint32_t id) { return (std::uintptr_t{id} * 0x10001u + 0x7FF612340000ull) & feed::IdLog::kNodeBits; };
        std::vector<std::thread> pushers;
        for (std::uint32_t t = 0; t < 4; ++t)
            pushers.emplace_back([&pairs, &nodeOf, t] {
                for (std::uint32_t i = 0; i < 1000; ++i) pairs.Push(t * 1000 + i + 1, reinterpret_cast<const void*>(nodeOf(t * 1000 + i + 1)));
            });
        for (auto& pusher : pushers) pusher.join();
        std::uint32_t read = 0, wrong = 0;
        Check(pairs.Read(pairMark, [&](std::uint32_t id, std::uintptr_t node) {
                  ++read;
                  if (node != nodeOf(id)) ++wrong;
              }) && read == 4000 && wrong == 0,
              "the id log hands each id back with its own node");
        // A logged id already in the set (cull-feed C1): with the row's own node the set answers for it; with another node the engine has mapped the id anew since
        // the set was read, and the id is fed unculled (and by no row) until the next read. An id the set does not hold goes in as ever.
        int nodes[4]{};
        feed::StaticSet held;
        held.Add(0xFD000010u, at(0.0, 0.0, 3000.0), &chunkA, &nodes[0]);
        held.Add(0xFD000011u, at(0.0, 0.0, -4000.0), &chunkB, &nodes[1]);  // behind the eye
        held.Add(0x0001F300u, at(0.5, 0.0, 3000.0), nullptr, &nodes[2]);
        held.Seal();
        feed::IdLog relog;
        const auto setMark = relog.Head();
        relog.Push(0xFD000010u, &nodes[0]);  // registered again with the node the set has: nothing changed
        relog.Push(0xFD000011u, &nodes[3]);  // another cell's chunk under the same id: a new node
        relog.Push(0x0001F300u, &nodes[2]);
        relog.Push(0x0001F300u, &nodes[3]);  // a reference whose 3D came back as a new node
        relog.Push(0x0001F300u, &nodes[2]);
        relog.Push(0x0001F301u, &nodes[3]);  // not in the set
        relog.Push(0x0001F301u, &nodes[3]);
        relog.Push(0u, &nodes[3]);
        std::vector<std::uint32_t> logged, stale;
        Check(feed::TakeLogged(relog, setMark, held, logged, stale), "the log is read against the set");
        std::ranges::sort(logged);
        Check(logged == std::vector<std::uint32_t>{0x0001F300u, 0x0001F301u, 0xFD000011u}, "logged ids to feed: those not in the set and those the set holds with another node, each once");
        Check(stale == std::vector<std::uint32_t>{0x0001F300u, 0xFD000011u}, "the ids whose row is another node's, sorted");
        // The frame's list: the stale rows' ids leave what the rows gave and come back once with the log's, in view or not, hidden by the table or not.
        std::vector<std::uint32_t> list;
        feed::SelectMain(held, planes, feed::kSlack, [&](std::size_t i) { return held.ids[i] == 0x0001F300u; }, list);
        Check(std::ranges::find(list, 0xFD000011u) == list.end() && std::ranges::find(list, 0x0001F300u) == list.end() && std::ranges::find(list, 0xFD000010u) != list.end(),
              "before: the old rows answer (one behind the eye, one hidden by the table)");
        feed::DropIds(list, stale);
        list.insert(list.end(), logged.begin(), logged.end());
        Check(std::ranges::count(list, 0xFD000011u) == 1 && std::ranges::count(list, 0x0001F300u) == 1 && std::ranges::count(list, 0xFD000010u) == 1 &&
                  std::ranges::count(list, 0x0001F301u) == 1,
              "after: an id mapped to a new node is fed whatever its old row says, each id once");
        std::vector<std::uint32_t> twice{5u, 3u, 9u, 3u, 7u};
        feed::DropIds(twice, {3u, 7u});
        Check(twice == std::vector<std::uint32_t>{5u, 9u}, "DropIds takes every copy out and keeps the order of the rest");
        feed::DropIds(twice, {});
        Check(twice.size() == 2, "nothing to drop: the list stays");
        // Unchanged since the set: nothing is fed from the log, nothing is stale.
        feed::IdLog same;
        same.Push(0xFD000010u, &nodes[0]);
        same.Push(0x0001F300u, &nodes[2]);
        Check(feed::TakeLogged(same, 0, held, logged, stale) && logged.empty() && stale.empty(), "ids logged with the nodes the set holds: the set answers for them");
        for (std::uint32_t i = 0; i < feed::IdLog::kSlots + 1; ++i) same.Push(i + 1, &nodes[0]);
        Check(!feed::TakeLogged(same, 0, held, logged, stale), "a log that ran out: the set must be read");
    }

    // The per-second lines.
    feed::FeedHistory history(4);
    feed::FeedSecond second;
    second.frames = 60;
    second.replaced = 50;
    second.umbra = 10;
    second.staticMs = 5.0;
    second.dynamicMs = 10.0;
    second.fed = 50000;
    second.hidden = 20000;
    history.Push(second);
    const auto text = history.Text();
    Check(text.find("cull.feed.frameMs.static=0.1000") != std::string::npos && text.find("cull.feed.frameMs.dynamic=0.2000") != std::string::npos &&
              text.find("cull.feed.perSecond.umbra=10") != std::string::npos && text.find("cull.feed.perFrame.fed=1000") != std::string::npos &&
              text.find("cull.feed.history=0 60 50 10") != std::string::npos,
          "the feed's lines per second");
}

// ---- the seat's key gate and entry switch ------------------------------------------------------------------------------------------------------
struct GateObject {
    std::array<std::byte, 0x160> before{};
    std::uintptr_t camera{0};
};
std::atomic<int> g_gateHookCalls{0}, g_gateOriginalCalls{0};
__declspec(noinline) std::uint64_t GateOriginal(void* a, void* b, void* c, void* d, std::uint64_t e, std::uint64_t f) {
    ++g_gateOriginalCalls;
    return reinterpret_cast<std::uintptr_t>(a) ^ (reinterpret_cast<std::uintptr_t>(b) << 1) ^ (reinterpret_cast<std::uintptr_t>(c) << 2) ^ (reinterpret_cast<std::uintptr_t>(d) << 3) ^
           (e << 4) ^ (f << 5);
}
__declspec(noinline) std::uint64_t GateHook(void* a, void* b, void* c, void* d, std::uint64_t e, std::uint64_t f) {
    ++g_gateHookCalls;
    return GateOriginal(a, b, c, d, e, f) + 1;
}
volatile std::uint64_t g_switchSink = 0;
__declspec(noinline) std::uint64_t SwitchTarget(std::uint64_t a) {
    g_switchSink = g_switchSink + a;
    return a * 3 + 1;
}
__declspec(noinline) std::uint64_t SwitchReplacement(std::uint64_t a) {
    g_switchSink = g_switchSink + 2 * a;
    return 7;
}

void TestCodeGate() {
    using GateFn = std::uint64_t (*)(void*, void*, void*, void*, std::uint64_t, std::uint64_t);
    KeyGate gate;
    Check(gate.Build(0x160, reinterpret_cast<const void*>(&GateHook)) && gate.Ready() && gate.Key() == KeyGate::kNever, "the key gate builds, keyed to nothing");
    *gate.OriginalSlot() = reinterpret_cast<std::uintptr_t>(&GateOriginal);
    const auto through = reinterpret_cast<GateFn>(const_cast<void*>(gate.Entry()));
    GateObject group;
    group.camera = 0x12345678;
    void* b = &g_gateHookCalls;
    void* c = &g_gateOriginalCalls;
    void* d = &group.before;
    const auto expected = GateOriginal(&group, b, c, d, 0x1111, 0x2222);
    g_gateHookCalls = 0;
    g_gateOriginalCalls = 0;
    Check(through(&group, b, c, d, 0x1111, 0x2222) == expected && g_gateOriginalCalls == 1 && g_gateHookCalls == 0, "another key: straight to the original, all six arguments intact");
    gate.SetKey(0x12345678);
    Check(through(&group, b, c, d, 0x1111, 0x2222) == expected + 1 && g_gateHookCalls == 1 && g_gateOriginalCalls == 2, "the key: through the hook, all six arguments intact");
    group.camera = 0x12345679;
    Check(through(&group, b, c, d, 0x1111, 0x2222) == expected && g_gateHookCalls == 1, "the field is read at every call");

    // The switch, on a hook of our own in this process.
    const auto entry = reinterpret_cast<std::uintptr_t>(&SwitchTarget);
    using SwitchFn = std::uint64_t (*)(std::uint64_t);
    volatile SwitchFn call = &SwitchTarget;
    EntrySwitch entrySwitch;
    if (!entrySwitch.CaptureOriginal(entry)) {
        std::printf("NOTE: the switch test's function is not 8-byte aligned here; the switch was not tested\n");
        return;
    }
    std::uint8_t prologue[8];
    std::memcpy(prologue, reinterpret_cast<const void*>(entry), sizeof(prologue));
    std::uintptr_t original = 0;
    const auto hooked = HookEntry(entry, std::span<const std::uint8_t>(prologue, 5), reinterpret_cast<const void*>(&SwitchReplacement), false, &original);
    Check(static_cast<bool>(hooked) && hooked.status == HookResult::Status::Installed, "a hook of our own goes in");
    Check(entrySwitch.CaptureHooked() && entrySwitch.Ready() && entrySwitch.Hooked(), "the switch knows both states");
    Check(call(5) == 7, "hooked");
    Check(entrySwitch.Set(false) && !entrySwitch.Hooked() && call(5) == 16, "out: the function runs as it was");
    Check(entrySwitch.Set(false) && call(5) == 16, "out again: nothing changes");
    Check(entrySwitch.Set(true) && entrySwitch.Hooked() && call(5) == 7, "back in");
    Check(reinterpret_cast<SwitchFn>(original)(5) == 16, "the hook's original still runs the function");
    // Someone else's bytes at the entry: the switch stops and leaves them.
    std::uint64_t ours = 0, foreign = 0;
    std::memcpy(&ours, reinterpret_cast<const void*>(entry), 8);
    foreign = ours ^ 0x0000FF0000000000ull;
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void*>(entry), 8, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(reinterpret_cast<void*>(entry), &foreign, 8);
    Check(!entrySwitch.Set(false) && entrySwitch.Broken(), "foreign bytes: the switch refuses for good");
    std::uint64_t now = 0;
    std::memcpy(&now, reinterpret_cast<const void*>(entry), 8);
    Check(now == foreign, "and leaves them as they are");
    std::memcpy(reinterpret_cast<void*>(entry), &ours, 8);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(entry), 8, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(entry), 8);
    Check(call(5) == 7 && !entrySwitch.Set(true), "the hook is back in by hand; the switch stays off");
}

// ---- the seat's entry for the bench: three functions of AddP1FadeNode's shape, hooked here as the plugin hooks the game's ---------------------
volatile std::uint64_t g_benchSeat = 0;
__declspec(noinline) std::uint64_t BenchSeatPlain(void* group, void* node, void*) {
    g_benchSeat = g_benchSeat + reinterpret_cast<std::uintptr_t>(node);
    return reinterpret_cast<std::uintptr_t>(group) + 1;
}
__declspec(noinline) std::uint64_t BenchSeatOld(void* group, void* node, void*) {
    g_benchSeat = g_benchSeat + reinterpret_cast<std::uintptr_t>(node) + 1;
    return reinterpret_cast<std::uintptr_t>(group) + 2;
}
__declspec(noinline) std::uint64_t BenchSeatGated(void* group, void* node, void*) {
    g_benchSeat = g_benchSeat + reinterpret_cast<std::uintptr_t>(node) + 2;
    return reinterpret_cast<std::uintptr_t>(group) + 3;
}
struct BenchSeatState {
    std::atomic<bool> sampling{false}, live{true};
    std::atomic<const void*> camera{reinterpret_cast<const void*>(0x2000)};
    std::uintptr_t original{0};
};
BenchSeatState& BenchSeat() {
    static auto* state = new BenchSeatState;  // as the plugin's S(): a function-local static
    return *state;
}
// FadeThunk's path (iSeatHook=0) for a call of another group, as the plugin has it.
std::uint64_t BenchOldThunk(void* group, void* node, void* sub) {
    using Fn = std::uint64_t (*)(void*, void*, void*);
    auto& s = BenchSeat();
    const bool timed = s.sampling.load(std::memory_order_relaxed);
    const std::uint64_t begin = timed ? __rdtsc() : 0;
    if (!s.live.load(std::memory_order_acquire) || !group || !node ||
        *reinterpret_cast<const void* const*>(static_cast<const std::byte*>(group) + 0x160) != s.camera.load(std::memory_order_relaxed)) {
        if (timed) g_benchSeat = g_benchSeat + (__rdtsc() - begin);
        return reinterpret_cast<Fn>(s.original)(group, node, sub);
    }
    return reinterpret_cast<Fn>(s.original)(group, node, sub) + 1;
}
std::uintptr_t g_benchGateOriginal = 0;
// What the gate lets through (iSeatHook=1, the main view): a thunk that only calls on. The seat's decision itself is timed in game.
std::uint64_t BenchGateThunk(void* group, void* node, void* sub) {
    using Fn = std::uint64_t (*)(void*, void*, void*);
    return reinterpret_cast<Fn>(g_benchGateOriginal)(group, node, sub) + 1;
}

// Offline measure of the CPU paths, for comparing builds: not a test, the numbers go to the console. Run alone on a quiet machine.
int RunBench() {
    using BenchClock = std::chrono::steady_clock;
    volatile std::uint64_t sink = 0;
    const auto report = [](const char* what, BenchClock::time_point begin, std::uint64_t calls) {
        const double ns = std::chrono::duration<double, std::nano>(BenchClock::now() - begin).count() / static_cast<double>(calls);
        std::printf("%-58s %9.1f ns per call\n", what, ns);
        return ns;
    };
    constexpr std::uint32_t kObjects = 2000, kPasses = 500;
    constexpr std::uint64_t kCalls = std::uint64_t{kObjects} * kPasses;
    // Objects spread over a block of memory, as nodes are, visited in an order that is not theirs.
    std::vector<std::array<std::byte, 512>> nodes(kObjects);
    std::vector<std::uint32_t> order(kObjects);
    std::vector<std::array<float, 4>> bounds(kObjects);
    std::mt19937 random(11);
    std::uniform_real_distribution<float> tangentX(-0.6f, 0.6f), tangentY(-0.35f, 0.35f), distance(300.f, 9000.f), radius(30.f, 900.f);
    Camera camera;
    camera.eye = {36864.f, -36864.f, 500.f};
    for (std::uint32_t i = 0; i < kObjects; ++i) {
        order[i] = i;
        const float d = distance(random);
        const auto p = camera.PointAt(tangentX(random) / 0.7, tangentY(random) / 0.4, d);
        bounds[i] = {static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2]), radius(random)};
    }
    std::shuffle(order.begin(), order.end(), random);

    double cachedNs = 0.0, testNs = 0.0, buildMicros = 0.0, boxNs = 0.0;
    {
        VerdictCache cache;
        for (std::uint32_t i = 0; i < kObjects; ++i) cache.Visible(&nodes[i], 1000, 64);
        const auto begin = BenchClock::now();
        std::uint64_t hits = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) hits += cache.Look(&nodes[i], bounds[i].data(), 1000, 1) == VerdictCache::Cached::Visible;
        cachedNs = report("VerdictCache::Look, visible", begin, kCalls);
        sink = sink + hits;
    }
    {
        VerdictCache cache;
        for (std::uint32_t i = 0; i < kObjects; ++i) cache.Hidden(&nodes[i], bounds[i].data(), 1000, 64, 1);
        const auto begin = BenchClock::now();
        std::uint64_t hits = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) hits += cache.Look(&nodes[i], bounds[i].data(), 1000, 1) == VerdictCache::Cached::Hidden;
        report("VerdictCache::Look, hidden (bound and view in the key)", begin, kCalls);
        sink = sink + hits;
    }
    {
        // How many of the objects are tested a frame: the old period of 1 + hash % 8 against a fixed period of 8.
        VerdictCache cache;
        std::uint64_t tests = 0;
        for (std::uint32_t frame = 100; frame < 100 + 64 * 8; ++frame)
            for (std::uint32_t i = 0; i < kObjects; ++i)
                if (cache.Look(&nodes[i], bounds[i].data(), frame, 1) == VerdictCache::Cached::None) {
                    ++tests;
                    cache.Visible(&nodes[i], frame, 8);
                }
        std::printf("%-58s %9.3f of the objects a frame (the old period: 0.340)\n", "tested with iVisibleRetest=8", static_cast<double>(tests) / (64.0 * 8.0) / kObjects);
    }
    const auto grid = WallGrid(camera, 128, 64, 2000.0, -1.0, 1.0);
    Pyramid pyramid;
    {
        const auto begin = BenchClock::now();
        for (int i = 0; i < 200; ++i) sink = sink + pyramid.Build(grid, camera.WorldToClip(), camera.Depth(), camera.eye, 64.f);
        buildMicros = report("Pyramid::Build 128x64, the same camera", begin, 200) / 1000.0;
    }
    {
        Camera moved = camera;
        moved.eye[1] += 12.f;
        const auto begin = BenchClock::now();
        for (int i = 0; i < 200; ++i) sink = sink + pyramid.Build(grid, moved.WorldToClip(), moved.Depth(), moved.eye, 64.f);
        report("Pyramid::Build 128x64, a moved camera", begin, 200);
    }
    pyramid.Build(grid, camera.WorldToClip(), camera.Depth(), camera.eye, 64.f);
    {
        const auto begin = BenchClock::now();
        std::uint64_t hidden = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) hidden += pyramid.Occluded(bounds[i].data(), bounds[i][3]);
        testNs = report("Pyramid::Occluded", begin, kCalls);
        sink = sink + hidden;
    }
    {
        boxes::BoxCamera boxCamera;
        boxCamera.eye = camera.eye;
        boxCamera.toClip = Relative(camera.WorldToClip(), camera.eye);
        boxCamera.nearest = 64.f;
        boxCamera.texel = boxes::TexelSpan(1.4f, 0.8f, 960, 540);
        const float identity[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        const float lo[3] = {-30, -30, -30}, hi[3] = {30, 30, 30};
        boxes::Box box{};
        const auto begin = BenchClock::now();
        std::uint64_t fits = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) fits += boxes::MakeEyeBox(lo, hi, identity, 1.f, bounds[i].data(), boxCamera, box);
        boxNs = report("boxes::MakeEyeBox", begin, kCalls);
        sink = sink + fits;
    }
    {
        std::vector<boxes::BoxKey> keys(kObjects);
        std::vector<std::uint32_t> visible(kObjects);
        for (std::uint32_t i = 0; i < kObjects; ++i) {
            keys[i].object = &nodes[i];
            std::memcpy(keys[i].center, bounds[i].data(), 12);
            keys[i].radius = bounds[i][3];
            visible[i] = i % 3 ? 1u : 0u;
        }
        boxes::HiddenTable table;
        table.Build(keys, visible.data());
        const auto begin = BenchClock::now();
        std::uint64_t hidden = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) hidden += table.Find(&nodes[i], bounds[i].data(), bounds[i][3]) == boxes::HiddenTable::Lookup::Hidden;
        report("boxes::HiddenTable::Find", begin, kCalls);
        sink = sink + hidden;
    }
    {
        Camera moved = camera;
        moved.eye[2] += 0.01f;
        const auto a = camera.WorldToClip(), b = moved.WorldToClip();
        const auto depth = camera.Depth();
        const auto begin = BenchClock::now();
        float total = 0.f;
        for (int i = 0; i < 100000; ++i) total += ViewShiftPixels(a, b, depth, 128.f, 1920, 1080);
        report("ViewShiftPixels, once a frame on the main thread", begin, 100000);
        sink = sink + static_cast<std::uint64_t>(total);
    }
    // The seat's entry per call, the hooks as the plugin installs them (Detours on a function of this process): the plain function (the hook out of the code), the old C++ thunk
    // on a call it does not touch (iSeatHook=0), the key gate on such a call (iSeatHook=1), and the gate letting a call through to a thunk. A frame calls AddP1FadeNode for every
    // fade node of every culling group (main view, shadow cascades, reflections): tens of thousands of calls.
    double seatPlain = 0.0, seatOld = 0.0, seatGated = 0.0, seatThrough = 0.0;
    {
        using SeatFn = std::uint64_t (*)(void*, void*, void*);
        GateObject group;
        group.camera = 0x1000;
        constexpr std::uint64_t kSeatCalls = 20'000'000;
        const auto measure = [&](const char* what, SeatFn fn) {
            volatile SeatFn call = fn;
            const auto begin = BenchClock::now();
            for (std::uint64_t i = 0; i < kSeatCalls; ++i) sink = sink + call(&group, &nodes[i & 1023], nullptr);
            return report(what, begin, kSeatCalls);
        };
        const auto prologue = [](const void* function) { return std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(function), 5); };
        seatPlain = measure("seat entry: the plain function (the hook out of the code)", &BenchSeatPlain);
        const auto old = HookEntry(reinterpret_cast<std::uintptr_t>(&BenchSeatOld), prologue(reinterpret_cast<const void*>(&BenchSeatOld)), reinterpret_cast<const void*>(&BenchOldThunk), false,
                                   &BenchSeat().original);
        static KeyGate gate;  // never freed: the bench function stays hooked to it
        const bool built = gate.Ready() || gate.Build(0x160, reinterpret_cast<const void*>(&BenchGateThunk));
        const auto gated = built ? HookEntry(reinterpret_cast<std::uintptr_t>(&BenchSeatGated), prologue(reinterpret_cast<const void*>(&BenchSeatGated)), gate.Entry(), false, gate.OriginalSlot())
                                 : HookResult{};
        if (!old || !gated) {
            std::printf("seat entry: a bench hook did not go in (%s / %s); seat numbers skipped\n", old.detail.c_str(), gated.detail.c_str());
        } else {
            g_benchGateOriginal = *gate.OriginalSlot();
            seatOld = measure("seat entry: Detours + C++ thunk, another group (iSeatHook=0)", &BenchSeatOld);
            gate.SetKey(0x2000);
            seatGated = measure("seat entry: Detours + key gate, another group (iSeatHook=1)", &BenchSeatGated);
            gate.SetKey(0x1000);
            seatThrough = measure("seat entry: key gate letting the main view through to a thunk", &BenchSeatGated);
        }
    }
    // The feed's main list: the static set against the frustum, per id; a dynamic object's box test.
    double feedPerId = 0.0, boxTestNs = 0.0;
    {
        feed::StaticSet set;
        std::uniform_real_distribution<float> around(-20000.f, 20000.f), up(-500.f, 1500.f), extent(20.f, 600.f);
        constexpr std::uint32_t kIds = 10000;
        for (std::uint32_t i = 0; i < kIds; ++i) {
            const Bound b{{camera.eye[0] + around(random), camera.eye[1] + around(random), camera.eye[2] + up(random)}, extent(random)};
            const ChunkId chunk{0x0000E12Eu, i};
            set.Add((i & 1) ? (0xFD000000u | i) : (0x00100000u + i), b, (i & 1) ? &chunk : nullptr);
        }
        set.Seal();
        feed::Planes planes;
        feed::MakePlanes(camera.WorldToClip(), camera.eye, planes);
        std::vector<std::uint32_t> out;
        out.reserve(set.Size());
        constexpr int kPassesFeed = 300;
        const auto begin = BenchClock::now();
        for (int pass = 0; pass < kPassesFeed; ++pass) {
            out.clear();
            sink = sink + feed::SelectMain(set, planes, feed::kSlack, [](std::size_t i) { return (i & 3) == 1; }, out).fed;
        }
        feedPerId = report("feed: the main list, per id of the static set", begin, std::uint64_t{kPassesFeed} * set.Size());
        const auto boxBegin = BenchClock::now();
        std::uint64_t touching = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) {
                const float lo[3] = {bounds[i][0] - bounds[i][3], bounds[i][1] - bounds[i][3], bounds[i][2] - bounds[i][3]};
                const float hi[3] = {bounds[i][0] + bounds[i][3], bounds[i][1] + bounds[i][3], bounds[i][2] + bounds[i][3]};
                touching += feed::BoxTouches(planes, lo, hi, feed::kSlack);
            }
        boxTestNs = report("feed: a dynamic object's box against the frustum", boxBegin, kCalls);
        sink = sink + touching;
    }
    // The sun's casters for one cache build and a static set's Seal at a read, on a set the size of a loaded exterior; a dynamic object's box swept down the sun.
    double sealMicros = 0.0, castersMicros = 0.0, sweepNs = 0.0;
    std::size_t castersKept = 0;
    constexpr std::uint32_t kBigIds = 50000;
    {
        feed::StaticSet big;
        std::uniform_real_distribution<float> around(-30000.f, 30000.f), up(-500.f, 3000.f), extent(10.f, 800.f);
        std::vector<Bound> bigBounds(kBigIds);
        for (auto& b : bigBounds) b = Bound{{camera.eye[0] + around(random), camera.eye[1] + around(random), camera.eye[2] + up(random)}, extent(random)};
        constexpr int kSeals = 20;
        const auto sealBegin = BenchClock::now();
        for (int pass = 0; pass < kSeals; ++pass) {
            big.Clear();
            big.Reserve(kBigIds);
            for (std::uint32_t i = 0; i < kBigIds; ++i) big.Add(0x00100000u + i, bigBounds[i], nullptr);
            big.Seal();
        }
        sealMicros = report("feed: 50,000 ids added and sealed (a set read, the map aside)", sealBegin, kSeals) / 1000.0;
        feed::Planes planes;
        feed::MakePlanes(camera.WorldToClip(), camera.eye, planes);
        feed::Sweep sun;
        const float light[3] = {0.3f, 0.2f, -0.933f};
        feed::MakeSweep(light, sun);
        // As a cache build widens them: kShadowSide, the eye's move and the sun's turn over the longest shadow; a 10,000-unit shadow distance.
        const auto shadowPlanes = feed::ShadowPlanes(planes, feed::kShadowSide + 128.f + 14096.f * 0.0087f, 10000.f + 128.f);
        std::vector<std::uint32_t> casters;
        casters.reserve(kBigIds);
        constexpr int kBuilds = 50;
        const auto castersBegin = BenchClock::now();
        for (int pass = 0; pass < kBuilds; ++pass) {
            casters.clear();
            sink = sink + feed::SelectCasters(big, shadowPlanes, sun, feed::kStaticRelief, 14096.f, 0.002f, casters);
        }
        castersMicros = report("feed: the sun's casters from 50,000 ids (one cache build)", castersBegin, kBuilds) / 1000.0;
        castersKept = casters.size();
        const auto sweepBegin = BenchClock::now();
        std::uint64_t touching = 0;
        for (std::uint32_t pass = 0; pass < kPasses; ++pass)
            for (const auto i : order) {
                const float lo[3] = {bounds[i][0] - bounds[i][3], bounds[i][1] - bounds[i][3], bounds[i][2] - bounds[i][3]};
                const float hi[3] = {bounds[i][0] + bounds[i][3], bounds[i][1] + bounds[i][3], bounds[i][2] + bounds[i][3]};
                touching += feed::BoxSweepTouches(shadowPlanes, lo, hi, sun, feed::SweepLength(sun, hi[2] - lo[2], feed::kDynamicRelief, 14096.f), feed::kSlack);
            }
        sweepNs = report("feed: a dynamic object's box swept down the sun", sweepBegin, kCalls);
        sink = sink + touching;
    }
    // What these give for the factory view of the first runs: 1,658 candidates through the seat, 265 of them hidden.
    const double visibleCalls = 1393.0, hiddenCalls = 265.0;
    const double oldTests = visibleCalls * 0.34 + hiddenCalls, stillTests = visibleCalls / 8.0 + hiddenCalls / 4.0, movingTests = visibleCalls / 8.0 + hiddenCalls;
    std::printf("\ntests a frame, factory view: old %.0f, still camera %.0f, moving %.0f\n", oldTests, stillTests, movingTests);
    std::printf("culling threads, cache read and test parts only: old %.1f us, still %.1f us, moving %.1f us (all threads together)\n", (oldTests * testNs + (visibleCalls + hiddenCalls - oldTests) * cachedNs) / 1000.0,
                (stillTests * testNs + (visibleCalls + hiddenCalls - stillTests) * cachedNs) / 1000.0, (movingTests * testNs + (visibleCalls + hiddenCalls - movingTests) * cachedNs) / 1000.0);
    std::printf("helper thread, grid build: every frame %.1f us, every 4th frame %.1f us a frame\n", buildMicros, buildMicros / 4.0);
    std::printf("box registration at about %.0f ns of box math per mesh, 930 meshes: every frame %.1f us, every 4th %.1f us a frame\n", boxNs, 930.0 * boxNs / 1000.0, 930.0 * boxNs / 4000.0);
    if (seatOld > 0.0) {
        const auto perFrame = [](double ns, double calls) { return ns * calls / 1e6; };
        std::printf("\nseat entry above the plain function, per call: old thunk %.1f ns (its mesh hook on AddP1 not counted), key gate %.1f ns, gate through to a thunk %.1f ns\n",
                    seatOld - seatPlain, seatGated - seatPlain, seatThrough - seatPlain);
        for (const double calls : {20000.0, 50000.0})
            std::printf("  %.0f AddP1FadeNode calls a frame, all another group's: old %.3f ms, key gate %.3f ms, hook out of the code 0 ms (all threads together)\n", calls,
                        perFrame(seatOld - seatPlain, calls), perFrame(seatGated - seatPlain, calls));
    }
    std::printf("feed, main thread: the main list from a 10,000-id static set %.1f us a frame; 3,000 dynamic boxes against the frustum %.1f us (the jobs together)\n",
                feedPerId * 10000.0 / 1000.0, boxTestNs * 3000.0 / 1000.0);
    std::printf("feed, 50,000 ids: a set's Seal %.0f us; a caster build %.0f us keeping %zu (built again after 128 units of walking or a 3-degree turn); 3,000 dynamic boxes down the sun %.1f us\n",
                sealMicros, castersMicros, castersKept, sweepNs * 3000.0 / 1000.0);
    std::printf("(the engine objects' cache misses and the hooks' own entry are not in these: cull.frameMs.seat measures those in game)\n");
    return 0;
}

int CheckIni(const wchar_t* path) {
    const auto loaded = LoadSettings(path);
    for (const auto& warning : loaded.warnings) std::printf("warning: %s\n", warning.c_str());
    const auto& s = loaded.settings;
    std::printf("found=%d iCullMode=%d bForcePrevisOff=%d bAudit=%d iGridWidth=%d fMinFrameMs=%g fMinYield=%g iVisibleRetest=%d sCacheFolder=%s sVisTableFolder=%s bPipeline=%d bRepairWipedCells=%d\n", loaded.fileFound ? 1 : 0, s.cullMode,
                s.forcePrevisOff ? 1 : 0, s.cullAudit ? 1 : 0, s.cullGridWidth, s.cullMinFrameMs, s.cullMinYield, s.cullVisibleRetest, s.cacheFolder.c_str(), s.cullVisTableFolder.c_str(), s.pipeline ? 1 : 0, s.repairWipedCells ? 1 : 0);
    std::printf("iFeedMode=%d iSeatHook=%d fFeedShadowMinRatio=%g\n", s.cullFeedMode, s.cullSeatHook, s.cullFeedShadowMinRatio);
    return loaded.fileFound && loaded.warnings.empty() ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && std::wstring(argv[1]) == L"--check-ini") return CheckIni(argv[2]);
    if (argc >= 2 && std::wstring(argv[1]) == L"--bench") return RunBench();
    const bool gpu = !(argc >= 2 && std::wstring(argv[1]) == L"--no-gpu");
    TestMath();
    TestPyramid();
    TestGates();
    TestSeatRules();
    TestBoxMath();
    TestBoxShift();
    TestStats();
    TestCullerInterface();
    TestExactFrames();
    TestSettings();
    TestSizeCull();
    TestVisTables();
    TestFeed();
    TestCodeGate();
    TestShadersCompile();
    if (gpu) {
        Device device;
        if (device.Create()) {
            TestPasses(device.device, device.context);
            device.context->ClearState();
            device.context->Flush();
        } else {
            std::printf("NOTE: no software device on this machine; the passes were not run\n");
        }
    }
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
