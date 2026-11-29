// Faster Objects FO4: the box test's CPU side (see BoxMath.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/BoxMath.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace fobj::cull::boxes {
namespace {
std::uint32_t BoxHash(const void* object) noexcept {
    return static_cast<std::uint32_t>(((reinterpret_cast<std::uintptr_t>(object) >> 4) * 0x9E3779B97F4A7C15ull) >> 32);
}
constexpr std::uint32_t kFullPrecisionFlag = 0x400;
constexpr std::uint32_t kVertexFlag = 0x1;
constexpr std::uint32_t kAttributes = 9;  // BSGraphics::Vertex::VA_COUNT
}  // namespace

float HalfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = std::uint32_t(h & 0x8000u) << 16, exponent = (h >> 10) & 0x1Fu, mantissa = h & 0x3FFu;
    if (exponent == 0) {
        const float value = std::ldexp(static_cast<float>(mantissa), -24);
        return sign ? -value : value;
    }
    const std::uint32_t bits = exponent == 31 ? sign | 0x7F800000u | (mantissa << 13) : sign | ((exponent + 112) << 23) | (mantissa << 13);
    float out;
    std::memcpy(&out, &bits, 4);
    return out;
}

bool FullPrecision(std::uint64_t desc) noexcept {
    const std::uint64_t flags = desc >> 44;
    const std::uint32_t stride = Stride(desc), position = static_cast<std::uint32_t>(desc >> 2) & 0x3C;
    std::uint32_t next = stride;
    for (std::uint32_t attribute = 1; attribute < kAttributes; ++attribute) {
        if (!(flags & (1ull << attribute))) continue;
        const std::uint32_t at = static_cast<std::uint32_t>(desc >> (4 * attribute + 2)) & 0x3C;
        if (at > position) next = std::min(next, at);
    }
    return (flags & kFullPrecisionFlag) != 0 || next >= position + 12;
}

bool BoxFromVertices(const std::uint8_t* data, std::uint32_t vertices, std::uint64_t desc, const float center[3], float radius, float lo[3], float hi[3]) noexcept {
    const std::uint32_t stride = Stride(desc);
    const std::uint32_t offset = static_cast<std::uint32_t>(desc >> 2) & 0x3C;  // VertexDesc::GetAttributeOffset(VA_POSITION)
    const std::uint64_t flags = desc >> 44;
    const bool full = FullPrecision(desc);
    if (!data || !vertices || !(flags & kVertexFlag) || stride < offset + (full ? 12u : 6u)) return false;
    const float limit = radius * 1.01f + 1.f;
    for (int k = 0; k < 3; ++k) {
        lo[k] = std::numeric_limits<float>::max();
        hi[k] = -std::numeric_limits<float>::max();
    }
    for (std::uint32_t v = 0; v < vertices; ++v) {
        const auto* at = data + std::size_t(v) * stride + offset;
        float p[3];
        if (full) {
            std::memcpy(p, at, sizeof(p));
        } else {
            for (int k = 0; k < 3; ++k) {
                std::uint16_t half;
                std::memcpy(&half, at + 2 * k, 2);
                p[k] = HalfToFloat(half);
            }
        }
        const float dx = p[0] - center[0], dy = p[1] - center[1], dz = p[2] - center[2];
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || dx * dx + dy * dy + dz * dz > limit * limit) return false;
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    }
    return true;
}

bool BoxPlausible(const float lo[3], const float hi[3], float radius) noexcept {
    const float dx = hi[0] - lo[0], dy = hi[1] - lo[1], dz = hi[2] - lo[2];
    return 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz) >= 0.2f * radius - 1.f;
}

bool MakeEyeBox(const float lo[3], const float hi[3], const float r[3][3], float scale, const float origin[3], const BoxCamera& camera, Box& out) noexcept {
    const float local[3] = {0.5f * (lo[0] + hi[0]), 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2])};
    // The centre relative to the eye, the difference taken in double: in world space the box pass's float projection was off by about 0.15%
    // in depth far from the origin (Skyrim, Fort Amol), close to the growth below; relative to the eye it is exact to a few thousandths.
    float center[3];
    for (int i = 0; i < 3; ++i)
        center[i] = static_cast<float>(double(origin[i]) - double(camera.eye[static_cast<std::size_t>(i)]) + double(scale * (r[i][0] * local[0] + r[i][1] * local[1] + r[i][2] * local[2])));
    const float distance = std::sqrt(center[0] * center[0] + center[1] * center[1] + center[2] * center[2]);
    const float grow = 2.f + 0.002f * distance, least = distance * camera.texel;
    // Column k of the rotation is the mesh's axis k in the world.
    float axis[3][3];
    for (int k = 0; k < 3; ++k) {
        const float half = std::max(0.5f * (hi[k] - lo[k]) * scale + grow, least);
        for (int i = 0; i < 3; ++i) axis[k][i] = r[i][k] * half;
    }
    const auto& m = camera.toClip.m;
    float c[4], a[3][4];
    for (int row = 0; row < 4; ++row) {
        c[row] = m[row][0] * center[0] + m[row][1] * center[1] + m[row][2] * center[2] + m[row][3];
        for (int k = 0; k < 3; ++k) a[k][row] = m[row][0] * axis[k][0] + m[row][1] * axis[k][1] + m[row][2] * axis[k][2];
    }
    for (std::uint32_t corner = 0; corner < 8; ++corner) {
        float p[4];
        for (int row = 0; row < 4; ++row)
            p[row] = c[row] + (corner & 1 ? a[0][row] : -a[0][row]) + (corner & 2 ? a[1][row] : -a[1][row]) + (corner & 4 ? a[2][row] : -a[2][row]);
        if (!(p[3] > camera.nearest) || !(std::abs(p[0]) <= 0.98f * p[3]) || !(std::abs(p[1]) <= 0.98f * p[3])) return false;
    }
    for (int i = 0; i < 3; ++i) {
        out.center[i] = center[i];
        for (int k = 0; k < 3; ++k) out.axis[k][i] = axis[k][i];
    }
    out.center[3] = 0.f;
    for (auto& a3 : out.axis) a3[3] = 0.f;
    return true;
}

void HiddenTable::Build(std::span<const BoxKey> keys, const std::uint32_t* visible) {
    std::uint32_t hidden = 0, objects = 0;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (!keys[i].object) continue;
        ++objects;
        if (!visible[i]) ++hidden;
    }
    objects_ = objects;
    std::uint32_t size = 64;
    while (size < hidden * 2) size <<= 1;
    entries_.assign(size, BoxKey{});
    mask_ = size - 1;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (visible[i] || !keys[i].object) continue;
        std::uint32_t at = BoxHash(keys[i].object) & mask_;
        while (entries_[at].object) at = (at + 1) & mask_;
        entries_[at] = keys[i];
    }
    hidden_ = hidden;
}

HiddenTable::Lookup HiddenTable::Find(const void* object, const float center[3], float radius) const noexcept {
    if (!hidden_ || entries_.empty()) return Lookup::NotHidden;
    for (std::uint32_t at = BoxHash(object) & mask_;; at = (at + 1) & mask_) {
        const auto& entry = entries_[at];
        if (!entry.object) return Lookup::NotHidden;
        if (entry.object != object) continue;
        return entry.center[0] == center[0] && entry.center[1] == center[1] && entry.center[2] == center[2] && entry.radius == radius ? Lookup::Hidden : Lookup::Changed;
    }
}

}  // namespace fobj::cull::boxes
