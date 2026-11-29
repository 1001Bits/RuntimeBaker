// Faster Objects FO4 scanner: which refs combine and into which key, reproduced offline from plugin data and NIF bounds.
// Engine sources (OG 1.10.163): TESObjectREFR::CanCollectObject 0x140401320, TESObjectCELL::CalcCollectedObjectKeyForRef
// 0x1403B7B30, AttachObjectToRoom / AttachToPortalInRoom. At run time the engine's own functions are exact; this model is
// what an offline planner has (fo4: eligibility 98.7%, exterior keys 99.8%, interior keys 92.2%). All math is in doubles
// (lesson hiz-float-precision: float cell math broke far from the origin).
//
// Exterior key: ref world bound relative to (gridX*4096, gridY*4096, LAND minimum); 2x2x4 boxes of 2048x2048x1024 tiling
// 4096^3; bit 3*ix+iy of word iz when |p-c| <= h+r on every axis; key = CRC(5 words) >> 2, | 0x40000000 radius < 100,
// | 0x80000000 base form flag 0x10. CRC = BSCRC32: table CRC, seed 0, no final xor.
// Interior key: a PortalMarker box holding the bound centre -> portal id; else the largest RoomMarker box holding it -> its
// master room; else CRC(3 floats = floor(c) & ~511, converted as unsigned 32 bit) >> 2; | 0x80000000 non-occluder.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "World.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fobj::scan {

// A transform in the Gamebryo form: world(v) = t + s * (R * v); R row-major.
struct Xf {
    std::array<double, 9> r{1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
    std::array<double, 3> t{0.0, 0.0, 0.0};
    double s = 1.0;
};
std::array<double, 9> MulRot(const std::array<double, 9>& a, const std::array<double, 9>& b) noexcept;
Xf Compose(const Xf& parent, const Xf& child) noexcept;
// parent * child as the engine's NiTransform product computes it in float (values returned as doubles of floats): rotation entries
// (a0 b0 + a1 b1) + a2 b2, translation ((r0 x + r1 y) + r2 z) * s + t per row, scale s * s. Bit for bit the transform of 1,278 /
// 1,285 (rotation) and 1,285 / 1,285 (translation, scale) vanilla precombined instances of SCOL parts (115 cells, 12 Nov 2026).
Xf ComposeAsEngine(const Xf& parent, const Xf& child) noexcept;
std::array<double, 3> Apply(const Xf& xf, const std::array<double, 3>& v) noexcept;
// Plugin rotation angles (radians) to a matrix: the product X * Y * Z with negated angles (verified against the CK's
// instance matrices, max error 2e-7).
std::array<double, 9> EulerToMatrix(const float rot[3]) noexcept;

struct Bound {
    std::array<double, 3> c{0.0, 0.0, 0.0};
    double r = 0.0;
};
Bound MergeBound(const Bound& a, const Bound& b) noexcept;

// What the key rules need from a NIF: every shape's transform and bound.
struct ShapeBound {
    Xf xf;  // the full node chain
    std::array<double, 3> centre{};
    double radius = 0.0;
    bool marker = false;  // the shape or an ancestor node is named *EditorMarker*
};
struct ModelInfo {
    bool ok = false;      // false: missing or unreadable
    std::string status;   // "ok", "missing", "error: ..."
    std::vector<ShapeBound> shapes;
    bool drawable = false;  // at least one non-marker shape
};
// `model` is relative to meshes/, lower case, forward slashes.
class ModelSource {
public:
    virtual ~ModelSource() = default;
    virtual const ModelInfo& Get(const std::string& model) = 0;
};

u32 CrcRaw(const void* bytes, std::size_t size) noexcept;  // BSCRC32: seed 0, no final xor
// Pure key math. Local = bound centre minus (gridX*4096, gridY*4096, land minimum).
u32 ExteriorKeyFromLocal(double lx, double ly, double lz, double radius, u32 baseFlags) noexcept;
u32 LatticeKey(double cx, double cy, double cz, u32 baseFlags) noexcept;

enum class Eligibility : u8 {
    Eligible, NotStatic, NoModel, MarkerFlag, Deleted, Disabled, RefFlag400000, BaseFlag400000, EnableParent, AttachRef,
    Emittance, LocRefType, UnsafeLink, NoDrawableShape, Scripted, Persistent,
    WorkshopRecipe,  // a workshop recipe item near a workshop (KeyModel::SetWorkshopRefs)
    Count
};
std::string_view Name(Eligibility e) noexcept;

// One part of a ref: a STAT/SCOL ref's model, or each placement of each SCOL part.
struct RefPart {
    u32 base = 0;       // the part's base form
    u32 scol = 0;       // the SCOL base for parts of a SCOL ref, else 0
    std::string model;  // relative to meshes/, lower case, forward slashes
    Xf xf;
    // The placement as the engine and the CK compute it, in float (plans carry this one): equal to xf for a plain ref; for a SCOL part
    // ComposeAsEngine(ref, placement). xf keeps the double composition the key model uses.
    Xf xfEngine;
};

class KeyModel {
public:
    KeyModel(const World& world, ModelSource& models);

