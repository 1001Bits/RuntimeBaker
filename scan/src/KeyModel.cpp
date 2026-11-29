// Faster Objects FO4 scanner: eligibility and key model (m1-parity/keys.py + eligible.py with the m1-dlc corrections:
// no-LAND rule v2, SCOL bound from parts).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "KeyModel.h"

#include <zlib.h>

#include <DirectXMath.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace fobj::scan {

std::array<double, 9> MulRot(const std::array<double, 9>& a, const std::array<double, 9>& b) noexcept {
    std::array<double, 9> m{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            double v = 0.0;
            for (int k = 0; k < 3; ++k) v += a[static_cast<std::size_t>(3 * i + k)] * b[static_cast<std::size_t>(3 * k + j)];
            m[static_cast<std::size_t>(3 * i + j)] = v;
        }
    }
    return m;
}

Xf ComposeAsEngine(const Xf& p, const Xf& c) noexcept {
    float pr[9], cr[9];
    for (std::size_t i = 0; i < 9; ++i) {
        pr[i] = static_cast<float>(p.r[i]);
        cr[i] = static_cast<float>(c.r[i]);
    }
    const float pt[3] = {static_cast<float>(p.t[0]), static_cast<float>(p.t[1]), static_cast<float>(p.t[2])};
    const float ct[3] = {static_cast<float>(c.t[0]), static_cast<float>(c.t[1]), static_cast<float>(c.t[2])};
    const float ps = static_cast<float>(p.s), cs = static_cast<float>(c.s);
    Xf out;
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
        out.t[i] = static_cast<double>(sc + pt[i]);
    }
    out.s = static_cast<double>(ps * cs);
    return out;
}

Xf Compose(const Xf& p, const Xf& c) noexcept {
    Xf out;
    const double vx = p.r[0] * c.t[0] + p.r[1] * c.t[1] + p.r[2] * c.t[2];
    const double vy = p.r[3] * c.t[0] + p.r[4] * c.t[1] + p.r[5] * c.t[2];
    const double vz = p.r[6] * c.t[0] + p.r[7] * c.t[1] + p.r[8] * c.t[2];
    out.r = MulRot(p.r, c.r);
    out.t = {p.t[0] + p.s * vx, p.t[1] + p.s * vy, p.t[2] + p.s * vz};
    out.s = p.s * c.s;
    return out;
}

std::array<double, 3> Apply(const Xf& xf, const std::array<double, 3>& v) noexcept {
    const double wx = xf.r[0] * v[0] + xf.r[1] * v[1] + xf.r[2] * v[2];
    const double wy = xf.r[3] * v[0] + xf.r[4] * v[1] + xf.r[5] * v[2];
    const double wz = xf.r[6] * v[0] + xf.r[7] * v[1] + xf.r[8] * v[2];
    return {xf.t[0] + xf.s * wx, xf.t[1] + xf.s * wy, xf.t[2] + xf.s * wz};
}

// A reference's rotation as the engine and the CK build it: DirectXMath rotations about x, y and z with DirectXMath's own sine / cosine
// approximation (XMScalarSinCos, as NiMatrix3::MakeZRotation and FromEulerAnglesXYZ call it, OG 0x140187F70, 0x141B90DA0), combined as
// Rx * (Ry * Rz) in float, row major (the NiMatrix3 layout). Bit for bit the rotation of 2,249 of 2,278 vanilla precombined instances of
// plain refs (115 cells, 12 Nov 2026); exact sine and cosine in double differ in the last bits of 96% of all instances.
std::array<double, 9> EulerToMatrix(const float rot[3]) noexcept {
    using namespace DirectX;
    const XMMATRIX m = XMMatrixMultiply(XMMatrixRotationX(rot[0]), XMMatrixMultiply(XMMatrixRotationY(rot[1]), XMMatrixRotationZ(rot[2])));
    XMFLOAT4X4 f;
    XMStoreFloat4x4(&f, m);
    return {f._11, f._12, f._13, f._21, f._22, f._23, f._31, f._32, f._33};
}

Bound MergeBound(const Bound& a, const Bound& b) noexcept {
    if (a.r <= 0.0) return b;
    if (b.r <= 0.0) return a;
    const double dx = b.c[0] - a.c[0], dy = b.c[1] - a.c[1], dz = b.c[2] - a.c[2];
    const double d = std::hypot(dx, dy, dz);
    if (d + b.r <= a.r) return a;
    if (d + a.r <= b.r) return b;
    const double r = (d + a.r + b.r) * 0.5;
    const double k = d > 0.0 ? (r - a.r) / d : 0.0;
    Bound out;
    out.c = {a.c[0] + dx * k, a.c[1] + dy * k, a.c[2] + dz * k};
    out.r = r;
    return out;
}

