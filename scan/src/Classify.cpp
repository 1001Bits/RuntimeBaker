// Faster Objects FO4 scanner: engine model E, ported from the verified census (loadorder/tools/census.py, classify, model E).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Classify.h"

#include "PluginReader.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <numbers>
#include <vector>

namespace fobj::scan {
namespace {

// A collection part's placements as the engine reads them: 7 floats each (position, rotation in radians, scale) with the part's base.
struct Placement {
    u32 base;
    const float* v;
};

std::vector<Placement> PlacementsOf(const World& w, const BaseRec& b) {
    std::vector<Placement> out;
    for (u32 i = 0; i < b.partsCount; ++i) {
        const ScolPartRec& part = w.parts[b.partsOff + i];
        for (u32 k = 0; k < part.placeCount; ++k) out.push_back({part.base, &w.floats[part.placeOff + k * 7]});
    }
    return out;
}

bool SamePlacement(const Placement& a, const Placement& b) noexcept {
    if (a.base != b.base) return false;
    for (int k = 0; k < 3; ++k)
        if (!(std::abs(static_cast<double>(a.v[k]) - b.v[k]) <= 0.01)) return false;
    for (int k = 3; k < 6; ++k)
        if (!(std::abs(std::remainder(static_cast<double>(a.v[k]) - b.v[k], 2.0 * std::numbers::pi)) <= 1e-3)) return false;
    return std::abs(static_cast<double>(a.v[6]) - b.v[6]) <= 1e-4;
}

// The stale rule's "same model and placements" for two versions of a base: equal signatures, or (a signature that differs only by
// how a plugin saved its collection: another order, 2 pi for 0, -pi for pi, float noise, a value on either side of a rounding step)
// the same model and the same placements within 1/100 unit, 1/1000 radian and 1/10000 of scale (28 Nov 2026: Scrap Everything's
// Far Harbor SCOL overrides, which the canonical signature alone left 50 builds stale for).
bool SameGeometry(const World& w, const BaseRec& a, const BaseRec& b) {
    if (a.geom == b.geom) return true;
    if (w.Str(a.modlOff) != w.Str(b.modlOff) || !a.partsCount || !b.partsCount) return false;
    const auto pa = PlacementsOf(w, a);
    auto pb = PlacementsOf(w, b);
    if (pa.size() != pb.size() || pa.size() > 4096) return false;
    for (const Placement& x : pa) {
        const auto match = std::find_if(pb.begin(), pb.end(), [&](const Placement& y) { return SamePlacement(x, y); });
        if (match == pb.end()) return false;
        pb.erase(match);
    }
    return true;
}

constexpr int kGroupPersistent = 8, kGroupTemporary = 9;

// census.DRAW_BASES: bases whose references draw 3D.
bool IsDrawBase(u32 s) noexcept {
    switch (s) {
        case FourCC("STAT"): case FourCC("SCOL"): case FourCC("MSTT"): case FourCC("FURN"): case FourCC("ACTI"):
        case FourCC("DOOR"): case FourCC("CONT"): case FourCC("LIGH"): case FourCC("TREE"): case FourCC("FLOR"):
        case FourCC("MISC"): case FourCC("TACT"): case FourCC("TERM"): case FourCC("BNDS"): case FourCC("MOVS"):
        case FourCC("ADDN"): case FourCC("WEAP"): case FourCC("ARMO"): case FourCC("ALCH"): case FourCC("BOOK"):
        case FourCC("KEYM"): case FourCC("AMMO"): case FourCC("NOTE"): case FourCC("CMPO"): case FourCC("INGR"):
        case FourCC("PKIN"):
            return true;
        default:
            return false;
    }
}

// One copy's XCRI as sets, built only for copies that carry it.
struct XcriSet {
    bool built = false, present = false;
    u32 meshes = 0;
    std::vector<u32> refs, keys;  // sorted, unique
};

double AngDiff(double x, double y) noexcept {
    const double tau = 2.0 * std::numbers::pi;
    const double d = std::fmod(std::abs(x - y), tau);
    return std::min(d, tau - d);
}

class Classifier {
public:
    Classifier(const World& world, const ClassifyOptions& options) : w_(world), opt_(options) {
        fileNames_.reserve(w_.files.size());
        for (const auto& f : w_.files) fileNames_.push_back(&f.name);
    }

    void Run(ClassifyResult& out) {
        for (const u32 gc : w_.CellIds()) {
            CellReport r;
            if (!Cell(gc, r)) continue;
            ++out.totals[static_cast<std::size_t>(r.cls)];
            if (r.cls == CellClass::None) continue;
            if (r.cls == CellClass::Wiped) out.refs3d += r.refs3d;
            out.cells.push_back(std::move(r));
        }
        std::sort(out.cells.begin(), out.cells.end(), [](const CellReport& a, const CellReport& b) { return a.cell < b.cell; });
    }

private:
    const XcriSet& Set(std::span<const u32> copies, std::size_t pos) {
        XcriSet& s = sets_[pos];
        if (s.built) return s;
        s.built = true;
        const XcriView v = w_.Xcri(w_.cells[copies[pos]]);
        if (!v.Valid()) return s;
        s.present = true;
        s.meshes = v.meshes;
        s.refs.resize(v.refCount);
        for (u32 i = 0; i < v.refCount; ++i) s.refs[i] = v.PairRef(i);
        std::sort(s.refs.begin(), s.refs.end());
        s.refs.erase(std::unique(s.refs.begin(), s.refs.end()), s.refs.end());
        s.keys.assign(v.raw + 2, v.raw + 2 + v.keyCount);
        std::sort(s.keys.begin(), s.keys.end());
        s.keys.erase(std::unique(s.keys.begin(), s.keys.end()), s.keys.end());
        return s;
    }
    bool HasRefs(std::span<const u32> copies, std::size_t pos) { return !Set(copies, pos).refs.empty(); }

