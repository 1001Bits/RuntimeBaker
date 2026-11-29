// Faster Objects baker: transforms, bounds, half floats and BSVertexDesc helpers.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace fobj::bake {

struct Vec3 {
    double x = 0.0, y = 0.0, z = 0.0;
};

// Gamebryo NiTransform: world(v) = t + s * (R * v), R row-major as stored in the NIF.
struct Transform {
    std::array<double, 9> r{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
    Vec3 t{};
    double s = 1.0;
};

Vec3 Rotate(const std::array<double, 9>& r, const Vec3& v) noexcept;
// parent * child, the Gamebryo way (world.t = p.t + p.s * p.R * c.t; world.R = p.R * c.R; world.s = p.s * c.s).
Transform Compose(const Transform& parent, const Transform& child) noexcept;
// parent * child as the engine's NiTransform product computes it in float (the result holds float values): rotation entries
// (a0 b0 + a1 b1) + a2 b2, translation ((r0 x + r1 y) + r2 z) * s + t per row, scale s * s (scan ComposeAsEngine, 12 Nov 2026).
Transform ComposeAsEngine(const Transform& parent, const Transform& child) noexcept;
Vec3 Apply(const Transform& xf, const Vec3& v) noexcept;
double Distance(const Vec3& a, const Vec3& b) noexcept;

float HalfToFloat(std::uint16_t h) noexcept;
// Round to nearest even; a value past the half range takes the largest finite half of its sign.
std::uint16_t FloatToHalf(float f) noexcept;

// Axis-aligned box accumulator; the CK's chunk bound is the box centre with the largest vertex distance as radius.
struct Box {
    Vec3 lo{1e300, 1e300, 1e300};
    Vec3 hi{-1e300, -1e300, -1e300};
    bool empty = true;
    void Add(const Vec3& p) noexcept;
    Vec3 Centre() const noexcept;
};

namespace vdesc {
// BSVertexDesc (Fallout 4): low nibbles hold the vertex size and attribute offsets in dwords, bits 44..55 the
// attribute flags.
enum Attr : std::uint32_t {
    kVertex = 0x001,
    kUVs = 0x002,
    kUV2 = 0x004,
    kNormals = 0x008,
    kTangents = 0x010,
    kColors = 0x020,
    kSkinned = 0x040,
    kLandData = 0x080,
    kEyeData = 0x100,
    kInstance = 0x200,
    kFullPrecision = 0x400,
};

constexpr std::uint32_t Attributes(std::uint64_t desc) noexcept { return static_cast<std::uint32_t>(desc >> 44) & 0xFFF; }
constexpr std::uint32_t VertexSize(std::uint64_t desc) noexcept { return static_cast<std::uint32_t>(desc & 0xF) * 4; }
constexpr bool HasColors(std::uint64_t desc) noexcept { return (Attributes(desc) & kColors) != 0; }
constexpr bool FullPrecision(std::uint64_t desc) noexcept { return (Attributes(desc) & kFullPrecision) != 0; }

// Canonical descriptor for an attribute set: position (2 dwords half, 4 full), UV, UV2, normal, tangent, colour,
// skinning (3 dwords), landscape data, eye data, each attribute packed after the previous one.
std::uint64_t Canonical(std::uint32_t attrs) noexcept;
// Chunk descriptor rule (verified on 17,816 vanilla chunks): canonical layout of the union of the member object
// attributes with full precision positions.
std::uint64_t ChunkDesc(std::span<const std::uint64_t> objectDescs) noexcept;
// The half-precision descriptor of an attribute set: every packed object is stored this way (vanilla: 55,935 of 55,935 objects; the
// game's build of an in-file combined shape reads an object's positions as half floats).
std::uint64_t HalfDesc(std::uint64_t desc) noexcept;
}  // namespace vdesc

// Decodes the positions of nverts vertices laid out with desc.
std::vector<Vec3> DecodePositions(std::uint64_t desc, std::span<const std::uint8_t> vertices, std::uint32_t nverts);

// Vertices of a canonical full-precision layout rewritten with half-precision positions and bitangent X, every other attribute as it
// was (they are stored alike in both layouts). False for a layout that is not canonical, or not full precision.
bool ToHalfPrecision(std::uint64_t desc, std::span<const std::uint8_t> vertices, std::uint32_t nverts, std::uint64_t& halfDesc,
                     std::vector<std::uint8_t>& out);

}  // namespace fobj::bake