u32 CrcRaw(const void* bytes, std::size_t size) noexcept {
    return static_cast<u32>(crc32(0xFFFFFFFFul, static_cast<const Bytef*>(bytes), static_cast<uInt>(size))) ^ 0xFFFFFFFFu;
}

u32 ExteriorKeyFromLocal(double lx, double ly, double lz, double r, u32 baseFlags) noexcept {
    constexpr int kXY = 2, kZ = 4;
    constexpr double hx = 2048.0 / kXY, hz = 2048.0 / kZ;
    u32 mask[5] = {};
    for (int ix = 0; ix < kXY; ++ix) {
        for (int iy = 0; iy < kXY; ++iy) {
            for (int iz = 0; iz < kZ; ++iz) {
                const double cx = (2 * ix + 1) * hx, cy = (2 * iy + 1) * hx, cz = (2 * iz + 1) * hz;
                if (std::abs(lx - cx) - (hx + r) <= 0.0 && std::abs(ly - cy) - (hx + r) <= 0.0 && std::abs(lz - cz) - (hz + r) <= 0.0) {
                    mask[iz] |= 1u << ((kXY + 1) * ix + iy);
                }
            }
        }
    }
    u32 k = CrcRaw(mask, sizeof mask) >> 2;
    if (r < 100.0) k |= 0x40000000u;
    if (baseFlags & kFlagNonOccluder) k |= 0x80000000u;
    return k;
}

u32 LatticeKey(double cx, double cy, double cz, u32 baseFlags) noexcept {
    const auto conv = [](double x) -> float {
        const auto fl = static_cast<std::int64_t>(std::floor(x));
        return static_cast<float>(static_cast<double>(static_cast<u32>(static_cast<std::uint64_t>(fl) & ~std::uint64_t{0x1FF})));
    };
    const float v[3] = {conv(cx), conv(cy), conv(cz)};
    u32 k = CrcRaw(v, sizeof v) >> 2;
    if (baseFlags & kFlagNonOccluder) k |= 0x80000000u;
    return k;
}

std::string_view Name(Eligibility e) noexcept {
    switch (e) {
        case Eligibility::Eligible: return "eligible";
        case Eligibility::NotStatic: return "base not STAT/SCOL";
        case Eligibility::NoModel: return "no model";
        case Eligibility::MarkerFlag: return "base marker flag 0x800000";
        case Eligibility::Deleted: return "deleted 0x20";
        case Eligibility::Disabled: return "initially disabled 0x800";
        case Eligibility::RefFlag400000: return "ref flag 0x400000";
        case Eligibility::BaseFlag400000: return "base flag 0x400000";
        case Eligibility::EnableParent: return "enable parent XESP";
        case Eligibility::AttachRef: return "attach ref XATR";
        case Eligibility::Emittance: return "emittance XEMI";
        case Eligibility::LocRefType: return "location ref type XLRT";
        case Eligibility::UnsafeLink: return "unsafe linked ref (keyword != 00195411)";
        case Eligibility::NoDrawableShape: return "no drawable shape";
        case Eligibility::Scripted: return "scripted VMAD";
        case Eligibility::Persistent: return "persistent group";
        case Eligibility::WorkshopRecipe: return "workshop recipe near a workshop";
        default: return "?";
    }
}

KeyModel::KeyModel(const World& world, ModelSource& models) : w_(world), models_(models) {
    // A ref's links as its winning record has them.
    for (const LinkRec& l : w_.links) {
        if (l.keyword == kSafeLinkKeyword) continue;
        const i32 wi = w_.WinnerOf(l.ref);
        if (wi >= 0 && w_.refs[static_cast<std::size_t>(wi)].file == l.file) unsafeLinks_.push_back(l.ref);
    }
    std::sort(unsafeLinks_.begin(), unsafeLinks_.end());
    unsafeLinks_.erase(std::unique(unsafeLinks_.begin(), unsafeLinks_.end()), unsafeLinks_.end());
}

bool KeyModel::Unsafe(u32 ref) const { return std::binary_search(unsafeLinks_.begin(), unsafeLinks_.end(), ref); }

