// Faster Objects FO4 scanner: bake plans (the C++ port of baker-py/export_plan.py).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PlanWriter.h"

#include "PluginReader.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <system_error>
#include <tuple>

namespace fobj::scan {
namespace fs = std::filesystem;
namespace {

std::string Trimmed(std::string s) {
    // Python's str.strip() for Latin-1 text.
    const auto space = [](unsigned char c) {
        return c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F) || c == 0x85 || c == 0xA0;
    };
    std::size_t a = 0, b = s.size();
    while (a < b && space(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && space(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string SigText(u32 sig) {
    std::string s(4, ' ');
    for (int i = 0; i < 4; ++i) s[static_cast<std::size_t>(i)] = static_cast<char>((sig >> (8 * i)) & 0xFF);
    return s;
}

// The ordered MSWP chain of one part: part base MODS, SCOL MODS, ref XMSP. The bare catch-all '*' (TempArtSwap 0007E24B)
// is left out: the CK does not apply it. A ref's own swap (XMSP) replaces its base's MODS, it does not add to it: vanilla
// 0000DFA5 1B92095F keeps BrickRedCornerDecal01 on a Bld03Angle45tBrickBCom01 whose base swaps brickred to bricktan and whose
// ref swaps only an awning, and leaves the awning of a Bld02CornerBrickACom02 tan when its ref swap has no awning entry while
// its base swaps the awning to blue (census 12 Nov 2026). A static collection's part keeps its part base's MODS: the CK
// draws the part from the collection's combined model, which already holds it (CM00097717.nif); there the ref's XMSP
// replaces the SCOL's own MODS.
void AppendSwapChain(const World& w, const RefRec& ref, u32 partBase, u32 scol, std::string& j) {
    const auto mods = [&](u32 base) -> u32 {
        const BaseRec* b = w.BaseWinner(base);
        return b && (b->sig == FourCC("STAT") || b->sig == FourCC("SCOL")) ? b->mods : 0u;
    };
    const u32 chain[3] = {scol || !ref.xmsp ? mods(partBase) : 0u, scol && !ref.xmsp ? mods(scol) : 0u, ref.xmsp};
    j += "\"swap_chain\":[";
    bool firstList = true;
    for (const u32 ms : chain) {
        const MswpRec* m = ms ? w.Mswp(ms) : nullptr;
        if (!m) continue;
        std::string list;
        bool first = true;
        for (u32 i = 0; i < m->subCount; ++i) {
            const MswpSub& sub = w.mswpSubs[m->firstSub + i];
            const std::string_view b = w.Str(sub.bOff), s = w.Str(sub.sOff);
            if (b.empty() || s.empty()) continue;
            const std::string from = MaterialPath(b);
            if (from == "materials/*") continue;
            if (!first) list += ',';
            first = false;
            list += '[' + JsonText(Latin1ToUtf8(from)) + ',' + JsonText(Latin1ToUtf8(MaterialPath(s))) + ',' + JsonText(Latin1ToUtf8(s)) + ',';
            list += sub.hasC ? JsonNumber(static_cast<double>(sub.c)) : std::string("null");
            list += ']';
        }
        if (first) continue;
        if (!firstList) j += ',';
        firstList = false;
        j += '[' + list + ']';
    }
    j += ']';
}

// The first swap of a part's chain (as AppendSwapChain picks them) that is no MSWP the plugins hold: the engine may know it (a
// record the reader could not keep), so what it shows cannot be told. 0: every swap is known.
u32 UnknownSwap(const World& w, const RefRec& ref, std::span<const RefPart> parts) {
    const auto mods = [&](u32 base) -> u32 {
        const BaseRec* b = w.BaseWinner(base);
        return b && (b->sig == FourCC("STAT") || b->sig == FourCC("SCOL")) ? b->mods : 0u;
    };
    for (const RefPart& p : parts) {
        const u32 chain[3] = {p.scol || !ref.xmsp ? mods(p.base) : 0u, p.scol && !ref.xmsp ? mods(p.scol) : 0u, ref.xmsp};
        for (const u32 ms : chain)
            if (ms && !w.Mswp(ms)) return ms;
    }
    return 0;
}

bool FiniteXf(const Xf& xf) noexcept {
    for (const double v : xf.r) {
        if (!std::isfinite(v)) return false;
    }
    return std::isfinite(xf.t[0]) && std::isfinite(xf.t[1]) && std::isfinite(xf.t[2]) && std::isfinite(xf.s);
}

// {"ref":...,"type":...,"keep3d":...,"edid":...,"ref_scale":...,"ck_rank":...,"collision_model":...,"parts":[...]}
// False when the ref cannot be written; `unknownSwap` then names a swap of its chain that is not in the plugins (else 0).
bool AppendRef(const World& w, KeyModel& model, const RefRec& r, std::int64_t ckRank, std::string& j, u32& partCount, u32& unknownSwap) {
    unknownSwap = 0;
    const BaseRec* b = w.BaseWinner(r.base);
    if (!b) return false;
    const auto parts = model.Parts(r);
    if ((unknownSwap = UnknownSwap(w, r, parts)) != 0) return false;
    std::string entry = std::format("{{\"ref\":\"{:08X}\",\"type\":{},\"keep3d\":{},\"edid\":{}", r.fid, JsonText(SigText(b->sig)),
                                    b->sig != FourCC("STAT") && b->sig != FourCC("SCOL"), JsonText(Latin1ToUtf8(w.Str(b->edidOff))));
    entry += ",\"ref_scale\":" + JsonNumber(static_cast<double>(r.scale));  // the baker's scaled collision clone chain
    if (ckRank >= 0) entry += std::format(",\"ck_rank\":{}", ckRank);
    if (b->sig == FourCC("SCOL")) {
        const std::string m = model.ModelPath(r.base);
        if (!m.empty()) entry += ",\"collision_model\":" + JsonText(Latin1ToUtf8("meshes/" + m));
    }
    entry += ",\"parts\":[";
    const bool hidden = ((r.flags | b->flags) & kFlagHiddenLocalMap) != 0;
    bool first = true;
    for (const RefPart& p : parts) {
        if (!FiniteXf(p.xfEngine)) return false;
        const BaseRec* pb = w.BaseWinner(p.base);
        const bool statOrScol = pb && (pb->sig == FourCC("STAT") || pb->sig == FourCC("SCOL"));
        if (!first) entry += ',';
        first = false;
        entry += "{\"model\":" + JsonText(Latin1ToUtf8("meshes/" + p.model)) + ",\"r\":[";
        for (std::size_t i = 0; i < 9; ++i) entry += (i ? "," : "") + JsonNumber(p.xfEngine.r[i]);
        entry += "],\"t\":[" + JsonNumber(p.xfEngine.t[0]) + ',' + JsonNumber(p.xfEngine.t[1]) + ',' + JsonNumber(p.xfEngine.t[2]) + "],\"s\":" + JsonNumber(p.xfEngine.s);
        entry += hidden ? ",\"hidden\":true" : ",\"hidden\":false";
        entry += ",\"remap\":";
        entry += statOrScol && (pb->bits & basebits::kHasModc) ? JsonNumber(static_cast<double>(pb->modc)) : std::string("null");
        entry += ",\"leaf\":";
        if (statOrScol && (pb->bits & basebits::kHasLeaf)) {
            entry += '[' + JsonNumber(static_cast<double>(pb->leafAmp)) + ',' + JsonNumber(static_cast<double>(pb->leafFreq)) + ']';
        } else {
            entry += "null";
        }
        entry += ',';
        AppendSwapChain(w, r, p.base, p.scol, entry);
        entry += std::format(",\"base\":\"{:08X}\",\"edid\":", p.base);
        entry += JsonText(Latin1ToUtf8(pb ? w.Str(pb->edidOff) : std::string_view{}));
        entry += '}';
        ++partCount;
    }
    entry += "]}";
    j += entry;
    return true;
}

struct KeyRefs {
    u32 key = 0;
    std::vector<u32> refs;  // winning record indexes
    bool dropped = false;   // XcriKeys left a ref of this key out (gone or a workshop recipe); a key the build had empty stays unmarked
};

// The ref's place in the CK's processing order of cell `gc` (fobj_bake --ck-order sorts by it, ascending). The CK walks the
// cell's reference array BACKWARDS (CK FUN_140D267E0 / FUN_140D3F320), and the array holds the refs in the order the CK
// created them in this cell or moved them into it: load order, then record order (a cell's persistent group before its
// temporary one). A ref's place = the record index of the version that brought it into the cell, among the versions the
// build could see (`bset`, else all). Smaller rank = walked earlier; -1 when the ref exists nowhere.
std::int64_t CkRank(const World& w, u32 gc, u32 ref, const std::vector<u8>* bset) {
    std::int64_t seen = -1, any = -1;
    bool inSeen = false, inAny = false;
    w.ForEachVersion(ref, [&](u32 rec) {
        const RefRec& v = w.refs[rec];
        const bool here = v.cell == gc;
        if (here && !inAny) any = rec;
        inAny = here;
        if (bset && !(*bset)[v.file]) return;
        if (here && !inSeen) seen = rec;
        inSeen = here;
    });
    const std::int64_t pos = seen >= 0 ? seen : any;
    const auto total = static_cast<std::int64_t>(w.refs.size());
    if (pos >= 0) return 2 * total - pos;  // above total: after the refs placed in the cell by position (below)
    // No version of the ref is in this cell's groups, yet the build holds it: the CK moved it here by position after loading, so
    // it sits at the end of the array and is walked first (vanilla chunks: 22 keys start with such a ref).
    const i32 winner = w.WinnerOf(ref);
    return winner < 0 ? -1 : total - winner;
}

// Interior computed keys in the CK's build order: room and portal keys first (the CK's NiNode*-hashed table: the order of the
// shipped XCRI when one lists them, else ascending), then every other key ascending (the B-tree walk). Exterior keys stay
// ascending, which is the CK's B-tree order.
void CkInteriorKeyOrder(const World& w, u32 gc, KeyModel& model, std::vector<KeyRefs>& keys) {
    std::vector<u32> shipped;
    for (const u32 ci : w.CopiesOf(gc)) {
        const XcriView x = w.Xcri(w.cells[ci]);
        if (x.Valid() && x.keyCount) {
            shipped.assign(x.raw + 2, x.raw + 2 + x.keyCount);
        }
    }
    const auto rank = [&](const KeyRefs& k) {
        const bool room = model.IsRoomKey(gc, k.key);
        const auto at = std::find(shipped.begin(), shipped.end(), k.key);
        const u64 place = room && at != shipped.end() ? static_cast<u64>(at - shipped.begin()) : 0xFFFFFFFFull;
        return std::make_tuple(room ? 0 : 1, place, k.key);
    };
    std::stable_sort(keys.begin(), keys.end(), [&](const KeyRefs& a, const KeyRefs& b) { return rank(a) < rank(b); });
}

// The cell's own build from the copy in `file`, with the refs that are still valid. Dropped: a plugin the build could not
// see deleted or disabled the ref, gave it an enable parent, or moved it to another cell. With `workshop` (a key model with the
// workshop rule's refs), a ref the rule leaves out now is dropped too: the Creation Kit would bake the cell without it.
bool XcriKeys(const World& w, u32 gc, u32 file, std::vector<KeyRefs>& out, PlannedCell& info, const KeyModel* workshop = nullptr) {
    const auto copies = w.CopiesOf(gc);
    const CellRec* copy = nullptr;
    for (const u32 ci : copies) {
        const CellRec& c = w.cells[ci];
        if (c.file == file && w.Xcri(c).Valid() && w.Xcri(c).refCount) copy = &c;
    }
    if (!copy) return false;
    const XcriView x = w.Xcri(*copy);
    const u32 origin = BuildOrigin(w, copies, file);
    const std::vector<u8> bset = BuilderSet(w, origin);
    std::map<u32, std::size_t> index;
    for (u32 i = 0; i < x.keyCount; ++i) {
        if (index.try_emplace(x.Key(i), out.size()).second) out.push_back({x.Key(i), {}});
    }
    constexpr StaleMask kGone = Bit(StaleKind::Deleted) | Bit(StaleKind::InitiallyDisabled) | Bit(StaleKind::EnableParent) | Bit(StaleKind::CellMoved);
    const auto markDropped = [&](u32 key) {
        const auto [it, added] = index.try_emplace(key, out.size());
        if (added) out.push_back({key, {}});
        out[it->second].dropped = true;
    };
    for (u32 i = 0; i < x.refCount; ++i) {
        const u32 gr = x.PairRef(i);
        i32 lastBefore = -1, winner = -1;
        w.ForEachVersion(gr, [&](u32 rec) {
            if (bset[w.refs[rec].file]) lastBefore = static_cast<i32>(rec);
            winner = static_cast<i32>(rec);
        });
        if (winner < 0 || w.refs[static_cast<std::size_t>(winner)].Sig() != RefSig::REFR || !w.refs[static_cast<std::size_t>(winner)].base) {
            ++info.skippedRefs;
            continue;
        }
        const RefRec& wv = w.refs[static_cast<std::size_t>(winner)];
        if (lastBefore >= 0 && !bset[wv.file] && (RefDiff(w.refs[static_cast<std::size_t>(lastBefore)], wv) & kGone)) {
            markDropped(x.PairKey(i));
            ++info.droppedRefs;
            continue;
        }
        if (workshop && workshop->WorkshopRef(gr)) {
            markDropped(x.PairKey(i));
            ++info.workshopRefs;
            continue;
        }
        const u32 key = x.PairKey(i);
        const auto [it, added] = index.try_emplace(key, out.size());
        if (added) out.push_back({key, {}});
        out[it->second].refs.push_back(static_cast<u32>(winner));
    }
    return true;
}

// Eligible refs of the cell that the file set `skip` does not already hold, keyed by the model.
void ComputedKeys(const World& w, u32 gc, KeyModel& model, std::vector<KeyRefs>& out, PlannedCell& info, const std::vector<u32>* exclude,
                  const std::vector<u8>* onlyOutside) {
    std::map<u32, std::vector<u32>> byKey;
    std::vector<u32> seen;
    for (const u32 rec : w.ChildrenOf(gc)) {
        const u32 gr = w.refs[rec].fid;
        const i32 wi = w.WinnerOf(gr);
        if (wi < 0 || static_cast<u32>(wi) != rec) continue;
        const RefRec& r = w.refs[rec];
        if (r.cell != gc || r.Sig() != RefSig::REFR) continue;
        if (exclude && std::binary_search(exclude->begin(), exclude->end(), gr)) continue;
        if (onlyOutside && (*onlyOutside)[r.file]) continue;
        if (model.Check(r) != Eligibility::Eligible) continue;
        const auto key = model.KeyOf(gc, r);
        if (!key) {
            ++info.skippedRefs;
            continue;
        }
        byKey[*key].push_back(rec);
    }
    for (auto& [key, recs] : byKey) {
        std::sort(recs.begin(), recs.end(), [&](u32 a, u32 b) { return w.refs[a].fid < w.refs[b].fid; });
        out.push_back({key, std::move(recs)});
    }
}

const CellReport* FindReport(const std::vector<CellReport>& reports, u32 cell) {
    const auto it = std::lower_bound(reports.begin(), reports.end(), cell, [](const CellReport& r, u32 c) { return r.cell < c; });
    return it != reports.end() && it->cell == cell ? &*it : nullptr;
}

}  // namespace

std::string MaterialPath(std::string_view raw) {
    std::string s(raw);
    std::replace(s.begin(), s.end(), '/', '\\');
    s = Trimmed(Latin1Lower(s));
    const auto at = s.find("materials\\");
    if (at != std::string::npos && at > 0) s = s.substr(at);
    std::replace(s.begin(), s.end(), '\\', '/');
    if (s.empty() || s.rfind("materials/", 0) == 0) return s;
    return "materials/" + s;
}

std::string JsonText(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
            out.push_back(ch);
        } else if (c < 0x20) {
            out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
    return out;
}

std::string JsonNumber(double value) {
    if (!std::isfinite(value)) return "null";
    char text[64];
    const auto r = std::to_chars(text, text + sizeof text, value);
    return std::string(text, r.ptr);
}

namespace {

std::string PlanCellText(const World& w, const CellReport* report, u32 gc, KeyModel& model, const PlanPolicy& policy, PlannedCell& info) {
    info.cell = gc;
    info.cls = report ? report->cls : CellClass::None;
    const auto copies = w.CopiesOf(gc);
    if (copies.empty()) {
        info.refused = "the cell is not in this load order";
        return {};
    }
    if ((report && report->unreliable) || w.IsBadCell(gc)) {
        info.refused = "a record of this cell could not be read";
        return {};
    }
    const CellRec& win = w.cells[copies.back()];
    if (win.bits & cellbits::kPersistentWorldCell) {
        info.refused = "a world's persistent cell";
        return {};
    }
    std::vector<KeyRefs> keys;
    std::vector<u8> rankSet;  // the plugins the restored build could see; empty: every plugin
    std::vector<u32> inXcri;  // augmented: the build's own refs (sorted)
    const bool wantComputed = policy.keys == PlanPolicy::Keys::Computed;
    const i32 sourceFile = !report ? -1 : (report->lostFile >= 0 ? report->lostFile : report->xcriFile);
    if (!wantComputed && sourceFile >= 0 && report->cls == CellClass::Augmented && policy.keys == PlanPolicy::Keys::Auto) {
        // Augmented: the build still stands. Rebuild only the keys that gain a ref: the build's refs of that key plus the
        // eligible refs from files the build could not see.
        info.augmentOnly = true;
        info.computed = true;
        std::vector<KeyRefs> own;
        if (!XcriKeys(w, gc, static_cast<u32>(sourceFile), own, info)) {
            info.refused = "no XCRI copy to extend";
            return {};
        }
        for (const auto& k : own) {
            for (const u32 rec : k.refs) inXcri.push_back(w.refs[rec].fid);
        }
        std::sort(inXcri.begin(), inXcri.end());
        const std::vector<u8> bset = BuilderSet(w, BuildOrigin(w, copies, static_cast<u32>(sourceFile)));
        std::vector<KeyRefs> added;
        ComputedKeys(w, gc, model, added, info, &inXcri, &bset);
        for (auto& a : added) {
            const auto it = std::find_if(own.begin(), own.end(), [&](const KeyRefs& k) { return k.key == a.key; });
            KeyRefs merged;
            merged.key = a.key;
            if (it != own.end()) merged.refs = it->refs;
            merged.refs.insert(merged.refs.end(), a.refs.begin(), a.refs.end());
            keys.push_back(std::move(merged));
        }
    } else if (!wantComputed && sourceFile >= 0) {
        // The whole build is baked again (keep, restore, reshape), so the workshop rule applies; the augmented branch above leaves
        // the engine's own refs as they are (the engine keeps its key list, and its refs have no 3D of their own).
        if (!XcriKeys(w, gc, static_cast<u32>(sourceFile), keys, info, &model)) {
            info.refused = "no XCRI copy to restore";
            return {};
        }
        // A key whose every ref was dropped: written, it would get no file of ours, and the engine would draw its vanilla file, the
        // dropped refs included. Left out, the engine never asks for it. A key the build itself left empty stays, as the engine has
        // it: a keep of such a cell matches the engine's key list (vanilla 000083B1, 28 Nov 2026).
        const auto before = keys.size();
        std::erase_if(keys, [](const KeyRefs& k) { return k.refs.empty() && k.dropped; });
        info.emptyKeys = static_cast<u32>(before - keys.size());
        // A restored build: the CK order of its refs is the one the build's own plugins gave.
        rankSet = BuilderSet(w, BuildOrigin(w, copies, static_cast<u32>(sourceFile)));
    } else if (policy.keys == PlanPolicy::Keys::Xcri) {
        info.refused = "the cell has no XCRI";
        return {};
    } else {
        info.computed = true;
        ComputedKeys(w, gc, model, keys, info, nullptr, nullptr);
        if (!win.world) CkInteriorKeyOrder(w, gc, model, keys);
    }
    std::size_t refCount = 0;
    for (const auto& k : keys) refCount += k.refs.size();
    if (refCount == 0) {
        info.refused = info.computed ? "no eligible refs with a readable model" : "no ref of the XCRI is still valid";
        return {};
    }
    const int originFile = w.FileOfForm(gc);
    const std::string dir = originFile > 0 ? w.files[static_cast<std::size_t>(originFile)].lower : std::string();
    std::string edid(w.Str(win.edidOff));
    std::string j = std::format("{{\"cell\":\"{:08X}\",\"dir\":{},\"world\":{},\"edid\":{},\"keys\":[", gc, JsonText(dir), win.world != 0,
                                JsonText(Latin1ToUtf8(edid)));
    bool firstKey = true;
    for (const KeyRefs& k : keys) {
        if (!firstKey) j += ',';
        firstKey = false;
        ++info.keys;
        j += std::format("{{\"key\":\"{:08X}\",\"refs\":[", k.key);
        bool firstRef = true;
        for (const u32 rec : k.refs) {
            std::string one;
            const RefRec& rr = w.refs[rec];
            u32 unknownSwap = 0;
            if (!AppendRef(w, model, rr, CkRank(w, gc, rr.fid, rankSet.empty() ? nullptr : &rankSet), one, info.parts, unknownSwap)) {
                if (unknownSwap && (!info.computed || std::binary_search(inXcri.begin(), inXcri.end(), rr.fid))) {
                    // The engine's data names it: it has no 3D of its own, so leaving it out would leave a hole.
                    info.refused = std::format("reference {:08X} of the build has a material swap {:08X} that is not in the plugins", rr.fid, unknownSwap);
                    return {};
                }
                if (unknownSwap) ++info.unknownSwaps;
                ++info.skippedRefs;
                continue;
            }
            if (!firstRef) j += ',';
            firstRef = false;
            j += one;
            ++info.refs;
        }
        j += "]}";
    }
    j += "]}";
    if (info.unknownSwaps) info.skipReasons = std::format("material swap not in the plugins {}", info.unknownSwaps);
    if (info.refs == 0) {
        info.refused = "no ref could be written";
        return {};
    }
    return j;
}

}  // namespace

std::string ExtraRefsPlanJson(const World& w, u32 gc, std::span<const RefRec> refs, KeyModel& model, std::span<const u32> takenKeys, PlannedCell& info,
                              const std::unordered_map<u32, u32>* forcedKeys) noexcept {
    try {
        info = PlannedCell{};
        info.cell = gc;
        info.computed = true;
        const auto copies = w.CopiesOf(gc);
        if (copies.empty()) {
            info.refused = "the cell is not in the load order";
            return {};
        }
        const CellRec& win = w.cells[copies.back()];
        std::map<u32, std::vector<std::size_t>> byKey;
        std::map<std::string, u32> skipped;
        for (std::size_t i = 0; i < refs.size(); ++i) {
            const RefRec& r = refs[i];
            if (r.Sig() != RefSig::REFR) {
                ++info.skippedRefs;
                ++skipped["not a REFR"];
                continue;
            }
            if (const Eligibility e = model.Check(r); e != Eligibility::Eligible) {
                ++info.skippedRefs;
                ++skipped[std::string(Name(e))];
                continue;
            }
            if (forcedKeys) {
                if (const auto f = forcedKeys->find(r.fid); f != forcedKeys->end()) {
                    byKey[f->second].push_back(i);  // the key the caller chose for it
                    continue;
                }
            }
            const auto key = model.KeyOf(gc, r);
            if (!key) {
                ++info.skippedRefs;  // no bound
                ++skipped["no key (no bound)"];
                continue;
            }
            if (std::find(takenKeys.begin(), takenKeys.end(), *key) != takenKeys.end()) {
                ++info.skippedRefs;  // a key whose file the engine's own data names
                ++skipped["key taken by the engine's data"];
                continue;
            }
            byKey[*key].push_back(i);
        }
        const auto reasons = [&] {
            info.skipReasons.clear();
            for (const auto& [why, count] : skipped) {
                if (!info.skipReasons.empty()) info.skipReasons += ", ";
                info.skipReasons += std::format("{} {}", why, count);
            }
        };
        reasons();
        if (byKey.empty()) {
            info.refused = "no eligible ref";
            return {};
        }
        const int originFile = w.FileOfForm(gc);
        const std::string dir = originFile > 0 ? w.files[static_cast<std::size_t>(originFile)].lower : std::string();
        std::string j = std::format("{{\"cell\":\"{:08X}\",\"dir\":{},\"world\":{},\"edid\":{},\"keys\":[", gc, JsonText(dir), win.world != 0,
                                    JsonText(Latin1ToUtf8(std::string(w.Str(win.edidOff)))));
        bool firstKey = true;
        for (auto& [key, indexes] : byKey) {
            std::sort(indexes.begin(), indexes.end(), [&](std::size_t a, std::size_t b) { return refs[a].fid < refs[b].fid; });
            std::string body;
            bool firstRef = true;
            for (const std::size_t i : indexes) {
                std::string one;
                u32 unknownSwap = 0;
                if (!AppendRef(w, model, refs[i], -1, one, info.parts, unknownSwap)) {
                    ++info.skippedRefs;
                    if (unknownSwap) {
                        ++info.unknownSwaps;
                        ++skipped["material swap not in the plugins"];
                    }
                    continue;
                }
                if (!firstRef) body += ',';
                firstRef = false;
                body += one;
                ++info.refs;
            }
            if (firstRef) continue;
            if (!firstKey) j += ',';
            firstKey = false;
            ++info.keys;
            j += std::format("{{\"key\":\"{:08X}\",\"refs\":[", key) + body + "]}";
        }
        j += "]}";
        reasons();
        if (info.refs == 0) {
            info.refused = "no ref could be written";
            return {};
        }
        return j;
    } catch (const std::exception& e) {
        info.refused = e.what();
    } catch (...) {
        info.refused = "unknown error";
    }
    return {};
}

std::string PlanCellJson(const World& w, const CellReport* report, u32 gc, KeyModel& model, const PlanPolicy& policy, PlannedCell& info) noexcept {
    try {
        return PlanCellText(w, report, gc, model, policy, info);
    } catch (const std::exception& e) {
        info.refused = e.what();
    } catch (...) {
        info.refused = "unknown error";
    }
    return {};
}

PlanOutcome WritePlans(const World& w, const std::vector<CellReport>& reports, KeyModel& model, const PlanPolicy& policy,
                       const PlanSetup& setup) noexcept {
    PlanOutcome out;
    try {
        std::error_code e;
        fs::create_directories(setup.outFolder, e);
        std::vector<u32> cells;
        for (const CellReport& r : reports) {
            if ((policy.wiped && r.cls == CellClass::Wiped) || (policy.stale && r.cls == CellClass::Stale) ||
                (policy.missing && r.cls == CellClass::Missing) || (policy.augmented && r.cls == CellClass::Augmented)) {
                cells.push_back(r.cell);
            }
        }
        cells.insert(cells.end(), policy.cells.begin(), policy.cells.end());
        std::sort(cells.begin(), cells.end());
        cells.erase(std::unique(cells.begin(), cells.end()), cells.end());

        std::string head = "{\"format\":\"fobj-bake-plan\",\"version\":1,\"archives\":[";
        for (std::size_t i = 0; i < setup.archives.size(); ++i) head += (i ? "," : "") + JsonText(setup.archives[i]);
        head += "],\"data_root\":";
        head += setup.dataRoot.empty() ? std::string("null") : JsonText(setup.dataRoot);
        head += ",\"cells\":[";

        std::string current;
        std::size_t inCurrent = 0;
        const auto flush = [&]() -> bool {
            if (!inCurrent) return true;
            const fs::path file = setup.outFolder / Wide(std::format("{}-{:04}.json", setup.filePrefix, out.files.size() + 1));
            const std::string text = head + current + "]}\n";
            if (const std::error_code error = AtomicWriteFile(file, std::string_view(text))) {
                out.error = std::format("cannot write {}: {}", Utf8(file), error.message());
                return false;
            }
            out.files.push_back(file);
            current.clear();
            inCurrent = 0;
            return true;
        };
        for (const u32 gc : cells) {
            PlannedCell info;
            const std::string json = PlanCellJson(w, FindReport(reports, gc), gc, model, policy, info);
            if (info.refused.empty()) {
                if (inCurrent) current += ',';
                current += json;
                ++inCurrent;
                info.planFile = static_cast<int>(out.files.size());
                if (inCurrent >= std::max<std::size_t>(1, policy.maxCellsPerPlan) || current.size() > (32u << 20)) {
                    if (!flush()) return out;
                }
            }
            out.cells.push_back(std::move(info));
        }
        if (!flush()) return out;
        out.ok = true;
    } catch (const std::exception& error) {
        out.error = error.what();
    } catch (...) {
        out.error = "unknown error";
    }
    return out;
}

}  // namespace fobj::scan
