// Faster Objects FO4: the Hi-Z occlusion test (see HiZ.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/HiZ.h"

#include <xmmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace fobj::cull {

Mat4 Mat4::Identity() {
    Mat4 out;
    for (int i = 0; i < 4; ++i) out.m[i][i] = 1.f;
    return out;
}

Mat4 Multiply(const Mat4& a, const Mat4& b) {
    Mat4 out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float sum = 0.f;
            for (int k = 0; k < 4; ++k) sum += a.m[r][k] * b.m[k][c];
            out.m[r][c] = sum;
        }
    return out;
}

Mat4 Transpose(const Mat4& a) {
    Mat4 out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = a.m[c][r];
    return out;
}

Mat4d ToDouble(const Mat4& a) {
    Mat4d out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = a.m[r][c];
    return out;
}

Mat4 ToFloat(const Mat4d& a) {
    Mat4 out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = static_cast<float>(a.m[r][c]);
    return out;
}

Mat4d Multiply(const Mat4d& a, const Mat4d& b) {
    Mat4d out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) sum += a.m[r][k] * b.m[k][c];
            out.m[r][c] = sum;
        }
    return out;
}

// Gauss-Jordan elimination with partial pivoting, in double precision: world coordinates reach hundreds of thousands of units,
// and the inverse feeds every reprojected texel.
bool Invert(const Mat4d& in, Mat4d& out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            a[r][c] = in.m[r][c];
            a[r][c + 4] = r == c ? 1.0 : 0.0;
        }
    for (int col = 0; col < 4; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 4; ++r)
            if (std::abs(a[r][col]) > std::abs(a[pivot][col])) pivot = r;
        if (std::abs(a[pivot][col]) < 1e-12) return false;
        if (pivot != col)
            for (int c = 0; c < 8; ++c) std::swap(a[pivot][c], a[col][c]);
        const double scale = 1.0 / a[col][col];
        for (int c = 0; c < 8; ++c) a[col][c] *= scale;
        for (int r = 0; r < 4; ++r) {
            if (r == col) continue;
            const double factor = a[r][col];
            if (factor != 0.0)
                for (int c = 0; c < 8; ++c) a[r][c] -= factor * a[col][c];
        }
    }
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = a[r][c + 4];
    return true;
}

bool Invert(const Mat4& in, Mat4& out) {
    Mat4d inverse;
    if (!Invert(ToDouble(in), inverse)) return false;
    out = ToFloat(inverse);
    return true;
}

bool Reprojection(const Mat4d& current, const Mat4d& captured, Mat4& out) {
    Mat4d inverse;
    if (!Invert(captured, inverse)) return false;
    const Mat4d r = Multiply(current, inverse);
    const bool same = std::memcmp(&current, &captured, sizeof(Mat4d)) == 0;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            if (!std::isfinite(r.m[i][j])) return false;
            if (same && std::abs(r.m[i][j] - (i == j ? 1.0 : 0.0)) > 1e-6) return false;
        }
    out = ToFloat(r);
    return true;
}

bool SphereInFrustum(const Mat4d& worldToClip, const float center[3], float radius) noexcept {
    const auto& m = worldToClip.m;
    // -w <= x <= w, -w <= y <= w, 0 <= z <= w.
    const auto inside = [&](double a, double b, double c, double d) {
        const double length = std::sqrt(a * a + b * b + c * c);
        return !(length > 0.0) || (a * center[0] + b * center[1] + c * center[2] + d) / length >= -double(radius);
    };
    const auto plane = [&](int row, double sign) { return inside(m[3][0] + sign * m[row][0], m[3][1] + sign * m[row][1], m[3][2] + sign * m[row][2], m[3][3] + sign * m[row][3]); };
    return plane(0, 1.0) && plane(0, -1.0) && plane(1, 1.0) && plane(1, -1.0) && plane(2, -1.0) && inside(m[2][0], m[2][1], m[2][2], m[2][3]);
}