std::string KeyModel::ModelPath(u32 base) const {
    std::string m(w_.BaseModel(base));
    std::replace(m.begin(), m.end(), '\\', '/');
    if (m.rfind("meshes/", 0) == 0) m.erase(0, 7);
    return m;
}

Xf KeyModel::RefXf(const RefRec& r) noexcept {
    Xf xf;
    xf.r = EulerToMatrix(r.rot);
    xf.t = {static_cast<double>(r.pos[0]), static_cast<double>(r.pos[1]), static_cast<double>(r.pos[2])};
    xf.s = static_cast<double>(r.scale);
    return xf;
}

std::vector<RefPart> KeyModel::Parts(const RefRec& r) const {
    std::vector<RefPart> out;
    const BaseRec* b = w_.BaseWinner(r.base);
    const Xf rxf = RefXf(r);
    if (b && b->sig == FourCC("SCOL")) {
        // A SCOL record without parts has nothing to bake (the CK bakes parts, not the merged cm*.nif).
        for (u32 i = 0; i < b->partsCount; ++i) {
            const ScolPartRec& part = w_.parts[b->partsOff + i];
            if (!part.base) continue;  // a null part: nothing to place
            const std::string model = ModelPath(part.base);
            for (u32 k = 0; k < part.placeCount; ++k) {
                const float* pl = w_.floats.data() + part.placeOff + k * 7;
                Xf local;
                local.r = EulerToMatrix(pl + 3);
                local.t = {static_cast<double>(pl[0]), static_cast<double>(pl[1]), static_cast<double>(pl[2])};
                local.s = static_cast<double>(pl[6]);
                RefPart p;
                p.base = part.base;
                p.scol = r.base;
                p.model = model;
                p.xf = Compose(rxf, local);
                p.xfEngine = ComposeAsEngine(rxf, local);
                out.push_back(std::move(p));
            }
        }
        return out;
    }
    RefPart p;
    p.base = r.base;
    p.model = ModelPath(r.base);
    p.xf = rxf;
    p.xfEngine = rxf;
    out.push_back(std::move(p));
    return out;
}

bool KeyModel::HasDrawable(u32 base, const BaseRec& b) {
    const auto it = drawable_.find(base);
    if (it != drawable_.end()) return it->second;
    bool ok = false;
    if (b.sig == FourCC("SCOL")) {
        for (u32 i = 0; i < b.partsCount && !ok; ++i) {
            ok = models_.Get(ModelPath(w_.parts[b.partsOff + i].base)).drawable;
        }
    } else {
        ok = models_.Get(ModelPath(base)).drawable;
    }
    drawable_[base] = ok;
    return ok;
}

Eligibility KeyModel::Check(const RefRec& r) {
    const BaseRec* b = w_.BaseWinner(r.base);
    if (!b || (b->sig != FourCC("STAT") && b->sig != FourCC("SCOL"))) return Eligibility::NotStatic;
    if (w_.BaseModel(r.base).empty()) return Eligibility::NoModel;
    if (b->flags & kFlagMarker) return Eligibility::MarkerFlag;
    if (r.flags & kFlagDeleted) return Eligibility::Deleted;
    if (r.flags & kFlagDisabled) return Eligibility::Disabled;
    if (r.flags & kFlagNoCollect) return Eligibility::RefFlag400000;
    if (b->flags & kFlagNoCollect) return Eligibility::BaseFlag400000;
    if (r.bits & refbits::kHasXesp) return Eligibility::EnableParent;
    if (r.bits & refbits::kAttach) return Eligibility::AttachRef;
    if (r.bits & refbits::kEmit) return Eligibility::Emittance;
    if (r.bits & refbits::kLocRefType) return Eligibility::LocRefType;
    if ((r.bits & refbits::kLinked) && Unsafe(r.fid)) return Eligibility::UnsafeLink;
    if (!HasDrawable(r.base, *b)) return Eligibility::NoDrawableShape;
    if (r.bits & refbits::kScript) return Eligibility::Scripted;
    if (r.GroupType() == 8) return Eligibility::Persistent;
    // CanCollectObject: Workshop::HasRecipe and FindNearestValidWorkshop (OG 0x1401F4780, Ghidra og-scrap1).
    if (WorkshopRef(r.fid)) return Eligibility::WorkshopRecipe;
    return Eligibility::Eligible;
}

