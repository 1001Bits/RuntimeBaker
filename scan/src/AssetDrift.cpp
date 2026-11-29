// Faster Objects FO4 scanner: precombines built from meshes that have been replaced since.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "AssetDrift.h"

#include "Classify.h"
#include "PluginReader.h"

#include <algorithm>
#include <string_view>
#include <unordered_set>

namespace fobj::scan {

std::string MeshPathOf(const World& w, u32 base) {
    // The same text KeyModel::ModelPath and the plan writer make ("meshes/" + model), so the resolver looks up what a bake would read.
    std::string m(w.BaseModel(base));
    if (m.empty()) return {};
    std::replace(m.begin(), m.end(), '\\', '/');
    for (char& c : m) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    std::size_t start = 0;
    while (start < m.size() && m[start] == '/') ++start;
    m.erase(0, start);
    if (m.rfind("meshes/", 0) == 0) m.erase(0, 7);
    if (m.empty()) return {};
    return Latin1ToUtf8("meshes/" + m);
}

const std::vector<std::string>& AssetDriftCheck::ModelsOf(u32 base) {
    if (const auto it = models_.find(base); it != models_.end()) return it->second;
    std::vector<std::string> out;
    const BaseRec* b = w_.BaseWinner(base);
    if (b && b->sig == FourCC("SCOL")) {
        // The CK bakes a collection's parts, each from its own model (KeyModel::Parts); the collection's own model is what its
        // collision comes from (PlanWriter's collision_model). A part placed nowhere draws nothing.
        for (u32 i = 0; i < b->partsCount; ++i) {
            const ScolPartRec& part = w_.parts[b->partsOff + i];
            if (!part.base || !part.placeCount) continue;
            if (auto m = MeshPathOf(w_, part.base); !m.empty()) out.push_back(std::move(m));
        }
    }
    if (auto m = MeshPathOf(w_, base); !m.empty()) out.push_back(std::move(m));
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return models_.emplace(base, std::move(out)).first->second;
}

AssetState AssetDriftCheck::Verdict(u32 builder, const std::vector<u8>& set, const std::string& model) {
    auto& known = verdicts_[builder];
    if (const auto it = known.find(model); it != known.end()) return it->second;
    ++asked_;
    const AssetState state = resolver_.Compare(model, builder, set);
    known.emplace(model, state);
    return state;
}

AssetDrift AssetDriftCheck::Cell(u32 cell, u32 file) {
    AssetDrift out;
    const auto copies = w_.CopiesOf(cell);
    const CellRec* copy = nullptr;
    for (const u32 ci : copies) {
        const CellRec& c = w_.cells[ci];
        if (c.file == file && w_.Xcri(c).Valid() && w_.Xcri(c).refCount) copy = &c;
    }
    if (!copy) return out;
    out.found = true;
    // The plugin that made the build, not one that only carried its XCRI over: the same rule as CheckXcriDrift.
    const u32 builder = BuildOrigin(w_, copies, file);
    auto setIt = sets_.find(builder);
    if (setIt == sets_.end()) {
        // The official masters' archives count as seen by every build: what Bethesda shipped later is the vanilla picture, not a
        // replacement. The DLC archives carry their own copies of Fallout4.esm's static-collection models (meshes/scol/fallout4.esm/
        // cm0021d9de.nif and others, other bytes): without this rule a vanilla-only load order flagged 53 of 6,927 drawn builds
        // (17 Nov 2026, PipelineTest --replaced-meshes on the lab's vanilla list).
        auto set = BuilderSet(w_, builder);
        for (std::size_t i = 0; i < set.size() && i < w_.files.size(); ++i) {
            if (w_.files[i].vanilla) set[i] = 1;
        }
        setIt = sets_.emplace(builder, std::move(set)).first;
    }
    const std::vector<u8>& set = setIt->second;
    const XcriView x = w_.Xcri(*copy);
    std::vector<u32> refs(x.refCount);
    for (u32 i = 0; i < x.refCount; ++i) refs[i] = x.PairRef(i);
    std::sort(refs.begin(), refs.end());
    refs.erase(std::unique(refs.begin(), refs.end()), refs.end());
    out.refs = static_cast<u32>(refs.size());
    std::unordered_set<std::string_view> counted;  // by text: two bases may name the same model
    for (const u32 ref : refs) {
        const i32 winner = w_.WinnerOf(ref);
        if (winner < 0) continue;  // an orphan: CheckXcriDrift counts it, and a plan refuses the cell for it
        bool uses = false;
        for (const std::string& model : ModelsOf(w_.refs[static_cast<std::size_t>(winner)].base)) {
            const AssetState state = Verdict(builder, set, model);
            if (counted.insert(model).second) {
                ++out.models;
                if (state == AssetState::Replaced) {
                    if (!out.replaced) out.first = model;
                    ++out.replaced;
                } else if (state == AssetState::Unknown) {
                    ++out.unknown;
                }
            }
            uses = uses || state == AssetState::Replaced;
        }
        if (uses) {
            if (!out.refsUsing) out.firstRef = ref;
            ++out.refsUsing;
        }
    }
    return out;
}

}  // namespace fobj::scan