    const std::vector<u8>& BSet(u32 file) {
        auto it = bsets_.find(file);
        if (it == bsets_.end()) it = bsets_.emplace(file, BuilderSet(w_, file)).first;
        return it->second;
    }

    // census: last copy of `file` in the sorted copies
    std::size_t LastPosOfFile(std::span<const u32> copies, u32 file) const {
        for (std::size_t i = copies.size(); i-- > 0;) {
            if (w_.cells[copies[i]].file == file) return i;
        }
        return 0;
    }

    u32 BuildOriginOf(std::span<const u32> copies, u32 effFile) {
        const std::size_t edPos = LastPosOfFile(copies, effFile);
        const XcriSet& ed = Set(copies, edPos);
        const u32 p = w_.cells[copies[edPos]].pcmb;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const XcriSet& s = Set(copies, i);
            if (s.present && s.refs == ed.refs && s.keys == ed.keys && (!p || w_.cells[copies[i]].pcmb == p)) {
                return w_.cells[copies[i]].file;
            }
        }
        return effFile;
    }

    std::vector<u32> Rebuilds(std::span<const u32> copies) {
        std::vector<u32> out;
        std::vector<std::size_t> seen;
        u32 maxp = 0;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const CellRec& d = w_.cells[copies[i]];
            const XcriSet& s = Set(copies, i);
            if (s.refs.empty()) continue;
            const u32 p = d.pcmb;
            if (!seen.empty() && !w_.files[d.file].vanilla && p) {
                bool known = false;
                for (const std::size_t j : seen) {
                    const XcriSet& o = sets_[j];
                    if (o.refs == s.refs && o.keys == s.keys) {
                        known = true;
                        break;
                    }
                }
                if (!known || p > maxp) out.push_back(d.file);
            }
            seen.push_back(i);
            maxp = std::max(maxp, p);
        }
        return out;
    }

    bool EligibleStatic(const RefRec& v) const {
        if (v.Sig() != RefSig::REFR || v.GroupType() != kGroupTemporary || (v.flags & (0x20u | 0x800u | 0x400u)) || v.xesp ||
            (v.bits & refbits::kLinked)) {
            return false;
        }
        const BaseRec* b = w_.BaseWinner(v.base);
        if (!b || (b->sig != FourCC("STAT") && b->sig != FourCC("SCOL")) || w_.Str(b->modlOff).empty()) return false;
        if (b->sig == FourCC("STAT") && (b->flags & (kFlagMarker | 0x4u))) return false;
        return !w_.IsCraftable(v.base);
    }

    // census.drawable: the base type, or 0.
    u32 Drawable(const RefRec& v) const {
        if (v.flags & kFlagDeleted) return 0;
        const BaseRec* b = w_.BaseWinner(v.base);
        if (!b || !IsDrawBase(b->sig)) return 0;
        if (b->sig == FourCC("STAT") && (b->flags & kFlagMarker)) return 0;
        if (b->sig != FourCC("LIGH") && w_.Str(b->modlOff).empty()) return 0;
        return b->sig;
    }

    std::string Region(u32 gworld, bool interior) const {
        if (interior) return "interior";
        const std::string name = w_.WorldName(gworld);
        if (name == "Commonwealth") return name;
        const int wf = w_.FileOfForm(gworld);
        const bool vanilla = wf >= 0 && w_.files[static_cast<std::size_t>(wf)].vanilla;
        if (vanilla && wf != 0) return "DLC-world:" + name;
        if (vanilla) return "FO4-world:" + name;
        return "mod-world:" + name;
    }

    static void AddCount(std::vector<FileCount>& list, u16 file, u32 n = 1) {
        for (auto& e : list) {
            if (e.file == file) {
                e.count += n;
                return;
            }
        }
        list.push_back({file, n});
    }

    struct Wipe {
        WipeRule rule;
        WipeStage stage;
        u16 file, date;
        u32 ref;
        i32 lost;    // copy position of the combined-refs extra at the wipe, -1 none
        i32 undone;  // file that re-armed it, -1 not undone
    };

    struct EState {
        u32 p = 0, v = 0;
        i32 c5 = -1;  // copy position of the combined-refs extra
    };