std::optional<Bound> KeyModel::RefBound(const RefRec& r, bool includeMarkers) {
    const BaseRec* b = w_.BaseWinner(r.base);
    if (!b || w_.BaseModel(r.base).empty()) return std::nullopt;
    const auto modelBound = [&](const std::string& model, const Xf& xf) -> std::optional<Bound> {
        const ModelInfo& info = models_.Get(model);
        if (!info.ok) return std::nullopt;
        Bound bound;
        for (const ShapeBound& s : info.shapes) {
            if (!includeMarkers && s.marker) continue;
            const Xf world = Compose(xf, s.xf);
            Bound one;
            one.c = Apply(world, s.centre);
            one.r = s.radius * world.s;
            bound = MergeBound(bound, one);
        }
        return bound;
    };
    if (b->sig == FourCC("SCOL")) {
        bool any = false;
        Bound bound;
        for (const RefPart& part : Parts(r)) {
            const auto pb = modelBound(part.model, part.xf);
            if (pb) {
                any = true;
                bound = MergeBound(bound, *pb);
            }
        }
        if (!any) return std::nullopt;
        return bound;
    }
    return modelBound(ModelPath(r.base), RefXf(r));
}

double KeyModel::LandMin(u32 cell) {
    const auto cached = landMin_.find(cell);
    if (cached != landMin_.end()) return cached->second;
    const auto copies = w_.CopiesOf(cell);
    if (copies.empty()) return 0.0;
    const CellRec& c = w_.cells[copies.back()];
    const u32 world = c.world;
    const auto lands = w_.LandsOf(cell);
    double value;
    if (lands.empty()) {
        value = 0.0;
        bool done = false;
        const u32 parent = w_.WorldParentLand(world);
        if (parent && (c.bits & cellbits::kHasGrid)) {
            const u32 pc = w_.GridCell(parent, c.gridX, c.gridY);
            if (pc && !w_.LandsOf(pc).empty()) {
                value = LandMin(pc);
                done = true;
            }
        }
        if (!done) {
            const auto d = w_.WorldDefaultLand(world);
            value = d ? static_cast<double>(*d) : 0.0;
        }
    } else {
        const LandRec& l = w_.lands[lands.back()];
        if (!(l.dflags & 1) || !l.hasHeight) {
            const auto d = w_.WorldDefaultLand(world);
            value = d ? static_cast<double>(*d) : -2048.0;
        } else {
            value = l.minHeight;
        }
    }
    landMin_[cell] = value;
    return value;
}

void KeyModel::BuildRooms() {
    roomsBuilt_ = true;
    // Last XPRM of each ref; the listing order is the first time a ref was seen with one.
    std::unordered_map<u32, std::size_t> lastPrm;
    std::vector<u32> order;
    for (std::size_t i = 0; i < w_.prm.size(); ++i) {
        const auto [it, added] = lastPrm.try_emplace(w_.prm[i].ref, i);
        if (added) {
            order.push_back(w_.prm[i].ref);
        } else {
            it->second = i;
        }
    }
    for (const u32 fid : order) {
        const i32 wi = w_.WinnerOf(fid);
        if (wi < 0) continue;
        const RefRec& r = w_.refs[static_cast<std::size_t>(wi)];
        if (r.Sig() != RefSig::REFR) continue;
        const BaseRec* b = w_.BaseWinner(r.base);
        if (!b || (b->sig != FourCC("STAT") && b->sig != FourCC("SCOL"))) continue;
        const std::string_view ed = w_.Str(b->edidOff);
        const bool room = ed == "RoomMarker", portal = ed == "PortalMarker";
        if (!room && !portal) continue;
        const PrmRec& p = w_.prm[lastPrm[fid]];
        Marker m;
        m.fid = fid;
        m.portal = portal;
        m.pos = {static_cast<double>(r.pos[0]), static_cast<double>(r.pos[1]), static_cast<double>(r.pos[2])};
        m.r = EulerToMatrix(r.rot);
        m.s = static_cast<double>(r.scale);
        m.half = {static_cast<double>(p.half[0]), static_cast<double>(p.half[1]), static_cast<double>(p.half[2])};
        markers_[r.cell].push_back(m);
    }
    // XRMR byte 2 bit 0 = master room; a non-master room maps to the master it links through XLRM (either direction).
    std::unordered_map<u32, u32> xrmr;
    for (const RmrRec& x : w_.rmr) xrmr[x.ref] = x.byte2;
    const auto isMaster = [&](u32 f) {
        const auto it = xrmr.find(f);
        return it == xrmr.end() || (it->second & 1) != 0;
    };
    std::unordered_map<u32, std::vector<u32>> links, back;
    for (const LrmRec& l : w_.lrm) {
        const i32 wi = w_.WinnerOf(l.ref);
        if (wi < 0 || w_.refs[static_cast<std::size_t>(wi)].file != l.file) continue;
        links[l.ref].push_back(l.target);
        back[l.target].push_back(l.ref);
    }
    std::vector<u32> rooms;
    for (const auto& [f, v] : xrmr) rooms.push_back(f);
    for (const auto& [f, v] : links) rooms.push_back(f);
    for (const u32 f : rooms) {
        if (isMaster(f)) continue;
        u32 chosen = 0;
        if (const auto it = links.find(f); it != links.end()) {
            for (const u32 l : it->second) {
                if (isMaster(l)) {
                    chosen = l;
                    break;
                }
            }
        }
        if (!chosen) {
            if (const auto it = back.find(f); it != back.end()) {
                for (const u32 m : it->second) {
                    if (isMaster(m)) {
                        chosen = m;
                        break;
                    }
                }
            }
        }
        if (chosen) masterRoom_[f] = chosen;
    }
}

