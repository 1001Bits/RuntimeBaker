// Faster Objects baker: minimal reader for the Havok 2014 binary packfiles inside bhkPhysicsSystem blocks: sections,
// fixups, object classes and the hknpPhysicsSystemData body infos (collision filter layer, motion id). Read only.
// Layout (64-bit, hk_2014.1.0-r1): 0x40-byte header plus predicate padding, 0x40-byte section headers; hkArray =
// {ptr, i32 size, i32 capacity}; hknpPhysicsSystemData body infos at +0x40, 0x60 bytes each (motion id +12, collision
// filter info +20, layer = low 7 bits).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace fobj::bake {

struct HavokBody {
    std::uint32_t motionId = 0;
    std::uint32_t filterInfo = 0;
    std::uint32_t Layer() const noexcept { return filterInfo & 0x7F; }
    bool Static() const noexcept { return motionId == 0x7FFFFFFF; }
};

struct HavokSummary {
    std::string contentsVersion;
    std::vector<std::string> objectClasses;  // class of every object, in virtual fixup order
    std::vector<HavokBody> bodies;
    // Vertex count of every hknpConvexPolytopeShape (the u16 size of its vertex hkRelArray at +48 of the object).
    std::vector<std::uint16_t> hullVertices;
    bool AllStatic() const noexcept;
    bool AllLayer(std::uint32_t layer) const noexcept;
};

// nullopt (with a message) when the blob is not a packfile this reader understands.
std::optional<HavokSummary> ReadHavokSummary(std::span<const std::uint8_t> blob, std::string* error);

// Makes every body static the way the CK does for precombined (_OC HavokRoot) collision: drops the hknpMotionCinfo
// array data of each hknpPhysicsSystemData (array set empty, capacity flag 0x80000000), sets every body motion id to
// 0x7FFFFFFF, removes the array's local fixup, shifts later data and fixup offsets, repads the fixup tables (16 bytes,
// 0xFF). Byte-identical to the CK output on 751/751 vanilla entries. Returns the input when every body is static, and
// nullopt when the packfile cannot be handled.
std::optional<std::vector<std::uint8_t>> HavokStripMotion(std::span<const std::uint8_t> blob, std::string* error);

}  // namespace fobj::bake