float ViewShiftPixels(const Mat4d& from, const Mat4d& to, const DepthModel& model, float viewDepth, std::uint32_t width, std::uint32_t height) {
    constexpr float kNever = std::numeric_limits<float>::infinity();
    Mat4d inverse;
    if (!Invert(from, inverse)) return kNever;
    const double z = model.Ndc(viewDepth);
    constexpr double kPoints[5][2] = {{0.0, 0.0}, {-0.9, -0.9}, {0.9, -0.9}, {-0.9, 0.9}, {0.9, 0.9}};
    double worst = 0.0;
    for (const auto& point : kPoints) {
        const double in[4] = {point[0], point[1], z, 1.0};
        double world[4], clip[4];
        for (int i = 0; i < 4; ++i) world[i] = inverse.m[i][0] * in[0] + inverse.m[i][1] * in[1] + inverse.m[i][2] * in[2] + inverse.m[i][3] * in[3];
        if (world[3] == 0.0) return kNever;
        for (int i = 0; i < 3; ++i) world[i] /= world[3];
        for (int i = 0; i < 4; ++i) clip[i] = to.m[i][0] * world[0] + to.m[i][1] * world[1] + to.m[i][2] * world[2] + to.m[i][3];
        if (!(clip[3] > 0.0)) return kNever;
        worst = std::max(worst, std::abs(clip[0] / clip[3] - point[0]) * 0.5 * width);
        worst = std::max(worst, std::abs(clip[1] / clip[3] - point[1]) * 0.5 * height);
    }
    return worst == worst ? static_cast<float>(worst) : kNever;
}

Mat4 Relative(const Mat4d& worldToClip, const std::array<float, 3>& origin) {
    Mat4d out = worldToClip;
    const auto& m = worldToClip.m;
    for (int r = 0; r < 4; ++r) out.m[r][3] = m[r][3] + m[r][0] * double(origin[0]) + m[r][1] * double(origin[1]) + m[r][2] * double(origin[2]);
    return ToFloat(out);
}

bool ScreenRect(const Mat4& worldToClip, const float c[3], float radius, float rect[4]) {
    if (!(radius >= 0.f)) return false;
    const auto& m = worldToClip.m;
    float norm[4];
    for (int r = 0; r < 4; ++r) norm[r] = std::sqrt(m[r][0] * m[r][0] + m[r][1] * m[r][1] + m[r][2] * m[r][2]);
    const float cx = m[0][0] * c[0] + m[0][1] * c[1] + m[0][2] * c[2] + m[0][3];
    const float cy = m[1][0] * c[0] + m[1][1] * c[1] + m[1][2] * c[2] + m[1][3];
    const float cw = m[3][0] * c[0] + m[3][1] * c[1] + m[3][2] * c[2] + m[3][3];
    // Over the sphere each clip component varies by at most radius times its row length (as in Pyramid::Occluded).
    const float wmin = cw - radius * norm[3], wmax = cw + radius * norm[3];
    if (!(wmin > 1.f)) return false;
    const auto range = [&](float v, float r, float& lo, float& hi) {
        const float a = (v - r) / wmin, b = (v - r) / wmax, d = (v + r) / wmin, e = (v + r) / wmax;
        lo = std::min({a, b, d, e});
        hi = std::max({a, b, d, e});
    };
    range(cx, radius * norm[0], rect[0], rect[2]);
    range(cy, radius * norm[1], rect[1], rect[3]);
    return true;
}

float FarthestW(const Mat4& worldToClip, const float c[3], float radius) {
    const auto& m = worldToClip.m;
    const float norm = std::sqrt(m[3][0] * m[3][0] + m[3][1] * m[3][1] + m[3][2] * m[3][2]);
    return m[3][0] * c[0] + m[3][1] * c[1] + m[3][2] * c[2] + m[3][3] + radius * norm;
}

Mat4 FromTransform(const float r[3][3], float scale, const float t[3]) {
    Mat4 out;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) out.m[i][j] = r[i][j] * scale;
        out.m[i][3] = t[i];
    }
    out.m[3][3] = 1.f;
    return out;
}

bool CameraToClip(const Frustum& f, Mat4d& out) {
    if (f.ortho || !(f.right > f.left) || !(f.top > f.bottom) || !(f.nearPlane > 0.f) || !(f.farPlane > f.nearPlane)) return false;
    const double l = f.left, r = f.right, t = f.top, b = f.bottom, n = f.nearPlane, fa = f.farPlane;
    out = Mat4d{};
    out.m[0][0] = -(r + l) / (r - l);
    out.m[0][2] = 2.0 / (r - l);
    out.m[1][0] = -(t + b) / (t - b);
    out.m[1][1] = 2.0 / (t - b);
    out.m[2][0] = fa / (fa - n);
    out.m[2][3] = -n * fa / (fa - n);
    out.m[3][0] = 1.0;
    return true;
}