    void EApply(std::span<const u32> copies, std::size_t pos, EState& s, std::vector<Wipe>& wipes) {
        const CellRec& d = w_.cells[copies[pos]];
        if (d.flags & (kFlagPartialForm | kFlagDeleted)) return;
        s.p = d.pcmb;
        s.v = d.visi;
        if (HasRefs(copies, pos)) {
            if (s.c5 < 0) {
                for (Wipe& x : wipes) {
                    if (x.undone < 0) x.undone = d.file;
                }
            }
            s.c5 = static_cast<i32>(pos);
        }
    }

    static void EWipe(EState& s, std::vector<Wipe>& wipes, WipeRule rule, u16 file, u32 ref, u16 date, WipeStage stage) {
        wipes.push_back({rule, stage, file, date, ref, s.c5, -1});
        s.c5 = -1;
        s.p = 0;
        s.v = 0;
    }

    // persistent: group 8 records; temporary: group 9 records and LAND.
    void ECheck(u32 gc, std::span<const u32> copies, u16 file, WipeStage stage, bool persistent, bool temporary, bool cdx,
                EState& s, std::vector<Wipe>& wipes, u32& guardianBlocked) {
        for (const u32 rec : w_.ChildrenOf(gc, file)) {
            if (!s.p) return;
            const RefRec& v = w_.refs[rec];
            const int g = v.GroupType();
            if (!((persistent && g == kGroupPersistent) || (temporary && g == kGroupTemporary)) || !v.base) continue;
            if (!(v.date == 0 || v.date > s.p)) continue;
            // InvalidatesPreCalcDataForCell: same file byte as the cell, and in the cell's XCRI set.
            if (((v.fid ^ gc) & 0xFF000000u) != 0 || s.c5 < 0) continue;
            const auto& refs = Set(copies, static_cast<std::size_t>(s.c5)).refs;
            if (!std::binary_search(refs.begin(), refs.end(), v.fid)) continue;
            if (opt_.guardian && cdx) {
                ++guardianBlocked;
                continue;
            }
            EWipe(s, wipes, WipeRule::Ref, file, v.fid, v.date, stage);
        }
        if (temporary) {
            for (const u32 li : w_.LandsOf(gc)) {
                const LandRec& l = w_.lands[li];
                if (l.file == file && s.p && (l.date == 0 || l.date > s.p)) {
                    EWipe(s, wipes, WipeRule::Land, file, l.fid, l.date, stage);
                }
            }
        }
    }

    bool Cell(u32 gc, CellReport& r) {
        const auto copies = w_.CopiesOf(gc);
        if (copies.empty()) return false;
        sets_.assign(copies.size(), XcriSet{});
        const int originFile = w_.FileOfForm(gc);
        if (originFile < 0) return false;

        u32 gworld = 0;
        bool hasWorld = false, hasGrid = false, hasData = false, unreliable = false;
        i32 gx = 0, gy = 0;
        u32 dataf = 0;
        for (const u32 ci : copies) {
            const CellRec& d = w_.cells[ci];
            if (d.bits & cellbits::kPersistentWorldCell) return false;
            if (!hasWorld && d.world) {
                gworld = d.world;
                hasWorld = true;
            }
            if (d.bits & cellbits::kHasGrid) {
                hasGrid = true;
                gx = d.gridX;
                gy = d.gridY;
            }
            if (d.bits & cellbits::kHasData) {
                hasData = true;
                dataf = d.dataFlags;
            }
            unreliable = unreliable || (d.bits & cellbits::kBad);
        }
        const bool interior = !hasWorld || (hasData && (dataf & 1));
        if (!interior && !hasGrid) return false;

        const CellRec& win = w_.cells[copies.back()];
        const u16 winIdx = win.file;
        r.cell = gc;
        r.interior = interior;
        r.hasGrid = hasGrid;
        r.gridX = gx;
        r.gridY = gy;
        r.world = gworld;
        r.region = Latin1ToUtf8(Region(gworld, interior));
        r.origin = static_cast<u16>(originFile);
        r.vanillaOrigin = w_.files[r.origin].vanilla;
        r.winner = winIdx;
        r.unreliable = unreliable || w_.IsBadCell(gc);
        std::string_view edid = w_.Str(win.edidOff);
        if (edid.empty()) {
            for (const u32 ci : copies) {
                edid = w_.Str(w_.cells[ci].edidOff);
                if (!edid.empty()) break;
            }
        }
        r.edid = Latin1ToUtf8(edid);
        for (std::size_t i = 1; i < copies.size(); ++i) r.overriddenBy.push_back(w_.cells[copies[i]].file);
        for (std::size_t i = copies.size(); i-- > 0;) {
            if (w_.cells[copies[i]].xlcn) {
                r.location = Latin1ToUtf8(w_.LocationName(w_.cells[copies[i]].xlcn));
                break;
            }
        }

        std::vector<std::size_t> had;
        bool cdx = false, anyVisi = false;
        std::size_t fullPos = 0;
        bool anyFull = false;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const CellRec& d = w_.cells[copies[i]];
            if (d.visi) anyVisi = true;
            if (HasRefs(copies, i)) {
                had.push_back(i);
                if (w_.files[d.file].vanilla) cdx = true;
            }
            if (!(d.flags & kFlagPartialForm)) {
                fullPos = i;
                anyFull = true;
            } else {
                r.partialOverrides.push_back(d.file);
            }
        }
        if (!anyFull) fullPos = 0;
        const CellRec& fullrec = w_.cells[copies[fullPos]];

