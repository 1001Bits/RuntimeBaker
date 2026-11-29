// Faster Objects FO4: size culling, engine free (see SizeCull.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/SizeCull.h"

#include "cull/Seat.h"

#include <cmath>
#include <format>

namespace fobj::cull::sizecull {

bool MakeView(const Mat4d& worldToClip, const std::array<float, 3>& eye, const Frustum& frustum, std::uint32_t width, std::uint32_t height, float minDistance,
              float quickKeepPixels, SizeView& out) noexcept {
    if (frustum.ortho || !(frustum.right > frustum.left) || !(frustum.top > frustum.bottom) || !(frustum.nearPlane > 0.f) || !width || !height) return false;
    const auto& w = worldToClip.m[3];
    const double norm = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (!(norm > 0.0) || !std::isfinite(norm) || !std::isfinite(w[3])) return false;
    SizeView view;
    // Clip w is the camera's own depth: divided by the row's length it is in world units, whatever scale the camera carries. The near plane with it.
    for (int k = 0; k < 4; ++k) view.depthRow[k] = w[k] / norm;
    for (int k = 0; k < 3; ++k) view.eye[k] = eye[static_cast<std::size_t>(k)];
    // The frustum's tangents span the whole viewport at the output resolution (dynamic resolution renders a part of the target, the frustum stays).
    const double fx = static_cast<double>(width) / (static_cast<double>(frustum.right) - frustum.left);
    const double fy = static_cast<double>(height) / (static_cast<double>(frustum.top) - frustum.bottom);
    view.focal = std::max(fx, fy);
    view.nearPlane = frustum.nearPlane / norm;
    view.minDistanceSq = minDistance > 0.f ? static_cast<double>(minDistance) * minDistance : 0.0;
    view.quickKeep = quickKeepPixels > 0.f ? 4.0 * view.focal * view.focal / (static_cast<double>(quickKeepPixels) * quickKeepPixels) : 0.0;
    if (!std::isfinite(view.focal) || !(view.focal > 0.0)) return false;
    out = view;
    return true;
}

double ProjectedPixels(const SizeView& view, const float center[3], float radius) noexcept {
    const double r = radius;
    const double dx = center[0] - view.eye[0], dy = center[1] - view.eye[1], dz = center[2] - view.eye[2];
    const double d2 = dx * dx + dy * dy + dz * dz;
    const double z = view.depthRow[0] * center[0] + view.depthRow[1] * center[1] + view.depthRow[2] * center[2] + view.depthRow[3];
    if (!(r > 0.0) || !(z - r > view.nearPlane)) return 0.0;
    // z <= d, so d^2 - r^2 > 0 here; the max only keeps rounding out of the root.
    return 2.0 * view.focal * r * std::sqrt(std::max(0.0, d2 - r * r)) / (z * z - r * r);
}

Measured MeasureSphere(const SizeView& view, const float center[3], float radius) noexcept {
    const double r = radius;
    // No usable bound is no size: kept.
    if (!(r > 0.0) || !std::isfinite(r)) return {Measure::Unprojectable, 0.f};
    const double dx = center[0] - view.eye[0], dy = center[1] - view.eye[1], dz = center[2] - view.eye[2];
    const double d2 = dx * dx + dy * dy + dz * dz;
    if (!(d2 >= view.minDistanceSq)) return {Measure::Near, 0.f};
    if (r * r * view.quickKeep >= d2) return {Measure::Large, 0.f};
    const double z = view.depthRow[0] * center[0] + view.depthRow[1] * center[1] + view.depthRow[2] * center[2] + view.depthRow[3];
    if (!(z - r > view.nearPlane)) return {Measure::Unprojectable, 0.f};
    const double pixels = 2.0 * view.focal * r * std::sqrt(std::max(0.0, d2 - r * r)) / (z * z - r * r);
    if (!std::isfinite(pixels)) return {Measure::Unprojectable, 0.f};
    return {Measure::Sized, static_cast<float>(pixels)};
}

Kind Classify(const ShapeFacts& f) noexcept {
    if (f.ordered || f.skinned || f.excludedShader) return Kind::NotTested;
    // An instanced shape is grass or nothing: precombine instancing and debris draw real objects. Grass is tested with or without the always-draw flag: every
    // BSMultiStreamInstanceTriShape::AddGroup (OG 0x141CC3670 and its overloads, AddGroupQueued) does what NiAVObject::SetAlwaysDraw 0x140198760 does to the
    // shape, flags |= 0x800 and a world bound radius (+0xBC) of 1.0 (sz4/sz5 dumps, 20 Nov), so BSCuller never frustum-tests that dummy bound and the walk
    // culls the shape group by group in CullGroups (z2-sizecount: every grass shape carried the flag). The size test reads those groups too, never the bound.
    if (f.instanced) return f.grass ? Kind::GrassGroups : Kind::NotTested;
    if ((f.flags & kNodeAlwaysDraw) != 0) return Kind::NotTested;
    if (f.lodObjects && !f.lodLandscape) return Kind::LodShape;
    return Kind::NotTested;
}

std::string_view Name(Reason reason) noexcept {
    switch (reason) {
    case Reason::Seen: return "seen";
    case Reason::Ordered: return "ordered";
    case Reason::NoProperty: return "noProperty";
    case Reason::AlwaysDraw: return "alwaysDraw";
    case Reason::Skinned: return "skinned";
    case Reason::ExcludedShader: return "excludedShader";
    case Reason::Instanced: return "instanced";
    case Reason::InstancedNotGrass: return "instancedNotGrass";
    case Reason::LodObjects: return "lodObjects";
    case Reason::LodLandscape: return "lodLandscape";
    case Reason::Neither: return "neither";
    case Reason::InstancedAlwaysDraw: return "instancedAlwaysDraw";
    default: return "?";
    }
}

std::uint32_t Reasons(const ShapeFacts& f, bool hasProperty, bool classAsked) noexcept {
    std::uint32_t out = Bit(Reason::Seen);
    if (f.ordered) out |= Bit(Reason::Ordered);
    if (!hasProperty) out |= Bit(Reason::NoProperty);
    if ((f.flags & kNodeAlwaysDraw) != 0) out |= Bit(Reason::AlwaysDraw);
    if (f.skinned) out |= Bit(Reason::Skinned);
    if (f.instanced) out |= Bit(Reason::Instanced);
    if (f.instanced && (f.flags & kNodeAlwaysDraw) != 0) out |= Bit(Reason::InstancedAlwaysDraw);
    if (hasProperty) {
        if (classAsked && f.excludedShader) out |= Bit(Reason::ExcludedShader);
        if (classAsked && f.instanced && !f.grass) out |= Bit(Reason::InstancedNotGrass);
        if (f.lodObjects) out |= Bit(Reason::LodObjects);
        if (f.lodLandscape) out |= Bit(Reason::LodLandscape);
    }
    if (!f.instanced && !(hasProperty && f.lodObjects)) out |= Bit(Reason::Neither);
    return out;
}

std::string DiagnosisText(const Diagnosis& d, std::uintptr_t base) {
    const auto at = [&](std::uint64_t address) { return address >= base ? std::format("+{:X}", address - base) : std::format("{:X}", address); };
    std::string out = std::format("[SizeCull] diagnosis over {} sampled frames:", d.frames);
    for (std::size_t i = 0; i < d.reasons.size(); ++i) out += std::format(" {} {}", Name(static_cast<Reason>(i)), d.reasons[i]);
    out += "; type byte";
    bool any = false;
    for (std::uint32_t i = 0; i < d.types.size(); ++i) {
        if (!d.types[i]) continue;
        out += std::format(" {}{}:{}", i == kTypeBins - 1 ? ">=" : "", i, d.types[i]);
        any = true;
    }
    if (!any) out += " none";
    out += "; shader flag bits";
    any = false;
    for (std::uint32_t i = 0; i < d.shaderBits.size(); ++i) {
        if (!d.shaderBits[i]) continue;
        out += std::format(" {}:{}", i, d.shaderBits[i]);
        any = true;
    }
    if (!any) out += " none";
    out += "; geometry classes";
    for (const auto v : d.geometryClasses)
        if (v) out += std::format(" {}/type {}", at(v >> 8), v & 0xFF);
    out += "; shader classes";
    for (const auto v : d.shaderClasses)
        if (v) out += " " + at(v);
    out += "; multistream shader RTTIs";
    for (const auto v : d.multiStreamRttis)
        if (v) out += " " + at(v);
    out += std::format("; grass RTTI {}", d.grassRtti ? at(d.grassRtti) : std::string("unmapped"));
    return out;
}

std::uint64_t SkipMemory::Hash(const void* object) noexcept {
    std::uint64_t h = reinterpret_cast<std::uintptr_t>(object);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

bool SkipMemory::Skipped(const void* object, std::uint32_t frame) const noexcept {
    const std::uint64_t h = Hash(object);
    const std::uint64_t key = static_cast<std::uint32_t>(h) | 1u;
    const std::size_t first = static_cast<std::size_t>(h >> (64 - kSlotsLog2));
    for (const std::size_t index : {first, first ^ 1u}) {
        const std::uint64_t entry = slots_[index].load(std::memory_order_relaxed);
        if ((entry >> 32) == key && Fresh(entry, frame)) return true;
    }
    return false;
}

bool SkipMemory::Remember(const void* object, std::uint32_t frame) noexcept {
    const std::uint64_t h = Hash(object);
    const std::uint64_t key = static_cast<std::uint32_t>(h) | 1u;
    const std::size_t first = static_cast<std::size_t>(h >> (64 - kSlotsLog2)), second = first ^ 1u;
    const std::uint64_t value = key << 32 | frame;
    const std::uint64_t a = slots_[first].load(std::memory_order_relaxed), b = slots_[second].load(std::memory_order_relaxed);
    // Its own entry first, then a free slot; another object's fresh entry is never taken (it would lose its band).
    std::size_t target;
    if ((a >> 32) == key) target = first;
    else if ((b >> 32) == key) target = second;
    else if (!Fresh(a, frame)) target = first;
    else if (!Fresh(b, frame)) target = second;
    else return false;
    slots_[target].store(value, std::memory_order_relaxed);
    return true;
}

void SkipMemory::Clear() noexcept {
    for (std::size_t i = 0; i < (std::size_t(1) << kSlotsLog2); ++i) slots_[i].store(0, std::memory_order_relaxed);
}

ClearList::Result ClearList::Clear(std::uint8_t* at) noexcept {
    auto* byte = reinterpret_cast<volatile std::uint8_t*>(at);
    const std::uint8_t was = *byte;
    // Already out (the engine's own answer, or a second call for the same byte): nothing to set back.
    if (!was) return Result::AlreadyClear;
    const std::uint32_t index = next_.fetch_add(1, std::memory_order_relaxed);
    if (index >= capacity_) return Result::Full;
    entries_[index] = Entry{at, was};
    *byte = 0;
    return Result::Cleared;
}

std::uint32_t ClearList::Restore() noexcept {
    const std::uint32_t count = Size();
    // Newest first: should one byte be in the list twice, it ends with what it held before the first clear.
    for (std::uint32_t i = count; i-- > 0;) *reinterpret_cast<volatile std::uint8_t*>(entries_[i].at) = entries_[i].was;
    next_.store(0, std::memory_order_relaxed);
    return count;
}

}  // namespace fobj::cull::sizecull
