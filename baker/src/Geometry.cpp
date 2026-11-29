// Faster Objects baker: transforms, bounds, half floats and BSVertexDesc helpers.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Geometry.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace fobj::bake {

Vec3 Rotate(const std::array<double, 9>& r, const Vec3& v) noexcept {
    return {r[0] * v.x + r[1] * v.y + r[2] * v.z, r[3] * v.x + r[4] * v.y + r[5] * v.z,
            r[6] * v.x + r[7] * v.y + r[8] * v.z};
}

Transform ComposeAsEngine(const Transform& p, const Transform& c) noexcept {
    float pr[9], cr[9];
    for (std::size_t i = 0; i < 9; ++i) {
        pr[i] = static_cast<float>(p.r[i]);
        cr[i] = static_cast<float>(c.r[i]);
    }
    const float pt[3] = {static_cast<float>(p.t.x), static_cast<float>(p.t.y), static_cast<float>(p.t.z)};
    const float ct[3] = {static_cast<float>(c.t.x), static_cast<float>(c.t.y), static_cast<float>(c.t.z)};
    const float ps = static_cast<float>(p.s), cs = static_cast<float>(c.s);
    Transform out;
    float t[3];
    for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
            const float a = pr[i * 3] * cr[j], b = pr[i * 3 + 1] * cr[3 + j], d = pr[i * 3 + 2] * cr[6 + j];
            const float ab = a + b;
            out.r[i * 3 + j] = static_cast<double>(ab + d);
        }
        const float x = pr[i * 3] * ct[0], y = pr[i * 3 + 1] * ct[1], z = pr[i * 3 + 2] * ct[2];
        const float xy = x + y;
        const float rv = xy + z;
        const float sc = rv * ps;
        t[i] = sc + pt[i];
    }
    out.t = {t[0], t[1], t[2]};
    out.s = static_cast<double>(ps * cs);
    return out;
}

Transform Compose(const Transform& parent, const Transform& child) noexcept {
    Transform out;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            double acc = 0.0;
            for (int k = 0; k < 3; ++k) {
                acc += parent.r[3 * i + k] * child.r[3 * k + j];
            }
            out.r[3 * i + j] = acc;
        }
    }
    const Vec3 v = Rotate(parent.r, child.t);
    out.t = {parent.t.x + parent.s * v.x, parent.t.y + parent.s * v.y, parent.t.z + parent.s * v.z};
    out.s = parent.s * child.s;
    return out;
}

Vec3 Apply(const Transform& xf, const Vec3& v) noexcept {
    const Vec3 w = Rotate(xf.r, v);
    return {xf.t.x + xf.s * w.x, xf.t.y + xf.s * w.y, xf.t.z + xf.s * w.z};
}