        // ---- model E ----
        EState s;
        std::vector<Wipe> wipes;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const u16 file = w_.cells[copies[i]].file;
            if (w_.files[file].header.master) {
                if (interior) {
                    EApply(copies, i, s, wipes);
                    ECheck(gc, copies, file, WipeStage::Startup, true, false, cdx, s, wipes, r.guardianBlocked);
                }
            } else {
                EApply(copies, i, s, wipes);
                ECheck(gc, copies, file, WipeStage::Startup, true, true, cdx, s, wipes, r.guardianBlocked);
            }
        }
        const u32 startP = s.p;
        u32 finalP;
        if (interior) {
            // LoadAllTempData: no CELL reload; master temp refs checked once against the startup state.
            for (std::size_t i = 0; i < copies.size(); ++i) {
                const u16 file = w_.cells[copies[i]].file;
                if (w_.files[file].header.master) ECheck(gc, copies, file, WipeStage::Load, false, true, cdx, s, wipes, r.guardianBlocked);
            }
            finalP = s.p;
        } else {
            // TESWorldSpace::LoadCell: every file's full copy again, master temp refs and LAND after each.
            for (std::size_t i = 0; i < copies.size(); ++i) {
                const u16 file = w_.cells[copies[i]].file;
                EApply(copies, i, s, wipes);
                if (w_.files[file].header.master) ECheck(gc, copies, file, WipeStage::Load, false, true, cdx, s, wipes, r.guardianBlocked);
            }
            finalP = startP;
        }
        if (!w_.files[winIdx].header.master && finalP == 0 && (s.c5 >= 0 || s.v)) {
            EWipe(s, wipes, WipeRule::EspCell, winIdx, 0, 0, WipeStage::Final);
        }

        const bool hasEff = s.c5 >= 0;
        const std::size_t effPos = hasEff ? static_cast<std::size_t>(s.c5) : 0;
        std::vector<const Wipe*> live;
        for (const Wipe& x : wipes) {
            if (x.undone >= 0) {
                if (r.undoneWipes.size() < 4) r.undoneWipes.push_back({x.rule, x.stage, x.file, static_cast<u16>(x.undone)});
                ++r.undoneCount;
            } else {
                live.push_back(&x);
            }
        }
        u8 wipeRules = 0;
        i32 lostPos = -1;
        if (!hasEff && !had.empty()) {
            if (!live.empty()) {
                for (const Wipe* x : live) wipeRules |= static_cast<u8>(1u << static_cast<int>(x->rule));
                for (std::size_t i = live.size(); i-- > 0;) {
                    if (live[i]->lost >= 0) {
                        lostPos = live[i]->lost;
                        break;
                    }
                }
                if (lostPos < 0) lostPos = static_cast<i32>(had.back());
            } else {
                wipeRules = 1u << static_cast<int>(WipeRule::Drop);
                lostPos = static_cast<i32>(had.back());
            }
        }
        r.finalPcmb = hasEff ? static_cast<u16>(s.p) : u16{0};
        r.finalVisi = hasEff ? static_cast<u16>(s.v) : u16{0};
        r.unguarded = hasEff && !s.p;
        r.previsOffByCopy = hasEff && !s.v && anyVisi;
        r.visi = fullrec.visi;
        r.pcmb = fullrec.pcmb;

        if (wipeRules) {
            r.cls = CellClass::Wiped;
            r.rules = wipeRules;
            const XcriSet& lost = Set(copies, static_cast<std::size_t>(lostPos));
            r.refs3d = static_cast<u32>(lost.refs.size());
            r.meshesLost = lost.meshes;
            r.previsLost = anyVisi;
            r.lostFile = w_.cells[copies[static_cast<std::size_t>(lostPos)]].file;
            std::vector<u16> by;
            if (wipeRules == (1u << static_cast<int>(WipeRule::Drop))) {
                by.push_back(winIdx);
                r.eventCounts[static_cast<std::size_t>(WipeRule::Drop)] = 1;
                r.events.push_back({WipeRule::Drop, WipeStage::Final, winIdx, 0, 0});
            }
            for (const Wipe* x : live) {
                by.push_back(x->file);
                ++r.eventCounts[static_cast<std::size_t>(x->rule)];
                if (r.events.size() < 5) r.events.push_back({x->rule, x->stage, x->file, x->date, x->ref});
            }
            std::sort(by.begin(), by.end(), [&](u16 a, u16 b) { return w_.files[a].name < w_.files[b].name; });
            by.erase(std::unique(by.begin(), by.end()), by.end());
            r.by = std::move(by);
        } else if (hasEff) {
            Intactish(gc, copies, effPos, r);
        } else {
            for (const u32 rec : w_.ChildrenOf(gc)) {
                const RefRec& child = w_.refs[rec];
                const i32 wi = w_.WinnerOf(child.fid);
                if (wi < 0) continue;
                const RefRec& wv = w_.refs[static_cast<std::size_t>(wi)];
                if (wv.file != child.file || wv.cell != gc) continue;
                if (EligibleStatic(wv)) {
                    ++r.eligibleRefs;
                    const int of = w_.FileOfForm(child.fid);
                    AddCount(r.eligibleBy, static_cast<u16>(of < 0 ? 0 : of));
                }
            }
            r.cls = r.eligibleRefs > 0 ? CellClass::Missing : CellClass::None;
        }
        return true;
    }

    void Intactish(u32 gc, std::span<const u32> copies, std::size_t effPos, CellReport& r) {
        const u16 effIdx = w_.cells[copies[effPos]].file;
        const XcriSet& eff = Set(copies, effPos);
        const u32 bIdx = BuildOriginOf(copies, effIdx);
        const auto& bset = BSet(bIdx);
        std::array<u32, static_cast<std::size_t>(StaleKind::Count)> stale{};
        std::vector<FileCount> staleBy;
        std::vector<StaleExample> examples;
        u32 staleRefs = 0, orphans = 0;
        for (const u32 gr : eff.refs) {
            i32 lastBefore = -1, winner = -1;
            w_.ForEachVersion(gr, [&](u32 rec) {
                if (bset[w_.refs[rec].file]) lastBefore = static_cast<i32>(rec);
                winner = static_cast<i32>(rec);
            });
            if (winner < 0) {
                ++orphans;
                continue;
            }
            const RefRec& winV = w_.refs[static_cast<std::size_t>(winner)];
            StaleMask kinds = 0;
            i32 who = -1;
            if (lastBefore >= 0 && !bset[winV.file]) {
                kinds = RefDiff(w_.refs[static_cast<std::size_t>(lastBefore)], winV);
                who = winV.file;
            }
            const auto vers = w_.BaseVersions(winV.base);
            if (!vers.empty()) {
                const BaseRec& bnow = w_.bases[vers.back()];
                const BaseRec* bthen = nullptr;
                for (const u32 bi : vers) {
                    if (bset[w_.bases[bi].file]) bthen = &w_.bases[bi];
                }
                if (bthen && !bset[bnow.file]) {
                    if (!SameGeometry(w_, bnow, *bthen)) {
                        kinds |= Bit(StaleKind::BaseModelEdit);
                        if (who < 0) who = bnow.file;
                    } else if (bnow.mat != bthen->mat) {
                        kinds |= Bit(StaleKind::BaseMaterialEdit);
                        if (who < 0) who = bnow.file;
                    }
                }
            }
            if (i32 by = -1; SwapEditedSince(w_, winV, bset, &by)) {
                kinds |= Bit(StaleKind::SwapEdit);
                if (who < 0) who = by;
            }
            if (kinds) {
                ++staleRefs;
                for (int k = 0; k < static_cast<int>(StaleKind::Count); ++k) {
                    if (kinds & (StaleMask{1} << k)) ++stale[static_cast<std::size_t>(k)];
                }
                AddCount(staleBy, static_cast<u16>(who));
                if (examples.size() < 4 || opt_.allStaleExamples) examples.push_back({gr, static_cast<u16>(who), kinds});
            }
        }
        // Stale by overwrite: a plugin rebuilt this cell, a later full copy put an older build back.
        std::vector<u32> ow;
        for (const u32 g : Rebuilds(copies)) {
            if (bIdx < g && g < effIdx) ow.push_back(g);
        }
        if (!ow.empty()) {
            const u32 g = ow.back();
            const std::size_t gPos = LastPosOfFile(copies, g);
            const CellRec& gd = w_.cells[copies[gPos]];
            const XcriSet& gs = Set(copies, gPos);
            OverwriteInfo o;
            o.rebuiltBy = static_cast<u16>(g);
            o.rebuiltPcmb = gd.pcmb;
            o.restoredBy = effIdx;
            o.restoredBuildOf = static_cast<u16>(bIdx);
            o.restoredPcmb = w_.cells[copies[LastPosOfFile(copies, effIdx)]].pcmb;
            o.rebuildMeshes = gs.meshes;
            o.rebuildRefs = static_cast<u32>(gs.refs.size());
            o.restoredMeshes = eff.meshes;
            o.restoredRefs = static_cast<u32>(eff.refs.size());
            {
                std::size_t i = 0, j = 0;
                u32 shared = 0;
                while (i < gs.keys.size() && j < eff.keys.size()) {
                    if (gs.keys[i] < eff.keys[j]) {
                        ++i;
                    } else if (eff.keys[j] < gs.keys[i]) {
                        ++j;
                    } else {
                        ++shared;
                        ++i;
                        ++j;
                    }
                }
                o.meshKeysShared = shared;
            }
            for (const u32 rec : w_.ChildrenOf(gc, g)) {
                const u32 gr = w_.refs[rec].fid;
                if (w_.FileOfForm(gr) == static_cast<int>(g)) continue;
                i32 prev = -1;
                w_.ForEachVersion(gr, [&](u32 v) {
                    if (w_.refs[v].file == g && prev >= 0) {
                        ++o.rebuilderRefOverrides;
                        if (RefDiff(w_.refs[static_cast<std::size_t>(prev)], w_.refs[v])) ++o.rebuilderVisibleRefChanges;
                    }
                    prev = static_cast<i32>(v);
                });
            }
            ++stale[static_cast<std::size_t>(StaleKind::OverwrittenRebuild)];
            AddCount(staleBy, effIdx);
            r.overwrite = o;
        }
        // Drawable refs the build could not have seen.
        std::vector<u32> cand;
        for (const u32 rec : w_.ChildrenOf(gc)) {
            if (!bset[w_.refs[rec].file]) cand.push_back(w_.refs[rec].fid);
        }
        const auto persistent = w_.PersistentRefsOf(gc);
        cand.insert(cand.end(), persistent.begin(), persistent.end());
        std::sort(cand.begin(), cand.end());
        cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
        std::map<u32, u32> added;
        std::vector<FileCount> addedBy;
        u32 addedTotal = 0;
        for (const u32 gr : cand) {
            if (std::binary_search(eff.refs.begin(), eff.refs.end(), gr)) continue;
            i32 lastBefore = -1, winner = -1;
            w_.ForEachVersion(gr, [&](u32 rec) {
                if (bset[w_.refs[rec].file]) lastBefore = static_cast<i32>(rec);
                winner = static_cast<i32>(rec);
            });
            if (winner < 0) continue;
            const RefRec& wv = w_.refs[static_cast<std::size_t>(winner)];
            if (wv.cell != gc && !std::binary_search(persistent.begin(), persistent.end(), gr)) continue;
            const int ofile = w_.FileOfForm(gr);
            const bool ownerSeen = ofile >= 0 && bset[static_cast<std::size_t>(ofile)];
            if (ownerSeen) {
                // Existed at build time: count only if a later file moved it into this cell.
                if (lastBefore < 0 || w_.refs[static_cast<std::size_t>(lastBefore)].cell == gc || bset[wv.file]) continue;
            }
            if (wv.flags & kFlagDeleted) continue;
            const u32 t = Drawable(wv);
            if (t) {
                ++added[t];
                ++addedTotal;
                AddCount(addedBy, ownerSeen ? wv.file : static_cast<u16>(ofile < 0 ? 0 : ofile));
            }
        }
        r.combinedRefs = static_cast<u32>(eff.refs.size());
        r.meshes = eff.meshes;
        r.xcriFile = effIdx;
        r.builtBy = static_cast<i32>(bIdx);
        bool anyStale = false;
        for (std::size_t k = 0; k < stale.size(); ++k) {
            if (stale[k]) {
                anyStale = true;
                r.staleKinds.emplace_back(static_cast<StaleKind>(k), stale[k]);
            }
        }
        r.cls = anyStale ? CellClass::Stale : (addedTotal ? CellClass::Augmented : CellClass::Intact);
        r.staleRefs = staleRefs;
        r.orphanRefs = orphans;
        r.staleBy = std::move(staleBy);
        r.staleExamples = std::move(examples);
        for (const auto& [sig, n] : added) r.added.push_back({sig, n});
        r.addedTotal = addedTotal;
        r.addedBy = std::move(addedBy);
    }

    const World& w_;
    const ClassifyOptions& opt_;
    std::vector<const std::string*> fileNames_;
    std::vector<XcriSet> sets_;
    std::map<u32, std::vector<u8>> bsets_;
};

}  // namespace