bool KeyModel::Inside(const Marker& m, const std::array<double, 3>& p) const noexcept {
    const double dx = p[0] - m.pos[0], dy = p[1] - m.pos[1], dz = p[2] - m.pos[2];
    const double lx = (m.r[0] * dx + m.r[3] * dy + m.r[6] * dz) / m.s;
    const double ly = (m.r[1] * dx + m.r[4] * dy + m.r[7] * dz) / m.s;
    const double lz = (m.r[2] * dx + m.r[5] * dy + m.r[8] * dz) / m.s;
    return std::abs(lx) <= m.half[0] && std::abs(ly) <= m.half[1] && std::abs(lz) <= m.half[2];
}

u32 KeyModel::RoomFor(u32 cell, const Bound& bound) {
    if (!roomsBuilt_) BuildRooms();
    const auto it = markers_.find(cell);
    if (it == markers_.end()) return 0;
    for (const Marker& m : it->second) {
        if (m.portal && Inside(m, bound.c)) return m.fid;
    }
    const Marker* best = nullptr;
    double bestVolume = -1.0;
    for (const Marker& m : it->second) {
        if (m.portal || !Inside(m, bound.c)) continue;
        const double v = m.half[0] * m.half[1] * m.half[2] * m.s * m.s * m.s;
        if (v > bestVolume) {
            bestVolume = v;
            best = &m;
        }
    }
    if (!best) return 0;
    const auto master = masterRoom_.find(best->fid);
    return master != masterRoom_.end() ? master->second : best->fid;
}

bool KeyModel::IsRoomKey(u32 cell, u32 key) {
    if (!roomsBuilt_) BuildRooms();
    const auto it = markers_.find(cell);
    if (it == markers_.end()) return false;
    const u32 id = key & 0x7FFFFFFFu;
    for (const Marker& m : it->second) {
        if (m.fid == id) return true;
        const auto master = masterRoom_.find(m.fid);
        if (master != masterRoom_.end() && master->second == id) return true;
    }
    return false;
}

u32 KeyModel::Key(u32 cell, const Bound& bound, u32 baseFlags) {
    const auto copies = w_.CopiesOf(cell);
    const CellRec* c = copies.empty() ? nullptr : &w_.cells[copies.back()];
    if (c && c->world) {
        const double lx = bound.c[0] - c->gridX * 4096.0;
        const double ly = bound.c[1] - c->gridY * 4096.0;
        const double lz = bound.c[2] - LandMin(cell);
        return ExteriorKeyFromLocal(lx, ly, lz, bound.r, baseFlags);
    }
    if (const u32 room = RoomFor(cell, bound)) {
        return room | (baseFlags & kFlagNonOccluder ? 0x80000000u : 0u);
    }
    return LatticeKey(bound.c[0], bound.c[1], bound.c[2], baseFlags);
}

std::optional<u32> KeyModel::KeyOf(u32 cell, const RefRec& winner, bool includeMarkers) {
    const auto bound = RefBound(winner, includeMarkers);
    if (!bound) return std::nullopt;
    const BaseRec* b = w_.BaseWinner(winner.base);
    return Key(cell, *bound, b ? b->flags : 0u);
}

}  // namespace fobj::scan
