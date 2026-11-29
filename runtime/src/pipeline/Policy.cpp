// Faster Objects FO4: the repair policy.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/Policy.h"

#include <algorithm>
#include <format>

namespace fobj::pipeline {
namespace {
using scan::Bit;
using scan::CellClass;
using scan::StaleKind;

// Changes that leave the refs where they are with the shapes they had: the merged collision in the vanilla _physics file
// still fits. Everything else moved, removed or reshaped something a body in that file stands for. A material swap (a ref's XMSP,
// an MSWP record) changes only what is drawn.
constexpr scan::StaleMask kCollisionFits =
    Bit(StaleKind::BaseMaterialEdit) | Bit(StaleKind::OverwrittenRebuild) | Bit(StaleKind::RefSwapEdit) | Bit(StaleKind::SwapEdit);

std::string Needs(std::string_view what, std::string_view first, std::string_view second = {}) {
    return second.empty() ? std::format("{} needs {}", what, first) : std::format("{} needs {} and {}", what, first, second);
}

bool IsListed(const PolicyOptions& o, std::uint32_t cell) { return std::find(o.listed.begin(), o.listed.end(), cell) != o.listed.end(); }

Choice Refuse(std::string reason) { return {Recipe::None, std::move(reason)}; }

Choice ChooseBaked(const scan::XcriDrift& drift, const PolicyOptions& o, std::string_view what) {
    if (!o.serveFiles) return Refuse(Needs(what, "bServeBakedFiles"));
    if (drift.orphans) return Refuse(std::format("{}: {} refs of the build exist in no plugin", what, drift.orphans));
    // Refs a later plugin's recipe made scrappable near a workshop: the Creation Kit's rule leaves them out (scan KeyModel), so they
    // keep their own 3D and the workshop can pick them. The vanilla art and _physics file still hold them: a reshape.
    if (drift.workshop)
        return {Recipe::Reshape, std::format("{}: {} of {} refs are workshop recipes near a workshop now, baked without them ({} changed)", what, drift.workshop, drift.refs,
                                             drift.changed)};
    if ((drift.kinds & ~kCollisionFits) != 0)
        return {Recipe::Reshape, std::format("{}: {} of {} refs changed, first {:08X}", what, drift.changed, drift.refs, drift.firstRef)};
    return {Recipe::Restore, std::format("{}: the build's refs stand where they did ({} of {} changed in material only)", what, drift.changed, drift.refs)};
}
}  // namespace

std::string_view Name(RepairClass value) noexcept {
    switch (value) {
    case RepairClass::Wiped: return "wiped";
    case RepairClass::Stale: return "stale";
    case RepairClass::StaleOverwrite: return "staleOverwrite";
    case RepairClass::MissingInterior: return "missingInterior";
    case RepairClass::Augmented: return "augmented";
    case RepairClass::Listed: return "listed";
    case RepairClass::Settlement: return "settlement";
    case RepairClass::ReplacedMesh: return "replacedMesh";
    case RepairClass::MissingExterior: return "missingExterior";
    default: return "?";
    }
}

std::string_view Name(Recipe value) noexcept {
    switch (value) {
    case Recipe::None: return "none";
    case Recipe::Keep: return "keep";
    case Recipe::Restore: return "restore";
    case Recipe::Reshape: return "reshape";
    case Recipe::Build: return "build";
    case Recipe::Touched: return "touched";
    case Recipe::Added: return "added";
    default: return "?";
    }
}

std::string PolicyText(const PolicyOptions& o) {
    auto cells = o.listed;
    std::sort(cells.begin(), cells.end());
    std::string out = std::format("wiped={} stale={} overwrite={} missing={} augmented={} keep={} serve={} late={} twoTier={} cells=", o.wiped, o.stale, o.staleOverwrite,
                                  o.missingInteriors, o.augmented, o.keepHooks, o.serveFiles, o.lateInject, o.twoTier);
    for (const auto cell : cells) out += std::format("{:08X},", cell);
    if (o.tomes) out += " tomes=1";
    if (o.previsStale) out += " previsStale=1";  // only when on: sessions from before tomes keep their key
    if (o.replacedMeshes) out += " replaced=1";  // likewise
    if (o.missingExteriors) out += " missingExteriors=1";
    return out;
}

Selection Select(const scan::CellReport& r, const PolicyOptions& o) {
    Selection s;
    const bool listed = IsListed(o, r.cell);
    if (listed) s.cls = RepairClass::Listed;
    bool wanted = listed;
    switch (r.cls) {
    case CellClass::Wiped:
        if (!listed) s.cls = RepairClass::Wiped;
        wanted = listed || o.wiped;
        break;
    case CellClass::Stale:
        if (r.overwrite) {
            if (!listed) s.cls = RepairClass::StaleOverwrite;
            wanted = listed || o.staleOverwrite;
        } else {
            if (!listed) s.cls = RepairClass::Stale;
            wanted = listed || o.stale;
        }
        break;
    case CellClass::Missing:
        // Only cells a mod made: a vanilla master's cell without precombines is that way on purpose (the CK left it so). An exterior also
        // needs a grid position (a worldspace's persistent cell has no scene and no block) and our tomes: the previs of its block is ours.
        if (r.interior) {
            if (!listed) s.cls = RepairClass::MissingInterior;
            wanted = listed || (o.missingInteriors && !r.vanillaOrigin);
        } else {
            if (!listed) s.cls = RepairClass::MissingExterior;
            wanted = listed || (o.missingExteriors && !r.vanillaOrigin && r.hasGrid);
        }
        break;
    case CellClass::Augmented:
        if (!listed) s.cls = RepairClass::Augmented;
        wanted = listed || o.augmented;
        break;
    default: break;
    }
    if (!wanted) {
        s.reason = std::format("class {} is not selected", scan::Name(r.cls));
        return s;
    }
    if (r.unreliable) {
        s.reason = "a record of this cell could not be read";  // fail closed, listed or not
        return s;
    }
    s.selected = true;
    return s;
}

std::string ListedWithoutReport() { return "listed, but the scanner has no row for it: nothing to repair, or it is not in this load order"; }

bool NeedsDrift(const scan::CellReport& r) noexcept { return r.cls == CellClass::Wiped || r.cls == CellClass::Stale || r.cls == CellClass::Intact || r.cls == CellClass::Augmented; }

bool DrawsOwnBuild(const scan::CellReport& r) noexcept {
    // Intact and augmented builds stand; a stale one with bClassStale off is still what the engine draws. A stale-by-overwrite cell
    // draws the older build that was put back: the same.
    return !r.unreliable && (r.cls == CellClass::Intact || r.cls == CellClass::Augmented || r.cls == CellClass::Stale) && r.xcriFile >= 0;
}

Selection SelectReplaced(const scan::CellReport& r, const PolicyOptions& o) {
    Selection s;
    s.cls = RepairClass::ReplacedMesh;
    if (!o.replacedMeshes) {
        s.reason = "bClassReplacedMeshes is off";
        return s;
    }
    if (r.unreliable) {
        s.reason = "a record of this cell could not be read";
        return s;
    }
    if (!DrawsOwnBuild(r)) {
        s.reason = std::format("class {} draws no build of its own", scan::Name(r.cls));
        return s;
    }
    s.selected = true;
    return s;
}

bool KeepsVanillaArt(Recipe recipe) noexcept { return recipe == Recipe::Keep || recipe == Recipe::Restore || recipe == Recipe::Touched; }

Choice WithReplacedModels(Choice choice, const scan::AssetDrift& a, const PolicyOptions& o) {
    if (!o.replacedMeshes || !a.replaced || !KeepsVanillaArt(choice.recipe)) return choice;
    const auto what = std::format("{} of {} models of the build replaced, first {}", a.replaced, a.models, a.first);
    if (!o.serveFiles) {
        choice.reason += std::format("; {} (reshape needs bServeBakedFiles)", what);
        return choice;
    }
    // Restore and keep leave the vanilla _physics file, which holds the old mesh's collision; touched leaves the engine's own keys
    // drawing the old shapes. Reshape bakes the whole build from the refs and meshes as they are now, collision included.
    return {Recipe::Reshape, std::format("{}; {}: reshape", choice.reason, what)};
}

Choice ChooseRecipe(const scan::CellReport& r, RepairClass cls, const scan::XcriDrift& drift, const PolicyOptions& o) {
    if (NeedsDrift(r) && !drift.found) return Refuse("the build's XCRI copy is gone");
    if (cls == RepairClass::ReplacedMesh) {
        // The engine draws this build with old meshes. Reshape: every key from the build as its refs win now, all collision in the
        // _OC files and an empty _physics file (the vanilla one holds the old collision). A stale build gets its plugin edits too.
        if (!o.serveFiles) return Refuse(Needs("a cell with replaced meshes", "bServeBakedFiles"));
        if (drift.orphans) return Refuse(std::format("replaced meshes: {} refs of the build exist in no plugin", drift.orphans));
        return {Recipe::Reshape, std::format("{} build with replaced meshes ({} refs, {} changed by plugins)", scan::Name(r.cls), drift.refs, drift.changed)};
    }
    switch (r.cls) {
    case CellClass::Wiped: {
        if (!o.keepHooks) return Refuse(Needs("a wiped cell", "bRepairWipedCells"));
        if (drift.orphans) return Refuse(std::format("wiped: {} refs of the lost build exist in no plugin", drift.orphans));
        if (drift.changed || drift.workshop) return ChooseBaked(drift, o, "wiped");
        // Nothing changed, so the engine's own data and art are right. A listed cell is the lab's: it asks for the baked files.
        if (cls == RepairClass::Listed && o.serveFiles) return {Recipe::Restore, std::format("listed, wiped, build unchanged ({} refs): baked", drift.refs)};
        return {Recipe::Keep, std::format("wiped, build unchanged ({} refs): the engine's data stays", drift.refs)};
    }
    case CellClass::Stale: return ChooseBaked(drift, o, r.overwrite ? "stale by overwrite" : "stale");
    case CellClass::Intact:
        if (cls != RepairClass::Listed) return Refuse("intact");
        if (o.serveFiles) return ChooseBaked(drift, o, "listed, intact");
        if (drift.workshop) return Refuse(Needs("a listed cell whose build holds workshop-scrappable refs", "bServeBakedFiles"));
        return {Recipe::Keep, "listed, intact: the engine's data stays"};
    case CellClass::Missing:
        if (!o.serveFiles || !o.lateInject) return Refuse(Needs("a cell without precombines", "bRebuildMissingCells", "bServeBakedFiles"));
        // A mod's exterior: its new chunks are drawn right only under our tome of its block (the engine's knows none of them).
        if (cls == RepairClass::MissingExterior && !o.tomes)
            return Refuse(Needs("a mod's exterior cell without precombines", "bBakePrevis (and a game version that serves our previs)"));
        return {Recipe::Build, std::format("missing{}: {} eligible refs", r.interior ? "" : " exterior", r.eligibleRefs)};
    case CellClass::Augmented:
        if (!o.serveFiles || !o.twoTier) return Refuse(Needs("an augmented cell", "bMoreObjectTypes", "bServeBakedFiles"));
        if (drift.orphans) return Refuse(std::format("augmented: {} refs of the build exist in no plugin", drift.orphans));
        return {Recipe::Touched, std::format("augmented: {} refs added", r.addedTotal)};
    default: return Refuse(std::format("class {} has no recipe", scan::Name(r.cls)));
    }
}

}  // namespace fobj::pipeline