XcriDrift CheckXcriDrift(const World& w, u32 gc, u32 file, const std::vector<u32>* workshopRefs) {
    XcriDrift out;
    const auto copies = w.CopiesOf(gc);
    const CellRec* copy = nullptr;
    for (const u32 ci : copies) {
        const CellRec& c = w.cells[ci];
        if (c.file <= file) {
            // The dates the build went with: a later copy without them (a plugin's plain override) does not take them away.
            if (c.visi) out.visi = c.visi;
            if (c.pcmb) out.pcmb = c.pcmb;
        }
        if (c.file == file && w.Xcri(c).Valid() && w.Xcri(c).refCount) copy = &c;
    }
    if (!copy) return out;
    out.found = true;
    const XcriView x = w.Xcri(*copy);
    const std::vector<u8> bset = BuilderSet(w, BuildOrigin(w, copies, file));
    std::vector<u32> refs(x.refCount);
    for (u32 i = 0; i < x.refCount; ++i) refs[i] = x.PairRef(i);
    std::sort(refs.begin(), refs.end());
    refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
    out.refs = static_cast<u32>(refs.size());
    for (const u32 gr : refs) {
        i32 lastBefore = -1, winner = -1;
        w.ForEachVersion(gr, [&](u32 rec) {
            if (bset[w.refs[rec].file]) lastBefore = static_cast<i32>(rec);
            winner = static_cast<i32>(rec);
        });
        if (winner < 0) {
            ++out.orphans;
            continue;
        }
        if (workshopRefs && std::binary_search(workshopRefs->begin(), workshopRefs->end(), gr)) ++out.workshop;
        const RefRec& winV = w.refs[static_cast<std::size_t>(winner)];
        StaleMask kinds = 0;
        i32 who = -1;
        if (lastBefore >= 0 && !bset[winV.file]) {
            kinds = RefDiff(w.refs[static_cast<std::size_t>(lastBefore)], winV);
            who = winV.file;
        }
        const auto versions = w.BaseVersions(winV.base);
        if (!versions.empty()) {
            const BaseRec& now = w.bases[versions.back()];
            const BaseRec* then = nullptr;
            for (const u32 bi : versions) {
                if (bset[w.bases[bi].file]) then = &w.bases[bi];
            }
            if (then && !bset[now.file]) {
                if (!SameGeometry(w, now, *then)) {
                    kinds |= Bit(StaleKind::BaseModelEdit);
                    if (who < 0) who = now.file;
                } else if (now.mat != then->mat) {
                    kinds |= Bit(StaleKind::BaseMaterialEdit);
                    if (who < 0) who = now.file;
                }
            }
        }
        if (i32 by = -1; SwapEditedSince(w, winV, bset, &by)) {
            kinds |= Bit(StaleKind::SwapEdit);
            if (who < 0) who = by;
        }
        if (kinds) {
            if (!out.changed) {
                out.firstRef = gr;
                out.firstBy = who;
            }
            ++out.changed;
            out.kinds |= kinds;
        }
    }
    return out;
}

