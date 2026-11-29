// Faster Objects FO4 scanner: model check (m1-dlc/eligible.py and keys.py run over the same cell sets).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "ModelCheck.h"

#include "PlanWriter.h"

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <string>
#include <vector>

namespace fobj::scan {
namespace {

struct GroupStats {
    u64 cells = 0;
    u64 tp = 0, fp = 0, fn = 0, tn = 0, notPlaced = 0;
    std::map<std::pair<int, bool>, u64> firstRule;  // (rule, in XCRI) -> count
    u64 extRefs = 0, extMark = 0, extNoMark = 0, extNoBound = 0;
    u64 intRefs = 0, intMark = 0, intNoMark = 0, intNoBound = 0;
    u64 extFlagsOnly = 0, intFlagsOnly = 0;
};

}  // namespace

std::string RunModelCheck(const World& w, ModelSource& models) {
    KeyModel model(w, models);
    std::map<std::string, GroupStats> groups;
    for (const u32 gc : w.CellIds()) {
        const auto copies = w.CopiesOf(gc);
        const CellRec& win = w.cells[copies.back()];
        const XcriView x = w.Xcri(win);
        if (!x.Valid() || x.refCount == 0) continue;
        const int origin = w.FileOfForm(gc);
        std::string name;
        if (origin != 0) {
            name = "new:" + w.files[static_cast<std::size_t>(origin)].name;
        } else if (copies.size() == 1) {
            name = "fo4";
        } else if (win.file != 0) {
            name = "over:" + w.files[win.file].name;
        } else {
            continue;
        }
        GroupStats& st = groups[name];
        ++st.cells;
        std::vector<u32> inXcri;
        inXcri.reserve(x.refCount);
        for (u32 i = 0; i < x.refCount; ++i) inXcri.push_back(x.PairRef(i));
        std::sort(inXcri.begin(), inXcri.end());
        inXcri.erase(std::unique(inXcri.begin(), inXcri.end()), inXcri.end());

        // Eligibility: every winning STAT/SCOL REFR placed in this cell.
        std::vector<u32> placed;
        for (const u32 rec : w.ChildrenOf(gc)) {
            const RefRec& r = w.refs[rec];
            const i32 wi = w.WinnerOf(r.fid);
            if (wi < 0 || static_cast<u32>(wi) != rec || r.cell != gc || r.Sig() != RefSig::REFR) continue;
            placed.push_back(r.fid);
            const BaseRec* b = w.BaseWinner(r.base);
            if (!b || (b->sig != FourCC("STAT") && b->sig != FourCC("SCOL"))) continue;
            const bool actual = std::binary_search(inXcri.begin(), inXcri.end(), r.fid);
            const Eligibility e = model.Check(r);
            if (e == Eligibility::Eligible) {
                ++(actual ? st.tp : st.fp);
            } else {
                ++(actual ? st.fn : st.tn);
                ++st.firstRule[{static_cast<int>(e), actual}];
            }
        }
        std::sort(placed.begin(), placed.end());
        // Only cells with at least one placed ref count here, like the parity tools (a stale XCRI copy of a removed cell is
        // a different finding).
        if (!placed.empty()) {
            for (const u32 f : inXcri) {
                if (!std::binary_search(placed.begin(), placed.end(), f)) ++st.notPlaced;
            }
        }

        // Keys: every XCRI pair.
        const bool exterior = win.world != 0;
        for (u32 i = 0; i < x.refCount; ++i) {
            const i32 wi = w.WinnerOf(x.PairRef(i));
            if (wi < 0) continue;
            const RefRec& r = w.refs[static_cast<std::size_t>(wi)];
            if (r.Sig() != RefSig::REFR) continue;
            const u32 key = x.PairKey(i);
            u64& refs = exterior ? st.extRefs : st.intRefs;
            ++refs;
            const auto mark = model.KeyOf(gc, r, true);
            if (!mark) {
                ++(exterior ? st.extNoBound : st.intNoBound);
                continue;
            }
            if (*mark == key) {
                ++(exterior ? st.extMark : st.intMark);
            } else if ((*mark & 0x3FFFFFFFu) == (key & 0x3FFFFFFFu)) {
                ++(exterior ? st.extFlagsOnly : st.intFlagsOnly);
            }
            const auto noMark = model.KeyOf(gc, r, false);
            if (noMark && *noMark == key) ++(exterior ? st.extNoMark : st.intNoMark);
        }
    }
    const auto pct = [](u64 a, u64 b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; };
    std::string j = "{\n";
    bool firstGroup = true;
    GroupStats all;
    for (const auto& [name, s] : groups) {
        if (!firstGroup) j += ",\n";
        firstGroup = false;
        const u64 total = s.tp + s.fp + s.fn + s.tn;
        j += " " + JsonText(name) + ":{";
        j += std::format("\"cells\":{},\"TP\":{},\"FP\":{},\"FN\":{},\"TN\":{},\"xcri_ref_not_in_cell\":{},\"agreement\":{:.4f},\"recall\":{:.4f},\"precision\":{:.4f},", s.cells, s.tp, s.fp, s.fn, s.tn,
                         s.notPlaced, pct(s.tp + s.tn, total), pct(s.tp, s.tp + s.fn), pct(s.tp, s.tp + s.fp));
        j += std::format("\"ext_refs\":{},\"ext_match_mark\":{},\"ext_match_nomark\":{},\"ext_nobound\":{},\"ext_miss_flags_only\":{},\"ext_pct\":{:.4f},", s.extRefs, s.extMark, s.extNoMark, s.extNoBound,
                         s.extFlagsOnly, pct(s.extMark, s.extRefs));
        j += std::format("\"int_refs\":{},\"int_match_mark\":{},\"int_match_nomark\":{},\"int_nobound\":{},\"int_miss_flags_only\":{},\"int_pct\":{:.4f},", s.intRefs, s.intMark, s.intNoMark, s.intNoBound,
                         s.intFlagsOnly, pct(s.intMark, s.intRefs));
        j += "\"first_rule\":[";
        bool first = true;
        for (const auto& [rule, n] : s.firstRule) {
            if (!first) j += ',';
            first = false;
            j += std::format("[{},\"{}\",{}]", JsonText(Name(static_cast<Eligibility>(rule.first))), rule.second ? "in XCRI" : "not in XCRI", n);
        }
        j += "]}";
    }
    j += "\n}\n";
    return j;
}

}  // namespace fobj::scan