double Distance(const Vec3& a, const Vec3& b) noexcept {
    const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

float HalfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000) << 16;
    std::uint32_t exp = (h >> 10) & 0x1F;
    std::uint32_t mant = h & 0x3FF;
    std::uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 15 + 1;
            while ((mant & 0x400) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x3FF;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000 | (mant << 13);
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

std::uint16_t FloatToHalf(float f) noexcept {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint16_t sign = static_cast<std::uint16_t>((x >> 16) & 0x8000);
    const std::uint32_t rawExp = (x >> 23) & 0xFF;
    std::uint32_t mant = x & 0x7FFFFF;
    if (rawExp == 0xFF) return static_cast<std::uint16_t>(sign | 0x7C00 | (mant ? 0x200 : 0));  // infinity, NaN
    const std::int32_t exp = static_cast<std::int32_t>(rawExp) - 127 + 15;
    if (exp >= 31) return static_cast<std::uint16_t>(sign | 0x7BFF);
    std::uint32_t half;
    if (exp <= 0) {
        if (exp < -10) return sign;  // below the smallest subnormal
        mant |= 0x800000;
        const std::uint32_t shift = static_cast<std::uint32_t>(14 - exp);
        half = mant >> shift;
        const std::uint32_t rest = mant & ((1u << shift) - 1), midway = 1u << (shift - 1);
        if (rest > midway || (rest == midway && (half & 1))) ++half;
    } else {
        half = (static_cast<std::uint32_t>(exp) << 10) | (mant >> 13);
        const std::uint32_t rest = mant & 0x1FFF;
        if (rest > 0x1000 || (rest == 0x1000 && (half & 1))) ++half;  // a carry into the exponent is the next half up
        if (half >= 0x7C00) half = 0x7BFF;
    }
    return static_cast<std::uint16_t>(sign | half);
}

void Box::Add(const Vec3& p) noexcept {
    lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
    hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    empty = false;
}

Vec3 Box::Centre() const noexcept {
    if (empty) {
        return {};
    }
    return {(lo.x + hi.x) * 0.5, (lo.y + hi.y) * 0.5, (lo.z + hi.z) * 0.5};
}

namespace vdesc {

std::uint64_t Canonical(std::uint32_t attrs) noexcept {
    std::uint64_t size = 0;
    std::uint64_t uv = 0, uv2 = 0, normal = 0, tangent = 0, color = 0, skin = 0, land = 0, eye = 0;
    if (attrs & kVertex) {
        size += (attrs & kFullPrecision) ? 4 : 2;
    }
    if (attrs & kUVs) {
        uv = size;
        size += 1;
    }
    if (attrs & kUV2) {
        uv2 = size;
        size += 1;
    }
    if (attrs & kNormals) {
        normal = size;
        size += 1;
    }
    if (attrs & kTangents) {
        tangent = size;
        size += 1;
    }
    if (attrs & kColors) {
        color = size;
        size += 1;
    }
    if (attrs & kSkinned) {
        skin = size;
        size += 3;
    }
    if (attrs & kLandData) {
        land = size;
        size += 1;
    }
    if (attrs & kEyeData) {
        eye = size;
        size += 1;
    }
    return (size & 0xF) | (uv << 8) | (uv2 << 12) | (normal << 16) | (tangent << 20) | (color << 24) | (skin << 28) |
           (land << 32) | (eye << 36) | (static_cast<std::uint64_t>(attrs & 0xFFF) << 44);
}

std::uint64_t ChunkDesc(std::span<const std::uint64_t> objectDescs) noexcept {
    std::uint32_t attrs = 0;
    for (const std::uint64_t d : objectDescs) {
        attrs |= Attributes(d);
    }
    return Canonical(attrs | kFullPrecision);
}

std::uint64_t HalfDesc(std::uint64_t desc) noexcept { return Canonical(Attributes(desc) & ~static_cast<std::uint32_t>(kFullPrecision)); }

}  // namespace vdesc

std::vector<Vec3> DecodePositions(std::uint64_t desc, std::span<const std::uint8_t> vertices, std::uint32_t nverts) {
    std::vector<Vec3> out;
    const std::uint32_t vs = vdesc::VertexSize(desc);
    if (vs == 0 || vertices.size() < static_cast<std::size_t>(vs) * nverts) {
        return out;
    }
    out.reserve(nverts);
    const bool full = vdesc::FullPrecision(desc);
    for (std::uint32_t i = 0; i < nverts; ++i) {
        const std::uint8_t* p = vertices.data() + static_cast<std::size_t>(i) * vs;
        if (full) {
            float f[3];
            std::memcpy(f, p, 12);
            out.push_back({f[0], f[1], f[2]});
        } else {
            std::uint16_t h[3];
            std::memcpy(h, p, 6);
            out.push_back({HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2])});
        }
    }
    return out;
}

bool ToHalfPrecision(std::uint64_t desc, std::span<const std::uint8_t> vertices, std::uint32_t nverts, std::uint64_t& halfDesc,
                     std::vector<std::uint8_t>& out) {
    if (!vdesc::FullPrecision(desc) || !(vdesc::Attributes(desc) & vdesc::kVertex) || desc != vdesc::Canonical(vdesc::Attributes(desc))) return false;
    halfDesc = vdesc::HalfDesc(desc);
    const std::uint32_t from = vdesc::VertexSize(desc), to = vdesc::VertexSize(halfDesc);
    if (from != to + 8 || vertices.size() < static_cast<std::size_t>(from) * nverts) return false;
    out.assign(static_cast<std::size_t>(to) * nverts, 0);
    for (std::uint32_t i = 0; i < nverts; ++i) {
        const std::uint8_t* src = vertices.data() + static_cast<std::size_t>(i) * from;
        std::uint8_t* dst = out.data() + static_cast<std::size_t>(i) * to;
        float position[4];  // x, y, z, bitangent x
        std::memcpy(position, src, 16);
        for (int k = 0; k < 4; ++k) {
            const std::uint16_t h = FloatToHalf(position[k]);
            std::memcpy(dst + 2 * k, &h, 2);
        }
        std::memcpy(dst + 8, src + 16, from - 16);
    }
    return true;
}

}  // namespace fobj::bake