std::string_view Name(CellClass c) noexcept {
    switch (c) {
        case CellClass::None: return "NONE";
        case CellClass::Intact: return "INTACT";
        case CellClass::Augmented: return "AUGMENTED";
        case CellClass::Stale: return "STALE";
        case CellClass::Wiped: return "WIPED";
        case CellClass::Missing: return "MISSING";
        default: return "?";
    }
}

std::string_view Name(WipeRule r) noexcept {
    switch (r) {
        case WipeRule::Ref: return "REF";
        case WipeRule::Land: return "LAND";
        case WipeRule::EspCell: return "ESPCELL";
        case WipeRule::Drop: return "DROP";
        default: return "?";
    }
}

std::string_view Name(WipeStage s) noexcept {
    switch (s) {
        case WipeStage::Startup: return "startup";
        case WipeStage::Load: return "load";
        case WipeStage::Final: return "final";
        default: return "?";
    }
}

std::string_view Name(StaleKind k) noexcept {
    switch (k) {
        case StaleKind::CellMoved: return "cell-moved";
        case StaleKind::BaseSwapped: return "base-swapped";
        case StaleKind::Position: return "position";
        case StaleKind::Rotation: return "rotation";
        case StaleKind::DataPresence: return "data-presence";
        case StaleKind::Scale: return "scale";
        case StaleKind::Deleted: return "deleted";
        case StaleKind::InitiallyDisabled: return "initially-disabled";
        case StaleKind::EnableParent: return "enable-parent";
        case StaleKind::BaseModelEdit: return "base-model-edit";
        case StaleKind::BaseMaterialEdit: return "base-material-edit";
        case StaleKind::OverwrittenRebuild: return "overwritten-rebuild";
        case StaleKind::RefSwapEdit: return "ref-swap-edit";
        case StaleKind::SwapEdit: return "swap-edit";
        default: return "?";
    }
}