    // Winner's model with forward slashes.
    std::string ModelPath(u32 base) const;
    // The ref's placement (DATA + XSCL).
    static Xf RefXf(const RefRec& r) noexcept;
    // The ref's parts, the way the CK bakes them: SCOL refs expand to their parts.
    std::vector<RefPart> Parts(const RefRec& r) const;

    // TESObjectREFR::CanCollectObject, the plugin-visible part, in the census' rule order.
    Eligibility Check(const RefRec& winner);

    // The references the workshop rule leaves out (umbra WorkshopRuleRefs: a workshop recipe item near a workshop, sorted form ids):
    // Check refuses them as WorkshopRecipe. Not set (the census, which reads no recipes): the rule is not applied. Plugin references
    // only, so a settlement's player-built objects (ExtraRefsPlanJson) never match.
    void SetWorkshopRefs(std::vector<u32> refs) noexcept { workshopRefs_ = std::move(refs); }
    bool WorkshopRef(u32 ref) const noexcept { return std::binary_search(workshopRefs_.begin(), workshopRefs_.end(), ref); }

    // The ref's world bound: merged shape spheres incl. markers by default; a SCOL ref merges its parts.
    std::optional<Bound> RefBound(const RefRec& winner, bool includeMarkers = true);

    // The land minimum a cell's exterior key uses, with the no-LAND rule: the parent world's LAND at the same grid when
    // the world uses parent land data (WNAM + PNAM bit 0), else the world's default land height.
    double LandMin(u32 cell);

    // The key for a bound in a cell. Exterior needs the cell's grid.
    u32 Key(u32 cell, const Bound& bound, u32 baseFlags);

    // Winner's key, or nothing without a bound.
    std::optional<u32> KeyOf(u32 cell, const RefRec& winner, bool includeMarkers = true);

    // The room or portal an interior bound centre sits in, 0 for none.
    u32 RoomFor(u32 cell, const Bound& bound);

    // An interior key made from a portal or a (master) room rather than from the lattice: the CK builds those keys first
    // (CK FUN_140D3F010), the rest after them in ascending order (FUN_140D3FB40).
    bool IsRoomKey(u32 cell, u32 key);

private:
    struct Marker {
        u32 fid = 0;
        bool portal = false;
        std::array<double, 3> pos{};
        std::array<double, 9> r{};
        double s = 1.0;
        std::array<double, 3> half{};
    };
    void BuildRooms();
    bool HasDrawable(u32 base, const BaseRec& b);
    bool Unsafe(u32 ref) const;
    bool Inside(const Marker& m, const std::array<double, 3>& p) const noexcept;

    const World& w_;
    ModelSource& models_;
    bool roomsBuilt_ = false;
    std::vector<u32> workshopRefs_;  // SetWorkshopRefs
    std::unordered_map<u32, std::vector<Marker>> markers_;
    std::unordered_map<u32, u32> masterRoom_;
    std::unordered_map<u32, bool> drawable_;
    std::vector<u32> unsafeLinks_;  // sorted ref ids whose winner has a keyword other than the safe one
    std::unordered_map<u32, double> landMin_;
};

// The keyword whose linked refs still combine (Fallout4.esm 00195411).
inline constexpr u32 kSafeLinkKeyword = 0x00195411;

}  // namespace fobj::scan