std::uint32_t Pyramid::Build(const Grid& grid, const Mat4d& current, const DepthModel& depth, const std::array<float, 3>& eye, float nearExempt) {
    clip_ = ToFloat(current);
    depth_ = depth;
    eye_ = eye;
    nearExempt_ = nearExempt;
    for (int r = 0; r < 4; ++r) rowNorm_[r] = std::sqrt(clip_.m[r][0] * clip_.m[r][0] + clip_.m[r][1] * clip_.m[r][1] + clip_.m[r][2] * clip_.m[r][2]);
    ready_ = false;
    const std::uint32_t w = grid.width, h = grid.height;
    // One matrix takes a captured texel (NDC x, y and depth) straight to the current clip space, composed in double.
    Mat4 r;
    if (!w || !h || grid.depth.size() != std::size_t(w) * h || !Reprojection(current, grid.captured, r)) return 0;
    // A texel lands on the one texel its centre reaches, but it stands for about a texel's area there: after the camera moved,
    // a texel can receive only a near surface's sample while part of it shows a far surface whose sample landed next door, and
    // it would read nearer than all it shows (a small object beside an outline hidden for a frame). A moved view therefore takes
    // the farthest of each texel's 3x3 neighbourhood, landing into a ring one texel outside the frame for the edge texels. That
    // holds while a captured texel covers under two texels here; one spread wider (a surface walked up to) leaves texels between
    // its samples that nothing reaches, which read as far and spread too. A still view lands every texel on itself.
    const bool moved = std::memcmp(&current, &grid.captured, sizeof(Mat4d)) != 0;
    const std::uint32_t ring = moved ? 1u : 0u, pw = w + 2 * ring, ph = h + 2 * ring;
    const float fring = static_cast<float>(ring);
    if (widths_.empty() || widths_[0] != w || heights_[0] != h) {
        levels_.clear();
        widths_.clear();
        heights_.clear();
        std::uint32_t lw = w, lh = h;
        while (true) {
            levels_.emplace_back(std::size_t(lw) * lh);
            widths_.push_back(lw);
            heights_.push_back(lh);
            if (lw == 1 && lh == 1) break;
            lw = std::max(1u, (lw + 1) / 2);
            lh = std::max(1u, (lh + 1) / 2);
        }
    }
    // Within a row, NDC y is constant, so each clip component is a*nx + b*d + c with per-row c; four texels per step.
    auto& landing = moved ? padded_ : levels_[0];
    landing.assign(std::size_t(pw) * ph, -1.f);
    const float fw = static_cast<float>(w), fh = static_cast<float>(h), step = 2.f / fw;
    std::uint32_t landed = 0;
    const auto scatter = [&](float z, float px, float py) {
        // Several texels can land on one: keep the farthest, which never hides more than before.
        float& target = landing[std::size_t(py + fring) * pw + std::size_t(px + fring)];
        target = std::max(target, z);
        ++landed;
    };
    {
        const __m128 one = _mm_set1_ps(1.f), zero = _mm_setzero_ps(), half = _mm_set1_ps(.5f), wMin = _mm_set1_ps(1e-4f);
        const __m128 vfw = _mm_set1_ps(fw), vfh = _mm_set1_ps(fh), lanes = _mm_setr_ps(0.f, 1.f, 2.f, 3.f), vstep = _mm_set1_ps(step);
        const __m128 edge = _mm_set1_ps(-fring), right = _mm_set1_ps(fw + fring), bottom = _mm_set1_ps(fh + fring);
        __m128 a[4], b[4];
        for (int k = 0; k < 4; ++k) {
            a[k] = _mm_set1_ps(r.m[k][0]);
            b[k] = _mm_set1_ps(r.m[k][2]);
        }
        alignas(16) float zs[4], xs[4], ys[4];
        for (std::uint32_t y = 0; y < h; ++y) {
            const float ny = 1.f - (static_cast<float>(y) + .5f) * 2.f / fh;
            const float* row = grid.depth.data() + std::size_t(y) * w;
            float rc[4];
            for (int k = 0; k < 4; ++k) rc[k] = r.m[k][1] * ny + r.m[k][3];
            const __m128 c0 = _mm_set1_ps(rc[0]), c1 = _mm_set1_ps(rc[1]), c2 = _mm_set1_ps(rc[2]), c3 = _mm_set1_ps(rc[3]);
            std::uint32_t x = 0;
            for (; x + 4 <= w; x += 4) {
                const __m128 d = _mm_loadu_ps(row + x);
                // Far plane, sky or no data (d >= 1, d < 0, NaN) occludes nothing.
                __m128 valid = _mm_and_ps(_mm_cmplt_ps(d, one), _mm_cmpge_ps(d, zero));
                if (!_mm_movemask_ps(valid)) continue;
                const __m128 nx = _mm_sub_ps(_mm_mul_ps(_mm_add_ps(_mm_set1_ps(static_cast<float>(x) + .5f), lanes), vstep), one);
                const __m128 cw = _mm_add_ps(_mm_add_ps(_mm_mul_ps(a[3], nx), _mm_mul_ps(b[3], d)), c3);
                valid = _mm_and_ps(valid, _mm_cmpgt_ps(cw, wMin));
                const __m128 inv = _mm_div_ps(one, cw);
                const __m128 z = _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(a[2], nx), _mm_mul_ps(b[2], d)), c2), inv);
                const __m128 px = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(a[0], nx), _mm_mul_ps(b[0], d)), c0), inv), half), half), vfw);
                const __m128 py = _mm_mul_ps(_mm_sub_ps(half, _mm_mul_ps(_mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(a[1], nx), _mm_mul_ps(b[1], d)), c1), inv), half)), vfh);
                valid = _mm_and_ps(valid, _mm_and_ps(_mm_cmpge_ps(z, zero), _mm_cmplt_ps(z, one)));
                valid = _mm_and_ps(valid, _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(px, edge), _mm_cmplt_ps(px, right)),
                                                     _mm_and_ps(_mm_cmpge_ps(py, edge), _mm_cmplt_ps(py, bottom))));
                const int mask = _mm_movemask_ps(valid);
                if (!mask) continue;
                _mm_store_ps(zs, z);
                _mm_store_ps(xs, px);
                _mm_store_ps(ys, py);
                for (int lane = 0; lane < 4; ++lane)
                    if (mask & (1 << lane)) scatter(zs[lane], xs[lane], ys[lane]);
            }
            for (; x < w; ++x) {
                const float d = row[x];
                if (!(d < 1.f) || d < 0.f) continue;
                const float nx = (static_cast<float>(x) + .5f) * step - 1.f;
                const float cw = r.m[3][0] * nx + r.m[3][2] * d + rc[3];
                if (!(cw > 1e-4f)) continue;
                const float inv = 1.f / cw;
                const float z = (r.m[2][0] * nx + r.m[2][2] * d + rc[2]) * inv;
                if (!(z >= 0.f && z < 1.f)) continue;
                const float px = ((r.m[0][0] * nx + r.m[0][2] * d + rc[0]) * inv * .5f + .5f) * fw;
                const float py = (.5f - (r.m[1][0] * nx + r.m[1][2] * d + rc[1]) * inv * .5f) * fh;
                if (!(px >= -fring && py >= -fring && px < fw + fring && py < fh + fring)) continue;
                scatter(z, px, py);
            }
        }
    }
    for (auto& value : landing)
        if (value < 0.f) value = 1.f;
    if (moved) {
        // The 3x3 farthest in two passes: across each padded row into scratch_, then down into level 0.
        scratch_.resize(std::size_t(w) * ph);
        for (std::uint32_t y = 0; y < ph; ++y) {
            const float* in = landing.data() + std::size_t(y) * pw;
            float* out = scratch_.data() + std::size_t(y) * w;
            for (std::uint32_t x = 0; x < w; ++x) out[x] = std::max(std::max(in[x], in[x + 1]), in[x + 2]);
        }
        auto& level = levels_[0];
        for (std::uint32_t y = 0; y < h; ++y) {
            const float* above = scratch_.data() + std::size_t(y) * w;
            for (std::uint32_t x = 0; x < w; ++x) level[std::size_t(y) * w + x] = std::max(std::max(above[x], above[x + w]), above[x + 2 * std::size_t(w)]);
        }
    }
    for (std::size_t i = 1; i < levels_.size(); ++i) {
        const std::uint32_t lw = widths_[i - 1], lh = heights_[i - 1], nw = widths_[i], nh = heights_[i];
        const auto& prev = levels_[i - 1];
        auto& next = levels_[i];
        for (std::uint32_t y = 0; y < nh; ++y) {
            const std::uint32_t y0 = std::min(2 * y, lh - 1), y1 = std::min(2 * y + 1, lh - 1);
            for (std::uint32_t x = 0; x < nw; ++x) {
                const std::uint32_t x0 = std::min(2 * x, lw - 1), x1 = std::min(2 * x + 1, lw - 1);
                next[std::size_t(y) * nw + x] = std::max(std::max(prev[std::size_t(y0) * lw + x0], prev[std::size_t(y0) * lw + x1]),
                                                         std::max(prev[std::size_t(y1) * lw + x0], prev[std::size_t(y1) * lw + x1]));
            }
        }
    }
    ready_ = true;
    return landed;
}