std::vector<u8> BuilderSet(const World& world, u32 file) {
    std::vector<u8> out(world.files.size(), 0);
    std::vector<u32> todo{file};
    while (!todo.empty()) {
        const u32 i = todo.back();
        todo.pop_back();
        if (out[i]) continue;
        out[i] = 1;
        for (const int m : world.files[i].masterFiles) {
            if (m >= 0) todo.push_back(static_cast<u32>(m));
        }
    }
    return out;
}

u32 BuildOrigin(const World& world, std::span<const u32> copies, u32 file) {
    const auto sets = [&](const CellRec& c, std::vector<u32>& refs, std::vector<u32>& keys) {
        const XcriView v = world.Xcri(c);
        if (!v.Valid()) return false;
        refs.resize(v.refCount);
        for (u32 i = 0; i < v.refCount; ++i) refs[i] = v.PairRef(i);
        std::sort(refs.begin(), refs.end());
        refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
        keys.assign(v.raw + 2, v.raw + 2 + v.keyCount);
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        return true;
    };
    const CellRec* ed = nullptr;
    for (const u32 ci : copies) {
        if (world.cells[ci].file == file) ed = &world.cells[ci];
    }
    std::vector<u32> er, ek, r, k;
    if (!ed || !sets(*ed, er, ek)) return file;
    for (const u32 ci : copies) {
        const CellRec& c = world.cells[ci];
        if (sets(c, r, k) && r == er && k == ek && (!ed->pcmb || c.pcmb == ed->pcmb)) return c.file;
    }
    return file;
}