float Pyramid::MaxOver(std::size_t level, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) const {
    const auto& data = levels_[level];
    const std::uint32_t w = widths_[level];
    float out = 0.f;
    for (std::uint32_t y = y0; y <= y1; ++y)
        for (std::uint32_t x = x0; x <= x1; ++x) out = std::max(out, data[std::size_t(y) * w + x]);
    return out;
}

bool Pyramid::Occluded(const float c[3], float radius) const {
    if (!ready_ || !(radius >= 0.f)) return false;
    const float ex = c[0] - eye_[0], ey = c[1] - eye_[1], ez = c[2] - eye_[2];
    if (std::sqrt(ex * ex + ey * ey + ez * ez) - radius < nearExempt_) return false;
    const auto& m = clip_.m;
    const float cx = m[0][0] * c[0] + m[0][1] * c[1] + m[0][2] * c[2] + m[0][3];
    const float cy = m[1][0] * c[0] + m[1][1] * c[1] + m[1][2] * c[2] + m[1][3];
    const float cw = m[3][0] * c[0] + m[3][1] * c[1] + m[3][2] * c[2] + m[3][3];
    // Over the sphere each clip component varies by at most radius times its row length.
    const float xr = radius * rowNorm_[0], yr = radius * rowNorm_[1], wr = radius * rowNorm_[3];
    const float wmin = cw - wr, wmax = cw + wr;
    if (!(wmin > 1.f)) return false;  // reaches the near plane or lies behind the eye
    // The extremes of (v -/+ r) / w over w in [wmin, wmax] (wmin > 1, r >= 0): of the four quotients the smallest has the lower
    // numerator and, when that is negative, the smaller divisor.
    const auto range = [&](float v, float r, float& lo, float& hi) {
        const float a = v - r, b = v + r;
        lo = a >= 0.f ? a / wmax : a / wmin;
        hi = b >= 0.f ? b / wmin : b / wmax;
    };
    float x0, x1, y0, y1;
    range(cx, xr, x0, x1);
    range(cy, yr, y0, y1);
    if (x1 < -1.f || x0 > 1.f || y1 < -1.f || y0 > 1.f) return false;  // off screen: frustum culling decides
    x0 = std::max(x0, -1.f);
    x1 = std::min(x1, 1.f);
    y0 = std::max(y0, -1.f);
    y1 = std::min(y1, 1.f);
    const std::uint32_t w = widths_[0], h = heights_[0];
    const auto texel = [](float v, std::uint32_t size) { return std::min(size - 1, static_cast<std::uint32_t>(std::max(0.f, v * static_cast<float>(size)))); };
    const std::uint32_t tx0 = texel(x0 * .5f + .5f, w), tx1 = texel(x1 * .5f + .5f, w);
    const std::uint32_t ty0 = texel(.5f - y1 * .5f, h), ty1 = texel(.5f - y0 * .5f, h);
    std::size_t level = 0;
    while (level + 1 < levels_.size() && ((tx1 >> level) - (tx0 >> level) >= 4 || (ty1 >> level) - (ty0 >> level) >= 4)) ++level;
    const float occluder = MaxOver(level, tx0 >> level, ty0 >> level, tx1 >> level, ty1 >> level);
    if (!(occluder < depth_.a) || occluder >= 1.f) return false;  // something in the rectangle is far or unknown
    // Compare in view depth: NDC depth is too compressed near the far plane for a fixed tolerance.
    return wmin > depth_.ViewDepth(occluder) * 1.001f + 1.f;
}

}  // namespace fobj::cull