StaleMask RefDiff(const RefRec& a, const RefRec& b) noexcept {
    StaleMask out = 0;
    if (a.cell != b.cell) out |= Bit(StaleKind::CellMoved);
    if (a.base != b.base) out |= Bit(StaleKind::BaseSwapped);
    const bool ad = (a.bits & refbits::kHasData) != 0, bd = (b.bits & refbits::kHasData) != 0;
    if (ad && bd) {
        if (std::memcmp(a.pos, b.pos, 24) != 0) {
            double dp = 0.0, dr = 0.0;
            for (int i = 0; i < 3; ++i) {
                dp = std::max(dp, std::abs(static_cast<double>(a.pos[i]) - static_cast<double>(b.pos[i])));
                dr = std::max(dr, AngDiff(a.rot[i], b.rot[i]));
            }
            if (dp > 0.05) out |= Bit(StaleKind::Position);
            if (dr > 0.0005) out |= Bit(StaleKind::Rotation);
        }
    } else if (ad != bd) {
        out |= Bit(StaleKind::DataPresence);
    }
    if (std::abs(static_cast<double>(a.scale) - static_cast<double>(b.scale)) > 1e-4) out |= Bit(StaleKind::Scale);
    if ((b.flags & kFlagDeleted) && !(a.flags & kFlagDeleted)) out |= Bit(StaleKind::Deleted);
    if ((b.flags & kFlagDisabled) && !(a.flags & kFlagDisabled)) out |= Bit(StaleKind::InitiallyDisabled);
    if (b.xesp && b.xesp != a.xesp) out |= Bit(StaleKind::EnableParent);
    if (a.xmsp != b.xmsp) out |= Bit(StaleKind::RefSwapEdit);
    return out;
}

bool SwapEditedSince(const World& w, const RefRec& ref, const std::vector<u8>& bset, i32* who) noexcept {
    if (!w.AnyMswpEdited()) return false;
    const auto edited = [&](u32 id) {
        if (!id || !w.MswpEdited(id)) return false;
        const auto versions = w.MswpVersions(id);
        if (versions.empty()) return false;
        const MswpRec* then = nullptr;
        for (const u32 i : versions) {
            if (w.mswp[i].file < bset.size() && bset[w.mswp[i].file]) then = &w.mswp[i];
        }
        const MswpRec& now = w.mswp[versions.back()];
        if (!then || (now.file < bset.size() && bset[now.file]) || w.SameSwap(*then, now)) return false;
        if (who) *who = static_cast<i32>(now.file);
        return true;
    };
    const auto mods = [&](const BaseRec* b) -> u32 { return b && (b->sig == FourCC("STAT") || b->sig == FourCC("SCOL")) ? b->mods : 0u; };
    const BaseRec* base = w.BaseWinner(ref.base);
    if (base && base->sig == FourCC("SCOL")) {
        for (u32 i = 0; i < base->partsCount && base->partsOff + i < w.parts.size(); ++i) {
            if (edited(mods(w.BaseWinner(w.parts[base->partsOff + i].base)))) return true;
        }
    }
    return edited(ref.xmsp ? ref.xmsp : mods(base));
}

std::string DateText(u16 d) {
    if (!d) return "0";
    return std::format("{:04}-{:02}-{:02}", 2000 + (d >> 9), (d >> 5) & 0xF, d & 0x1F);
}

std::string ReasonText(const CellReport& r, const std::vector<std::string>& names) {
    const auto nameOf = [&](std::size_t f) -> const std::string& {
        static const std::string unknown = "?";
        return f < names.size() ? names[f] : unknown;
    };
    std::string text;
    switch (r.cls) {
        case CellClass::Wiped: {
            text = "wiped by ";
            for (std::size_t i = 0; i < r.by.size(); ++i) text += (i ? ", " : "") + nameOf(r.by[i]);
            text += " (";
            bool first = true;
            for (const WipeRule rule : {WipeRule::EspCell, WipeRule::Land, WipeRule::Ref, WipeRule::Drop}) {
                if (r.rules & (1u << static_cast<int>(rule))) {
                    text += (first ? "" : ", ") + std::string(Name(rule));
                    first = false;
                }
            }
            text += std::format("): {} refs to 3D", r.refs3d);
            break;
        }
        case CellClass::Stale: {
            text = "stale:";
            for (const auto& [kind, n] : r.staleKinds) text += std::format(" {} {}", Name(kind), n);
            if (!r.staleBy.empty()) text += " by " + nameOf(r.staleBy.front().file);
            break;
        }
        case CellClass::Augmented:
            text = std::format("{} drawable refs added", r.addedTotal);
            if (!r.addedBy.empty()) text += " by " + nameOf(r.addedBy.front().file);
            break;
        case CellClass::Missing:
            text = std::format("no precombines, {} eligible refs", r.eligibleRefs);
            break;
        case CellClass::Intact:
            text = std::format("intact, {} refs in {} keys, built by {}", r.combinedRefs, r.meshes,
                               r.builtBy >= 0 ? nameOf(static_cast<std::size_t>(r.builtBy)) : std::string("?"));
            break;
        default:
            text = "no precombines, nothing eligible";
            break;
    }
    return text;
}

ClassifyResult ClassifyWorld(const World& world, const ClassifyOptions& options) {
    ClassifyResult out;
    Classifier c(world, options);
    c.Run(out);
    return out;
}

}  // namespace fobj::scan
