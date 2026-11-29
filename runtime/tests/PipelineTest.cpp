// Faster Objects FO4: self test of the worker pipeline against a fake engine. No game needed. Exit code 0 = pass.
//   FasterObjectsFO4PipelineTest                                  the parts that need no game data
//   FasterObjectsFO4PipelineTest --real <work folder> <list>      also the whole pipeline on real plugins and archives, read only;
//                                                                 <list> is "Name|absolute path" per line. Everything it writes is
//                                                                 under <work folder>.
//   FasterObjectsFO4PipelineTest --measure <work folder> <list> <cell>   one launch and the next, for time and memory: alone in the process
//   FasterObjectsFO4PipelineTest --replaced-meshes <work folder> <list>  bClassReplacedMeshes on real plugins and archives: a vanilla list
//                                                                 finds no replaced mesh; a loose replacer plans exactly its cell
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Ba2.h"
#include "Geometry.h"
#include "Baker.h"
#include "Havok.h"
#include "NifBounds.h"
#include "Scene.h"
#include "Scan.h"
#include "Tome.h"
#include "KeyModel.h"
#include "PlanWriter.h"
#include "WorkshopRule.h"
#include "core/Cache.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hash.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/WorkQueue.h"
#include "inject/Injector.h"
#include "inject/NifCheck.h"
#include "inject/Plan.h"
#include "pipeline/BakeCache.h"
#include "pipeline/AssetView.h"
#include "pipeline/EngineFiles.h"
#include "pipeline/GameOptions.h"
#include "core/Runtime.h"
#include "core/Settings.h"
#include "pipeline/Pipeline.h"
#include "pipeline/SettlementEdits.h"
#include "pipeline/Policy.h"

#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace fobj;
using namespace fobj::pipeline;
// SceneSources.cpp (its header needs the umbra include paths): positions of a vertex buffer as the game decodes them.
namespace fobj::umbra {
std::vector<float> DecodePositionsCk(std::uint64_t desc, std::span<const std::uint8_t> vertices, std::uint32_t n);
}
namespace fs = std::filesystem;

namespace {
int g_failures = 0, g_checks = 0;
void Check(bool ok, std::string_view what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %.*s\n", static_cast<int>(what.size()), what.data());
        std::fflush(stdout);
    }
}

// ---- policy --------------------------------------------------------------------------------------------------------------------
scan::CellReport Report(scan::CellClass cls, std::uint32_t cell = 0x1234) {
    scan::CellReport r;
    r.cell = cell;
    r.cls = cls;
    return r;
}
scan::XcriDrift Drift(std::uint32_t changed = 0, scan::StaleMask kinds = 0) {
    scan::XcriDrift d;
    d.found = true;
    d.refs = 100;
    d.changed = changed;
    d.kinds = kinds;
    return d;
}

void TestPolicy() {
    PolicyOptions off;
    Check(!Select(Report(scan::CellClass::Wiped), off).selected, "all off: a wiped cell is not selected");
    Check(!Select(Report(scan::CellClass::Stale), off).selected, "all off: a stale cell is not selected");
    Check(!Select(Report(scan::CellClass::Augmented), off).selected, "all off: an augmented cell is not selected");
    Check(!Select(Report(scan::CellClass::Missing), off).selected, "all off: a missing cell is not selected");
    Check(!Select(Report(scan::CellClass::Intact), off).selected, "all off: an intact cell is not selected");

    PolicyOptions on;
    on.wiped = on.stale = on.staleOverwrite = on.missingInteriors = on.augmented = true;
    on.keepHooks = on.serveFiles = on.lateInject = on.twoTier = true;
    const auto wiped = Select(Report(scan::CellClass::Wiped), on);
    Check(wiped.selected && wiped.cls == RepairClass::Wiped, "wiped switch selects wiped cells");

    auto bad = Report(scan::CellClass::Wiped);
    bad.unreliable = true;
    Check(!Select(bad, on).selected, "fail closed: an unreliable cell is never selected");
    auto listed = on;
    listed.listed = {bad.cell};
    Check(!Select(bad, listed).selected, "fail closed: not even when it is listed");

    auto stale = Report(scan::CellClass::Stale);
    Check(Select(stale, on).cls == RepairClass::Stale, "stale class");
    stale.overwrite = scan::OverwriteInfo{};
    Check(Select(stale, on).cls == RepairClass::StaleOverwrite, "stale by overwrite is its own class");
    auto onlyStale = PolicyOptions{};
    onlyStale.stale = true;
    Check(!Select(stale, onlyStale).selected, "bClassStale alone leaves a stale-by-overwrite cell");
    auto onlyOverwrite = PolicyOptions{};
    onlyOverwrite.staleOverwrite = true;
    Check(Select(stale, onlyOverwrite).selected, "bClassStaleOverwrite takes it");

    auto missing = Report(scan::CellClass::Missing);
    missing.interior = true;
    missing.vanillaOrigin = false;
    Check(Select(missing, on).selected && Select(missing, on).cls == RepairClass::MissingInterior, "a mod's interior is selected");
    missing.vanillaOrigin = true;
    Check(!Select(missing, on).selected, "a vanilla interior is not");
    missing.vanillaOrigin = false;
    missing.interior = false;
    Check(!Select(missing, on).selected, "a mod's exterior is not");
    auto listMissing = PolicyOptions{};
    listMissing.listed = {missing.cell};
    Check(Select(missing, listMissing).selected && Select(missing, listMissing).cls == RepairClass::Listed, "a listed exterior is, as the lab's");
    // bClassMissingExteriors: a mod's own exterior with a grid position; never a vanilla master's, never a persistent cell (no grid).
    auto ext = on;
    ext.missingExteriors = true;
    ext.tomes = true;
    missing.hasGrid = true;
    Check(Select(missing, ext).selected && Select(missing, ext).cls == RepairClass::MissingExterior, "a mod's exterior is selected with bClassMissingExteriors");
    missing.vanillaOrigin = true;
    Check(!Select(missing, ext).selected && Select(missing, ext).cls == RepairClass::MissingExterior, "a vanilla master's exterior without precombines is not");
    missing.vanillaOrigin = false;
    missing.hasGrid = false;
    Check(!Select(missing, ext).selected, "a cell without a grid position (a worldspace's persistent cell) is not");
    missing.hasGrid = true;
    auto extNoInteriors = ext;
    extNoInteriors.missingInteriors = false;
    Check(Select(missing, extNoInteriors).selected, "exteriors do not need bClassMissingInteriors");
    auto interiorOnly = on;
    interiorOnly.missingExteriors = false;
    Check(!Select(missing, interiorOnly).selected, "nor interiors bClassMissingExteriors: each switch takes its own");
    auto modInterior = missing;
    modInterior.interior = true;
    Check(Select(modInterior, extNoInteriors).selected == false && Select(modInterior, ext).cls == RepairClass::MissingInterior,
          "an interior stays its own class under the interior switch");
    auto unreliableExt = missing;
    unreliableExt.unreliable = true;
    Check(!Select(unreliableExt, ext).selected, "fail closed: an unreadable exterior is never selected");
    Check(Name(RepairClass::MissingExterior) == "missingExterior", "the class's name");

    // Recipes.
    const auto r = Report(scan::CellClass::Wiped);
    Check(ChooseRecipe(r, RepairClass::Wiped, Drift(), on).recipe == Recipe::Keep, "wiped, unchanged: the engine's data stays, no bake");
    auto noServe = on;
    noServe.serveFiles = false;
    Check(ChooseRecipe(r, RepairClass::Wiped, Drift(), noServe).recipe == Recipe::Keep, "keeping needs no served files");
    auto noHooks = on;
    noHooks.keepHooks = false;
    const auto refused = ChooseRecipe(r, RepairClass::Wiped, Drift(), noHooks);
    Check(refused.recipe == Recipe::None && refused.reason.find("bRepairWipedCells") != std::string::npos, "wiped without its hooks: refused, and the reason names the switch");
    Check(ChooseRecipe(r, RepairClass::Listed, Drift(), on).recipe == Recipe::Restore, "a listed wiped cell is baked when files are served");
    Check(ChooseRecipe(r, RepairClass::Listed, Drift(), noServe).recipe == Recipe::Keep, "and kept when they are not");
    Check(ChooseRecipe(r, RepairClass::Wiped, Drift(3, scan::Bit(scan::StaleKind::Position)), on).recipe == Recipe::Reshape, "wiped, refs moved: reshape");
    Check(ChooseRecipe(r, RepairClass::Wiped, Drift(3, scan::Bit(scan::StaleKind::Position)), noServe).recipe == Recipe::None, "and it needs served files");
    Check(ChooseRecipe(r, RepairClass::Wiped, Drift(3, scan::Bit(scan::StaleKind::BaseMaterialEdit)), on).recipe == Recipe::Restore, "wiped, a material changed: restore, the vanilla physics fits");
    auto orphaned = Drift();
    orphaned.orphans = 1;
    Check(ChooseRecipe(r, RepairClass::Wiped, orphaned, on).recipe == Recipe::None, "a build with refs no plugin holds is refused");
    // The workshop rule: refs a scrap mod's recipe made scrappable near a workshop leave the build, which is baked again without them.
    auto scrappable = Drift();
    scrappable.workshop = 4;
    const auto scrapWiped = ChooseRecipe(r, RepairClass::Wiped, scrappable, on);
    Check(scrapWiped.recipe == Recipe::Reshape && scrapWiped.reason.find("workshop") != std::string::npos, "wiped, refs now workshop-scrappable: reshape without them: " + scrapWiped.reason);
    Check(ChooseRecipe(r, RepairClass::Wiped, scrappable, noServe).recipe == Recipe::None, "and never a keep that leaves them merged when files are not served");
    Check(ChooseRecipe(r, RepairClass::Listed, scrappable, on).recipe == Recipe::Reshape, "a listed wiped cell with them: reshape");
    Check(ChooseRecipe(Report(scan::CellClass::Stale), RepairClass::Stale, scrappable, on).recipe == Recipe::Reshape, "a stale cell with them: reshape");
    auto scrapMaterial = Drift(2, scan::Bit(scan::StaleKind::BaseMaterialEdit));
    scrapMaterial.workshop = 1;
    Check(ChooseRecipe(r, RepairClass::Wiped, scrapMaterial, on).recipe == Recipe::Reshape, "with them a material change is a reshape, not a restore");
    Check(ChooseRecipe(Report(scan::CellClass::Intact), RepairClass::Listed, scrappable, noServe).recipe == Recipe::None,
          "a listed intact cell with them is not kept when files are not served");
    auto gone = Drift();
    gone.found = false;
    Check(ChooseRecipe(r, RepairClass::Wiped, gone, on).recipe == Recipe::None, "a build that cannot be found is refused");

    const auto s = Report(scan::CellClass::Stale);
    Check(ChooseRecipe(s, RepairClass::Stale, Drift(1, scan::Bit(scan::StaleKind::Deleted)), on).recipe == Recipe::Reshape, "stale, a ref deleted: reshape");
    Check(ChooseRecipe(s, RepairClass::Stale, Drift(1, scan::Bit(scan::StaleKind::BaseMaterialEdit)), on).recipe == Recipe::Restore, "stale, a material: restore");
    Check(ChooseRecipe(s, RepairClass::Stale, Drift(1, scan::Bit(scan::StaleKind::BaseMaterialEdit)), noServe).recipe == Recipe::None, "stale without served files: refused");

    auto m = Report(scan::CellClass::Missing);
    m.interior = true;
    Check(ChooseRecipe(m, RepairClass::MissingInterior, {}, on).recipe == Recipe::Build, "missing: build");
    {
        auto e = m;
        e.interior = false;
        e.hasGrid = true;
        auto withTomes = on;
        withTomes.missingExteriors = withTomes.tomes = true;
        const auto built = ChooseRecipe(e, RepairClass::MissingExterior, {}, withTomes);
        Check(built.recipe == Recipe::Build && built.reason.find("exterior") != std::string::npos, "a mod's exterior: build");
        auto noTomes = withTomes;
        noTomes.tomes = false;
        const auto refusedExt = ChooseRecipe(e, RepairClass::MissingExterior, {}, noTomes);
        Check(refusedExt.recipe == Recipe::None && refusedExt.reason.find("bBakePrevis") != std::string::npos,
              "without our tomes a mod's exterior is refused, naming bBakePrevis (the engine's tome knows none of its chunks)");
        auto noLateExt = withTomes;
        noLateExt.lateInject = false;
        Check(ChooseRecipe(e, RepairClass::MissingExterior, {}, noLateExt).recipe == Recipe::None, "and without bRebuildMissingCells");
        Check(ChooseRecipe(e, RepairClass::Listed, {}, noTomes).recipe == Recipe::Build, "a listed exterior keeps its build (the lab's; served only with our tome)");
    }
    auto noLate = on;
    noLate.lateInject = false;
    Check(ChooseRecipe(m, RepairClass::MissingInterior, {}, noLate).recipe == Recipe::None, "missing without bRebuildMissingCells: refused");

    const auto a = Report(scan::CellClass::Augmented);
    Check(ChooseRecipe(a, RepairClass::Augmented, Drift(), on).recipe == Recipe::Touched, "augmented: touched keys");
    auto noTwoTier = on;
    noTwoTier.twoTier = false;
    Check(ChooseRecipe(a, RepairClass::Augmented, Drift(), noTwoTier).recipe == Recipe::None, "augmented without bMoreObjectTypes: refused");

    Check(ChooseRecipe(Report(scan::CellClass::Intact), RepairClass::Wiped, Drift(), on).recipe == Recipe::None, "intact, not listed: nothing");
    Check(ChooseRecipe(Report(scan::CellClass::Intact), RepairClass::Listed, Drift(), on).recipe == Recipe::Restore, "intact, listed, served: the lab's bake");
    Check(ChooseRecipe(Report(scan::CellClass::Intact), RepairClass::Listed, Drift(), noServe).recipe == Recipe::Keep, "intact, listed, not served: nothing changes");

    auto text = on;
    Check(PolicyText(text) == PolicyText(on), "policy text is stable");
    text.listed = {1, 2};
    auto textOther = on;
    textOther.listed = {2, 1};
    Check(PolicyText(text) == PolicyText(textOther), "the list's order does not change the session");
    textOther.wiped = false;
    Check(PolicyText(text) != PolicyText(textOther), "a switch does");
    auto textExt = text;
    textExt.missingExteriors = true;
    Check(PolicyText(textExt) != PolicyText(text) && PolicyText(text).find("missingExteriors") == std::string::npos,
          "bClassMissingExteriors replans when on, and leaves the keys of sessions without it as they were");
}

// ---- the engine's load order on a fake ------------------------------------------------------------------------------------------
struct FakeFile {
    std::vector<std::byte> memory = std::vector<std::byte>(kFileSize);
    void Set(std::string_view name, std::uint8_t compile, std::uint16_t light) {
        std::memcpy(memory.data() + kFileName, name.data(), name.size());
        std::memcpy(memory.data() + kFileCompileIndex, &compile, 1);
        std::memcpy(memory.data() + kFileLightIndex, &light, 2);
    }
    std::uintptr_t Address() const { return reinterpret_cast<std::uintptr_t>(memory.data()); }
};
struct FakeNode {
    std::uintptr_t value{0}, next{0};
};
struct FakeHandler {
    std::vector<std::byte> memory = std::vector<std::byte>(kHandlerSize);
    std::vector<std::uintptr_t> full, light;
    std::deque<FakeNode> nodes;
    std::uintptr_t Address() const { return reinterpret_cast<std::uintptr_t>(memory.data()); }
    template <class T>
    void Put(std::ptrdiff_t at, T value) {
        std::memcpy(memory.data() + at, &value, sizeof(T));
    }
    void Link(const std::vector<std::uintptr_t>& order) {
        nodes.clear();
        for (std::size_t i = 1; i < order.size(); ++i) nodes.push_back({order[i], 0});
        for (std::size_t i = 0; i + 1 < nodes.size(); ++i) nodes[i].next = reinterpret_cast<std::uintptr_t>(&nodes[i + 1]);
        Put<std::uintptr_t>(kHandlerFiles, order.empty() ? 0 : order[0]);
        Put<std::uintptr_t>(kHandlerFiles + 8, nodes.empty() ? 0 : reinterpret_cast<std::uintptr_t>(&nodes[0]));
    }
    void Arrays() {
        Put<std::uintptr_t>(kHandlerFull, reinterpret_cast<std::uintptr_t>(full.data()));
        Put<std::uint32_t>(kHandlerFullCount, static_cast<std::uint32_t>(full.size()));
        Put<std::uintptr_t>(kHandlerLight, reinterpret_cast<std::uintptr_t>(light.data()));
        Put<std::uint32_t>(kHandlerLightCount, static_cast<std::uint32_t>(light.size()));
    }
};

void TestEngineFiles() {
    FakeFile esm, inactive, esl, esp;
    esm.Set("Fallout4.esm", 0, 0);
    inactive.Set("NotActive.esp", 0xFF, 0);
    esl.Set("Small.esl", 0xFE, 0);
    esp.Set("Mod.esp", 1, 0);
    FakeHandler h;
    h.full = {esm.Address(), esp.Address()};
    h.light = {esl.Address()};
    h.Arrays();
    h.Link({esm.Address(), inactive.Address(), esl.Address(), esp.Address()});
    std::string why;
    const auto files = ReadEngineFiles(h.Address(), &why);
    Check(files.size() == 3, "the walk finds the compiled files, not the inactive one");
    if (files.size() == 3) {
        Check(files[0].name == "Fallout4.esm" && !files[0].light, "first: Fallout4.esm");
        Check(files[1].name == "Small.esl" && files[1].light, "the light file sits where the list has it, between the full ones");
        Check(files[2].name == "Mod.esp" && files[2].compileIndex == 1, "then the esp");
    }
    // The list and the arrays disagree: the engine's own order is not what we read, so nothing of it counts.
    FakeFile other;
    other.Set("Other.esp", 2, 0);
    FakeHandler swapped;
    swapped.full = {esm.Address(), esp.Address(), other.Address()};
    swapped.Arrays();
    other.Set("Other.esp", 2, 0);
    swapped.Link({esm.Address(), other.Address(), esp.Address()});
    Check(ReadEngineFiles(swapped.Address(), &why).empty() && !why.empty(), "a list order the arrays do not share: refused");
    FakeHandler missing;
    missing.full = {esm.Address(), esp.Address()};
    missing.Arrays();
    missing.Link({esm.Address()});
    Check(ReadEngineFiles(missing.Address(), &why).empty(), "a compiled file the list does not hold: refused");
    FakeHandler firstNotMaster;
    firstNotMaster.full = {esp.Address()};
    firstNotMaster.Arrays();
    firstNotMaster.Link({esp.Address()});
    Check(ReadEngineFiles(firstNotMaster.Address(), &why).empty(), "a first file other than Fallout4.esm: refused");
    Check(ReadEngineFiles(0, &why).empty(), "no data handler: refused");
    FakeHandler nonsense;
    nonsense.Put<std::uint32_t>(kHandlerFullCount, 100000);
    Check(ReadEngineFiles(nonsense.Address(), &why).empty(), "an implausible count: refused");
    FakeFile wrongIndex;
    wrongIndex.Set("Fallout4.esm", 7, 0);
    FakeHandler indexed;
    indexed.full = {wrongIndex.Address()};
    indexed.Arrays();
    indexed.Link({wrongIndex.Address()});
    Check(ReadEngineFiles(indexed.Address(), &why).empty(), "an index that is not its position: refused");
}

// ---- archives repacked to LZ4 (Faster File Copy) --------------------------------------------------------------------------------
void TestLz4() {
    // Frame: magic, FLG (version 1, independent blocks), BD, header checksum (not read); one stored block, one compressed.
    const std::vector<std::uint8_t> frame = {
        0x04, 0x22, 0x4D, 0x18, 0x60, 0x40, 0x82,
        5, 0, 0, 0x80, 'h', 'e', 'l', 'l', 'o',
        // Token 0x34: 3 literals, match 4 + 4 = 8 at offset 2 (overlapping); last token: 2 literals and no match.
        9, 0, 0, 0, 0x34, 'a', 'b', 'c', 2, 0, 0x20, 'x', 'y',
        0, 0, 0, 0};
    std::vector<std::uint8_t> out(5 + 3 + 8 + 2);
    std::string why;
    Check(bake::DecodeLz4Frame(frame, out, &why), std::string("an LZ4 frame decodes: ") + why);
    Check(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()) == "helloabcbcbcbcbcxy", "with the overlapping match right");
    std::vector<std::uint8_t> small(out.size() - 1), large(out.size() + 1);
    Check(!bake::DecodeLz4Frame(frame, small, &why), "more data than the entry says is refused");
    Check(!bake::DecodeLz4Frame(frame, large, &why), "less data than the entry says is refused");
    for (std::size_t cut = 7; cut < frame.size(); ++cut) {
        const std::span<const std::uint8_t> shortFrame(frame.data(), cut);
        std::vector<std::uint8_t> target(out.size());
        Check(!bake::DecodeLz4Frame(shortFrame, target, &why), std::format("a frame cut at {} is refused", cut));
    }
    auto badOffset = frame;
    badOffset[24] = 0xFF;  // past everything written so far
    badOffset[25] = 0xFF;
    Check(!bake::DecodeLz4Frame(badOffset, out, &why), "a match before the start is refused");
    Check(!bake::DecodeLz4Frame(std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6, 7, 8}, out, &why), "no frame: refused");
}

// ---- plan keys: plugin + local ids -------------------------------------------------------------------------------------------------
// Two plugins and a mod in the given order; the mod's cell holds a room marker and a static, at this load order's ids.
struct KeyWorld {
    scan::World world;
    std::uint32_t cell{0}, marker{0}, staticRef{0}, modTop{0};
    explicit KeyWorld(const std::vector<std::string>& order) {
        std::vector<bool> light(order.size(), false);
        std::string ignored;
        world.forms.Assign(light, &ignored);
        for (std::size_t i = 0; i < order.size(); ++i) {
            scan::WorldFile file;
            file.name = order[i];
            file.lower = Lower(order[i]);
            world.files.push_back(std::move(file));
            if (file.lower == "mod.esp" || order[i] == "Mod.esp") modTop = static_cast<std::uint32_t>(i);
        }
        cell = (modTop << 24) | 0x000800;
        marker = (modTop << 24) | 0x000900;
        staticRef = (modTop << 24) | 0x000901;
        for (const auto id : {marker, staticRef}) {
            scan::RefRec ref{};
            ref.fid = id;
            ref.cell = cell;
            ref.file = static_cast<std::uint16_t>(modTop);
            world.refs.push_back(ref);
        }
        world.Finish();
    }
    bake::PlanCell Plan(std::uint32_t key) const {
        bake::PlanCell plan;
        plan.cell = cell;
        plan.dir = "mod.esp";
        bake::PlanKey planKey;
        planKey.key = key;
        bake::PlanRef ref;
        ref.ref = staticRef;
        ref.type = "STAT";
        bake::PlanPart part;
        part.model = "meshes/a.nif";
        ref.parts.push_back(part);
        planKey.refs.push_back(ref);
        plan.keys.push_back(planKey);
        return plan;
    }
};

void TestPlanKeys() {
    const KeyWorld a({"Fallout4.esm", "Other.esp", "Mod.esp"});
    const KeyWorld b({"Fallout4.esm", "Mod.esp"});
    Check(a.modTop == 2 && b.modTop == 1, "the mod moves between the two load orders");
    // A room key is the marker's runtime id: another value in each order, one identity.
    const auto ka = PlanKeyOf(a.world, a.Plan(a.marker), Recipe::Build, true);
    const auto kb = PlanKeyOf(b.world, b.Plan(b.marker), Recipe::Build, true);
    Check(a.marker != b.marker && ka == kb, "a room key by plugin + local id: the same plan key in both load orders");
    Check(PlanKeyOf(a.world, a.Plan(a.marker | 0x80000000u), Recipe::Build, true) == PlanKeyOf(b.world, b.Plan(b.marker | 0x80000000u), Recipe::Build, true), "with the non-occluder bit too");
    Check(PlanKeyOf(a.world, a.Plan(a.marker | 0x80000000u), Recipe::Build, true) != ka, "and the bit counts");
    // Without the rule it would not hold: the same key read as a plain value differs.
    Check(PlanKeyOf(a.world, a.Plan(a.marker), Recipe::Build, false) != PlanKeyOf(b.world, b.Plan(b.marker), Recipe::Build, false), "as a plain value the runtime id would change the key");
    // A hash of a position is a value: the same in both, even when it reads like some plugin's id.
    Check(PlanKeyOf(a.world, a.Plan(0x01234567), Recipe::Build, true) == PlanKeyOf(b.world, b.Plan(0x01234567), Recipe::Build, true), "a position hash that looks like a form id stays a value");
    Check(PlanKeyOf(a.world, a.Plan(0x01234567), Recipe::Build, true) != PlanKeyOf(a.world, a.Plan(0x01234568), Recipe::Build, true), "another key, another identity");
    // What the bytes depend on changes the identity.
    auto moved = a.Plan(a.marker);
    moved.keys[0].refs[0].parts[0].xf.t.x = 1.0;
    Check(PlanKeyOf(a.world, moved, Recipe::Build, true) != ka, "a moved part: another identity");
    auto swapped = a.Plan(a.marker);
    bake::SwapEntry swap;
    swap.from = "materials/a.bgsm";
    swap.swap.to = "materials/b.bgsm";
    swapped.keys[0].refs[0].parts[0].swapChain.push_back({swap});
    Check(PlanKeyOf(a.world, swapped, Recipe::Build, true) != ka, "a material swap: another identity");
    Check(PlanKeyOf(a.world, a.Plan(a.marker), Recipe::Reshape, true) != ka, "another recipe: another identity");
    auto otherRef = a.Plan(a.marker);
    otherRef.keys[0].refs[0].ref = a.marker;
    Check(PlanKeyOf(a.world, otherRef, Recipe::Build, true) != ka, "another ref: another identity");
}

// ---- our tomes never occlude with a settlement's objects -----------------------------------------------------------------------------
// The player scraps, moves and stores them while the tome stays: a chunk of a key a row added beside the cell's XCRI is a target only
// (umbra Scene.cpp AddChunks). A cell built from nothing has no XCRI to compare with: its keys stay occluders.
void TestChunkKeyAdded() {
    const std::uint32_t xcri[] = {0x0971F8CAu, 0x1B92095Fu, 0x34AD0C17u};
    Check(!umbra::ChunkKeyAdded(xcri, true, 0x1B92095Fu), "tome: an engine key (in the cell's XCRI) keeps occluding");
    Check(umbra::ChunkKeyAdded(xcri, true, 0x25C6F4C3u), "tome: a key a settlement row added is a target only");
    Check(!umbra::ChunkKeyAdded({}, false, 0x25C6F4C3u), "tome: a cell without XCRI (built from nothing) keeps its occluders");
    Check(umbra::ChunkKeyAdded({}, true, 0x11u), "tome: a cell whose XCRI holds no keys: every row key is added");
}

// ---- tome members: the cells served a tome under their own name ---------------------------------------------------------------------
void TestTomeMembers() {
    scan::World world;
    std::string ignored;
    world.forms.Assign({false, false, false}, &ignored);
    for (const char* name : {"Fallout4.esm", "NewLands.esp", "Patch.esp"}) {
        scan::WorldFile file;
        file.name = name;
        file.lower = Lower(name);
        file.vanilla = file.lower == "fallout4.esm";
        world.files.push_back(std::move(file));
    }
    constexpr std::uint32_t kRoot = 0x01000A00, kMember = 0x01000A01, kRvisLater = 0x01000A02, kVanilla = 0x00000A03, kNotBuilt = 0x01000A04,
                            kOtherBlock = 0x01000A05, kPatchCell = 0x02000A06, kRvisFirst = 0x01000A07;
    const auto add = [&](std::uint32_t fid, std::uint16_t file, std::uint32_t rvis) {
        scan::CellRec c{};
        c.fid = fid;
        c.world = 0x01000800;
        c.file = file;
        c.rvis = rvis;
        world.cells.push_back(c);
    };
    add(kRoot, 1, 0);
    add(kMember, 1, 0);
    add(kRvisLater, 1, 0);
    add(kRvisLater, 2, kRoot);  // a later plugin's copy has RVIS: the engine may ask under the root's id
    add(kVanilla, 0, 0);
    add(kNotBuilt, 1, 0);
    add(kOtherBlock, 1, 0);
    add(kPatchCell, 2, 0);
    add(kRvisFirst, 1, kRoot);  // the cell's own record has it, a later copy does not
    add(kRvisFirst, 2, 0);
    world.Finish();
    inject::VisPlan tome;
    tome.root = kRoot;
    tome.plugin = "NewLands.esp";
    tome.cells = {kRoot, kMember, kRvisLater, kVanilla, kNotBuilt, kPatchCell, kRvisFirst};
    std::vector<std::uint32_t> built{kRoot, kMember, kRvisLater, kVanilla, kOtherBlock, kPatchCell, kRvisFirst};
    std::sort(built.begin(), built.end());
    const auto members = TomeMembers(world, tome, built);
    const std::vector<inject::VisMember> want{{kMember, "NewLands.esp"}, {kPatchCell, "Patch.esp"}};
    Check(members == want, std::format("tome members: a built mod cell without RVIS, under its own plugin; never the root, a vanilla master's cell, a cell "
                                       "with RVIS in any copy, one not built or one of another block ({} members)", members.size()));
    Check(TomeMembers(world, tome, {}).empty(), "tome members: nothing built, no members");
    inject::VisPlan interior;
    interior.root = interior.cells.emplace_back(kMember);
    Check(TomeMembers(world, interior, built).empty(), "tome members: an interior's tome (its root is its only cell) has none");
}

// ---- the cache on disk ------------------------------------------------------------------------------------------------------------
void Remove(const fs::path& folder) {
    std::error_code e;
    fs::remove_all(folder, e);
}

// A real NiNode root through the writer's check: what an entry's file looks like at its smallest.
std::string EmptyNif() {
    // Hand-made, as NifCheck reads it: header line, version, endian, user, blocks, stream, 4 short strings, one type, one block.
    std::string out = "Gamebryo File Format, Version 20.2.0.7\n";
    const auto u32 = [&](std::uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); };
    const auto u16 = [&](std::uint16_t v) { out.append(reinterpret_cast<const char*>(&v), 2); };
    u32(0x14020007);
    out.push_back(1);
    u32(12);
    u32(1);
    u32(130);
    out.append(4, '\0');
    u16(1);
    u32(6);
    out += "NiNode";
    u16(0);
    u32(4);  // block size
    u32(0);  // strings
    u32(0);  // longest string
    u32(0);  // groups
    u32(0);  // the block
    u32(1);  // roots
    u32(0);
    return out;
}

// A minimal Havok 2014 packfile, as the baker's self test makes it (SyntheticPackfile): one hknpPhysicsSystemData with one static body.
std::vector<std::uint8_t> TinyPackfile() {
    std::vector<std::uint8_t> w;
    const auto put = [&](const auto& v) { w.insert(w.end(), reinterpret_cast<const std::uint8_t*>(&v), reinterpret_cast<const std::uint8_t*>(&v) + sizeof v); };
    const auto patch = [&](std::size_t at, const auto& v) { std::memcpy(w.data() + at, &v, sizeof v); };
    put(std::uint32_t{0x57E0E057});
    put(std::uint32_t{0x10C0C010});
    put(std::int32_t{0});
    put(std::int32_t{11});
    for (const std::uint8_t b : std::initializer_list<std::uint8_t>{8, 1, 0, 1}) put(b);
    for (const std::int32_t v : {3, 2, 0, 0, 5}) put(v);
    const char version[16] = "hk_2014.1.0-r1";
    w.insert(w.end(), version, version + 16);
    put(std::int32_t{0});
    put(std::int16_t{-1});
    put(std::int16_t{0});
    const std::size_t headers = w.size();
    w.resize(w.size() + 3 * 64, 0);
    const std::size_t classStart = w.size();
    put(std::uint32_t{0x12345678});
    put(std::uint8_t{9});
    const std::string name = "hknpPhysicsSystemData";
    w.insert(w.end(), name.begin(), name.end());
    w.push_back(0);
    const auto classLength = static_cast<std::uint32_t>(w.size() - classStart);
    const std::size_t dataStart = w.size();
    const std::int32_t bodyOffset = 0x60;
    const std::uint32_t dataSize = static_cast<std::uint32_t>(bodyOffset) + 0x60;
    w.resize(w.size() + dataSize, 0);
    patch(dataStart + 0x3C, std::uint32_t{0x80000000u});
    patch(dataStart + 0x48, std::int32_t{1});
    patch(dataStart + bodyOffset + 12, std::uint32_t{0x7FFFFFFFu});
    patch(dataStart + bodyOffset + 20, std::uint32_t{1});
    put(std::int32_t{0x40});
    put(bodyOffset);
    while ((w.size() - dataStart) % 16) w.push_back(0xFF);
    const auto globalOffset = static_cast<std::uint32_t>(w.size() - dataStart);
    put(std::int32_t{0});
    put(std::int32_t{0});
    put(std::int32_t{5});
    while ((w.size() - dataStart) % 16) w.push_back(0xFF);
    const auto endOffset = static_cast<std::uint32_t>(w.size() - dataStart);
    const auto header = [&](int i, const char* tag, std::size_t start, std::uint32_t local, std::uint32_t global, std::uint32_t virt, std::uint32_t exports, std::uint32_t end) {
        const std::size_t h = headers + 64 * static_cast<std::size_t>(i);
        for (std::size_t k = 0; tag[k]; ++k) w[h + k] = static_cast<std::uint8_t>(tag[k]);
        const std::uint32_t fields[7] = {static_cast<std::uint32_t>(start), local, global, virt, exports, exports, end};
        for (std::size_t k = 0; k < 7; ++k) patch(h + 20 + 4 * k, fields[k]);
    };
    header(0, "__classnames__", classStart, classLength, classLength, classLength, classLength, classLength);
    header(1, "__types__", dataStart, 0, 0, 0, 0, 0);
    header(2, "__data__", dataStart, dataSize, globalOffset, globalOffset, endOffset, endOffset);
    return w;
}

Entry MakeEntry(const CachePaths& paths, std::string_view folder, std::string_view planKey, const std::string& bytes) {
    Entry e;
    e.planKey = planKey;
    e.folder = folder;
    EntryFile file;
    file.disk = "0000_oc.nif";
    file.size = bytes.size();
    file.crc = Crc32(std::as_bytes(std::span(bytes.data(), bytes.size())));
    e.files.push_back(file);
    std::error_code ec;
    fs::create_directories(paths.EntryFolder(folder), ec);
    Check(!AtomicWriteFile(paths.EntryFolder(folder) / L"0000_oc.nif", std::string_view(bytes)), "entry file written");
    Check(!AtomicWriteFile(paths.EntryFolder(folder) / Wide(kEntryMarker), std::string_view(EntryToJson(e))), "entry marker written");
    Check(!WriteIndexRow(paths, e), "index row written");
    return e;
}

std::size_t CountEntries(const CachePaths& paths) {
    std::size_t n = 0;
    std::error_code e;
    for (fs::directory_iterator it(paths.Entries(), e), end; !e && it != end; it.increment(e)) {
        std::error_code e2;
        if (it->is_directory(e2) && fs::exists(it->path() / Wide(kEntryMarker), e2)) ++n;
    }
    return n;
}

void TestCache(const fs::path& scratch) {
    Remove(scratch);
    CachePaths paths;
    paths.root = scratch;
    std::error_code ec;
    fs::create_directories(paths.Work(), ec);
    const auto bytes = EmptyNif();
    {
        const auto check = inject::CheckOcNif(std::as_bytes(std::span(bytes.data(), bytes.size())));
        Check(check.ok, std::string("the test's NIF passes the load-time check: ") + check.detail);
    }

    // Entry text round trip.
    Entry e = MakeEntry(paths, "00e12e-0123456789abcdef", "PLAN1", bytes);
    e.sources.push_back({"meshes/a b/ü.nif", "C:/x/Fallout4 - Meshes.ba2", false, 123, 456, 0xDEADBEEF});
    e.sources.push_back({"materials/none.bgsm", "", false, 0, 0, 0});
    e.scaled.push_back({"AA_3_3F800000", true, 77});
    e.scaled.push_back({"BB_3_3F800000", false, 0});
    Entry back;
    std::string why;
    Check(EntryFromJson(EntryToJson(e), back, &why), "entry json parses");
    Check(back.planKey == "PLAN1" && back.sources.size() == 2 && back.sources[0].crc == 0xDEADBEEF && back.sources[0].path == "meshes/a b/ü.nif" && back.Unscaled() == 1, "entry json round trip");
    Check(!EntryFromJson("{\"format\":\"other\"}", back, &why), "another format is refused");
    Check(!EntryFromJson("not json", back, &why), "garbage is refused, without an exception");

    Check(ReadEntryFor(paths, "PLAN1", back, &why) && back.folder == e.folder, "the index row leads to the entry");
    Check(!ReadEntryFor(paths, "NOPE", back, &why), "no row: no entry");

    // Verification.
    Entry written;
    Check(ReadEntryFor(paths, "PLAN1", written, &why), "read back");
    Check(VerifyEntryFiles(paths, written, true, &why), "a good entry verifies, CRC and blocks");
    {
        auto wrong = written;
        wrong.files[0].crc ^= 1;
        Check(!VerifyEntryFiles(paths, wrong, true, &why), "the wrong CRC is found");
        Check(VerifyEntryFiles(paths, wrong, false, &why), "the size-only check does not read the file");
    }
    {
        const auto file = paths.EntryFolder(written.folder) / L"0000_oc.nif";
        Check(!AtomicWriteFile(file, std::string_view(bytes).substr(0, bytes.size() - 1)), "truncate");
        Check(!VerifyEntryFiles(paths, written, false, &why) && why.find("bytes") != std::string::npos, "a truncated file is found by size alone");
        DeleteFileW(file.c_str());
        Check(!VerifyEntryFiles(paths, written, false, &why) && why.find("gone") != std::string::npos, "a missing file is found");
        Check(!AtomicWriteFile(file, std::string_view(bytes)), "restore");
    }

    // Quick source check, no archive opened.
    const auto data = scratch / L"data ünï";
    fs::create_directories(data / L"meshes", ec);
    {
        Entry withSource = written;
        withSource.sources.push_back({"meshes/from-archive.nif", "C:/x.ba2", false, 10, 20, 1});
        Check(SourcesUnchangedQuick(paths, withSource, data, &why), "an archive source with no loose file: unchanged");
        Check(!AtomicWriteFile(data / L"meshes" / L"from-archive.nif", std::string_view("x")), "a replacer appears");
        Check(!SourcesUnchangedQuick(paths, withSource, data, &why) && why.find("loose") != std::string::npos, "a new loose replacer is found");
        Entry withLoose = written;
        std::error_code stat;
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(fs::last_write_time(data / L"meshes" / L"from-archive.nif", stat)).time_since_epoch()).count();
        withLoose.sources.push_back({"meshes/from-archive.nif", "x", true, 1, seconds, 0});
        Check(SourcesUnchangedQuick(paths, withLoose, data, &why), "a loose source as it was: unchanged");
        Check(!AtomicWriteFile(data / L"meshes" / L"from-archive.nif", std::string_view("xy")), "the replacer changes");
        Check(!SourcesUnchangedQuick(paths, withLoose, data, &why), "a changed loose source is found");
        Entry withScaled = written;
        withScaled.scaled.push_back({"CC_1_3F800000", false, 0});
        Check(SourcesUnchangedQuick(paths, withScaled, data, &why), "an unscaled copy with no scaled file: unchanged");
        fs::create_directories(paths.Scaled(), ec);
        Check(!AtomicWriteFile(paths.Scaled() / L"CC_1_3F800000.bin", std::string_view("packfile")), "the scaled file appears");
        Check(!SourcesUnchangedQuick(paths, withScaled, data, &why) && why.find("scaled") != std::string::npos, "a scaled file that appeared rebakes the cell");
    }

    // Scaled collision requests (scaled\wanted): the file, its check, and a key's states.
    {
        ScaledWant want{"0A0B0C0D_2_3F000000-40000000", 0.5f, 2.0f, TinyPackfile()};
        const auto file = ScaledWantBytes(want);
        ScaledWant wantBack;
        Check(ParseScaledWant(file, wantBack, &why) && wantBack.key == want.key && wantBack.scale == 0.5f && wantBack.thenScale == 2.0f && wantBack.source == want.source,
              "a request round trips: key, both scales, the source");
        auto damaged = file;
        damaged[damaged.size() / 2] ^= 0x40;
        Check(!ParseScaledWant(damaged, wantBack, &why) && why.find("CRC") != std::string::npos, "a damaged request is refused by its CRC");
        Check(!ParseScaledWant(std::span(file).first(file.size() - 5), wantBack, &why), "a cut request is refused");
        auto zero = want;
        zero.scale = 0.0f;
        Check(!ParseScaledWant(ScaledWantBytes(zero), wantBack, &why) && why.find("implausible") != std::string::npos, "a zero scale is refused");
        Check(ScaledStateOf(paths, want.key) == ScaledState::Unknown, "no file, request or refusal: unknown");
        Check(!WriteScaledWant(paths, want) && ScaledStateOf(paths, want.key) == ScaledState::Wanted, "a request on record: wanted");
        Check(ReadScaledWant(paths, want.key, wantBack, &why) && wantBack.source == want.source, std::string("and read wantBack: ") + why);
        auto other = want;
        other.source.assign(64, 7);
        Check(!WriteScaledWant(paths, other) && ReadScaledWant(paths, want.key, wantBack, &why) && wantBack.source == want.source, "a second request for the key leaves the first");
        Check(!StoreScaled(paths, want.key, want.source) && ScaledStateOf(paths, want.key) == ScaledState::Have && !fs::exists(paths.ScaledWanted() / Wide(want.key + ".req"), ec),
              "the engine's shape lands: have, and the request goes");
        Check(!WriteScaledWant(paths, want) && !fs::exists(paths.ScaledWanted() / Wide(want.key + ".req"), ec), "a key that has its shape gets no new request");
        const std::string refusedKey = "0A0B0C0D_3_3F000000";
        auto refused = want;
        refused.key = refusedKey;
        Check(!WriteScaledWant(paths, refused) && !RefuseScaled(paths, refusedKey, "the fake engine says no") && ScaledStateOf(paths, refusedKey) == ScaledState::Refused &&
                  !fs::exists(paths.ScaledWanted() / Wide(refusedKey + ".req"), ec),
              "a refusal: refused, and the request goes");
        Check(!WriteScaledWant(paths, refused) && ScaledStateOf(paths, refusedKey) == ScaledState::Refused, "a refused key is never asked again");
        auto bad = want;
        bad.key = "..\\escape";
        Check(WriteScaledWant(paths, bad) && ScaledStateOf(paths, bad.key) == ScaledState::Unknown, "a key that is no file name is refused");
        const std::string dropKey = "0A0B0C0D_4_3F000000";
        auto dropped = want;
        dropped.key = dropKey;
        Check(!WriteScaledWant(paths, dropped), "another request");
        DropScaledWant(paths, dropKey);
        Check(ScaledStateOf(paths, dropKey) == ScaledState::Unknown, "a dropped request: unknown again");
    }

    // Session round trip and damage.
    Session session;
    session.key = "KEY1";
    session.scanKey = "SCAN";
    session.loadOrderStamp = "STAMP";
    session.complete = true;
    session.archives = {{"C:/a.ba2", 1, 2}};
    session.plugins = {{"C:/Fallout4.esm", 3, 4}};
    SessionRow row;
    row.plan.cell = 0xE12E;
    row.plan.cls = inject::CellClass::Wiped;
    row.plan.plugin = "dlccoast.esm";
    row.plan.folder = std::string(written.folder);
    row.plan.keys = {1, 2, 3};
    inject::PlanRef ref;
    ref.form = 0xABC;
    ref.key = 2;
    ref.keep3d = true;
    ref.hasPlacement = true;
    ref.position[1] = -1.5f;
    ref.rotation[2] = 6.25f;
    ref.materialSwap = 0x0100F00D;
    ref.swapKnown = ref.own3dInGame = true;
    row.plan.refs.push_back(ref);
    row.plan.files.push_back({"0000e12e_00000001_oc.nif", 1, false, 99, "0000_oc.nif"});
    row.plan.precombineDate = 8244;
    row.plan.visCalcDate = 8365;
    row.repair = RepairClass::Wiped;
    row.recipe = Recipe::Restore;
    row.reason = "because";
    session.rows.push_back(row);
    SessionRow no;
    no.plan.cell = 0x777;
    no.refused = true;
    no.reason = "no";
    session.rows.push_back(no);
    // A tome of ours: written, verified, loaded back from its marker; then in the session.
    inject::VisPlan tome;
    tome.root = 0x0002A728;
    tome.plugin = "Fallout4.esm";
    tome.folder = "0002a728-0011223344556677";
    tome.disk = "0002a728.uvd";
    tome.cells = {0x0002A728};
    const std::vector<std::uint8_t> tomeBytes{'U', 'M', 'B', 'R', 'A', 1, 2, 3, 4, 5};
    tome.size = tomeBytes.size();
    tome.crc = Crc32(std::as_bytes(std::span(tomeBytes.data(), tomeBytes.size())));
    Check(!WriteTome(paths, tome, tomeBytes), "tome written");
    Check(VerifyTome(paths, tome, true, &why), std::string("tome verifies: ") + why);
    inject::VisPlan reread;
    reread.folder = tome.folder;
    reread.disk = tome.disk;
    Check(LoadTome(paths, reread, true, &why) && reread.size == tome.size && reread.crc == tome.crc, std::string("tome loads from its marker: ") + why);
    {
        inject::VisPlan wrong = tome;
        wrong.crc ^= 1;
        Check(!VerifyTome(paths, wrong, false, &why), "a tome with another CRC than its marker's is refused");
        const auto file = paths.TomeFolder(tome.folder) / Wide(tome.disk);
        auto changed = tomeBytes;
        changed[3] ^= 0x20;
        Check(!AtomicWriteFile(file, std::as_bytes(std::span(changed.data(), changed.size()))), "tome bytes changed on disk");
        Check(VerifyTome(paths, tome, false, &why), "a size check passes a changed tome of the same size");
        Check(!VerifyTome(paths, tome, true, &why) && why.find("CRC") != std::string::npos, "the full check refuses it");
        Check(!WriteTome(paths, tome, tomeBytes), "tome written again");
    }
    // Schema 7: the cells served the tome under their own name.
    tome.members = {{0x0002A729, "Fallout4.esm"}, {0x0100A72A, "NewLands.esp"}};
    session.tomes.push_back(tome);
    Check(!SaveSession(paths, session), "session saved");
    Session loaded;
    Check(LoadSession(paths.SessionFile("KEY1"), loaded, &why), "session loads");
    Check(loaded.tomes.size() == 1 && loaded.tomes[0].members == tome.members, "tome members round trip (schema 8)");
    {
        // The same bytes under schema 7 (a session from before each row's place): another format, never read as one without it.
        auto raw = *ReadWholeFile(paths.SessionFile("KEY1"));
        std::uint32_t schema = 0;
        std::memcpy(&schema, raw.data() + 4, 4);
        Check(schema == 8, "the session file says schema 8");
        schema = 7;
        std::memcpy(raw.data() + 4, &schema, 4);
        const auto crc = Crc32(std::as_bytes(std::span(raw.data(), raw.size() - 4)));
        std::memcpy(raw.data() + raw.size() - 4, &crc, 4);
        const auto older = paths.Sessions() / L"schema7.bin";
        Check(!AtomicWriteFile(older, std::string_view(raw)), "schema 7 copy");
        Session old;
        Check(!LoadSession(older, old, &why) && why == "another session format", "a schema 7 session is another format");
        DeleteFileW(older.c_str());
    }
    Check(loaded.key == "KEY1" && loaded.complete && loaded.archives == session.archives && loaded.plugins == session.plugins && loaded.rows.size() == 2, "session fields");
    if (loaded.rows.size() == 2) {
        const auto& p = loaded.rows[0].plan;
        Check(p.cell == 0xE12E && p.cls == inject::CellClass::Wiped && p.plugin == "dlccoast.esm" && p.keys.size() == 3 && p.precombineDate == 8244 && p.visCalcDate == 8365, "row fields");
        Check(p.refs.size() == 1 && p.refs[0].form == 0xABC && p.refs[0].keep3d && p.refs[0].hasPlacement && p.refs[0].position[1] == -1.5f && p.refs[0].rotation[2] == 6.25f, "ref fields, floats exact");
        Check(p.refs.size() == 1 && p.refs[0].materialSwap == 0x0100F00D && p.refs[0].swapKnown && p.refs[0].own3dInGame, "ref material swap, swap known and own 3D round trip");
        Check(p.files.size() == 1 && p.files[0].disk == "0000_oc.nif" && p.files[0].key == 1 && p.files[0].size == 99, "file fields");
        Check(loaded.rows[0].recipe == Recipe::Restore && loaded.rows[0].repair == RepairClass::Wiped && loaded.rows[1].refused && loaded.rows[1].reason == "no", "row verdicts");
    }
    Check(loaded.tomes.size() == 1 && loaded.tomes[0].root == tome.root && loaded.tomes[0].plugin == tome.plugin && loaded.tomes[0].folder == tome.folder &&
              loaded.tomes[0].disk == tome.disk && loaded.tomes[0].size == tome.size && loaded.tomes[0].crc == tome.crc && loaded.tomes[0].cells == tome.cells,
          "tome fields");
    {
        auto raw = *ReadWholeFile(paths.SessionFile("KEY1"));
        raw[raw.size() / 2] ^= 0x40;
        const auto damaged = paths.Sessions() / L"damaged.bin";
        Check(!AtomicWriteFile(damaged, std::string_view(raw)), "damaged copy");
        Check(!LoadSession(damaged, loaded, &why) && why.find("CRC") != std::string::npos, "a damaged session is refused by its CRC");
        Check(!AtomicWriteFile(damaged, std::string_view(raw).substr(0, 7)), "short copy");
        Check(!LoadSession(damaged, loaded, &why), "a truncated session is refused");
        DeleteFileW(damaged.c_str());
    }

    // The sweep.
    const auto stale = MakeEntry(paths, "00aaaa-1111111111111111", "PLANOLD", bytes);
    const auto hand = paths.Entries() / L"0000e12e";  // a folder staged by hand for a lab: no marker
    fs::create_directories(hand, ec);
    Check(!AtomicWriteFile(hand / L"0000e12e_physics.nif", std::string_view(bytes)), "hand staged file");
    fs::create_directories(paths.Work() / L"baking-999999-0", ec);
    Check(!AtomicWriteFile(paths.Work() / L"spill-999999-0.tmp", std::string_view("x")), "a crashed process's spill");
    Check(CountEntries(paths) == 2, "two entries before the sweep");
    inject::VisPlan orphanTome = tome;
    orphanTome.folder = "0001aaaa-8888888888888888";
    Check(!WriteTome(paths, orphanTome, tomeBytes), "an orphan tome");
    fs::create_directories(paths.TomeFolder("0001bbbb-unfinished"), ec);  // a write that never got its marker
    const auto swept = SweepEntries(paths, 8, {});
    Check(swept.countOk, std::string("the sweep's file count holds: ") + swept.error);
    Check(swept.tomesBefore == 2 && swept.tomesKept == 1 && swept.tomesRemoved == 1 && swept.tomesAfter == 1, "the orphan tome goes, the session's stays");
    Check(fs::exists(paths.TomeFolder(tome.folder), ec) && !fs::exists(paths.TomeFolder(orphanTome.folder), ec), "the right tome folder stays");
    Check(!fs::exists(paths.TomeFolder("0001bbbb-unfinished"), ec), "a tome folder without a marker goes");
    Check(swept.before == 2 && swept.removed == 1 && swept.after == 1 && swept.kept == 1, "the orphan goes, the session's entry stays");
    Check(swept.indexRemoved == 1 && !fs::exists(paths.IndexFile("PLANOLD"), ec), "the orphan's index row goes");
    Check(fs::exists(paths.IndexFile("PLAN1"), ec), "the kept entry's stays");
    Check(fs::exists(hand / L"0000e12e_physics.nif", ec), "a folder we did not make is never touched");
    Check(swept.tempRemoved == 3 && !fs::exists(paths.Work() / L"baking-999999-0", ec), "a crashed process's leftovers go");
    // A refusal row survives: it is what stops the retry.
    Entry refusedRow;
    refusedRow.planKey = "PLANREFUSED";
    refusedRow.refused = "torch";
    Check(!WriteIndexRow(paths, refusedRow), "refusal row");
    (void)SweepEntries(paths, 8, {});
    Check(ReadEntryFor(paths, "PLANREFUSED", back, &why) && back.refused == "torch", "a refusal row survives the sweep");
    // Only the newest sessions keep their entries.
    Session newer = session;
    newer.key = "KEY2";
    newer.rows.clear();
    newer.tomes.clear();
    Sleep(20);
    Check(!SaveSession(paths, newer), "newer session");
    const auto one = SweepEntries(paths, 1, {});
    Check(one.sessionsRemoved == 1 && one.removed == 1 && one.after == 0 && one.countOk, "beyond the kept sessions, their entries go too");
    Check(one.tomesRemoved == 1 && one.tomesAfter == 0, "and their tomes");
    Remove(scratch);
}

void TestPlanDiskNames() {
    inject::CellPlan plan;
    plan.cell = 0x21000870;
    plan.plugin = "projectreclamation.esp";
    plan.folder = "000870-0123456789abcdef";
    plan.keys = {0x21000900};
    plan.files.push_back({"00000870_21000900_oc.nif", 0x21000900, false, 10, "0000_oc.nif"});
    plan.files.push_back({"00000870_physics.nif", 0, true, 10});
    Check(plan.files[0].DiskName() == "0000_oc.nif" && plan.files[1].DiskName() == "00000870_physics.nif", "a file's disk name, or its name");
    const inject::PlanTable table({plan});
    const char* rewritten = table.Rewrite("PreCombined\\ProjectReclamation.esp\\00000870_21000900_OC.NIF");
    Check(rewritten && std::string_view(rewritten) == "PreCombined\\FObj\\000870-0123456789abcdef\\0000_oc.nif", "the engine's name for a runtime key leads to the stable name on disk");
    rewritten = table.Rewrite("meshes\\PreCombined\\ProjectReclamation.esp\\00000870_Physics.NIF");
    Check(rewritten && std::string_view(rewritten) == "PreCombined\\FObj\\000870-0123456789abcdef\\00000870_physics.nif", "a file without a disk name keeps its own");
    Check(!table.Rewrite("PreCombined\\ProjectReclamation.esp\\00000870_22000900_OC.NIF"), "a file the plan does not hold stays the engine's");
}

// ---- the fake engine ------------------------------------------------------------------------------------------------------------
class FakeHost final : public IHost {
public:
    std::atomic<bool> alive{true};
    std::atomic<std::uint32_t> aliveAsked{0};
    bool canProduce{false};
    std::atomic<bool> served{true};        // the engine answers scaled requests now (the main menu)
    std::atomic<bool> retryAnswers{false};  // PumpScaled answers "the engine path is not available" (retry)
    std::atomic<std::uint32_t> requested{0};
    bool ScaledServed() noexcept override { return served.load(); }

    bool MainThreadAlive() noexcept override {
        aliveAsked.fetch_add(1);
        return alive.load();
    }
    void Publish(std::shared_ptr<const inject::PlanTable> table) noexcept override {
        std::scoped_lock guard(lock_);
        tables_.push_back(std::move(table));
        threads_.push_back(GetCurrentThreadId());
    }
    bool CanProduceScaled() noexcept override { return canProduce; }
    void RequestScaled(std::vector<ScaledRequest> requests) noexcept override {
        std::scoped_lock guard(lock_);
        requested.fetch_add(static_cast<std::uint32_t>(requests.size()));
        for (auto& r : requests) requests_.push_back(std::move(r));
    }
    std::size_t Waiting() {
        std::scoped_lock guard(lock_);
        return requests_.size();
    }
    bool TakeScaled(ScaledResult& out) noexcept override {
        std::scoped_lock guard(lock_);
        if (results_.empty()) return false;
        out = std::move(results_.front());
        results_.pop_front();
        return true;
    }
    // "The main thread": answers scaled requests with the source bytes (a real packfile).
    std::size_t PumpScaled(bool failFirst) {
        std::scoped_lock guard(lock_);
        std::size_t done = 0;
        while (!requests_.empty()) {
            ScaledResult r;
            r.key = requests_.front().key;
            if (retryAnswers) {
                r.error = "the engine path is not available";
                r.retry = true;
            } else if (failFirst && done == 0) r.error = "the fake engine says no";
            else r.bytes = requests_.front().source;
            results_.push_back(std::move(r));
            requests_.pop_front();
            ++done;
        }
        return done;
    }
    std::shared_ptr<const inject::PlanTable> Latest() {
        std::scoped_lock guard(lock_);
        return tables_.empty() ? nullptr : tables_.back();
    }
    std::size_t Publishes() {
        std::scoped_lock guard(lock_);
        return tables_.size();
    }
    std::vector<std::uint32_t> Threads() {
        std::scoped_lock guard(lock_);
        return threads_;
    }

private:
    std::mutex lock_;
    std::vector<std::shared_ptr<const inject::PlanTable>> tables_;
    std::vector<std::uint32_t> threads_;
    std::deque<ScaledRequest> requests_;
    std::deque<ScaledResult> results_;
};

bool WaitFinished(Pipeline& p, FakeHost* pumpScaled = nullptr, bool failFirst = false, int minutes = 20) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::minutes(minutes);
    while (!p.Finished()) {
        if (std::chrono::steady_clock::now() > end) return false;
        if (pumpScaled) pumpScaled->PumpScaled(failFirst);
        Sleep(20);
    }
    return true;
}

// Paths the worker cannot read: no result, nothing published, every repair holds.
void TestScanFailureHolds(const fs::path& scratch) {
    Remove(scratch);
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.policy.wiped = true;
    options.policy.keepHooks = true;
    Request request;
    request.plugins.push_back({"Fallout4.esm", scratch / L"not there" / L"Fallout4.esm"});
    FakeHost host;
    {
        Pipeline pipeline(host, options);
        pipeline.Start(request);
        Check(WaitFinished(pipeline), "a failing scan ends the worker");
        const auto& r = pipeline.Report();
        Check(!r.ok && !r.error.empty(), std::string("a failing scan says why: ") + r.error);
        Check(r.loadOrderSource == "engine", "the plain copy was used");
        Check(host.Publishes() == 0, "a failing scan publishes nothing");
        Check(r.workerThread != GetCurrentThreadId(), "it ran on its own thread");
    }
    // No plain copy and no plugins.txt: the fallback fails the same way.
    {
        Options fallback = options;
        fallback.pluginsTxt = scratch / L"no plugins.txt";
        fallback.dataRoot = scratch / L"no data";
        Pipeline pipeline(host, fallback);
        pipeline.Start({});
        Check(WaitFinished(pipeline), "a failing fallback ends the worker");
        Check(!pipeline.Report().ok && pipeline.Report().loadOrderSource == "plugins.txt", "the fallback was tried, and repairs hold");
        Check(host.Publishes() == 0, "still nothing published");
    }
    // Held: the worker does nothing at all until the hold ends; a stopped clock holds too.
    {
        Stats().ResetForTest();
        FakeHost held;
        Pipeline pipeline(held, options);
        pipeline.SetHold(true);
        pipeline.Start(request);
        // Until the worker reaches the hold, not a fixed sleep: on a busy machine (a game running beside the test) 200 ms was not
        // always enough for the thread to get there.
        for (int i = 0; i < 50 && Stats().Get(Counter::PipelineHolds) == 0; ++i) Sleep(100);
        Sleep(200);
        Check(!pipeline.Finished(), "a hold keeps the worker idle");
        Check(Stats().Get(Counter::PipelineHolds) == 1, "and counts one hold");
        held.alive = false;
        pipeline.SetHold(false);
        Sleep(200);
        Check(!pipeline.Finished(), "the main thread's clock standing still holds it as well");
        held.alive = true;
        Check(WaitFinished(pipeline), "released, it runs");
    }
    // Stopped while held.
    {
        FakeHost held;
        Pipeline pipeline(held, options);
        pipeline.SetHold(true);
        pipeline.Start(request);
        Sleep(50);
        pipeline.Stop();
        Check(WaitFinished(pipeline), "Stop ends a held worker");
        Check(held.Publishes() == 0, "nothing from a stopped worker");
    }
    Remove(scratch);
}

// ---- the fallback load order in Fallout 4 VR ----------------------------------------------------------------------------------------
// VR's engine loads Fallout4.esm and Fallout4_VR.esm first; DLC (when a player adds them) come from plugins.txt like any plugin. A flat
// game's Data never holds Fallout4_VR.esm, so its order keeps the seven implicit masters.
void TestVrLoadOrder(const fs::path& scratch) {
    Remove(scratch);
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const auto put = [&](const wchar_t* name, std::uint32_t flags) {
        // TES4 with an empty HEDR-only body: what ReadPluginHeader needs (flags, no masters).
        std::string hedr = "HEDR";
        const std::uint16_t hedrSize = 12;
        hedr.append(reinterpret_cast<const char*>(&hedrSize), 2);
        const float version = 1.0f;
        const std::int32_t records = 0;
        const std::uint32_t nextId = 0x800;
        hedr.append(reinterpret_cast<const char*>(&version), 4).append(reinterpret_cast<const char*>(&records), 4).append(reinterpret_cast<const char*>(&nextId), 4);
        std::string rec = "TES4";
        const std::uint32_t size = static_cast<std::uint32_t>(hedr.size()), zero = 0;
        const std::uint16_t formVersion = 131, zero16 = 0;
        rec.append(reinterpret_cast<const char*>(&size), 4).append(reinterpret_cast<const char*>(&flags), 4).append(reinterpret_cast<const char*>(&zero), 4);
        rec.append(reinterpret_cast<const char*>(&zero), 4).append(reinterpret_cast<const char*>(&formVersion), 2).append(reinterpret_cast<const char*>(&zero16), 2);
        rec += hedr;
        Check(!AtomicWriteFile(scratch / name, std::string_view(rec)), "test plugin written");
    };
    put(L"Fallout4.esm", 1);
    put(L"DLCRobot.esm", 1);
    put(L"Mod.esp", 0);
    Check(!AtomicWriteFile(scratch / L"plugins.txt", std::string_view("*Mod.esp\n*DLCRobot.esm\n")), "plugins.txt written");
    const auto order = [&] {
        scan::PluginsTxtRequest request{scratch / L"plugins.txt", scratch, {}};
        std::vector<scan::PluginEntry> list;
        std::vector<std::string> warnings;
        std::string error, joined;
        if (!scan::BuildLoadOrder(request, list, warnings, &error)) return "error: " + error;
        for (const auto& p : list) joined += p.name + ";";
        return joined;
    };
    const auto flat = order();
    Check(flat == "Fallout4.esm;DLCRobot.esm;Mod.esp;", "flat game: the seven implicit masters first, " + flat);
    put(L"Fallout4_VR.esm", 1);
    const auto vr = order();
    Check(vr == "Fallout4.esm;Fallout4_VR.esm;DLCRobot.esm;Mod.esp;", "VR: Fallout4.esm, Fallout4_VR.esm, then plugins.txt, " + vr);
    Check(&scan::ImplicitMastersFor(scratch) == &scan::ImplicitMastersVR() && &scan::ImplicitMastersFor(scratch / L"elsewhere") == &scan::ImplicitMasters(),
          "the masters follow the Data folder");
    Remove(scratch);
}

// ---- early plans belong to the version that made them -----------------------------------------------------------------------------
// The rows a launch serves before the worker has checked anything come from the last-session file. A file of another version of
// the plugin or of its scan and bake rules, or one written before the file carried versions, is no earlier session.
void TestEarlyPlansVersion(const fs::path& scratch) {
    Remove(scratch);
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.pluginsTxt = scratch / L"plugins.txt";
    options.policy.wiped = true;
    options.policy.keepHooks = true;
    CachePaths paths;
    paths.root = options.cacheRoot;
    std::error_code ec;
    fs::create_directories(paths.Work(), ec);
    Check(!AtomicWriteFile(options.pluginsTxt, std::string_view("*Mod.esp\n")), "plugins.txt for the early plans");
    Session session;
    session.key = "EARLYKEY";
    session.scanKey = "SCAN";
    session.complete = true;
    session.loadOrderStamp = LoadOrderStamp(options.pluginsTxt, options.cccFile);
    SessionRow row;
    row.plan.cell = 0xE12E;
    row.plan.cls = inject::CellClass::Wiped;
    row.plan.keys = {1};
    row.repair = RepairClass::Wiped;
    row.recipe = Recipe::Keep;
    session.rows.push_back(row);
    Check(!SaveSession(paths, session), "an earlier session is saved");
    const std::string text = LastSessionText(session.key, options);
    Check(!AtomicWriteFile(paths.Last(), std::string_view(text)), "with its last-session file");
    const auto early = LoadEarlyPlans(options);
    Check(early.why.empty() && early.sessionKey == "EARLYKEY" && early.plans.size() == 1, std::string("this version's last session is served early: ") + early.why);

    // The same session, named by a file as a build before the version line wrote it: three lines.
    const auto versionLine = text.size() > 2 ? text.rfind('\n', text.size() - 2) : std::string::npos;
    Check(versionLine != std::string::npos, "the last-session file ends with its version line");
    if (versionLine == std::string::npos) return;
    const std::string threeLines = text.substr(0, versionLine + 1);
    Check(!AtomicWriteFile(paths.Last(), std::string_view(threeLines)), "a last-session file without versions");
    const auto unversioned = LoadEarlyPlans(options);
    Check(unversioned.sessionKey.empty() && unversioned.plans.empty() && unversioned.why.find("version") != std::string::npos,
          std::string("a last session without versions is no earlier session: ") + unversioned.why);

    // Another rule number or plugin version.
    const std::string otherVersion = threeLines + "rules 0 bake 0 session 0 baker 0 plugin 0.0.0\n";
    Check(!AtomicWriteFile(paths.Last(), std::string_view(otherVersion)), "a last-session file of another version");
    const auto other = LoadEarlyPlans(options);
    Check(other.sessionKey.empty() && other.plans.empty() && other.why.find("version") != std::string::npos,
          std::string("another rule or plugin version is no earlier session: ") + other.why);

    // And back: the version check is what decided.
    Check(!AtomicWriteFile(paths.Last(), std::string_view(text)), "this version's file again");
    Check(LoadEarlyPlans(options).sessionKey == "EARLYKEY", "this version's file is taken again");
    Remove(scratch);
}

// ---- replaced meshes (bClassReplacedMeshes) and the launch's loose files --------------------------------------------------------------
// A GNRL archive of stored (uncompressed) entries.
void WriteStoredBa2(const fs::path& file, const std::vector<std::pair<std::string, std::string>>& entries) {
    std::string out = "BTDX";
    const auto u32 = [&](std::uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); };
    const auto u64 = [&](std::uint64_t v) { out.append(reinterpret_cast<const char*>(&v), 8); };
    u32(1);
    out += "GNRL";
    u32(static_cast<std::uint32_t>(entries.size()));
    std::uint64_t at = 24 + 36 * entries.size();
    std::uint64_t names = at;
    for (const auto& e : entries) names += e.second.size();
    u64(names);
    for (const auto& e : entries) {
        u32(0);
        out.append("bin\0", 4);
        u32(0);
        u32(0);
        u64(at);
        u32(0);  // packed 0: stored
        u32(static_cast<std::uint32_t>(e.second.size()));
        u32(0xBAADF00D);
        at += e.second.size();
    }
    for (const auto& e : entries) out += e.second;
    for (const auto& e : entries) {
        const auto n = static_cast<std::uint16_t>(e.first.size());
        out.append(reinterpret_cast<const char*>(&n), 2);
        out += e.first;
    }
    Check(!AtomicWriteFile(file, std::string_view(out)), "test archive written");
}

// A file's time as the baker and BakeCache stamp it.
std::int64_t SecondsOf(const fs::path& p) {
    std::error_code e;
    const auto t = fs::last_write_time(p, e);
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(t).time_since_epoch()).count();
}

void TestReplacedMeshes(const fs::path& scratch) {
    // The policy.
    {
        PolicyOptions o;
        o.serveFiles = true;
        auto intact = Report(scan::CellClass::Intact);
        intact.xcriFile = 0;
        Check(!SelectReplaced(intact, o).selected, "bClassReplacedMeshes off: a build with a replaced mesh is not selected");
        o.replacedMeshes = true;
        const auto selected = SelectReplaced(intact, o);
        Check(selected.selected && selected.cls == RepairClass::ReplacedMesh, "on: an intact build with a replaced mesh is selected as its own class");
        auto augmented = Report(scan::CellClass::Augmented);
        augmented.xcriFile = 0;
        Check(SelectReplaced(augmented, o).selected, "an augmented build too");
        auto stale = Report(scan::CellClass::Stale);
        stale.xcriFile = 0;
        Check(SelectReplaced(stale, o).selected, "a stale build the engine still draws too");
        auto wiped = Report(scan::CellClass::Wiped);
        wiped.lostFile = 0;
        Check(!DrawsOwnBuild(wiped) && !SelectReplaced(wiped, o).selected, "a wiped cell draws no build: its refs show the new mesh themselves");
        auto bad = intact;
        bad.unreliable = true;
        Check(!DrawsOwnBuild(bad) && !SelectReplaced(bad, o).selected, "fail closed: an unreliable cell is never selected");
        Check(!SelectReplaced(Report(scan::CellClass::Intact), o).selected, "a report without its build's copy is not");
        Check(Name(RepairClass::ReplacedMesh) == "replacedMesh", "the class's name");
        Check(ChooseRecipe(intact, RepairClass::ReplacedMesh, Drift(), o).recipe == Recipe::Reshape, "a replaced mesh: reshape (the vanilla physics holds the old collision)");
        Check(ChooseRecipe(stale, RepairClass::ReplacedMesh, Drift(2, scan::Bit(scan::StaleKind::Position)), o).recipe == Recipe::Reshape, "a stale build with one: reshape as well");
        auto noServe = o;
        noServe.serveFiles = false;
        const auto refused = ChooseRecipe(intact, RepairClass::ReplacedMesh, Drift(), noServe);
        Check(refused.recipe == Recipe::None && refused.reason.find("bServeBakedFiles") != std::string::npos, "it needs served files, and says so");
        auto orphaned = Drift();
        orphaned.orphans = 2;
        Check(ChooseRecipe(intact, RepairClass::ReplacedMesh, orphaned, o).recipe == Recipe::None, "a build with refs no plugin holds is refused");
        scan::AssetDrift found;
        found.replaced = 1;
        found.models = 9;
        found.first = "meshes/x.nif";
        const Choice keep{Recipe::Keep, "wiped, build unchanged"};
        Check(WithReplacedModels(keep, found, o).recipe == Recipe::Reshape, "a keep row whose build uses a replaced mesh becomes a reshape");
        Check(WithReplacedModels(Choice{Recipe::Restore, "stale"}, found, o).recipe == Recipe::Reshape, "a restore too: its physics file is the vanilla one");
        Check(WithReplacedModels(Choice{Recipe::Touched, "augmented"}, found, o).recipe == Recipe::Reshape, "a touched row too: the engine's keys would draw the old mesh");
        Check(WithReplacedModels(Choice{Recipe::Build, "missing"}, found, o).recipe == Recipe::Build && WithReplacedModels(Choice{Recipe::Reshape, "moved"}, found, o).recipe == Recipe::Reshape,
              "recipes that bake everything stay as they are");
        Check(WithReplacedModels(keep, scan::AssetDrift{}, o).recipe == Recipe::Keep, "nothing replaced: nothing changes");
        auto off = o;
        off.replacedMeshes = false;
        Check(WithReplacedModels(keep, found, off).recipe == Recipe::Keep, "switch off: nothing changes");
        const auto unserved = WithReplacedModels(keep, found, noServe);
        Check(unserved.recipe == Recipe::Keep && unserved.reason.find("bServeBakedFiles") != std::string::npos, "without served files the keep stays, and the reason says why");
        Check(PolicyText(off) != PolicyText(o) && PolicyText(off).find("replaced") == std::string::npos, "the switch is part of the session key; off leaves older keys as they were");
    }

    Remove(scratch);
    std::error_code ec;
    const auto write = [&](const fs::path& file, std::string_view bytes) {
        fs::create_directories(file.parent_path(), ec);
        Check(!AtomicWriteFile(file, bytes), "test file written");
    };
    // The launch's listing.
    const auto data = scratch / L"data ünï";
    const auto wallFile = data / L"Meshes" / L"Set" / L"Wall.NIF";
    write(wallFile, "wall-loose");
    write(data / L"materials" / L"x.bgsm", "material");
    write(data / L"textures" / L"t.dds", "not listed");
    const std::vector<FileStamp> archives{{"C:/a.ba2", 1, 2}};
    const auto view = AssetView::List(data, archives);
    Check(view.loose.size() == 2, std::format("the listing holds meshes and materials only ({} files)", view.loose.size()));
    const auto* wall = view.Find("MESHES\\Set\\wall.nif");
    Check(wall && wall->size == 10, "a listed file is found by its archive name, in any case and with either slash");
    Check(wall && wall->mtime == SecondsOf(wallFile), "its time is the one a stat of the file gives");
    Check(wall && wall->path.filename() == L"Wall.NIF", "its path keeps the names as they are on disk");
    Check(view.LooseIndex().size() == 2 && !view.stamp.empty() && view.folders >= 3, "the bake's index and a stamp");
    Check(AssetView::List(data, archives).stamp == view.stamp, "the stamp is stable");
    Check(AssetView::List(data, {{"C:/a.ba2", 1, 3}}).stamp != view.stamp, "an archive's stamp is part of it");
    write(data / L"meshes" / L"set" / L"other.nif", "x");
    const auto added = AssetView::List(data, archives);
    Check(added.stamp != view.stamp, "an added loose mesh changes the stamp");
    write(data / L"meshes" / L"set" / L"other.nif", "xy");
    Check(AssetView::List(data, archives).stamp != added.stamp, "a changed size changes it");
    Check(AssetView::List({}, archives).loose.empty(), "no Data folder: no loose files");

    // The folder-at-a-time probe of the early plans answers what the listing answers.
    LooseProbe probe(data);
    const auto probed = probe.Stat("meshes/set/wall.nif");
    Check(probed && wall && probed->size == wall->size && probed->mtime == wall->mtime, "the probe finds the same size and time");
    Check(!probe.Stat("meshes/set/none.nif") && !probe.Stat("meshes/nothing/here.nif"), "a missing file or folder: nothing");
    // Data, meshes and meshes/set are listed once each; meshes/nothing is known missing from the listing of meshes.
    Check(probe.Folders() == 3, std::format("each folder on the way is listed once, a missing one never ({} listings)", probe.Folders()));

    // An entry's sources through a lookup.
    CachePaths paths;
    paths.root = scratch / L"cache";
    std::string why;
    {
        Entry entry;
        entry.sources.push_back({"meshes/set/wall.nif", Utf8(wallFile), true, 10, wall ? wall->mtime : 0, 0});
        entry.sources.push_back({"meshes/from-archive.nif", "C:/x.ba2", false, 10, 20, 1});
        const LooseLookup byView = [&](std::string_view p) { return view.Stat(p); };
        Check(SourcesUnchangedQuick(paths, entry, byView, &why), std::string("sources as they were: unchanged: ") + why);
        write(data / L"meshes" / L"from-archive.nif", "replacer");
        const auto later = AssetView::List(data, archives);
        const LooseLookup byLater = [&](std::string_view p) { return later.Stat(p); };
        Check(!SourcesUnchangedQuick(paths, entry, byLater, &why) && why.find("loose") != std::string::npos, "a loose file over an archive source is a change");
    }

    // The session keeps the stamp and the cells left for a later launch.
    {
        Session session;
        session.key = "ASSETKEY";
        session.complete = true;
        session.assetStamp = view.stamp;
        session.deferred = 7;
        Check(!SaveSession(paths, session), "session saved");
        Session loaded;
        Check(LoadSession(paths.SessionFile("ASSETKEY"), loaded, &why) && loaded.assetStamp == view.stamp && loaded.deferred == 7, "the asset stamp and the deferred count round trip");
    }

    // The resolver over archives: Fallout4's own, then a mod's that loads later, and loose files over both.
    {
        const auto game = scratch / L"game";
        fs::create_directories(game, ec);
        WriteStoredBa2(game / L"Fallout4 - Meshes.ba2", {{"meshes\\a.nif", "aaaa"}, {"Meshes\\b.nif", "bbbb"}, {"meshes/c.nif", "cccc"}, {"meshes/d.nif", "dddd"}, {"meshes/e.nif", "eeee"}});
        WriteStoredBa2(game / L"Mod - Main.ba2", {{"meshes/b.nif", "bbbbbb"}, {"meshes/c.nif", "cccc"}, {"meshes/d.nif", "dxdd"}, {"meshes/f.nif", "ffff"}});
        const auto looseRoot = scratch / L"loose";
        write(looseRoot / L"meshes" / L"a.nif", "aaaaaa");
        write(looseRoot / L"meshes" / L"e.nif", "eeee");
        const auto assetsView = AssetView::List(looseRoot, {});
        scan::World world;
        world.files.resize(2);
        world.files[0].name = "Fallout4.esm";
        world.files[0].path = game / L"Fallout4.esm";
        world.files[1].name = "Mod.esp";
        world.files[1].path = game / L"Mod.esp";
        ArchiveAssets assets(assetsView);
        std::string error;
        Check(assets.Open(world, &error) && assets.archives == 2 && assets.meshesIndexed == 6, std::string("the resolver opens both archives: ") + error);
        const std::vector<scan::u8> master{1, 0}, both{1, 1};
        using scan::AssetState;
        Check(assets.Compare("meshes/a.nif", 0, master) == AssetState::Replaced, "a loose replacer of another size: replaced");
        Check(assets.Compare("meshes/b.nif", 0, master) == AssetState::Replaced, "a later archive's copy of another size: replaced");
        Check(assets.Compare("meshes/c.nif", 0, master) == AssetState::Same && assets.pairsRead == 1, "a later archive's copy with the same bytes: the same, after one read");
        Check(assets.Compare("meshes/d.nif", 0, master) == AssetState::Replaced && assets.pairsRead == 2, "the same size with other bytes: replaced");
        Check(assets.Compare("meshes/e.nif", 0, master) == AssetState::Same, "a loose copy with the same bytes: the same");
        Check(assets.Compare("meshes/f.nif", 0, master) == AssetState::Unknown, "a file the builder's archives never held: unknown, never replaced");
        Check(assets.Compare("meshes/none.nif", 0, master) == AssetState::Unknown, "a file nowhere: unknown");
        const auto readBefore = assets.pairsRead;
        Check(assets.Compare("meshes/b.nif", 1, both) == AssetState::Same && assets.pairsRead == readBefore, "the copy a build's own plugin ships: the same, nothing read");
        const auto verdicts = scratch / L"verdicts.txt";
        assets.SaveVerdicts(verdicts);
        ArchiveAssets again(assetsView);
        Check(again.Open(world, &error), "the resolver opens again");
        again.LoadVerdicts(verdicts);
        Check(again.Compare("meshes/c.nif", 0, master) == AssetState::Same && again.Compare("meshes/d.nif", 0, master) == AssetState::Replaced && again.pairsRead == 0 && again.verdictsKnown == 2,
              "verdicts of equal sizes are kept on disk: nothing is read again");
    }

    // The plans served before the data load: only while the sources of their bakes are as they were.
    {
        Options options;
        options.cacheRoot = scratch / L"early" / L"cache";
        options.pluginsTxt = scratch / L"early" / L"plugins.txt";
        options.dataRoot = data;
        options.policy.keepHooks = true;
        CachePaths early;
        early.root = options.cacheRoot;
        fs::create_directories(early.Work(), ec);
        Check(!AtomicWriteFile(options.pluginsTxt, std::string_view("*Mod.esp\n")), "plugins.txt for the early plans");
        auto entry = MakeEntry(early, "00e12e-0123456789abcdef", "PLANEARLY", EmptyNif());
        entry.sources.push_back({"meshes/set/wall.nif", Utf8(wallFile), true, 10, SecondsOf(wallFile), 0});
        entry.sources.push_back({"meshes/set/archived.nif", "C:/x.ba2", false, 10, 20, 1});
        Check(!AtomicWriteFile(early.EntryFolder(entry.folder) / Wide(kEntryMarker), std::string_view(EntryToJson(entry))), "the entry names its sources");
        Session session;
        session.key = "EARLYSOURCES";
        session.scanKey = "SCAN";
        session.complete = true;
        session.loadOrderStamp = LoadOrderStamp(options.pluginsTxt, options.cccFile);
        SessionRow row;
        row.plan.cell = 0xE12E;
        row.plan.cls = inject::CellClass::Wiped;
        row.plan.keys = {1};
        row.plan.folder = entry.folder;
        row.plan.files.push_back({"0000e12e_00000001_oc.nif", 1, false, entry.files.front().size, "0000_oc.nif"});
        row.repair = RepairClass::Wiped;
        row.recipe = Recipe::Restore;
        session.rows.push_back(row);
        Check(!SaveSession(early, session), "an earlier session");
        Check(!AtomicWriteFile(early.Last(), std::string_view(LastSessionText(session.key, options))), "with its last-session file");
        const auto served = LoadEarlyPlans(options);
        Check(served.sessionKey == "EARLYSOURCES" && served.plans.size() == 1 && served.sourceFolders == 3, std::string("sources as they were: the row is served early (Data, meshes, meshes/set listed): ") + served.why);
        auto noTime = options;
        noTime.earlySourceBudget = std::chrono::milliseconds(-1);
        const auto late = LoadEarlyPlans(noTime);
        Check(late.plans.empty() && late.sessionKey.empty() && late.why.find("within") != std::string::npos, std::string("a check that does not fit the budget serves nothing: ") + late.why);
        {
            // Out of time after one row: the settlement row is checked first (it is pinned for the session only from this table), the
            // other waits for the worker, and the table is partial so the worker publishes the whole session.
            Session two = session;
            SessionRow settle = row;
            settle.plan.cell = 0xE12F;
            settle.repair = RepairClass::Settlement;
            settle.recipe = Recipe::Added;
            two.rows.push_back(settle);
            Check(!SaveSession(early, two), "a session with a settlement row after another row");
            auto oneRow = options;
            oneRow.settlements = true;
            oneRow.testEarlyRowsInBudget = 1;
            const auto part = LoadEarlyPlans(oneRow);
            Check(part.partial && part.rowsUnchecked == 1 && part.plans.size() == 1 && part.plans.front().cell == 0xE12F && part.sessionKey == "EARLYSOURCES",
                  std::string("out of time after one row: the settlement row is served, the other comes from the worker: ") + part.why);
            oneRow.testEarlyRowsInBudget = 0;
            const auto whole = LoadEarlyPlans(oneRow);
            Check(!whole.partial && whole.plans.size() == 2, std::string("with time for both: both rows, not partial: ") + whole.why);
            Check(!SaveSession(early, session), "the one-row session again");
        }
        write(data / L"meshes" / L"set" / L"archived.nif", "a replacer");
        const auto replaced = LoadEarlyPlans(options);
        Check(replaced.plans.empty() && replaced.sessionKey.empty() && replaced.why.find("0000E12E") != std::string::npos, std::string("a loose replacer that appeared since serves nothing: ") + replaced.why);
        DeleteFileW((data / L"meshes" / L"set" / L"archived.nif").c_str());
        Check(LoadEarlyPlans(options).plans.size() == 1, "gone again: served again");
        write(wallFile, "wall-loose-changed");
        const auto changed = LoadEarlyPlans(options);
        Check(changed.plans.empty() && changed.why.find("changed") != std::string::npos, std::string("a loose source that changed serves nothing: ") + changed.why);
    }
    Remove(scratch);
}

// ---- the session is saved while the main run still works ----------------------------------------------------------------------------
// Synthetic plugins, written the scanner self test's way: Fallout4.esm with one precombined interior, and Light.esp with a copy of that
// cell that has no precombine date, which wipes it at the final check (WIPED by ESPCELL). With bClassWiped and the keep hooks its
// row is a keep: no bake, no archive, no NIF.
namespace synth {
using Bytes = std::string;
template <class T>
Bytes Raw(const T& v) {
    return Bytes(reinterpret_cast<const char*>(&v), sizeof v);
}
Bytes Sub(const char* sig, const Bytes& body) { return Bytes(sig, 4) + Raw(static_cast<std::uint16_t>(body.size())) + body; }
Bytes Zs(std::string_view s) { return Bytes(s) + '\0'; }
Bytes Rec(const char* sig, std::uint32_t flags, std::uint32_t fid, const Bytes& body) {
    return Bytes(sig, 4) + Raw(static_cast<std::uint32_t>(body.size())) + Raw(flags) + Raw(fid) + Raw(std::uint32_t{50}) + Raw(std::uint16_t{131}) + Raw(std::uint16_t{0}) + body;
}
Bytes Grup(std::uint32_t label, std::int32_t type, const Bytes& body) {
    return Bytes("GRUP", 4) + Raw(static_cast<std::uint32_t>(body.size() + 24)) + Raw(label) + Raw(type) + Raw(std::uint32_t{0}) + Raw(std::uint32_t{0}) + body;
}
Bytes Top(const char* label, const Bytes& body) {
    std::uint32_t l = 0;
    std::memcpy(&l, label, 4);
    return Grup(l, 0, body);
}
Bytes Plugin(std::uint32_t flags, const char* master, const Bytes& body) {
    Bytes subs = Sub("HEDR", Raw(1.0f) + Raw(std::int32_t{10}) + Raw(std::uint32_t{0x800}));
    if (master) subs += Sub("MAST", Zs(master)) + Sub("DATA", Raw(std::uint64_t{0}));
    return Rec("TES4", flags, 0, subs) + body;
}
Bytes InteriorCell(std::uint32_t cell, const Bytes& cellBody, const Bytes& temporaryRefs) {
    const Bytes children = temporaryRefs.empty() ? Bytes() : Grup(cell, 6, Grup(cell, 9, temporaryRefs));
    return Top("CELL", Grup(0, 2, Grup(0, 3, Rec("CELL", 0, cell, cellBody) + children)));
}
constexpr std::uint32_t kCell = 0x2000, kRef = 0x3000, kBase = 0x1000, kKey = 0x0ABCDEF0;

// `xmsp`: the combined ref's material swap (MSWP 0x900 is in the master, other ids are not).
std::vector<scan::PluginEntry> WipedCellOrder(const fs::path& data, std::uint32_t xmsp = 0) {
    const Bytes swaps = Top("MSWP", Rec("MSWP", 0, 0x900, Sub("EDID", Zs("Swap")) + Sub("BNAM", Zs("Set\\A.bgsm")) + Sub("SNAM", Zs("Set\\B.bgsm"))));
    const Bytes stat = Top("STAT", Rec("STAT", 0, kBase, Sub("EDID", Zs("Wall")) + Sub("MODL", Zs("Set\\Wall.nif"))));
    const Bytes cell = Sub("EDID", Zs("SynthCell")) + Sub("DATA", Bytes("\x01\x00", 2)) +
                       Sub("XCRI", Raw(std::uint32_t{1}) + Raw(std::uint32_t{2}) + Raw(kKey) + Raw(kRef) + Raw(kKey)) +
                       Sub("PCMB", Raw(std::uint16_t{100}) + Raw(std::uint16_t{0})) + Sub("VISI", Raw(std::uint16_t{100}) + Raw(std::uint16_t{0}));
    const Bytes ref = Rec("REFR", 0, kRef, Sub("NAME", Raw(kBase)) + (xmsp ? Sub("XMSP", Raw(xmsp)) : Bytes()) + Sub("DATA", Bytes(24, '\0')));
    const Bytes copy = Sub("EDID", Zs("SynthCell")) + Sub("DATA", Bytes("\x01\x00", 2));
    std::error_code ec;
    fs::create_directories(data, ec);
    Check(!AtomicWriteFile(data / L"Fallout4.esm", std::string_view(Plugin(1, nullptr, swaps + stat + InteriorCell(kCell, cell, ref)))), "synthetic master written");
    Check(!AtomicWriteFile(data / L"Light.esp", std::string_view(Plugin(0, "Fallout4.esm", InteriorCell(kCell, copy, {})))), "synthetic plugin written");
    return {{"Fallout4.esm", data / L"Fallout4.esm"}, {"Light.esp", data / L"Light.esp"}};
}
}  // namespace synth

// The Creation Kit's workshop rule (umbra WorkshopRule.h) on synthetic plugins: a master with a precombined interior (a wall and a pillar,
// each in its own key), a workbench and a second wall far from it; Scrap.esp wipes the cell and adds a recipe for the wall. The wall
// near the workbench leaves the build (it keeps its own 3D, so the workshop can scrap it), its key goes with it, and the planner
// reshapes the cell. Area.esp then gives the workbench a build area that holds the first wall only.
void TestWorkshopRule(const fs::path& scratch) {
    using namespace synth;
    Remove(scratch);
    constexpr std::uint32_t kPillar = 0x1001, kBench = 0x1002, kWorkshopKw = 0x500, kPrimitiveKw = 0x501;
    constexpr std::uint32_t kWall = kRef, kPillarRef = 0x3001, kBenchRef = 0x3002, kFarWall = 0x3003, kKey2 = 0x0ABCDEF4, kEmptyKey = 0x0ABCDEF8;
    const auto refAt = [](std::uint32_t fid, std::uint32_t base, float x, const Bytes& extra = {}) {
        const float data[6] = {x, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
        return Rec("REFR", 0, fid, Sub("NAME", Raw(base)) + extra + Sub("DATA", Bytes(reinterpret_cast<const char*>(data), sizeof data)));
    };
    const Bytes keywords = Top("KYWD", Rec("KYWD", 0, kWorkshopKw, Sub("EDID", Zs("WorkshopKeyword"))) +
                                           Rec("KYWD", 0, kPrimitiveKw, Sub("EDID", Zs("WorkshopLinkedPrimitive"))));
    const Bytes stats = Top("STAT", Rec("STAT", 0, kBase, Sub("EDID", Zs("Wall")) + Sub("MODL", Zs("Set\\Wall.nif"))) +
                                        Rec("STAT", 0, kPillar, Sub("EDID", Zs("Pillar")) + Sub("MODL", Zs("Set\\Pillar.nif"))));
    const Bytes furn = Top("FURN", Rec("FURN", 0, kBench, Sub("EDID", Zs("WorkshopWorkbench")) + Sub("MODL", Zs("Set\\Bench.nif")) + Sub("KWDA", Raw(kWorkshopKw))));
    // Three keys, the third with no ref in the build (as vanilla 000083B1 has one): a keep must keep it, the workshop rule drops only the wall's.
    const Bytes xcri = Raw(std::uint32_t{3}) + Raw(std::uint32_t{4}) + Raw(kKey) + Raw(kKey2) + Raw(kEmptyKey) + Raw(kWall) + Raw(kKey) + Raw(kPillarRef) + Raw(kKey2);
    const Bytes cell = Sub("EDID", Zs("SynthCell")) + Sub("DATA", Bytes("\x01\x00", 2)) + Sub("XCRI", xcri) + Sub("PCMB", Raw(std::uint16_t{100}) + Raw(std::uint16_t{0})) +
                       Sub("VISI", Raw(std::uint16_t{100}) + Raw(std::uint16_t{0}));
    const Bytes refs = refAt(kWall, kBase, 0.0f) + refAt(kPillarRef, kPillar, 100.0f) + refAt(kBenchRef, kBench, 200.0f) + refAt(kFarWall, kBase, 9000.0f);
    const Bytes copy = Sub("EDID", Zs("SynthCell")) + Sub("DATA", Bytes("\x01\x00", 2));
    const Bytes recipe = Top("COBJ", Rec("COBJ", 0, 0x01000800, Sub("EDID", Zs("ScrapWall")) + Sub("CNAM", Raw(kBase))));
    // A box of half size 50 around the first wall, linked to the workbench; a third wall 1000 units away, inside 5000 but outside the box.
    const float half[8] = {50.0f, 50.0f, 50.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    const Bytes prm = Sub("XPRM", Bytes(reinterpret_cast<const char*>(half), sizeof half) + Raw(std::uint32_t{1})) + Sub("XLKR", Raw(kPrimitiveKw) + Raw(kBenchRef));
    const Bytes area = InteriorCell(kCell, copy, refAt(0x02000801, kPillar, 0.0f, prm) + refAt(0x02000802, kBase, 1000.0f));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    Check(!AtomicWriteFile(scratch / L"Fallout4.esm", std::string_view(Plugin(1, nullptr, keywords + stats + furn + InteriorCell(kCell, cell, refs)))), "workshop rule: master written");
    Check(!AtomicWriteFile(scratch / L"Scrap.esp", std::string_view(Plugin(0, "Fallout4.esm", recipe + InteriorCell(kCell, copy, {})))), "workshop rule: Scrap.esp written");
    // Area.esp has two masters, so its own refs carry index 2.
    const Bytes areaHeader = Sub("HEDR", Raw(1.0f) + Raw(std::int32_t{10}) + Raw(std::uint32_t{0x800})) + Sub("MAST", Zs("Fallout4.esm")) + Sub("DATA", Raw(std::uint64_t{0})) +
                             Sub("MAST", Zs("Scrap.esp")) + Sub("DATA", Raw(std::uint64_t{0}));
    Check(!AtomicWriteFile(scratch / L"Area.esp", std::string_view(Rec("TES4", 0, 0, areaHeader) + area)), "workshop rule: Area.esp written");

    struct Models final : scan::ModelSource {
        scan::ModelInfo info;
        const scan::ModelInfo& Get(const std::string&) override { return info; }
    } models;
    models.info.ok = models.info.drawable = true;  // every model draws, so the workshop rule is what refuses
    const auto load = [&](std::vector<scan::PluginEntry> order, scan::ScanResult& scanned) -> std::unique_ptr<scan::World> {
        scan::ScanRequest request;
        request.plugins = std::move(order);
        scanned = scan::RunScan(request);
        Check(scanned.ok, "workshop rule: the order scans: " + scanned.error);
        std::string error;
        auto world = scan::LoadWorld(request, nullptr, &error);
        Check(world != nullptr, "workshop rule: the world loads: " + error);
        return world;
    };
    const auto findReport = [](const scan::ScanResult& s, std::uint32_t cell) -> const scan::CellReport* {
        for (const auto& c : s.cells)
            if (c.cell == cell) return &c;
        return nullptr;
    };

    scan::ScanResult scanned;
    const auto world = load({{"Fallout4.esm", scratch / L"Fallout4.esm"}, {"Scrap.esp", scratch / L"Scrap.esp"}}, scanned);
    if (!world) return;
    umbra::PluginExtras extras;
    std::string error;
    Check(extras.Read(*world, &error), "workshop rule: the recipes read: " + error);
    umbra::WorkshopRuleStats rule;
    const auto ruled = umbra::WorkshopRuleRefs(*world, extras, &rule);
    Check(ruled == std::vector<std::uint32_t>{kWall}, std::format("workshop rule: the wall within 5000 units of the workbench, not the far wall, the pillar or the bench ({} refs)", ruled.size()));
    Check(rule.craftable == 1 && rule.workshops == 1 && rule.buildAreas == 0 && rule.refs == 1, "workshop rule: its counts");
    const scan::CellReport* report = findReport(scanned, kCell);
    Check(report && report->cls == scan::CellClass::Wiped, "workshop rule: Scrap.esp wipes the cell");
    if (!report) return;
    const std::int32_t source = report->lostFile >= 0 ? report->lostFile : report->xcriFile;
    const auto drift = scan::CheckXcriDrift(*world, kCell, static_cast<scan::u32>(source), &ruled);
    Check(drift.found && drift.refs == 2 && drift.workshop == 1 && drift.changed == 0, "workshop rule: the drift counts the wall and nothing changed");
    PolicyOptions on;
    on.wiped = on.keepHooks = on.serveFiles = true;
    Check(ChooseRecipe(*report, RepairClass::Wiped, drift, on).recipe == Recipe::Reshape, "workshop rule: the wiped cell is a reshape, not a keep");
    Check(ChooseRecipe(*report, RepairClass::Wiped, scan::CheckXcriDrift(*world, kCell, static_cast<scan::u32>(source)), on).recipe == Recipe::Keep,
          "workshop rule: without it the same cell is a keep");

    scan::KeyModel keyModel(*world, models);
    keyModel.SetWorkshopRefs(ruled);
    const auto winner = [](const scan::World& w, std::uint32_t fid) -> const scan::RefRec& { return w.refs[static_cast<std::size_t>(w.WinnerOf(fid))]; };
    Check(keyModel.Check(winner(*world, kWall)) == scan::Eligibility::WorkshopRecipe && keyModel.Check(winner(*world, kFarWall)) != scan::Eligibility::WorkshopRecipe,
          "workshop rule: the key model refuses the near wall only");
    scan::PlannedCell info;
    const std::string json = scan::PlanCellJson(*world, report, kCell, keyModel, scan::PlanPolicy{}, info);
    Check(!json.empty() && info.refs == 1 && info.keys == 2 && info.workshopRefs == 1 && info.emptyKeys == 1,
          std::format("workshop rule: the plan keeps the pillar, its key and the build's empty key ({} refs, {} keys, {} workshop, {} empty) {}", info.refs, info.keys,
                      info.workshopRefs, info.emptyKeys, info.refused));
    Check(json.find("\"ref\":\"00003001\"") != std::string::npos && json.find("\"ref\":\"00003000\"") == std::string::npos && json.find("0ABCDEF0") == std::string::npos,
          "workshop rule: neither the wall nor its key is in the plan");
    Check(json.find("0ABCDEF8") != std::string::npos, "workshop rule: the key the build had empty stays in the plan");
    scan::KeyModel plain(*world, models);
    scan::PlannedCell all;
    const std::string plainJson = scan::PlanCellJson(*world, report, kCell, plain, scan::PlanPolicy{}, all);
    Check(!plainJson.empty() && all.refs == 2 && all.keys == 3 && all.workshopRefs == 0 && all.emptyKeys == 0,
          std::format("workshop rule: without it the plan is the build as it was, its empty key included, so a keep is not refused ({} keys, {} empty)", all.keys,
                      all.emptyKeys));

    // With a build area the workbench's reach is the box: the first wall is in it, the wall 1000 units away is not.
    scan::ScanResult scannedArea;
    const auto areaWorld = load({{"Fallout4.esm", scratch / L"Fallout4.esm"}, {"Scrap.esp", scratch / L"Scrap.esp"}, {"Area.esp", scratch / L"Area.esp"}}, scannedArea);
    if (!areaWorld) return;
    umbra::PluginExtras areaExtras;
    Check(areaExtras.Read(*areaWorld, &error), "workshop rule: the recipes read with Area.esp: " + error);
    umbra::WorkshopRuleStats areaRule;
    const auto inArea = umbra::WorkshopRuleRefs(*areaWorld, areaExtras, &areaRule);
    Check(areaRule.buildAreas == 1 && inArea == std::vector<std::uint32_t>{kWall},
          std::format("workshop rule: with a build area only the wall inside it ({} areas, {} refs)", areaRule.buildAreas, inArea.size()));
    Remove(scratch);
}

// A run stopped right after it published its rows (the game quit while the previs baked) still leaves a session whose rows the next
// start serves before the data load; the next worker plans again (the run did not finish), and the one after takes its session.
void TestEarlySave(const fs::path& scratch) {
    Remove(scratch);
    const auto plugins = synth::WipedCellOrder(scratch / L"data");
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.dataRoot = scratch / L"data";
    options.pluginsTxt = scratch / L"plugins.txt";
    options.policy.wiped = options.policy.keepHooks = true;
    Check(!AtomicWriteFile(options.pluginsTxt, std::string_view("*Light.esp\n")), "plugins.txt for the early save");
    {
        Pipeline* running = nullptr;
        auto stopping = options;
        stopping.testAfterProgressSave = [&running] {
            if (running) running->Stop();
        };
        FakeHost host;
        Pipeline pipeline(host, stopping);
        running = &pipeline;
        Request request;
        request.plugins = plugins;
        pipeline.Start(std::move(request));
        Check(WaitFinished(pipeline), "the stopped run ends");
        const auto& r = pipeline.Report();
        Check(r.sessionSaves == 1, std::format("the session was saved once, when the rows were published ({}): {}", r.sessionSaves, r.error));
        const auto table = host.Latest();
        const auto* row = table ? table->Find(synth::kCell) : nullptr;
        Check(row && !row->BakedArt(), "the wiped cell's keep row was published");
        Check(row && row->refs.size() == 1 && row->refs[0].swapKnown && row->refs[0].materialSwap == 0 && row->refs[0].own3dInGame,
              "its ref: no swap, known; a wiped cell's ref draws its own 3D without us");
    }
    const auto early = LoadEarlyPlans(options);
    Check(early.why.empty() && early.plans.size() == 1 && early.plans.front().cell == synth::kCell && early.plans.front().keys.size() == 1,
          std::string("the next start serves the keep row before the data load, though the run never finished: ") + early.why);
    CachePaths paths;
    paths.root = options.cacheRoot;
    Session saved;
    std::string why;
    Check(LoadSession(paths.SessionFile(early.sessionKey), saved, &why) && !saved.complete && saved.servable, "the file says servable, not complete: " + why);
    const auto runOnce = [&] {
        FakeHost host;
        Pipeline pipeline(host, options);
        Request request;
        request.plugins = plugins;
        pipeline.Start(std::move(request));
        Check(WaitFinished(pipeline), "early save: a launch finishes");
        return pipeline.Report();
    };
    const auto next = runOnce();
    Check(next.ok && !next.sessionHit && next.sessionMissReason.find("did not finish") != std::string::npos && next.cellsKept == 1,
          std::string("the next worker plans again and keeps the row: ") + next.sessionMissReason);
    const auto after = runOnce();
    Check(after.ok && after.sessionHit, std::string("the launch after takes the finished session: ") + after.sessionMissReason);
    Remove(scratch);
}

// Parity B: a wiped cell whose combined ref has a material swap. The keep row carries the swap the build used, as known, and marks
// the ref as one that would draw its own 3D without us (the engine wipes the cell); a swap the plugins do not hold refuses the row.
void TestSwapRows(const fs::path& scratch) {
    for (const std::uint32_t xmsp : {0x900u, 0x950u}) {
        Remove(scratch);
        const auto plugins = synth::WipedCellOrder(scratch / L"data", xmsp);
        Options options;
        options.cacheRoot = scratch / L"cache";
        options.dataRoot = scratch / L"data";
        options.pluginsTxt = scratch / L"plugins.txt";
        options.policy.wiped = options.policy.keepHooks = true;
        Check(!AtomicWriteFile(options.pluginsTxt, std::string_view("*Light.esp\n")), "plugins.txt for the swap rows");
        FakeHost host;
        Pipeline pipeline(host, options);
        Request request;
        request.plugins = plugins;
        pipeline.Start(std::move(request));
        Check(WaitFinished(pipeline), "swap rows: the run finishes");
        const auto& r = pipeline.Report();
        const auto table = host.Latest();
        const auto* row = table ? table->Find(synth::kCell) : nullptr;
        if (xmsp == 0x900) {
            Check(row && row->refs.size() == 1 && row->refs[0].materialSwap == 0x900 && row->refs[0].swapKnown && row->refs[0].own3dInGame,
                  "swap rows: the keep row's ref carries the build's swap, known, and draws its own 3D without us");
        } else {
            const bool refused = std::any_of(r.cells.begin(), r.cells.end(), [](const CellOutcome& c) {
                return c.cell == synth::kCell && c.state == pipeline::CellState::Refused && c.reason.find("material swap 00000950") != std::string::npos;
            });
            Check(!row && refused, "swap rows: a swap the plugins do not hold refuses the cell, with the reason");
        }
    }
    Remove(scratch);
}

// A settlement row and its tome in the session: they round trip with the first key of the row's own, and the next start serves both
// before the data load.
void TestSettlementSession(const fs::path& scratch) {
    Remove(scratch);
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.pluginsTxt = scratch / L"plugins.txt";
    options.policy.serveFiles = options.policy.tomes = true;
    options.previs = true;
    options.settlements = true;
    CachePaths paths;
    paths.root = options.cacheRoot;
    std::error_code ec;
    fs::create_directories(paths.Work(), ec);
    Check(!AtomicWriteFile(options.pluginsTxt, std::string_view("*Mod.esp\n")), "plugins.txt for the settlement session");
    const auto entry = MakeEntry(paths, "00aaaa-0123456789abcdef", "PLANSETTLE", EmptyNif());
    Session session;
    session.key = "SETTLEKEY";
    session.scanKey = "SCAN";
    session.complete = session.servable = true;
    session.loadOrderStamp = LoadOrderStamp(options.pluginsTxt, options.cccFile);
    SessionRow row;
    row.plan.cell = 0xAAAA;
    row.plan.cls = inject::CellClass::Intact;
    row.plan.keys = {0x11, 0x22, 0x33};
    row.plan.addedFrom = 2;
    row.plan.gridKnown = true;  // Sanctuary's place: the engine's index preloads are matched by it (d4-settle-diag)
    row.plan.worldId = 0x3C;
    row.plan.gridX = -20;
    row.plan.gridY = 21;
    inject::PlanRef built;
    built.form = 0xFF000800;
    built.key = 0x33;
    built.keep3d = built.hasPlacement = true;
    row.plan.refs.push_back(built);
    row.plan.folder = entry.folder;
    row.plan.files.push_back({"0000aaaa_00000033_oc.nif", 0x33, false, entry.files.front().size, "0000_oc.nif"});
    row.repair = RepairClass::Settlement;
    row.recipe = Recipe::Added;
    row.planKey = "PLANSETTLE";
    session.rows.push_back(row);
    inject::VisPlan tome;
    tome.root = 0xAAAA;
    tome.plugin = "Fallout4.esm";
    tome.folder = "0000aaaa-0011223344556677";
    tome.disk = "0000aaaa.uvd";
    tome.cells = {0xAAAA};
    const std::vector<std::uint8_t> tomeBytes{'U', 'M', 'B', 'R', 'A', 9};
    tome.size = tomeBytes.size();
    tome.crc = Crc32(std::as_bytes(std::span(tomeBytes.data(), tomeBytes.size())));
    Check(!WriteTome(paths, tome, tomeBytes), "the settlement's tome written");
    session.tomes.push_back(tome);
    Check(!SaveSession(paths, session), "a session with a settlement row");
    Check(!AtomicWriteFile(paths.Last(), std::string_view(LastSessionText(session.key, options))), "its last-session file");
    Session loaded;
    std::string why;
    Check(LoadSession(paths.SessionFile("SETTLEKEY"), loaded, &why) && loaded.rows.size() == 1 && loaded.rows.front().plan.addedFrom == 2 &&
              loaded.rows.front().repair == RepairClass::Settlement && loaded.servable,
          "a settlement row round trips with the first key of its own");
    Check(loaded.rows.size() == 1 && loaded.rows.front().plan.gridKnown && loaded.rows.front().plan.worldId == 0x3C && loaded.rows.front().plan.gridX == -20 &&
              loaded.rows.front().plan.gridY == 21,
          "a settlement row round trips with its place (worldspace and a negative grid x)");
    const auto early = LoadEarlyPlans(options);
    Check(early.plans.size() == 1 && early.plans.front().addedFrom == 2 && early.plans.front().refs.size() == 1 && early.tomes.size() == 1 && early.tomes.front().root == 0xAAAA,
          std::string("the next start serves the settlement row and its tome before the data load: ") + early.why);
    auto off = options;
    off.settlements = false;
    const auto earlyOff = LoadEarlyPlans(off);
    Check(earlyOff.plans.empty() && earlyOff.sessionKey == "SETTLEKEY", std::string("with settlement merging off the same session serves no settlement row: ") + earlyOff.why);
    Remove(scratch);
}

// ---- scaled collision, every launch (iScaledCollision=1) ---------------------------------------------------------------------------
// The synthetic order's session with a row of our own whose entry holds unscaled copies (no NIF is baked: the session's check is what
// reads the entry): the launch asks the engine for them at the main menu from the requests on record, keeps what is not answered for
// the next launch, stores what is, and the launch after a shape lands misses the session once. iBakeMode=1 keeps serving and leaves the
// rebake to the tool; a cell from before requests were kept rebakes once; iScaledCollision=0 asks nothing.
void TestScaledFlow(const fs::path& scratch) {
    Remove(scratch);
    const auto plugins = synth::WipedCellOrder(scratch / L"data");
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.dataRoot = scratch / L"data";
    options.pluginsTxt = scratch / L"plugins.txt";
    options.policy.wiped = options.policy.keepHooks = true;
    options.scaled = ScaledMode::Produce;
    CachePaths paths;
    paths.root = options.cacheRoot;
    std::error_code ec;
    std::string why;
    // One launch. `pump`: answer while the worker runs; `late`: answer once the main run is over (the player came back to the menu).
    const auto launch = [&](const Options& o, FakeHost& host, bool pump, bool failFirst = false, bool late = false) {
        Stats().ResetForTest();
        Pipeline pipeline(host, o);
        Request request;
        request.plugins = plugins;
        pipeline.Start(std::move(request));
        Check(WaitFinished(pipeline, pump ? &host : nullptr, failFirst), "scaled flow: a launch finishes");
        auto report = pipeline.Report();
        if (late) {
            host.PumpScaled(false);
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (Stats().Get(Counter::ScaledProduced) < report.scaledLeft && std::chrono::steady_clock::now() < end) Sleep(20);
        }
        return report;
    };
    const auto bins = [&] {
        std::uint32_t n = 0;
        for (fs::directory_iterator it(paths.Scaled(), ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == L".bin") ++n;
        return n;
    };
    const std::string k1 = "0A000001_1_3F000000", k2 = "0A000002_1_40000000", k3 = "0A000003_1_3FC00000";
    // The session as the last launch saved it, with our row: the entry and its unscaled keys.
    std::uint32_t crafted = 0;
    const auto craft = [&](const std::string& sessionKey, const std::vector<std::string>& keys) {
        const auto folder = std::format("002001-01234567890abc{:02x}", ++crafted);
        auto entry = MakeEntry(paths, folder, std::format("PLANSCALED{}", crafted), EmptyNif());
        for (const auto& k : keys) entry.scaled.push_back({k, false, 0});
        Check(!AtomicWriteFile(paths.EntryFolder(folder) / Wide(kEntryMarker), std::string_view(EntryToJson(entry))), "scaled flow: the entry with its unscaled keys");
        Session session;
        Check(LoadSession(paths.SessionFile(sessionKey), session, &why), std::string("scaled flow: the session reads: ") + why);
        std::erase_if(session.rows, [](const SessionRow& r) { return r.plan.cell == 0x2001; });
        SessionRow row;
        row.plan.cell = 0x2001;
        row.plan.cls = inject::CellClass::Wiped;
        row.plan.folder = folder;
        row.repair = RepairClass::Listed;
        row.recipe = Recipe::Restore;
        session.rows.push_back(row);
        Check(!SaveSession(paths, session), "scaled flow: the session with our row");
    };
    const auto want = [&](const std::string& key) { Check(!WriteScaledWant(paths, ScaledWant{key, 0.5f, 1.0f, TinyPackfile()}), "scaled flow: a request on record"); };

    // The first launch (the offline tool, or a game that cannot make shapes): the session is saved.
    FakeHost tool;
    const auto first = launch(options, tool, false);
    Check(first.ok && !first.sessionHit, "scaled flow: the first launch plans and saves the session");
    craft(first.sessionKey, {k1, k2});
    want(k1);
    want(k2);

    // The player is in the game before anything was answered (the menu is left): asked, nothing made, both wait for the next launch.
    FakeHost inGame;
    inGame.canProduce = true;
    inGame.served = false;
    const auto gone = launch(options, inGame, false);
    Check(gone.sessionHit && gone.scaledWanted == 2 && gone.scaledRequested == 2 && gone.scaledProduced == 0 && gone.scaledLeft == 2 && inGame.requested == 2,
          std::format("scaled flow: a session hit asks for its cells' shapes; left the menu: none made, two left ({} wanted, {} asked, {} left)", gone.scaledWanted,
                      gone.scaledRequested, gone.scaledLeft));
    Check(ScaledStateOf(paths, k1) == ScaledState::Wanted && ScaledStateOf(paths, k2) == ScaledState::Wanted && bins() == 0, "scaled flow: their requests stay on record");
    Check(Stats().Get(Counter::ScaledWanted) == 2 && Stats().Get(Counter::ScaledRequested) == 2 && Stats().Get(Counter::ScaledProduced) == 0, "scaled flow: and the counters say so");

    // The engine path is not there for them (a fault earlier this session): a retry, not a refusal.
    FakeHost faulted;
    faulted.canProduce = true;
    faulted.retryAnswers = true;
    const auto retried = launch(options, faulted, true);
    Check(retried.sessionHit && retried.scaledRequested == 2 && retried.scaledProduced == 0 && retried.scaledRefused == 0 && retried.scaledLeft == 2 &&
              ScaledStateOf(paths, k1) == ScaledState::Wanted && ScaledStateOf(paths, k2) == ScaledState::Wanted,
          "scaled flow: answers without the engine path keep their requests for the next launch");

    // Answered after the main run (the player went back to the main menu): stored all the same, counted by the counters only.
    FakeHost back;
    back.canProduce = true;
    back.served = false;
    const auto later = launch(options, back, false, false, true);
    Check(later.sessionHit && later.scaledLeft == 2 && later.scaledProduced == 0 && Stats().Get(Counter::ScaledProduced) == 2 && bins() == 2 &&
              ScaledStateOf(paths, k1) == ScaledState::Have && ScaledStateOf(paths, k2) == ScaledState::Have,
          std::format("scaled flow: answers after the main run are stored ({} files, {} made by the counters)", bins(), Stats().Get(Counter::ScaledProduced)));

    // The next launch: the shapes landed, so the session misses once for the cells that use them.
    FakeHost menu;
    menu.canProduce = true;
    const auto landed = launch(options, menu, true);
    Check(!landed.sessionHit && landed.sessionMissReason.find("scaled") != std::string::npos,
          std::string("scaled flow: shapes that landed make the session miss, to rebake their cells: ") + landed.sessionMissReason);
    const auto quiet = launch(options, menu, true);
    Check(quiet.sessionHit && quiet.scaledRequested == 0 && quiet.cellsBaked == 0, "scaled flow: then a launch is quiet again, nothing asked");

    // At the main menu: asked and made in the same launch; the engine refuses one, which is never asked again.
    for (const auto& k : {k1, k2}) {
        fs::remove(paths.Scaled() / Wide(k + ".bin"), ec);
        want(k);
    }
    craft(quiet.sessionKey, {k1, k2});
    const auto made = launch(options, menu, true, true);
    Check(made.sessionHit && made.scaledRequested == 2 && made.scaledProduced == 1 && made.scaledRefused == 1 && made.scaledLeft == 0,
          std::format("scaled flow: at the menu one is made and one refused ({} made, {} refused)", made.scaledProduced, made.scaledRefused));
    Check(ScaledStateOf(paths, k1) == ScaledState::Refused && ScaledStateOf(paths, k2) == ScaledState::Have && Stats().Get(Counter::ScaledRefused) == 1,
          "scaled flow: the refusal is on record");

    // iBakeMode=1: the game keeps serving the tool's session though a shape landed, and asks for nothing more; the refused one stays.
    auto offline = options;
    offline.offlineOnly = true;
    const auto served = launch(offline, menu, true);
    Check(served.sessionHit && !served.offlineMiss && served.scaledRequested == 0 && served.scaledWaitingRebake == 1 && served.scaledRefused == 1,
          std::string("scaled flow: iBakeMode=1 serves on and leaves the rebake to the tool: ") + served.sessionMissReason);
    // The tool's next run sees the shape and rebakes.
    const auto toolAgain = launch(options, tool, false);
    Check(!toolAgain.sessionHit && toolAgain.sessionMissReason.find("scaled") != std::string::npos, "scaled flow: the tool's next run misses for the shape that landed");

    // A cell baked before requests were kept: rebaked once (not by the iBakeMode=1 game, which cannot).
    craft(toolAgain.sessionKey, {k3});
    const auto offlineLegacy = launch(offline, menu, true);
    Check(offlineLegacy.sessionHit && offlineLegacy.scaledNoRequest == 1 && offlineLegacy.scaledRequested == 0,
          "scaled flow: iBakeMode=1 serves a cell with no request on record and says so");
    const auto legacy = launch(options, menu, true);
    Check(!legacy.sessionHit && legacy.sessionMissReason.find("no request on record") != std::string::npos,
          std::string("scaled flow: the game rebakes a cell with no request on record, once: ") + legacy.sessionMissReason);

    // An unreadable request goes, so its cell records it again.
    const auto again = launch(options, menu, true);
    craft(again.sessionKey, {k3});
    want(k3);
    Check(!AtomicWriteFile(paths.ScaledWanted() / Wide(k3 + ".req"), std::string_view("damaged")), "scaled flow: a damaged request");
    const auto damaged = launch(options, menu, true);
    Check(damaged.sessionHit && damaged.scaledNoRequest == 1 && damaged.scaledRequested == 0 && ScaledStateOf(paths, k3) == ScaledState::Unknown,
          "scaled flow: a damaged request is dropped, not asked");

    // iScaledCollision=0: nothing asked, no request kept, and no cell rebaked for one.
    auto off = options;
    off.scaled = ScaledMode::Unscaled;
    off.cacheRoot = scratch / L"cache-off";
    paths.root = off.cacheRoot;
    const auto offFirst = launch(off, tool, false);
    craft(offFirst.sessionKey, {k3});
    FakeHost offHost;
    offHost.canProduce = true;
    const auto offHit = launch(off, offHost, true);
    Check(offHit.sessionHit && offHit.scaledRequested == 0 && offHit.scaledWanted == 0 && offHost.requested == 0 && !fs::exists(paths.ScaledWanted(), ec),
          "scaled flow: iScaledCollision=0 asks nothing and keeps no request");
    Remove(scratch);
}

// ---- the whole pipeline on real data ----------------------------------------------------------------------------------------------
// What the injection reads, as an attached cell with this plan's data and art would answer.
class FakeEngine final : public inject::IEngine {
public:
    const inject::CellPlan* plan{nullptr};
    bool hasExtra{true};
    bool ReadCell(std::uint32_t, inject::CellFacts& out) noexcept override {
        out = {};
        out.exists = out.hasLoadedData = out.attached = true;
        out.hasExtra = hasExtra;
        out.artRequested = out.artAttached = true;
        out.artNodes = static_cast<std::uint32_t>(plan->keys.size()) + 1;
        out.mapCount = static_cast<std::uint32_t>(plan->refs.size());
        return true;
    }
    bool ReadRef(std::uint32_t form, std::uint32_t, inject::RefFacts& out) noexcept override {
        out = {};
        for (const auto& ref : plan->refs) {
            if (ref.form != form) continue;
            out.exists = out.inCell = true;
            std::memcpy(out.position, ref.position, sizeof(out.position));
            std::memcpy(out.rotation, ref.rotation, sizeof(out.rotation));
            out.swapRead = true;  // the engine made the swap extra from the plugin's XMSP
            out.materialSwap = ref.materialSwap;
        }
        return true;
    }
    bool ReadKeys(std::uint32_t, std::vector<std::uint32_t>& out) noexcept override {
        try {
            out = plan->keys;
        } catch (...) {
            return false;
        }
        return true;
    }
    bool ReadLoadedKeys(std::uint32_t, std::vector<std::uint32_t>& out) noexcept override {
        out.clear();
        return false;
    }
    bool HasChangedCombinedRef(std::uint32_t) noexcept override { return false; }
    bool CreateCombinedExtra(std::uint32_t, std::span<const std::uint32_t>, std::span<const inject::PlanRef>) noexcept override { return false; }
    bool QueueArt(std::uint32_t) noexcept override { return false; }
    bool UnloadLooseRef(std::uint32_t) noexcept override { return false; }
    bool DropCell(std::uint32_t, inject::DropOutcome&) noexcept override { return false; }
    bool WriteVisCalcDate(std::uint32_t, std::uint16_t) noexcept override { return true; }
    bool CollectDrawnShapes(std::uint32_t, std::vector<inject::DrawnShape>& out) noexcept override {
        out.clear();
        return true;
    }
    FlagRegistry* Flags() noexcept override { return nullptr; }
};

inject::CellState DriveInjector(std::shared_ptr<const inject::PlanTable> table, std::uint32_t cell) {
    FakeEngine engine;
    engine.plan = table->Find(cell);
    if (!engine.plan) return inject::CellState::Idle;
    inject::InjectOptions options;
    std::deque<std::pair<std::uint32_t, std::uint64_t>> work;
    inject::Injector injector(engine, options, [&](std::uint32_t c, std::uint64_t t) { work.emplace_back(c, t); });
    injector.SetPlans(table);
    injector.OnCellEvent(EventKind::CellPostAttach, cell);
    for (int frame = 0; frame < 1000 && injector.StateOf(cell) != inject::CellState::Active && injector.StateOf(cell) != inject::CellState::Refused; ++frame) {
        injector.OnFrame();
        while (!work.empty()) {
            const auto [c, t] = work.front();
            work.pop_front();
            injector.Step(c, t);
        }
    }
    return injector.StateOf(cell);
}

// The start after a launch that baked settlements (g1-launch2-r, g2-launch3: heap corruption at start): three settlement rows (the
// engine's keys first, then keys of the row's own that hold only keep3d, own-3D player-built objects and are the only ones with files)
// and two tomes, one of them named after a cell that has no row. LoadEarlyPlans serves them, the table is built as
// pipeline_host::EarlyPlans builds it, InstallHooks' copy without tomes as features::InstallHooks builds it, and the injector takes
// the table as features::Configure hands it over. The tome ids themselves (engine code) wait for kGameDataReady (ReadyVisIds).
void TestEarlySettlementTable(const fs::path& scratch) {
    Remove(scratch);
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.pluginsTxt = scratch / L"plugins.txt";
    options.policy.keepHooks = options.policy.serveFiles = options.policy.twoTier = options.policy.tomes = true;
    options.previs = options.settlements = true;
    CachePaths paths;
    paths.root = options.cacheRoot;
    std::error_code ec;
    fs::create_directories(paths.Work(), ec);
    Check(!AtomicWriteFile(options.pluginsTxt, std::string_view("*Mod.esp\n")), "early settlement table: plugins.txt");
    Session session;
    session.key = "SETTLEEARLY";
    session.scanKey = "SCAN";
    session.complete = session.servable = true;
    session.loadOrderStamp = LoadOrderStamp(options.pluginsTxt, options.cccFile);
    const std::vector<std::uint32_t> engineKeys{0x01B8656E, 0x0A82376A, 0x135B94FB};
    const std::vector<std::uint32_t> addedKeys{0x0971F8CA, 0x0BA1D60A};
    const std::string nif = EmptyNif();
    const std::uint32_t cells[] = {0xDD60, 0xDD61, 0xDD5F};
    for (std::size_t c = 0; c < std::size(cells); ++c) {
        const auto cell = cells[c];
        SessionRow row;
        row.plan.cell = cell;
        row.plan.cls = inject::CellClass::Intact;
        row.plan.keys = engineKeys;
        row.plan.keys.insert(row.plan.keys.end(), addedKeys.begin(), addedKeys.end());
        row.plan.addedFrom = static_cast<std::uint32_t>(engineKeys.size());
        row.plan.folder = std::format("{:06x}-0123456789abcd{:02x}", cell, c);
        row.planKey = std::format("PLANEARLY{}", c);
        row.repair = RepairClass::Settlement;
        row.recipe = Recipe::Added;
        row.reason = "player-built objects in new keys beside keys of the engine's own";
        Entry entry;
        entry.planKey = row.planKey;
        entry.folder = row.plan.folder;
        for (std::size_t k = 0; k < addedKeys.size(); ++k) {
            const auto disk = std::format("{:04}_oc.nif", k);
            EntryFile file;
            file.disk = disk;
            file.keyIndex = static_cast<std::uint32_t>(engineKeys.size() + k);
            file.size = nif.size();
            file.crc = Crc32(std::as_bytes(std::span(nif.data(), nif.size())));
            entry.files.push_back(file);
            fs::create_directories(paths.EntryFolder(entry.folder), ec);
            Check(!AtomicWriteFile(paths.EntryFolder(entry.folder) / Wide(disk), std::string_view(nif)), "early settlement table: entry file");
            row.plan.files.push_back({std::format("{:08x}_{:08x}_oc.nif", cell, addedKeys[k]), addedKeys[k], false, nif.size(), disk});
            for (std::uint32_t i = 0; i < 3; ++i) {
                inject::PlanRef built;
                built.form = 0xFF000800u + static_cast<std::uint32_t>(c * 16 + k * 4 + i);
                built.key = addedKeys[k];
                built.keep3d = built.hasPlacement = built.swapKnown = built.own3dInGame = true;
                built.position[0] = static_cast<float>(i) * 64.0f;
                row.plan.refs.push_back(built);
            }
        }
        Check(!AtomicWriteFile(paths.EntryFolder(entry.folder) / Wide(kEntryMarker), std::string_view(EntryToJson(entry))), "early settlement table: entry marker");
        Check(!WriteIndexRow(paths, entry), "early settlement table: index row");
        session.rows.push_back(std::move(row));
    }
    // DD60 and DD61 in the block named after DD61; DD5F in the one named after DD5E, which has no row.
    const std::pair<std::uint32_t, std::vector<std::uint32_t>> blocks[] = {{0xDD61, {0xDD83, 0xDD62, 0xDD41, 0xDD82, 0xDD61, 0xDD40, 0xDD81, 0xDD60, 0xDD3F}},
                                                                           {0xDD5E, {0xDD80, 0xDD5F, 0xDD3E, 0xDD7F, 0xDD5E, 0xDD3D, 0xDD7E, 0xDD5D, 0xDD3C}}};
    for (const auto& [root, covered] : blocks) {
        inject::VisPlan tome;
        tome.root = root;
        tome.plugin = "Fallout4.esm";
        tome.folder = std::format("{:08x}-00112233445566{:02x}", root, root & 0xFF);
        tome.disk = std::format("{:08x}.uvd", root);
        tome.cells = covered;
        const std::vector<std::uint8_t> bytes(4096, static_cast<std::uint8_t>(root));
        tome.size = bytes.size();
        tome.crc = Crc32(std::as_bytes(std::span(bytes.data(), bytes.size())));
        Check(!WriteTome(paths, tome, bytes), "early settlement table: a tome written");
        session.tomes.push_back(tome);
    }
    Check(!SaveSession(paths, session), "early settlement table: the session saved");
    Check(!AtomicWriteFile(paths.Last(), std::string_view(LastSessionText(session.key, options))), "early settlement table: its last-session file");

    auto early = LoadEarlyPlans(options);
    Check(early.sessionKey == "SETTLEEARLY" && early.plans.size() == 3 && early.tomes.size() == 2,
          std::format("early settlement table: the next start serves 3 rows and 2 tomes ({} and {}): {}", early.plans.size(), early.tomes.size(), early.why));
    if (early.plans.size() != 3 || early.tomes.size() != 2) {
        Remove(scratch);
        return;
    }
    const auto table = std::make_shared<const inject::PlanTable>(std::move(early.plans), std::move(early.tomes));
    for (const auto cell : cells) {
        const auto* row = table->Find(cell);
        Check(row && row->addedFrom == engineKeys.size() && row->keys.size() == engineKeys.size() + addedKeys.size() && row->refs.size() == 6 &&
                  std::all_of(row->refs.begin(), row->refs.end(), [](const inject::PlanRef& r) { return r.keep3d && r.own3dInGame; }),
              std::format("early settlement table: row {:08X} as saved (the engine's keys first, keep3d objects in the row's own keys)", cell));
        if (!row) continue;
        for (const auto& ref : row->refs) Check(table->IsPlanRef(ref.form), "early settlement table: the row's objects are plan refs");
        // Only the row's own keys are served from our folder; the engine's keys keep the engine's files.
        const char* added = table->Rewrite(std::format("PreCombined\\{:08X}_{:08X}_OC.NIF", cell, addedKeys.front()));
        Check(added && std::string_view(added) == std::format("PreCombined\\FObj\\{}\\0000_oc.nif", row->folder),
              std::format("early settlement table: {:08X}'s added key is served from its folder", cell));
        Check(!table->Rewrite(std::format("PreCombined\\{:08X}_{:08X}_OC.NIF", cell, engineKeys.front())), "early settlement table: an engine key stays the engine's");
    }
    Check(table->FindVis(0xDD60) && table->FindVis(0xDD60)->root == 0xDD61 && table->FindVis(0xDD5F) && table->FindVis(0xDD5F)->root == 0xDD5E,
          "early settlement table: each row's cell finds the tome of its block, also one named after a cell without a row");
    Check(table->RewriteVis("Data\\Vis\\Fallout4.esm\\0000DD5E.uvd") && table->RewriteVis("data/vis/fallout4.esm/0000dd61.uvd"),
          "early settlement table: both tomes are served by name");
    table->NoteKept(0xDD5F);
    Check(table->WasKept(0xDD5F) && !table->WasKept(0xDD60), "early settlement table: kept per row");
    table->ClearKept();
    // features::InstallHooks without both tome hooks: the same rows, no tome.
    const auto noTomes = std::make_shared<const inject::PlanTable>(std::vector<inject::CellPlan>(table->Plans().begin(), table->Plans().end()));
    Check(noTomes->Plans().size() == 3 && noTomes->VisPlans().empty() && !noTomes->FindVis(0xDD60) && noTomes->Find(0xDD61) &&
              noTomes->Find(0xDD61)->addedFrom == engineKeys.size(),
          "early settlement table: the copy without tomes keeps the rows");
    // The injector takes the table. Our tome is not in the engine here: the row's added art never draws beside the objects, and the
    // engine's precombines stay (refused, never a drop of a settlement row).
    for (const auto cell : cells) {
        Check(DriveInjector(table, cell) == inject::CellState::Refused, std::format("early settlement table: {:08X} without our tome served stays the engine's", cell));
        Check(DriveInjector(noTomes, cell) == inject::CellState::Refused, std::format("early settlement table: {:08X} in the copy without tomes too", cell));
    }
    Remove(scratch);
}

const CellOutcome* OutcomeOf(const RunReport& r, std::uint32_t cell) {
    for (const auto& c : r.cells)
        if (c.cell == cell) return &c;
    return nullptr;
}

void PrintRun(std::string_view title, const RunReport& r) {
    std::printf("-- %.*s: ok=%d hit=%d parsed=%u extracts=%u worldLoads=%u modelOpens=%u archiveOpens=%u | baked=%u reused=%u kept=%u refused=%u notSelected=%u | files=%llu %.1f MB | publishes=%u rows=%u | scaled hits=%u unscaled=%u | scan %.2f verify %.3f plan %.2f bake %.2f total %.2f s | peak WS %.0f MB%s%s\n",
                static_cast<int>(title.size()), title.data(), r.ok, r.sessionHit, r.pluginsParsed, r.pluginsFromCache, r.worldLoads, r.modelOpens, r.archiveOpens, r.cellsBaked, r.cellsReused, r.cellsKept,
                r.cellsRefused, r.cellsNotSelected, static_cast<unsigned long long>(r.filesWritten), static_cast<double>(r.bytesWritten) / 1048576.0, r.publishes, r.rowsPublished, r.scaledHits, r.scaledUnscaled,
                r.scanSeconds, r.verifySeconds, r.planSeconds, r.bakeSeconds, r.totalSeconds, static_cast<double>(r.peakWorkingSetBytes) / 1048576.0, r.sessionMissReason.empty() ? "" : " | miss: ", r.sessionMissReason.c_str());
    std::fflush(stdout);
}

void PrintCells(const RunReport& r) {
    for (const auto& c : r.cells) {
        static constexpr const char* kStates[] = {"refused", "kept", "baked", "reused"};
        std::printf("   %08X %-16.*s %-8.*s %-7s keys=%u refs=%u files=%u unscaled=%u  %s\n", c.cell, static_cast<int>(Name(c.repair).size()), Name(c.repair).data(), static_cast<int>(Name(c.recipe).size()),
                    Name(c.recipe).data(), kStates[static_cast<int>(c.state)], c.keys, c.refs, c.files, c.unscaled, c.reason.c_str());
    }
    std::fflush(stdout);
}

struct Snapshot {
    std::map<std::wstring, std::pair<std::uintmax_t, fs::file_time_type>> files;
};
Snapshot TakeSnapshot(const fs::path& folder) {
    Snapshot s;
    std::error_code e;
    for (fs::recursive_directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
        std::error_code e2;
        if (it->is_regular_file(e2)) s.files[fs::relative(it->path(), folder, e2).native()] = {it->file_size(e2), it->last_write_time(e2)};
    }
    return s;
}

struct RealRig {
    fs::path work;
    std::vector<scan::PluginEntry> plugins;
    Options base;
};

RunReport RunOnce(std::string_view title, const Options& options, const std::vector<scan::PluginEntry>& plugins, std::shared_ptr<const inject::PlanTable>* latest = nullptr, std::size_t* publishes = nullptr,
                  FakeHost* hostIn = nullptr, bool failFirst = false) {
    FakeHost own;
    FakeHost& host = hostIn ? *hostIn : own;
    Pipeline pipeline(host, options);
    Request request;
    request.plugins = plugins;
    const auto publishedBefore = host.Threads().size();
    pipeline.Start(std::move(request));
    Check(WaitFinished(pipeline, hostIn, failFirst), std::format("{}: the worker finished", title));
    const auto report = pipeline.Report();
    PrintRun(title, report);
    const auto threads = host.Threads();
    for (std::size_t i = publishedBefore; i < threads.size(); ++i) Check(threads[i] == report.workerThread, std::format("{}: published from the worker", title));
    if (latest) *latest = host.Latest();
    if (publishes) *publishes = host.Publishes();
    return report;
}

// --previs: the previs stage on real plugins and archives (read only). The listed cell is baked (bServeBakedFiles), its block or
// interior gets a tome of ours that the umbra reader takes back, and a second launch takes the session: no bake, the same tome.
void TestPrevisReal(const fs::path& work, const fs::path& listFile, std::uint32_t cell) {
    Remove(work);
    std::error_code ec;
    fs::create_directories(work, ec);
    Logger::Options logOptions;
    logOptions.countersInterval = std::chrono::seconds(0);
    Log().Open(work, L"pipeline-previs", "pipeline previs test", logOptions);
    std::vector<scan::PluginEntry> plugins;
    std::string error;
    Check(scan::ReadExplicitList(listFile, plugins, &error), std::string("the load order list reads: ") + error);
    if (plugins.empty()) return;
    Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("")), "plugins.txt stand-in");
    Options options;
    options.cacheRoot = work / L"cache";
    options.dataRoot = plugins.front().path.parent_path();
    options.pluginsTxt = work / L"plugins.txt";
    options.policy.listed = {cell};
    options.policy.keepHooks = options.policy.serveFiles = true;
    options.policy.tomes = true;
    options.previs = true;
    options.previsThreads = 4;
    std::shared_ptr<const inject::PlanTable> first, second;
    const auto r1 = RunOnce("previs: first launch", options, plugins, &first);
    std::printf("previs: %u wanted, %u baked, %u reused, %u refused in %.1f s\n", r1.tomesWanted, r1.tomesBaked, r1.tomesReused, r1.tomesRefused, r1.previsSeconds);
    Check(r1.ok, "previs: the first launch finishes");
    Check(r1.cellsBaked == 1, std::format("previs: the listed cell is baked ({} baked)", r1.cellsBaked));
    Check(r1.tomesWanted >= 1 && r1.tomesBaked == r1.tomesWanted, "previs: every wanted tome is baked");
    Check(first && !first->VisPlans().empty(), "previs: the published table holds the tome");
    if (!first || first->VisPlans().empty()) return;
    const auto& tome = first->VisPlans().front();
    Check(first->FindVis(cell) == &tome, "previs: the tome covers the listed cell");
    const auto enginePath = std::format("Data\\Vis\\{}\\{:08X}.uvd", tome.plugin, tome.root & 0x00FFFFFFu);
    const char* rewritten = first->RewriteVis(enginePath);
    Check(rewritten && std::string_view(rewritten) == inject::VisRewrittenPath(tome), std::format("previs: {} is rewritten", enginePath));
    CachePaths paths;
    paths.root = options.cacheRoot;
    std::string why;
    Check(VerifyTome(paths, tome, true, &why), std::format("previs: the tome verifies ({})", why));
    const auto bytes = ReadWholeFile(paths.TomeFolder(tome.folder) / Wide(tome.disk), 256u << 20);
    umbra::Tome parsed;
    std::string parseError;
    const bool reads = bytes && umbra::ReadTome(std::span(reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size()), parsed, &parseError);
    Check(reads, std::format("previs: the umbra reader takes the tome back ({})", parseError));
    if (reads) std::printf("previs: tome %08X: %zu bytes, %zu tiles, %zu objects, %zu clusters, %zu cells covered\n", tome.root, bytes->size(), parsed.tiles.size(), parsed.userIds.size(),
                           parsed.clusters.size(), tome.cells.size());
    const auto r2 = RunOnce("previs: second launch", options, plugins, &second);
    Check(r2.ok && r2.sessionHit, "previs: the second launch takes the session");
    Check(r2.tomesBaked == 0 && r2.cellsBaked == 0, "previs: nothing is baked again");
    Check(second && second->VisPlans().size() == first->VisPlans().size() && second->VisPlans().front().folder == tome.folder, "previs: the same tome is published");
}

const scan::CellReport* PickSmallest(const std::vector<scan::CellReport>& cells, scan::CellClass cls, const std::function<bool(const scan::CellReport&)>& ok) {
    const scan::CellReport* best = nullptr;
    const auto size = [](const scan::CellReport& r) { return r.combinedRefs + r.refs3d + r.eligibleRefs; };
    for (const auto& r : cells) {
        if (r.cls != cls || r.unreliable || !ok(r) || size(r) == 0) continue;
        if (!best || size(r) < size(*best)) best = &r;
    }
    return best;
}

void TestReal(const fs::path& work, const fs::path& listFile) {
    Remove(work);
    std::error_code ec;
    fs::create_directories(work, ec);
    Logger::Options logOptions;
    logOptions.countersInterval = std::chrono::seconds(0);
    Log().Open(work, L"pipeline-test", "pipeline self test", logOptions);
    std::vector<scan::PluginEntry> plugins;
    std::string error;
    Check(scan::ReadExplicitList(listFile, plugins, &error), std::string("the load order list reads: ") + error);
    if (plugins.empty()) return;
    bool hasUltra = false;
    for (const auto& plugin : plugins) {
        hasUltra = hasUltra || Lower(plugin.name) == "ultraexteriorlighting.esp";
        Check(Lower(Utf8(plugin.path)).rfind("d:", 0) != 0, "no plugin on the D: drive");
    }
    Check(hasUltra, "the list holds UltraExteriorLighting.esp");

    // A look at the classes first, without any cache, to pick small cells of each kind.
    scan::ScanRequest look;
    look.plugins = plugins;
    const auto looked = scan::RunScan(look);
    Check(looked.ok, std::string("the first look scans: ") + looked.error);
    if (!looked.ok) return;
    constexpr std::uint32_t kE12E = 0x0000E12E;
    const scan::CellReport* e12e = nullptr;
    for (const auto& r : looked.cells)
        if (r.cell == kE12E) e12e = &r;
    Check(e12e && e12e->cls == scan::CellClass::Wiped, "0000E12E is WIPED in this load order");
    if (!e12e) return;
    Check(!e12e->unreliable, "and reliable");
    std::printf("0000E12E: %s\n", scan::ReasonText(*e12e, looked.FileNames()).c_str());
    const auto staleCell = PickSmallest(looked.cells, scan::CellClass::Stale, [](const scan::CellReport& r) {
        for (const auto& [kind, n] : r.staleKinds)
            if (kind == scan::StaleKind::BaseMaterialEdit) return r.staleKinds.size() == 1;
        return false;
    });
    const auto movedCell = PickSmallest(looked.cells, scan::CellClass::Stale, [](const scan::CellReport& r) {
        for (const auto& [kind, n] : r.staleKinds)
            if (kind == scan::StaleKind::Position || kind == scan::StaleKind::CellMoved) return true;
        return false;
    });
    // Taking a plugin away must shift this one: an esp of the same kind (full or light) that loads before it.
    const auto droppable = [&](std::size_t owner) -> std::size_t {
        if (owner >= looked.plugins.size() || looked.plugins[owner].master) return looked.plugins.size();
        for (std::size_t i = 0; i < owner; ++i) {
            const auto& plugin = looked.plugins[i];
            if (!plugin.master && !plugin.vanilla && plugin.light == looked.plugins[owner].light) return i;
        }
        return looked.plugins.size();
    };
    const auto missingCell = PickSmallest(looked.cells, scan::CellClass::Missing,
                                          [&](const scan::CellReport& r) { return r.interior && !r.vanillaOrigin && droppable(r.origin) != looked.plugins.size(); });
    const auto augmentedCell = PickSmallest(looked.cells, scan::CellClass::Augmented, [](const scan::CellReport&) { return true; });
    const auto wipedInterior = PickSmallest(looked.cells, scan::CellClass::Wiped, [](const scan::CellReport& r) { return r.interior; });
    std::vector<std::uint32_t> list{kE12E};
    for (const auto* picked : {staleCell, movedCell, missingCell, augmentedCell})
        if (picked) list.push_back(picked->cell);
    std::printf("picked: stale %08X, moved %08X, missing interior %08X, augmented %08X, wiped interior %08X\n", staleCell ? staleCell->cell : 0, movedCell ? movedCell->cell : 0, missingCell ? missingCell->cell : 0,
                augmentedCell ? augmentedCell->cell : 0, wipedInterior ? wipedInterior->cell : 0);
    Check(staleCell && movedCell && missingCell && augmentedCell && wipedInterior, "a small cell of every kind exists");

    // A stand-in for plugins.txt and the empty loose Data folder: replacers go in here.
    Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("*UltraExteriorLighting.esp\n")), "plugins.txt stand-in");
    const auto data = work / L"data";
    fs::create_directories(data, ec);

    Options options;
    options.cacheRoot = work / L"cache";
    options.dataRoot = data;
    options.pluginsTxt = work / L"plugins.txt";
    auto& policy = options.policy;
    policy.listed = list;
    policy.wiped = true;  // every wiped cell of the list: the keep rows
    policy.keepHooks = policy.serveFiles = policy.lateInject = policy.twoTier = true;
    CachePaths paths;
    paths.root = options.cacheRoot;

    // ---- first launch ----
    Stats().ResetForTest();
    Faults().ResetForTest();
    std::shared_ptr<const inject::PlanTable> first;
    std::size_t firstPublishes = 0;
    const auto r1 = RunOnce("first launch", options, plugins, &first, &firstPublishes);
    PrintCells(r1);
    Check(r1.ok, std::string("first launch ok: ") + r1.error);
    Check(!r1.sessionHit && r1.pluginsParsed == plugins.size(), "first launch parses every plugin");
    Check(r1.worldLoads == 1, "first launch loads the world once");
    Check(r1.loadOrderSource == "engine", "the plain copy of the load order is what it used");
    const auto* c1 = OutcomeOf(r1, kE12E);
    Check(c1 && c1->state == CellState::Baked && c1->recipe == Recipe::Restore && c1->repair == RepairClass::Listed, "0000E12E: wiped, listed, baked");
    Check(first != nullptr, "a table reached the main thread");
    Check(firstPublishes >= 2, "the keep rows did not wait for the bake");
    if (!first || !c1) return;
    Check(Stats().Get(Counter::PipelineRuns) == 1 && Stats().Get(Counter::PipelineCellsBaked) == r1.cellsBaked && Stats().Get(Counter::PipelinePlannedListed) >= 1, "per-class counters count");
    Check(Stats().Get(Counter::PipelinePlannedWiped) == r1.planned[static_cast<std::size_t>(RepairClass::Wiped)], "the wiped class has its own counter");
    Check(r1.sweep.countOk, std::string("the sweep's count holds: ") + r1.sweep.error);
    const auto* row = first->Find(kE12E);
    Check(row != nullptr, "0000E12E has a row");
    if (!row) return;
    Check(row->cls == inject::CellClass::Wiped && row->plugin.empty(), "row: class, and a cell of Fallout4.esm has no plugin folder");
    Check(row->keys.size() == e12e->meshesLost, std::format("row: every key of the lost build ({} of {})", row->keys.size(), e12e->meshesLost));
    Check(row->refs.size() > 500, std::format("row: the build's refs ({})", row->refs.size()));
    Check(row->BakedArt() && row->files.size() == row->keys.size(), std::format("row: a file per key ({} files)", row->files.size()));
    Check(std::all_of(row->refs.begin(), row->refs.end(), [](const inject::PlanRef& ref) { return ref.hasPlacement; }), "row: every ref's placement from the winning record");
    Check(row->precombineDate != 0, "row: the build's date");
    Check(!row->folder.empty() && row->folder.find(std::format("{:06x}-", kE12E)) == 0, std::format("row: the folder is named from local ids ({})", row->folder));
    const auto& file0 = row->files.front();
    const char* rewritten = first->Rewrite(std::format("PreCombined\\{}", file0.name));
    Check(rewritten && std::string_view(rewritten) == std::format("PreCombined\\FObj\\{}\\{}", row->folder, file0.disk), "the engine's request leads to our file");
    std::uint64_t bytesOnDisk = 0;
    for (const auto& file : row->files) {
        const auto bytes = ReadWholeFile(paths.EntryFolder(row->folder) / Wide(file.disk), 512u << 20);
        Check(bytes && bytes->size() == file.size, std::format("{} is on disk", file.disk));
        if (!bytes) continue;
        bytesOnDisk += bytes->size();
        Check(inject::CheckOcNif(std::as_bytes(std::span(bytes->data(), bytes->size()))).ok, std::format("{} passes the load-time check", file.disk));
    }
    std::printf("0000E12E: %zu files, %.1f MB, %u unscaled copies\n", row->files.size(), static_cast<double>(bytesOnDisk) / 1048576.0, c1->unscaled);
    Check(DriveInjector(first, kE12E) == inject::CellState::Active, "the injection takes the row to active against the fake engine");

    const auto findOutcome = [&](const RunReport& r, const scan::CellReport* picked) { return picked ? OutcomeOf(r, picked->cell) : nullptr; };
    if (const auto* c = findOutcome(r1, staleCell)) Check(c->recipe == Recipe::Restore && c->state == CellState::Baked, "stale by a material: restore, baked");
    if (const auto* c = findOutcome(r1, movedCell)) Check(c->recipe == Recipe::Reshape && c->state == CellState::Baked, std::string("stale by a move: reshape, baked: ") + c->reason);
    if (const auto* c = findOutcome(r1, missingCell)) Check(c->recipe == Recipe::Build && c->state == CellState::Baked, std::string("missing interior: build, baked: ") + c->reason);
    if (const auto* c = findOutcome(r1, augmentedCell)) Check(c->recipe == Recipe::Touched, std::string("augmented: touched: ") + c->reason);
    if (const auto* c = findOutcome(r1, wipedInterior)) Check(c->repair == RepairClass::Wiped && (c->state == CellState::Kept || c->state == CellState::Baked), std::string("a wiped interior by the class switch: ") + c->reason);
    if (movedCell) {
        if (const auto* moved = first->Find(movedCell->cell)) {
            Check(std::any_of(moved->files.begin(), moved->files.end(), [](const inject::PlanFile& f) { return f.physics; }), "reshape replaces the physics file");
            Check(moved->files.back().DiskName() == "physics.nif", "reshape's physics file is on disk under its own name");
        }
    }
    if (augmentedCell) {
        if (const auto* augmented = first->Find(augmentedCell->cell)) {
            Check(std::any_of(augmented->refs.begin(), augmented->refs.end(), [](const inject::PlanRef& ref) { return ref.keep3d; }), "augmented: the added refs keep their 3D");
            Check(augmented->files.size() <= augmented->keys.size(), "augmented: only touched keys have files");
        }
    }
    std::uint32_t keeps = 0;
    for (const auto& plan : first->Plans()) {
        if (plan.BakedArt()) continue;
        ++keeps;
        Check(!plan.keys.empty() && !plan.refs.empty(), "a keep row has the build's keys and refs for the verify");
    }
    std::printf("keep rows: %u\n", keeps);

    // ---- second launch: nothing to do ----
    const auto before = TakeSnapshot(options.cacheRoot);
    Stats().ResetForTest();
    std::shared_ptr<const inject::PlanTable> second;
    std::size_t secondPublishes = 0;
    const auto r2 = RunOnce("second launch", options, plugins, &second, &secondPublishes);
    Check(r2.ok && r2.sessionHit, std::string("second launch hits the session: ") + r2.sessionMissReason);
    Check(r2.pluginsParsed == 0 && r2.resultFromCache, "second launch parses 0 plugins");
    Check(r2.worldLoads == 0 && r2.modelOpens == 0 && r2.archiveOpens == 0, "second launch loads no world, no models, no archive");
    Check(r2.cellsBaked == 0 && r2.filesWritten == 0 && r2.bytesWritten == 0, "second launch bakes 0 cells and writes 0 files");
    Check(secondPublishes == 1, "second launch publishes once");
    Check(Stats().Get(Counter::PipelineSessionHits) == 1 && Stats().Get(Counter::CacheFilesWritten) == 0 && Stats().Get(Counter::PipelinePluginsParsed) == 0, "and its counters say so");
    if (second) {
        Check(second->Plans().size() == first->Plans().size(), "the same rows");
        const auto* again = second->Find(kE12E);
        Check(again && again->folder == row->folder && again->keys == row->keys && again->refs.size() == row->refs.size() && again->files.size() == row->files.size(), "0000E12E's row is the same");
        if (again && again->refs.size() == row->refs.size()) {
            bool same = true;
            for (std::size_t i = 0; i < row->refs.size(); ++i) same = same && std::memcmp(&again->refs[i].position, &row->refs[i].position, sizeof(row->refs[i].position)) == 0 && again->refs[i].form == row->refs[i].form;
            Check(same, "with every ref the same, to the bit");
        }
        Check(DriveInjector(second, kE12E) == inject::CellState::Active, "and it works the same");
    }
    {
        const auto after = TakeSnapshot(options.cacheRoot);
        bool same = after.files.size() == before.files.size();
        for (const auto& [name, stamp] : before.files) {
            if (name.find(L"sessions") != std::wstring::npos) continue;  // the used session's time, so the sweep keeps it
            const auto it = after.files.find(name);
            same = same && it != after.files.end() && it->second == stamp;
        }
        Check(same, "second launch leaves every cache file as it was");
    }

    // ---- early plans: before the data load ----
    {
        const auto early = LoadEarlyPlans(options);
        Check(early.why.empty() && early.sessionKey == r2.sessionKey, std::string("the session is there before the data load: ") + early.why);
        Check(early.plans.size() == first->Plans().size(), "with all its rows");
        Options withEarly = options;
        withEarly.earlySessionKey = early.sessionKey;
        std::size_t publishes = 0;
        const auto r = RunOnce("after early plans", withEarly, plugins, nullptr, &publishes);
        Check(r.sessionHit && publishes == 0, "the worker only confirms what is already published");
        auto changed = options;
        changed.policy.wiped = false;
        Check(LoadEarlyPlans(changed).sessionKey.empty(), "a changed switch: no early plans");
        Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("*Other.esp\n")), "plugins.txt changes");
        Check(LoadEarlyPlans(options).sessionKey.empty() && !LoadEarlyPlans(options).why.empty(), "a changed plugins.txt: no early plans");
        Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("*UltraExteriorLighting.esp\n")), "plugins.txt back");
    }

    // ---- partial cache: a deleted file and a truncated file ----
    {
        const auto entries = CountEntries(paths);
        const auto folder = paths.EntryFolder(row->folder);
        const auto deleted = folder / Wide(row->files[1].disk);
        Check(DeleteFileW(deleted.c_str()) != 0, "a file of 0000E12E is deleted");
        const auto r = RunOnce("one file deleted", options, plugins);
        Check(r.ok && !r.sessionHit && r.sessionMissReason.find("gone") != std::string::npos, "the session notices");
        Check(r.pluginsParsed == 0, "still 0 parses: the extracts are cached");
        const auto* c = OutcomeOf(r, kE12E);
        Check(c && c->state == CellState::Baked && c->folder == row->folder, "the cell rebakes whole, to the same content and folder");
        Check(r.cellsBaked == 1 && r.cellsReused + 1 + r.cellsKept + r.cellsRefused == r1.cellsBaked + r1.cellsKept + r1.cellsRefused, "only that cell");
        Check(fs::exists(deleted, ec), "the file is back");
        Check(CountEntries(paths) == entries && r.sweep.countOk, "the file count stays flat");

        // Determinism, byte for byte, is what the content-addressed name stands on.
        const auto r3 = RunOnce("after the rebake", options, plugins);
        Check(r3.sessionHit && r3.cellsBaked == 0, "the launch after it has nothing to do");
    }

    // ---- a mesh replacer, then a material replacer, on the smallest baked cell ----
    if (staleCell) {
        const auto* c = OutcomeOf(r1, staleCell->cell);
        Entry entry;
        std::string why;
        CachePaths p2 = paths;
        const auto text = c ? ReadWholeFile(paths.EntryFolder(c->folder) / Wide(kEntryMarker)) : std::nullopt;
        Check(text && EntryFromJson(*text, entry, &why), "the small cell's entry reads");
        std::string mesh, material;
        for (const auto& s : entry.sources) {
            if (s.origin.empty()) continue;
            if (mesh.empty() && s.path.starts_with("meshes/")) mesh = s.path;
            if (material.empty() && s.path.starts_with("materials/")) material = s.path;
        }
        Check(!mesh.empty() && !material.empty(), "it was baked from a mesh and a material, recorded with their identities");
        bake::ArchiveSet archives;
        for (const auto& a : scan::ArchivesForLoadOrder(plugins)) {
            if (Lower(a).find(" - voices") != std::string::npos || Lower(a).find(" - sounds") != std::string::npos) continue;
            std::string e;
            Check(archives.Add(a, &e), std::string("archive opens: ") + e);
        }
        {
            // TrueGrass - Main.ba2 is LZ4 (repacked for Faster File Copy): later than Fallout4's own, so its copy is what the game reads.
            std::vector<std::uint8_t> repacked;
            bake::SourceIdentity identity;
            std::string e;
            Check(archives.Read("materials/landscape/plants/deadshrub.bgsm", repacked, &e, &identity), std::string("a material in an LZ4 archive reads: ") + e);
            Check(repacked.size() == 402 && std::memcmp(repacked.data(), "BGSM", 4) == 0, "and is a material of the size its entry says");
            Check(Lower(identity.origin).find("truegrass") != std::string::npos, "from the later archive");
        }
        const auto writeLoose = [&](const std::string& path, std::span<const std::uint8_t> bytes) {
            const auto file = data / bake::PathFromUtf8(path);
            fs::create_directories(file.parent_path(), ec);
            Check(!AtomicWriteFile(file, std::as_bytes(bytes)), std::format("loose {} written", path));
            return file;
        };
        // The same mesh with a changed byte in its export info: another identity, the same shapes.
        std::vector<std::uint8_t> bytes;
        std::string readWhy;
        Check(archives.Read(mesh, bytes, &readWhy), "the mesh reads");
        const auto entriesBefore = CountEntries(paths);
        const auto folderBefore = c ? c->folder : std::string();
        const auto meshFile = writeLoose(mesh, bytes);  // the very same bytes first: a location move, not a change
        {
            const auto r = RunOnce("loose copy of a mesh, same bytes", options, plugins);
            Check(!r.sessionHit && r.sessionMissReason.find("loose") != std::string::npos, "the session notices the loose file");
            Check(r.cellsBaked == 0, "same bytes: nothing bakes");
            const auto* again = OutcomeOf(r, staleCell->cell);
            Check(again && again->state == CellState::Reused && again->folder == folderBefore, "the entry stands");
            const auto r2b = RunOnce("after it", options, plugins);
            Check(r2b.sessionHit, std::string("and the entry now remembers where the file is: ") + r2b.sessionMissReason);
        }
        std::string other;
        for (const auto& s : entry.sources)
            if (!s.origin.empty() && s.path != mesh && s.path.starts_with("meshes/") && other.empty()) other = s.path;
        // A really different mesh in its place: a replacer. When the cell has one mesh, another archive mesh serves.
        if (other.empty()) other = row ? std::string() : std::string();
        std::vector<std::uint8_t> replacement;
        if (!other.empty()) {
            Check(archives.Read(other, replacement, &readWhy), "the other mesh reads");
        } else {
            // Any other cell's mesh.
            const auto largeText = ReadWholeFile(paths.EntryFolder(row->folder) / Wide(kEntryMarker));
            Entry large;
            if (largeText && EntryFromJson(*largeText, large, &why)) {
                for (const auto& s : large.sources) {
                    if (s.origin.empty() || s.path == mesh || !s.path.starts_with("meshes/")) continue;
                    if (archives.Read(s.path, replacement, &readWhy)) break;
                }
            }
        }
        Check(!replacement.empty() && replacement != bytes, "a different mesh to replace it with");
        writeLoose(mesh, replacement);
        std::string folderAfterMesh;
        {
            const auto r = RunOnce("mesh replacer", options, plugins);
            const auto* again = OutcomeOf(r, staleCell->cell);
            Check(again && again->state == CellState::Baked && again->folder != folderBefore, "a replaced mesh rebakes the cell, under a new name");
            Check(r.cellsBaked == 1, "and only that cell");
            Check(r.pluginsParsed == 0, "0 parses");
            Check(r.sweep.removed == 1 && r.sweep.countOk && CountEntries(paths) == entriesBefore, "the old folder is swept: the file count stays flat");
            if (again) folderAfterMesh = again->folder;
        }
        DeleteFileW(meshFile.c_str());
        {
            const auto r = RunOnce("mesh replacer removed", options, plugins);
            const auto* again = OutcomeOf(r, staleCell->cell);
            Check(again && again->state == CellState::Baked && again->folder == folderBefore, "without it the bake returns to the first name: the name is the content");
        }
        // The material.
        std::vector<std::uint8_t> bgsm;
        Check(archives.Read(material, bgsm, &readWhy), "the material reads");
        // Flip the swizzle-free part of the BGSM: the last byte. Parsers take it; the identity changes.
        Check(!bgsm.empty(), "the material has bytes");
        if (!bgsm.empty()) bgsm.back() ^= 1;
        const auto materialFile = writeLoose(material, bgsm);
        {
            const auto r = RunOnce("material replacer", options, plugins);
            const auto* again = OutcomeOf(r, staleCell->cell);
            Check(again && again->state == CellState::Baked && r.cellsBaked >= 1, "a replaced material rebakes the cell");
            std::string afterWhy;
            Check(r.ok && !r.sessionHit, "the session notices it");
        }
        DeleteFileW(materialFile.c_str());
        {
            const auto r = RunOnce("material replacer removed", options, plugins);
            Check(r.ok && r.cellsBaked >= 1, "and its removal");
        }
    }

    // ---- the load order shifts: a plugin before the mod's goes away, its runtime ids move ----
    if (missingCell) {
        const auto dropped = droppable(missingCell->origin);
        Check(dropped != looked.plugins.size(), "a plugin to take away before the mod");
        const auto droppedName = dropped < looked.plugins.size() ? Lower(looked.plugins[dropped].name) : std::string();
        std::vector<scan::PluginEntry> shifted;
        for (const auto& plugin : plugins)
            if (Lower(plugin.name) != droppedName) shifted.push_back(plugin);
        std::printf("shift: without %s\n", droppedName.c_str());
        scan::ScanRequest look2;
        look2.plugins = shifted;
        const auto looked2 = scan::RunScan(look2);
        Check(looked2.ok, std::string("the shifted order scans: ") + looked2.error);
        // The same cell, by plugin and local id.
        std::uint32_t moved = 0;
        const auto& owner = looked.plugins[missingCell->origin];
        for (const auto& r : looked2.cells)
            if (looked2.plugins[r.origin].lower == owner.lower && (r.cell & 0xFFFFFF) == (missingCell->cell & 0xFFFFFF) && r.cls == scan::CellClass::Missing) moved = r.cell;
        Check(moved != 0 && moved != missingCell->cell, std::format("the cell moved: {:08X} -> {:08X}", missingCell->cell, moved));
        auto shiftedOptions = options;
        shiftedOptions.policy.listed = {moved};
        auto unshiftedOptions = options;
        unshiftedOptions.policy.listed = {missingCell->cell};
        shiftedOptions.policy.wiped = unshiftedOptions.policy.wiped = false;
        std::shared_ptr<const inject::PlanTable> tableA, tableB;
        const auto ra = RunOnce("the cell alone", unshiftedOptions, plugins, &tableA);
        const auto rb = RunOnce("a plugin earlier gone", shiftedOptions, shifted, &tableB);
        const auto* a = OutcomeOf(ra, missingCell->cell);
        const auto* b = OutcomeOf(rb, moved);
        Check(a && a->state == CellState::Reused, "the cell's own session reuses its entry");
        Check(b && b->state == CellState::Reused && a && b->folder == a->folder, std::format("a load-order shift reuses the entry: plugin + local ids ({} of {} baked)", rb.cellsBaked, rb.cells.size()));
        Check(rb.cellsBaked == 0, "nothing bakes after a shift");
        Check(rb.pluginsParsed == 0, std::format("nothing is parsed after a shift ({})", rb.pluginsParsed));
        if (tableA && tableB) {
            const auto* pa = tableA->Find(missingCell->cell);
            const auto* pb = tableB->Find(moved);
            Check(pa && pb && pa->refs.size() == pb->refs.size() && !pb->refs.empty(), "rows with the same refs");
            if (pa && pb && !pb->refs.empty()) {
                Check((pb->refs[0].form & 0xFFFFFF) == (pa->refs[0].form & 0xFFFFFF) && pb->refs[0].form != pa->refs[0].form, "the rows use the new runtime ids");
                Check(pa->files.size() == pb->files.size(), "the same files");
                bool sameDisk = pa->files.size() == pb->files.size();
                for (std::size_t i = 0; sameDisk && i < pa->files.size(); ++i) sameDisk = pa->files[i].disk == pb->files[i].disk;
                Check(sameDisk, "under the same names on disk");
                std::uint32_t roomKeys = 0;
                for (const auto key : pb->keys)
                    if (((key & 0x7FFFFFFFu) >> 24) == (moved >> 24)) ++roomKeys;
                std::printf("shift: %08X -> %08X, %zu keys, %u hold the plugin's new id; first file %s\n", missingCell->cell, moved, pb->keys.size(), roomKeys, pb->files.empty() ? "-" : pb->files[0].name.c_str());
                if (!pb->files.empty()) {
                    const char* path = tableB->Rewrite(std::format("PreCombined\\{}\\{}", pb->plugin, pb->files[0].name));
                    Check(path != nullptr, "the engine's request under the new ids still finds the file");
                }
            }
        }
        // Back to the full list for what follows: restored rows, one session.
    }

    // ---- a refused file stays refused; faults stop baking ----
    if (staleCell && movedCell) {
        auto smallOptions = options;
        smallOptions.cacheRoot = work / L"cache-refusals";
        smallOptions.policy.listed = {staleCell->cell, movedCell->cell};
        smallOptions.policy.wiped = false;
        smallOptions.scanFolder = paths.Scan();  // the main run's: no reason to parse again

        Stats().ResetForTest();
        Faults().ResetForTest();
        auto corrupt = smallOptions;
        corrupt.testCorruptFile = [](std::vector<std::uint8_t>& bytes) {
            // A block type outside the whitelist: what TorchFire's stray nodes looked like.
            const std::string_view from = "NiNode", to = "NiWhat";
            const auto at = std::search(bytes.begin(), bytes.end(), from.begin(), from.end());
            if (at != bytes.end()) std::copy(to.begin(), to.end(), at);
        };
        const auto rc = RunOnce("a file fails the whitelist", corrupt, plugins);
        PrintCells(rc);
        Check(rc.cellsBaked == 0 && rc.cellsRefused == 2, "no cell gets a row from a refused file");
        Check(rc.bakerFaulted && !Faults().BakingAllowed(), "the first refused file stops baking for the session");
        Check(Stats().Get(Refusal::RefusedFile) == 1, "one file was refused, and baking stopped there");
        Check(Stats().Get(Refusal::BakerFaulted) == 1, "the fault is counted");
        const auto* firstOutcome = rc.cells.empty() ? nullptr : &rc.cells[0];
        Check(firstOutcome && firstOutcome->reason.find("whitelist") != std::string::npos, "the log line says why");
        Check(CountEntries(CachePaths{smallOptions.cacheRoot}) == 0, "nothing reached the cache's names");
        std::size_t bakingLeft = 0;
        for (fs::directory_iterator it(smallOptions.cacheRoot / L"pipeline", ec), end; !ec && it != end; it.increment(ec))
            if (it->path().filename().native().starts_with(L"baking-")) ++bakingLeft;
        Check(bakingLeft == 0, "the bake folder is gone");
        // A new session: the refused plan is not tried again. The other cell, never reached, bakes.
        Faults().ResetForTest();
        std::uint32_t attempts = 0;
        auto retry = smallOptions;
        retry.testBeforeBakeCell = [&](std::uint32_t) { ++attempts; };
        const auto rr = RunOnce("the launch after it", retry, plugins);
        Check(attempts == 1, "the refused cell is never baked again: only the other one is");
        Check(rr.cellsBaked == 1 && rr.cellsRefused == 1, "one baked, one refused");
        const auto* refusedOne = rc.cells.empty() ? nullptr : OutcomeOf(rr, rc.cells[0].cell);
        Check(refusedOne && refusedOne->state == CellState::Refused && refusedOne->reason.find("refused earlier") != std::string::npos, "with the earlier reason");

        // A C++ exception in the bake, then an access violation: both end baking, neither ends the process.
        auto throwing = smallOptions;
        throwing.cacheRoot = work / L"cache-faults";
        Faults().ResetForTest();
        throwing.testBeforeBakeCell = [](std::uint32_t) { throw std::bad_alloc(); };
        const auto rt = RunOnce("an exception in the bake", throwing, plugins);
        Check(rt.bakerFaulted && !Faults().BakingAllowed() && rt.cellsRefused == 2, "out of memory in the bake stops baking");
        Check(rt.cells.size() == 2 && rt.cells[1].reason.find("stopped") != std::string::npos, "and the next cell says why it waited");
        Faults().ResetForTest();
        auto violating = throwing;
        violating.testBeforeBakeCell = [](std::uint32_t) {
            volatile int* nowhere = nullptr;
            *nowhere = 1;
        };
        const auto rv = RunOnce("an access violation in the bake", violating, plugins);
        Check(rv.bakerFaulted && !Faults().BakingAllowed() && !rv.workerFaulted, "an access violation stops baking and leaves the worker standing");
        Faults().ResetForTest();
        auto clean = throwing;
        clean.testBeforeBakeCell = nullptr;
        const auto rf = RunOnce("the launch after the faults", clean, plugins);
        Check(!rf.sessionHit && rf.cellsBaked == 2, "a session cut short by a fault is not reused: everything it missed bakes");
        const auto rg = RunOnce("and the one after", clean, plugins);
        Check(rg.sessionHit && rg.cellsBaked == 0, "then all is quiet");
    }

    // ---- scaled collision: the counted unscaled copy, then the engine's ----
    {
        auto scaledOptions = options;
        scaledOptions.cacheRoot = work / L"cache-scaled";
        scaledOptions.policy.listed = {kE12E};
        scaledOptions.policy.wiped = false;
        scaledOptions.scaled = ScaledMode::Produce;
        scaledOptions.scanFolder = paths.Scan();
        Stats().ResetForTest();
        Faults().ResetForTest();
        FakeHost host;
        host.canProduce = true;
        const auto rs = RunOnce("scaled: first launch", scaledOptions, plugins, nullptr, nullptr, &host, true);
        const auto* c = OutcomeOf(rs, kE12E);
        std::printf("scaled: %u unscaled uses, %u distinct asked of the engine, %u made, unscaled in the entry %u\n", rs.scaledUnscaled, rs.scaledRequested, rs.scaledProduced, c ? c->unscaled : 0);
        Check(c && c->state == CellState::Baked, "the cell bakes at once with the unscaled copies");
        Check(rs.scaledUnscaled > 0 && Stats().Get(Counter::ScaledUnscaled) == rs.scaledUnscaled, "the unscaled copies are counted");
        Check(rs.scaledRequested > 0 && rs.scaledProduced + 1 == rs.scaledRequested, "the engine is asked; one failure stays unscaled");
        std::uint32_t bins = 0, refusals = 0;
        for (fs::directory_iterator it(scaledOptions.cacheRoot / L"scaled", ec), end; !ec && it != end; it.increment(ec)) bins += it->path().extension() == L".bin" ? 1 : 0;
        for (fs::directory_iterator it(scaledOptions.cacheRoot / L"scaled" / L"wanted", ec), end; !ec && it != end; it.increment(ec)) refusals += it->path().extension() == L".refused" ? 1 : 0;
        Check(bins == rs.scaledProduced && refusals == 1, "each answer is a file in the scaled cache, the failure a refusal on record");
        const auto rs2 = RunOnce("scaled: second launch", scaledOptions, plugins, nullptr, nullptr, &host, false);
        const auto* c2 = OutcomeOf(rs2, kE12E);
        Check(!rs2.sessionHit && rs2.sessionMissReason.find("scaled") != std::string::npos, std::string("the new scaled files invalidate the session: ") + rs2.sessionMissReason);
        Check(c2 && c2->state == CellState::Baked && rs2.scaledHits > 0 && rs2.scaledUnscaled < rs.scaledUnscaled, "and the cell rebakes with them");
        const auto rs3 = RunOnce("scaled: third launch", scaledOptions, plugins, nullptr, nullptr, &host, false);
        Check(rs3.cellsBaked == 0 || rs3.scaledProduced == rs3.scaledRequested, "the last failure gets its second chance, then it is quiet");
        // Default mode: nothing asked, whatever the host can do.
        auto defaultMode = scaledOptions;
        defaultMode.scaled = ScaledMode::Unscaled;
        defaultMode.cacheRoot = work / L"cache-unscaled";
        FakeHost hostDefault;
        hostDefault.canProduce = true;
        const auto rd = RunOnce("scaled: the default mode", defaultMode, plugins, nullptr, nullptr, &hostDefault, false);
        Check(rd.scaledUnscaled > 0 && rd.scaledRequested == 0, "by default the engine is never asked");
    }

    // ---- a hold in the middle of the work: nothing is lost ----
    {
        auto holdOptions = options;
        holdOptions.cacheRoot = work / L"cache-hold";
        holdOptions.policy.listed = {staleCell ? staleCell->cell : kE12E};
        holdOptions.policy.wiped = false;
        FakeHost host;
        Pipeline pipeline(host, holdOptions);
        Request request;
        request.plugins = plugins;
        pipeline.Start(std::move(request));
        Sleep(100);  // inside the parse
        pipeline.SetHold(true);
        Sleep(500);
        const auto extractsWhileHeld = TakeSnapshot(holdOptions.cacheRoot).files.size();
        Sleep(500);
        Check(TakeSnapshot(holdOptions.cacheRoot).files.size() == extractsWhileHeld, "during a hold no file is written");
        Check(!pipeline.Finished(), "the worker waits");
        pipeline.SetHold(false);
        Check(WaitFinished(pipeline), "after the hold it finishes");
        PrintRun("held in the parse", pipeline.Report());
        Check(pipeline.Report().ok, std::string("a cancelled scan starts over from its caches: ") + pipeline.Report().error);
    }
}

// One cell as a lab's first pipeline run would ask for it, with nothing else in the process.
// --replaced-meshes: bClassReplacedMeshes on real plugins and archives, read only (loose files go to <work>\data). A vanilla-only load order
// finds no replaced mesh: Bethesda's own archives, patched files included, are what its builds were made from. Then a loose file over a
// mesh that exactly one drawn build uses: the same bytes plan nothing; other bytes with the switch off plan nothing; with it on, exactly
// that cell is planned as its own class, reshaped and baked, and a second launch takes the session; the early plans serve the row
// until the file changes; without the file the cell goes back to the engine.
void TestReplacedReal(const fs::path& work, const fs::path& listFile) {
    Remove(work);
    std::error_code ec;
    const auto data = work / L"data";
    fs::create_directories(data, ec);
    Logger::Options logOptions;
    logOptions.countersInterval = std::chrono::seconds(0);
    Log().Open(work, L"pipeline-replaced", "pipeline replaced-mesh test", logOptions);
    std::vector<scan::PluginEntry> plugins;
    std::string error;
    Check(scan::ReadExplicitList(listFile, plugins, &error), std::string("the load order list reads: ") + error);
    if (plugins.empty()) return;
    Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("")), "plugins.txt stand-in");
    const auto printAssets = [](const char* title, const RunReport& r) {
        std::printf("   %s: listing %u loose files in %u folders, %.3f s; check %.2f s, %u models asked, %u equal-size pairs read, %u unreadable; %u builds with a replaced mesh, %u planned for it, %u waiting\n",
                    title, r.looseFiles, r.looseFolders, r.assetViewSeconds, r.assetCheckSeconds, r.assetModelsAsked, r.assetPairsRead, r.assetReadFailures, r.replacedMeshCells,
                    r.planned[static_cast<std::size_t>(RepairClass::ReplacedMesh)], r.replacedMeshDeferred);
        std::fflush(stdout);
    };

    // The check itself, outside the pipeline: its cost, any finding by name, and which builds use which mesh.
    scan::ScanRequest look;
    look.plugins = plugins;
    const auto looked = scan::RunScan(look);
    Check(looked.ok, std::string("the load order scans: ") + looked.error);
    if (!looked.ok) return;
    auto world = scan::LoadWorld(look, nullptr, &error);
    Check(world != nullptr, std::string("the world loads: ") + error);
    if (!world) return;
    const auto t0 = std::chrono::steady_clock::now();
    const auto view = AssetView::List(data, {});
    ArchiveAssets resolver(view);
    Check(resolver.Open(*world, &error), std::string("the archives open: ") + error);
    const auto opened = std::chrono::steady_clock::now();
    scan::AssetDriftCheck check(*world, resolver);
    std::map<std::string, std::set<std::uint32_t>> usedBy;  // model -> the drawn builds that use it
    std::map<std::uint32_t, std::vector<std::pair<std::string, std::uint32_t>>> statModels;  // cell -> (a static's model, its ref)
    std::uint32_t drawnCells = 0, replaced = 0, unknown = 0;
    for (const auto& report : looked.cells) {
        if (!DrawsOwnBuild(report)) continue;
        ++drawnCells;
        const auto d = check.Cell(report.cell, static_cast<scan::u32>(report.xcriFile));
        unknown += d.unknown;
        if (d.replaced && ++replaced <= 12) std::printf("   replaced: %08X uses %s (ref %08X), %u of %u models\n", report.cell, d.first.c_str(), d.firstRef, d.replaced, d.models);
        for (const auto ci : world->CopiesOf(report.cell)) {
            const auto& copy = world->cells[ci];
            if (copy.file != static_cast<scan::u16>(report.xcriFile)) continue;
            const auto x = world->Xcri(copy);
            if (!x.Valid()) continue;
            for (std::uint32_t i = 0; i < x.refCount; ++i) {
                const auto win = world->WinnerOf(x.PairRef(i));
                if (win < 0) continue;
                const auto base = world->refs[static_cast<std::size_t>(win)].base;
                for (const auto& model : check.ModelsOf(base)) usedBy[model].insert(report.cell);
                const auto* b = world->BaseWinner(base);
                if (b && b->sig == scan::FourCC("STAT") && report.cls == scan::CellClass::Intact) statModels[report.cell].emplace_back(scan::MeshPathOf(*world, base), x.PairRef(i));
            }
        }
    }
    const double openSeconds = std::chrono::duration<double>(opened - t0).count();
    const double checkSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - opened).count();
    std::printf("replaced meshes on this list: %u of %u drawn builds, %zu models asked, %u unknown model uses; archives %u (%u meshes) opened in %.2f s, check %.2f s, %u pairs read\n", replaced, drawnCells,
                check.Asked(), unknown, resolver.archives, resolver.meshesIndexed, openSeconds, checkSeconds, resolver.pairsRead);
    Check(drawnCells > 1000, std::format("the list draws many builds ({})", drawnCells));
    Check(replaced == 0, std::format("a vanilla-only load order has no replaced mesh ({} builds)", replaced));

    Options options;
    options.cacheRoot = work / L"cache";
    options.dataRoot = data;
    options.pluginsTxt = work / L"plugins.txt";
    options.policy.serveFiles = options.policy.keepHooks = true;
    options.policy.replacedMeshes = true;
    {
        // Nothing may bake here even if the check is wrong: the cap holds every finding back, and it is counted.
        auto first = options;
        first.replacedMeshesPerLaunch = 0;
        const auto r = RunOnce("replaced meshes: the vanilla list", first, plugins);
        printAssets("vanilla", r);
        Check(r.ok && r.replacedMeshCells == 0 && r.cellsBaked == 0 && r.replacedMeshDeferred == 0, "the pipeline finds no replaced mesh either, and bakes nothing");
        const auto again = RunOnce("replaced meshes: the vanilla list again", first, plugins);
        Check(again.ok && again.sessionHit, std::string("the next launch takes the session: ") + again.sessionMissReason);
        printAssets("vanilla again", again);
    }

    // A mesh of a static that exactly one drawn build uses (the smallest such intact cell), and another static's mesh of a different
    // size from the same cell to put in its place.
    std::uint32_t cell = 0;
    std::string mesh, other;
    std::uint32_t cellRefs = std::numeric_limits<std::uint32_t>::max();
    bake::ArchiveSet archives;
    for (const auto& a : scan::ArchivesForLoadOrder(plugins)) {
        const auto lower = Lower(a);
        if (lower.find(" - voices") != std::string::npos || lower.find(" - sounds") != std::string::npos) continue;
        std::string e;
        if (!archives.Add(a, &e) && !e.starts_with("not a GNRL")) Check(false, "archive opens: " + e);
    }
    for (const auto& report : looked.cells) {
        if (report.cls != scan::CellClass::Intact || report.unreliable || report.combinedRefs >= cellRefs) continue;
        const auto it = statModels.find(report.cell);
        if (it == statModels.end()) continue;
        std::string pick, swap;
        bake::SourceIdentity a, b;
        for (const auto& [model, ref] : it->second) {
            if (usedBy[model].size() == 1 && pick.empty() && archives.Peek(model, a)) pick = model;
        }
        if (pick.empty()) continue;
        for (const auto& [model, ref] : it->second) {
            if (model != pick && archives.Peek(model, b) && b.size != a.size) {
                swap = model;
                break;
            }
        }
        if (swap.empty()) continue;
        cell = report.cell;
        cellRefs = report.combinedRefs;
        mesh = pick;
        other = swap;
    }
    Check(cell != 0, "an intact cell whose build alone uses a static's mesh");
    if (!cell) return;
    std::printf("replacer: %s in %08X (%u refs), replaced by the bytes of %s\n", mesh.c_str(), cell, cellRefs, other.c_str());
    std::vector<std::uint8_t> original, replacement;
    std::string why;
    Check(archives.Read(mesh, original, &why) && archives.Read(other, replacement, &why), "both meshes read: " + why);
    const auto meshFile = data / bake::PathFromUtf8(mesh);
    fs::create_directories(meshFile.parent_path(), ec);
    const auto put = [&](const std::vector<std::uint8_t>& bytes) { Check(!AtomicWriteFile(meshFile, std::as_bytes(std::span(bytes.data(), bytes.size()))), "the loose mesh is written"); };
    const auto replacedOutcome = [&](const RunReport& r) {
        const auto* c = OutcomeOf(r, cell);
        return c && c->repair == RepairClass::ReplacedMesh ? c : nullptr;
    };

    put(original);
    {
        const auto r = RunOnce("replaced meshes: a loose copy, same bytes", options, plugins);
        printAssets("same bytes", r);
        Check(r.ok && !r.sessionHit && r.sessionMissReason.find("loose") != std::string::npos, "the session notices the loose file");
        Check(r.replacedMeshCells == 0 && r.cellsBaked == 0 && !replacedOutcome(r), "the same bytes: nothing replaced, nothing baked");
        Check(r.assetPairsRead >= 1, "the equal size was settled by reading the bytes");
    }
    put(replacement);
    {
        auto off = options;
        off.policy.replacedMeshes = false;
        const auto r = RunOnce("replaced meshes: other bytes, switch off", off, plugins);
        printAssets("switch off", r);
        Check(r.ok && r.replacedMeshCells == 0 && r.cellsBaked == 0 && !OutcomeOf(r, cell), "switch off: nothing is looked for, planned or baked");
    }
    std::shared_ptr<const inject::PlanTable> table;
    {
        const auto r = RunOnce("replaced meshes: other bytes, switch on", options, plugins, &table);
        printAssets("switch on", r);
        PrintCells(r);
        const auto* c = replacedOutcome(r);
        Check(c && c->recipe == Recipe::Reshape && c->state == CellState::Baked, std::string("the cell is planned for its replaced mesh, reshaped and baked: ") + (c ? c->reason : std::string("no row")));
        Check(r.replacedMeshCells == 1 && r.planned[static_cast<std::size_t>(RepairClass::ReplacedMesh)] == 1 && r.cellsBaked == 1, "exactly that cell");
        const auto* row = table ? table->Find(cell) : nullptr;
        Check(row && row->cls == inject::CellClass::Intact && std::any_of(row->files.begin(), row->files.end(), [](const inject::PlanFile& f) { return f.physics; }),
              "its row serves our files with a physics file of its own (the vanilla one holds the old collision)");
        Check(Stats().Get(Counter::PipelinePlannedReplacedMesh) >= 1, "its class has its own counter");
    }
    {
        const auto r = RunOnce("replaced meshes: the next launch", options, plugins);
        Check(r.ok && r.sessionHit && r.cellsBaked == 0, std::string("the next launch takes the session: ") + r.sessionMissReason);
        printAssets("next launch", r);
        const auto early = LoadEarlyPlans(options);
        Check(early.sessionKey == r.sessionKey && std::any_of(early.plans.begin(), early.plans.end(), [&](const inject::CellPlan& p) { return p.cell == cell; }),
              std::string("the row is served before the data load: ") + early.why);
        std::printf("   early plans: %zu rows, sources checked in %.3f s over %u folders\n", early.plans.size(), early.sourceSeconds, early.sourceFolders);
    }
    DeleteFileW(meshFile.c_str());
    {
        const auto early = LoadEarlyPlans(options);
        Check(early.plans.empty() && early.why.find("changed") != std::string::npos, std::string("without the replacer, the early plans serve nothing: ") + early.why);
        const auto r = RunOnce("replaced meshes: the replacer removed", options, plugins);
        printAssets("removed", r);
        Check(r.ok && !r.sessionHit && r.replacedMeshCells == 0 && !replacedOutcome(r), "without the replacer the cell goes back to the engine");
    }
}

int Measure(const fs::path& work, const fs::path& listFile, const std::wstring& cell) {
    Remove(work);
    std::error_code ec;
    fs::create_directories(work / L"data", ec);
    std::vector<scan::PluginEntry> plugins;
    std::string error;
    if (!scan::ReadExplicitList(listFile, plugins, &error)) {
        std::printf("%s\n", error.c_str());
        return 1;
    }
    Options options;
    options.cacheRoot = work / L"cache";
    options.dataRoot = work / L"data";
    options.pluginsTxt = work / L"plugins.txt";
    options.policy.listed = inject::ParseCellList(Utf8(std::wstring_view(cell)), nullptr);
    options.policy.keepHooks = options.policy.serveFiles = true;
    const auto first = RunOnce("first launch, this cell only", options, plugins);
    PrintCells(first);
    PROCESS_MEMORY_COUNTERS m{};
    m.cb = sizeof m;
    GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m);
    std::printf("peak working set %.0f MB, peak commit %.0f MB\n", static_cast<double>(m.PeakWorkingSetSize) / 1048576.0, static_cast<double>(m.PeakPagefileUsage) / 1048576.0);
    const auto second = RunOnce("second launch", options, plugins);
    PrintCells(second);
    GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m);
    std::printf("working set after both %.0f MB\n", static_cast<double>(m.WorkingSetSize) / 1048576.0);
    std::error_code size;
    std::uintmax_t total = 0;
    for (fs::recursive_directory_iterator it(work / L"cache", size), end; !size && it != end; it.increment(size)) {
        std::error_code e2;
        if (it->is_regular_file(e2)) total += it->file_size(e2);
    }
    std::printf("cache on disk %.1f MB\n", static_cast<double>(total) / 1048576.0);
    Remove(work);
    return first.ok && second.ok && second.sessionHit && second.pluginsParsed == 0 && second.cellsBaked == 0 ? 0 : 1;
}
}  // namespace

// ---- the offline tool and the plugin: one options builder, one session key (pipeline/GameOptions.h) -----------------------------------
void TestGameOptions(const fs::path& scratch) {
    Remove(scratch);
    Settings s;
    s.cacheLocation = 2;
    s.cacheFolder = Utf8(scratch / L"cache");
    pipeline::GameSetup og;
    og.runtime = Runtime::OG_1_10_163;
    og.dataRoot = scratch / L"Fallout 4" / L"Data";
    og.localAppData = scratch / L"local";
    og.tomesServable = true;
    const auto plugin = pipeline::OptionsForGame(s, og);
    Check(plugin.error.empty() && plugin.options.pluginsTxt == scratch / L"local" / L"Fallout4" / L"plugins.txt" &&
              plugin.options.cccFile == scratch / L"Fallout 4" / L"Fallout4.ccc" && plugin.options.previs && plugin.options.policy.tomes &&
              !plugin.options.offlineOnly,
          "game options: OG reads Fallout4\\plugins.txt and Fallout4.ccc, previs on: " + plugin.error);
    auto vr = og;
    vr.runtime = Runtime::VR_1_2_72;
    const auto vrOptions = pipeline::OptionsForGame(s, vr);
    Check(vrOptions.options.pluginsTxt == scratch / L"local" / L"Fallout4VR" / L"plugins.txt" && vrOptions.options.cccFile.empty(),
          "game options: VR reads Fallout4VR\\plugins.txt and no Creation Club list");
    Check(CacheFolderName(true) == L"RuntimeBakerVR" && CacheFolderName(false) == L"RuntimeBaker", "game options: the default cache folders' names");
    Check(static_cast<bool>(ResolveCacheRoot(2, Wide(Utf8(og.dataRoot / L"cache")), false, og.dataRoot).error), "game options: never a cache under the game's Data");
    // iCacheLocation=0 (the default): the plugin and the offline tool both find Runtime Baker Cache next to the game's Data.
    Check(pipeline::OptionsForGame(Settings{}, og).options.cacheRoot == scratch / L"Fallout 4" / L"Runtime Baker Cache", "game options: the default cache is beside the game");

    // The tool: the same settings, the Data folder spelled another way, its own bake switches. The session key is the game's.
    auto toolSetup = og;
    toolSetup.dataRoot = fs::path(Lower(Utf8(og.dataRoot)) + "\\");
    auto tool = pipeline::OptionsForGame(s, toolSetup).options;
    tool.offlineOnly = false;
    tool.settlements = false;
    tool.replacedMeshesPerLaunch = 0xFFFFFFFFu;
    tool.previsThreads = tool.previsMenuThreads = 7;
    tool.testKeepWorkerPriority = true;
    Check(SessionKeyFor("scan-key", plugin.options) == SessionKeyFor("scan-key", tool), "game options: the tool's session key is the game's");
    Check(SessionKeyFor("scan-key", plugin.options) != SessionKeyFor("other scan", plugin.options), "game options: another load order, another key");
    auto noTomes = og;
    noTomes.tomesServable = false;
    Check(SessionKeyFor("scan-key", pipeline::OptionsForGame(s, noTomes).options) != SessionKeyFor("scan-key", plugin.options),
          "game options: a game that cannot use our previs is another session (the tool asks the runtime's table)");
    auto offline = s;
    offline.bakeMode = 1;
    const auto offlineOptions = pipeline::OptionsForGame(offline, og).options;
    Check(offlineOptions.offlineOnly && SessionKeyFor("scan-key", offlineOptions) == SessionKeyFor("scan-key", plugin.options),
          "game options: iBakeMode=1 serves the same session, it only stops the game from baking");
    auto otherSwitch = s;
    otherSwitch.classStale = false;
    Check(SessionKeyFor("scan-key", pipeline::OptionsForGame(otherSwitch, og).options) != SessionKeyFor("scan-key", plugin.options),
          "game options: a repair switch in the INI changes the session for both");
    for (const auto r : {Runtime::OG_1_10_163, Runtime::NG_1_10_984, Runtime::AE_1_11_191, Runtime::AE_1_11_221, Runtime::AE_1_11_240, Runtime::VR_1_2_72})
        Check(pipeline::TomesMapped(r), std::format("game options: {} maps the previs file hooks", RuntimeName(r)));
    Check(!pipeline::TomesMapped(Runtime::Unsupported), "game options: no table, no previs");

    // --game and the executable next to Data.
    Check(pipeline::RuntimeWord("og") == Runtime::OG_1_10_163 && pipeline::RuntimeWord("NG") == Runtime::NG_1_10_984 &&
              pipeline::RuntimeWord("ae") == Runtime::AE_1_11_240 && pipeline::RuntimeWord("ae191") == Runtime::AE_1_11_191 &&
              pipeline::RuntimeWord("vr") == Runtime::VR_1_2_72 && !pipeline::RuntimeWord("skyrim"),
          "game options: the words of --game");
    Check(pipeline::GameOf("vr", scratch / L"none" / L"Data") == Runtime::VR_1_2_72 && pipeline::GameOf("", scratch / L"none" / L"Data") == Runtime::Unsupported &&
              pipeline::GameOf("ae", scratch / L"none" / L"Data") == Runtime::AE_1_11_240 && pipeline::GameOf("x", scratch / L"none" / L"Data") == Runtime::Unsupported,
          "game options: --game wins; without it and without an executable, unknown");
    // This test program has a version resource of its own? Then a copy named Fallout4.exe next to a Data folder is read as that version.
    {
        std::wstring self(32768, L'\0');
        self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
        const auto game = scratch / L"exe";
        std::error_code e;
        fs::create_directories(game / L"Data", e);
        fs::copy_file(self, game / L"Fallout4.exe", fs::copy_options::overwrite_existing, e);
        const auto version = ReadFileVersion((game / L"Fallout4.exe").wstring());
        const auto expected = version ? Identify(*version) : Runtime::Unsupported;
        Check(!e && pipeline::GameOf("", game / L"Data") == expected, "game options: the executable next to Data says the version");
    }

    // Archive stamps by file name: the game and the tool may spell the Data folder differently.
    std::vector<FileStamp> a{{"C:\\Games\\Fallout 4\\Data\\Fallout4 - Meshes.ba2", 10, 5}}, b{{"c:\\games\\FALLOUT 4\\data\\fallout4 - meshes.BA2", 10, 5}};
    Check(SameArchives(a, b), "archives: the same files under another spelling of Data");
    b[0].mtime = 6;
    Check(!SameArchives(a, b), "archives: another time is another archive");
    b[0] = {"C:\\Games\\Fallout 4\\Data\\Other - Meshes.ba2", 10, 5};
    Check(!SameArchives(a, b) && !SameArchives(a, {}), "archives: another name or count");

    // iBakeMode in the INI.
    Check(Settings{}.bakeMode == 0 && ParseSettings("[Pipeline]\niBakeMode=1\n").settings.bakeMode == 1, "iBakeMode: 0 by default, 1 read");
    const auto bad = ParseSettings("[Pipeline]\niBakeMode=2\n");
    Check(bad.settings.bakeMode == 0 && bad.warnings.size() == 1, "iBakeMode: out of range keeps the default, with a warning");
    Remove(scratch);
}

// iBakeMode=1: the game never bakes. A load order the offline tool did not finish: nothing planned, baked, saved or published; once the
// tool (the same pipeline with offlineOnly off) finished it, the game takes the session.
void TestOfflineOnly(const fs::path& scratch) {
    Remove(scratch);
    const auto plugins = synth::WipedCellOrder(scratch / L"data");
    Options options;
    options.cacheRoot = scratch / L"cache";
    options.dataRoot = scratch / L"data";
    options.pluginsTxt = scratch / L"plugins.txt";
    options.policy.wiped = options.policy.keepHooks = true;
    const auto runOnce = [&](bool offlineOnly, FakeHost& host) {
        auto o = options;
        o.offlineOnly = offlineOnly;
        Pipeline pipeline(host, o);
        Request request;
        request.plugins = plugins;
        pipeline.Start(std::move(request));
        Check(WaitFinished(pipeline), "offline only: a launch finishes");
        return pipeline.Report();
    };
    FakeHost game;
    const auto miss = runOnce(true, game);
    Check(!miss.ok && miss.offlineMiss && !miss.sessionHit && miss.error.find("RuntimeBakerOffline") != std::string::npos,
          "offline only: no finished session, the game stops and names the tool: " + miss.error);
    Check(miss.cellsKept == 0 && miss.cellsBaked == 0 && miss.sessionSaves == 0 && game.Publishes() == 0, "offline only: nothing planned, baked, saved or published");
    FakeHost toolHost;
    const auto baked = runOnce(false, toolHost);
    Check(baked.ok && !baked.sessionHit && baked.cellsKept == 1, "offline only: the tool's run plans and saves the session");
    FakeHost later;
    const auto hit = runOnce(true, later);
    Check(hit.ok && hit.sessionHit && !hit.offlineMiss && later.Publishes() >= 1 && later.Latest() && later.Latest()->Find(synth::kCell),
          "offline only: the next launch serves the tool's session: " + hit.sessionMissReason);
    Remove(scratch);
}

// Workshop edits settle per cell: each edit starts the wait over, a quiet cell is handed out once, cell 0 never.
void TestSettlementEdits() {
    pipeline::SettlementEdits edits(10000);
    Check(edits.Empty() && edits.Due(50000).empty(), "nothing edited");
    edits.Note(0xDD60, 1000);
    edits.Note(0xDD61, 2000);
    edits.Note(0, 2000);
    Check(edits.Size() == 2, "two cells wait; cell 0 is ignored");
    Check(edits.Due(10999).empty(), "not quiet long enough");
    edits.Note(0xDD60, 9000);  // the player goes on building there
    Check(edits.Due(12000) == std::vector<std::uint32_t>{0xDD61}, "the quiet cell only");
    Check(edits.Size() == 1 && edits.Due(18999).empty(), "the busy one waits from its last edit");
    Check(edits.Due(19000) == std::vector<std::uint32_t>{0xDD60}, "then it is due");
    Check(edits.Empty(), "handed out once");
    edits.Note(0xDD5E, 5000);
    edits.Clear();
    Check(edits.Empty() && edits.Due(100000).empty(), "a load clears what waits");
}

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    main_thread::Bind(GetCurrentThreadId());
    if (argc == 5 && std::wstring_view(argv[1]) == L"--measure") return Measure(argv[2], argv[3], argv[4]);
    const auto temp = fs::temp_directory_path() / L"FObjFO4PipelineTest Ünï";
    TestPolicy();
    TestEngineFiles();
    TestLz4();
    TestPlanKeys();
    TestTomeMembers();
    TestChunkKeyAdded();
    TestCache(temp / L"cache");
    TestPlanDiskNames();
    TestSettlementEdits();
    TestScanFailureHolds(temp / L"hold");
    TestEarlyPlansVersion(temp / L"early");
    TestReplacedMeshes(temp / L"replaced");
    TestWorkshopRule(temp / L"workshoprule");
    TestEarlySave(temp / L"earlysave");
    TestGameOptions(temp / L"gameoptions");
    TestOfflineOnly(temp / L"offlineonly");
    TestScaledFlow(temp / L"scaledflow");
    TestSettlementSession(temp / L"settlesession");
    TestEarlySettlementTable(temp / L"earlysettle");
    TestSwapRows(temp / L"swaprows");
    TestVrLoadOrder(temp / L"vrorder");
    Remove(temp);
    if (argc == 4 && std::wstring_view(argv[1]) == L"--real") {
        Faults().ResetForTest();
        TestReal(argv[2], argv[3]);
    } else if (argc == 3 && std::wstring_view(argv[1]) == L"--workshop-rule") {
        // Diagnostic: what the workshop rule leaves out for a load order list, and the builds it changes per class (a wiped or stale
        // cell becomes a reshape; an intact one keeps the engine's build, which a vanilla CK bake should never hold such refs in).
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        Check(scan::ReadExplicitList(argv[2], plugins, &error), std::string("the load order list reads: ") + error);
        scan::ScanRequest request;
        request.plugins = plugins;
        const auto t0 = std::chrono::steady_clock::now();
        const auto scanned = scan::RunScan(request);
        Check(scanned.ok, std::string("the load order scans: ") + scanned.error);
        auto world = scanned.ok ? scan::LoadWorld(request, nullptr, &error) : nullptr;
        Check(world != nullptr, std::string("the world loads: ") + error);
        if (world) {
            const auto t1 = std::chrono::steady_clock::now();
            umbra::PluginExtras extras;
            Check(extras.Read(*world, &error), std::string("the recipes read: ") + error);
            umbra::WorkshopRuleStats rule;
            const auto ruled = umbra::WorkshopRuleRefs(*world, extras, &rule);
            const auto seconds = [](auto a, auto b) { return std::chrono::duration<double>(b - a).count(); };
            std::printf("%zu plugins, scan + world %.2f s; workshop rule %.2f s: %u craftable bases, %u workshops, %u build areas, %u refs\n", plugins.size(),
                        seconds(t0, t1), seconds(t1, std::chrono::steady_clock::now()), rule.craftable, rule.workshops, rule.buildAreas, rule.refs);
            std::map<std::string, std::array<std::uint32_t, 3>> byClass;  // class -> cells with a build, cells the rule changes, refs it takes out
            std::uint32_t shown = 0;
            for (const auto& report : scanned.cells) {
                if (!NeedsDrift(report)) continue;
                const std::int32_t source = report.lostFile >= 0 ? report.lostFile : report.xcriFile;
                if (source < 0) continue;
                auto& row = byClass[std::string(scan::Name(report.cls))];
                ++row[0];
                const auto d = scan::CheckXcriDrift(*world, report.cell, static_cast<scan::u32>(source), &ruled);
                if (!d.workshop) continue;
                ++row[1];
                row[2] += d.workshop;
                if (shown++ < 40) {
                    const auto copies = world->CopiesOf(report.cell);
                    const std::string edid = copies.empty() ? std::string() : std::string(world->Str(world->cells[copies.back()].edidOff));
                    std::printf("  %08X %-28s %-8s %4u of %4u refs out (%u changed)\n", report.cell, edid.c_str(), std::string(scan::Name(report.cls)).c_str(), d.workshop,
                                d.refs, d.changed);
                }
            }
            for (const auto& [cls, row] : byClass) std::printf("%-10s %5u cells with a build, %4u changed by the rule, %6u refs out\n", cls.c_str(), row[0], row[1], row[2]);
        }
    } else if (argc == 3 && std::wstring_view(argv[1]) == L"--stale-previs") {
        // Diagnostic: the cells whose previs lists objects a plugin changed after it was baked, for a load order list.
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        Check(scan::ReadExplicitList(argv[2], plugins, &error), std::string("the load order list reads: ") + error);
        scan::ScanRequest request;
        request.plugins = plugins;
        scan::ScanStats stats;
        const auto world = scan::LoadWorld(request, &stats, &error);
        Check(world != nullptr, std::string("the world loads: ") + error);
        if (world) {
            std::uint32_t refs = 0;
            const auto cells = StalePrevisCells(*world, &refs);
            std::printf("stale previs: %zu cells, %u objects\n", cells.size(), refs);
            for (std::size_t i = 0; i < cells.size() && i < 40; ++i) std::printf("  %08X\n", cells[i]);
        }
    } else if (argc == 5 && std::wstring_view(argv[1]) == L"--settlement") {
        // A settlement snapshot on real data: eight of the cell's own statics, labelled as player-built (FF ids). Four are lifted
        // 3000 units into keys of their own, four stay where they are, on keys the engine's data names, and go into keys beside
        // those. The worker bakes only the new keys, keeps the engine's first and untouched, and bakes the block's tome.
        Faults().ResetForTest();
        const fs::path work = argv[2];
        const auto cell = static_cast<std::uint32_t>(std::wcstoul(argv[4], nullptr, 16));
        Remove(work);
        std::error_code ec;
        fs::create_directories(work, ec);
        Logger::Options logOptions;
        logOptions.countersInterval = std::chrono::seconds(0);
        Log().Open(work, L"pipeline-settlement", "pipeline settlement test", logOptions);
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        Check(scan::ReadExplicitList(argv[3], plugins, &error), std::string("the load order list reads: ") + error);
        scan::ScanRequest request;
        request.plugins = plugins;
        scan::ScanStats stats;
        const auto world = scan::LoadWorld(request, &stats, &error);
        Check(world != nullptr, std::string("the world loads: ") + error);
        if (!world) return 1;
        SettlementSnapshot snapshot;
        snapshot.cell = cell;
        std::uint32_t engineKeys = 0;
        for (const auto ci : world->CopiesOf(cell)) {
            const auto x = world->Xcri(world->cells[ci]);
            if (!x.Valid() || !x.refCount) continue;
            engineKeys = x.keyCount;
            snapshot.refs.clear();
            for (std::uint32_t i = 0; i < x.refCount && snapshot.refs.size() < 8; ++i) {
                const auto win = world->WinnerOf(x.PairRef(i));
                if (win < 0) continue;
                const auto& rec = world->refs[static_cast<std::size_t>(win)];
                BuiltRef b;
                b.ref = 0xFF000800u + static_cast<std::uint32_t>(snapshot.refs.size());
                b.base = rec.base;
                b.materialSwap = rec.xmsp;
                std::copy(std::begin(rec.pos), std::end(rec.pos), b.position);
                if (snapshot.refs.size() % 2 == 0) b.position[2] += 3000.0f;
                std::copy(std::begin(rec.rot), std::end(rec.rot), b.rotation);
                b.scale = rec.scale;
                snapshot.refs.push_back(b);
            }
        }
        Check(snapshot.refs.size() == 8, "eight statics of the cell to copy");
        Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("")), "plugins.txt stand-in");
        Options options;
        options.cacheRoot = work / L"cache";
        options.dataRoot = plugins.front().path.parent_path();
        options.pluginsTxt = work / L"plugins.txt";
        options.policy.serveFiles = options.policy.tomes = true;
        options.previs = true;
        options.previsThreads = 6;
        options.settlements = true;
        FakeHost host;
        Pipeline pipeline(host, options);
        Request start;
        start.plugins = plugins;
        pipeline.Start(std::move(start));
        Check(WaitFinished(pipeline), "settlement: the main run finishes");
        const auto publishedBefore = host.Publishes();
        pipeline.SubmitSettlement(snapshot);
        const auto end = std::chrono::steady_clock::now() + std::chrono::minutes(15);
        while (pipeline.SettlementsDone() == 0 && std::chrono::steady_clock::now() < end) Sleep(100);
        Check(pipeline.SettlementsDone() == 1, "settlement: the snapshot was taken");
        const auto table = host.Latest();
        Check(host.Publishes() > publishedBefore && table, "settlement: a table was published");
        const auto* plan = table ? table->Find(cell) : nullptr;
        Check(plan != nullptr, "settlement: the cell has a row");
        if (plan) {
            std::printf("settlement: %zu keys (%u the engine's), %zu refs, %zu files, tome %s\n", plan->keys.size(), engineKeys, plan->refs.size(), plan->files.size(),
                        table->FindVis(cell) ? "yes" : "no");
            Check(plan->keys.size() > engineKeys, "settlement: new keys after the engine's");
            Check(plan->refs.size() == 8, "settlement: all eight combined, the four on the engine's keys beside them");
            Check(plan->addedFrom == engineKeys, "settlement: the engine's keys first, none rebuilt");
            std::vector<std::uint32_t> mine(plan->keys.begin() + std::min<std::size_t>(engineKeys, plan->keys.size()), plan->keys.end());
            std::sort(mine.begin(), mine.end());
            Check(std::adjacent_find(mine.begin(), mine.end()) == mine.end() &&
                      std::none_of(mine.begin(), mine.end(), [&](std::uint32_t k) { return std::find(plan->keys.begin(), plan->keys.begin() + engineKeys, k) != plan->keys.begin() + engineKeys; }),
                  "settlement: every new key is one the engine's data does not name");
            Check(std::all_of(plan->refs.begin(), plan->refs.end(), [](const inject::PlanRef& r) { return r.keep3d && (r.form >> 24) == 0xFF; }),
                  "settlement: every row ref is a player-built one that keeps its 3D");
            Check(std::all_of(plan->refs.begin(), plan->refs.end(), [&](const inject::PlanRef& r) {
                      const auto it = std::find_if(snapshot.refs.begin(), snapshot.refs.end(), [&](const BuiltRef& b) { return b.ref == r.form; });
                      return it != snapshot.refs.end() && r.materialSwap == it->materialSwap && r.swapKnown && r.own3dInGame;
                  }), "settlement: every row ref carries the swap the snapshot read, known, and draws its own 3D in the game");
            Check(!plan->files.empty() && std::all_of(plan->files.begin(), plan->files.end(), [&](const inject::PlanFile& f) {
                      return !f.physics && std::find(plan->keys.begin() + engineKeys, plan->keys.end(), f.key) != plan->keys.end();
                  }), "settlement: files only for the new keys, no physics file");
            Check(table->FindVis(cell) != nullptr, "settlement: the block has a tome of ours");
        }
        pipeline.Stop();
        Sleep(1000);  // its settlement loop looks every 200 ms
        // The row and its tome are in the session: the next start serves them before the data load, and its worker keeps them.
        const auto early = LoadEarlyPlans(options);
        const auto kept = std::find_if(early.plans.begin(), early.plans.end(), [&](const inject::CellPlan& p) { return p.cell == cell; });
        Check(kept != early.plans.end() && kept->addedFrom == engineKeys && kept->refs.size() == 8, std::string("settlement: the next start serves the row before the data load: ") + early.why);
        Check(std::any_of(early.tomes.begin(), early.tomes.end(), [&](const inject::VisPlan& t) { return std::find(t.cells.begin(), t.cells.end(), cell) != t.cells.end(); }),
              "settlement: and its tome");
        FakeHost nextHost;
        Pipeline next(nextHost, options);
        Request again;
        again.plugins = plugins;
        next.Start(std::move(again));
        Check(WaitFinished(next), "settlement: the next launch finishes");
        const auto nextTable = nextHost.Latest();
        const auto* nextRow = nextTable ? nextTable->Find(cell) : nullptr;
        Check(next.Report().sessionHit && nextRow && nextRow->addedFrom == engineKeys && nextTable->FindVis(cell),
              std::string("settlement: the next launch takes the session with the row and its tome: ") + next.Report().sessionMissReason);
        next.Stop();
    } else if (argc == 5 && std::wstring_view(argv[1]) == L"--settlement-previs") {
        // A settlement snapshot taken while the main run's previs phase bakes the tome of the settlement's own block: the other cells
        // of its block are listed (their rows want that tome), and the snapshot (eight of the cell's statics as player-built, as in
        // --settlement) is handed over when the main run builds that block's scene. The worker takes it between its tomes, bakes the
        // row and the block's tome with it, and builds the block again once the bake that started first ends: the published tome is
        // the settlement's.
        Faults().ResetForTest();
        const fs::path work = argv[2];
        const auto cell = static_cast<std::uint32_t>(std::wcstoul(argv[4], nullptr, 16));
        Remove(work);
        std::error_code ec;
        fs::create_directories(work, ec);
        Logger::Options logOptions;
        logOptions.countersInterval = std::chrono::seconds(0);
        Log().Open(work, L"pipeline-settlement-previs", "pipeline settlement during previs test", logOptions);
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        Check(scan::ReadExplicitList(argv[3], plugins, &error), std::string("the load order list reads: ") + error);
        scan::ScanRequest request;
        request.plugins = plugins;
        scan::ScanStats stats;
        const auto world = scan::LoadWorld(request, &stats, &error);
        Check(world != nullptr, std::string("the world loads: ") + error);
        if (!world) return 1;
        const auto block = umbra::BlockOf(*world, cell);
        Check(block.valid && !block.interior && block.cells.size() > 1, std::format("an exterior block with more cells than the settlement's: {}", block.error));
        SettlementSnapshot snapshot;
        snapshot.cell = cell;
        for (const auto ci : world->CopiesOf(cell)) {
            const auto x = world->Xcri(world->cells[ci]);
            if (!x.Valid() || !x.refCount) continue;
            snapshot.refs.clear();
            for (std::uint32_t i = 0; i < x.refCount && snapshot.refs.size() < 8; ++i) {
                const auto win = world->WinnerOf(x.PairRef(i));
                if (win < 0) continue;
                const auto& rec = world->refs[static_cast<std::size_t>(win)];
                BuiltRef b;
                b.ref = 0xFF000800u + static_cast<std::uint32_t>(snapshot.refs.size());
                b.base = rec.base;
                b.materialSwap = rec.xmsp;
                std::copy(std::begin(rec.pos), std::end(rec.pos), b.position);
                if (snapshot.refs.size() % 2 == 0) b.position[2] += 3000.0f;
                std::copy(std::begin(rec.rot), std::end(rec.rot), b.rotation);
                b.scale = rec.scale;
                snapshot.refs.push_back(b);
            }
        }
        Check(snapshot.refs.size() == 8, "eight statics of the cell to copy");
        Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("")), "plugins.txt stand-in");
        Options options;
        options.cacheRoot = work / L"cache";
        options.dataRoot = plugins.front().path.parent_path();
        options.pluginsTxt = work / L"plugins.txt";
        for (const auto c : block.cells)
            if (c != cell) options.policy.listed.push_back(c);
        options.policy.keepHooks = options.policy.serveFiles = options.policy.tomes = true;
        options.previs = true;
        options.previsThreads = 4;
        options.previsMenuThreads = 4;
        options.settlements = true;
        // Worker thread: the scenes of the block's tomes in the order they were built.
        struct Scene {
            std::string folder;
            bool settlement;
            std::uint32_t settlementsDone;
        };
        std::vector<Scene> scenes;
        Pipeline* running = nullptr;
        options.testTomeScene = [&](const inject::VisPlan& tome, bool settlement) {
            if (tome.root != block.rootCell) return;
            scenes.push_back({tome.folder, settlement, running ? running->SettlementsDone() : 0u});
            if (scenes.size() == 1 && !settlement && running) running->SubmitSettlement(snapshot);
        };
        FakeHost host;
        Pipeline pipeline(host, options);
        running = &pipeline;
        Request start;
        start.plugins = plugins;
        pipeline.Start(std::move(start));
        Check(WaitFinished(pipeline), "settlement during previs: the main run finishes");
        const auto& report = pipeline.Report();
        std::printf("settlement during previs: %u cells baked, %u tomes wanted, %u baked, %u reused, %u refused; %zu scenes of block %08X:\n", report.cellsBaked, report.tomesWanted,
                    report.tomesBaked, report.tomesReused, report.tomesRefused, scenes.size(), block.rootCell);
        for (const auto& s : scenes) std::printf("  %s %s (%u settlements done)\n", s.folder.c_str(), s.settlement ? "settlement" : "main run", s.settlementsDone);
        Check(report.ok && report.cellsBaked >= 1, "settlement during previs: the main run bakes a cell of the block");
        Check(pipeline.SettlementsDone() == 1, "settlement during previs: the snapshot was taken within the main run");
        Check(scenes.size() == 3 && !scenes[0].settlement && scenes[1].settlement && !scenes[2].settlement,
              "settlement during previs: the main run's scene, the settlement's, then the main run's again");
        if (scenes.size() == 3) {
            Check(scenes[0].folder != scenes[1].folder, "settlement during previs: the settlement's chunks change the block's scene");
            Check(scenes[2].folder == scenes[1].folder && scenes[2].settlementsDone == 1, "settlement during previs: the block built again holds the settlement's chunks");
        }
        const auto table = host.Latest();
        const auto* plan = table ? table->Find(cell) : nullptr;
        const auto* vis = table ? table->FindVis(cell) : nullptr;
        Check(plan != nullptr && plan->refs.size() == 8, "settlement during previs: the cell has its settlement row");
        Check(vis != nullptr && !scenes.empty() && vis->folder == scenes[1].folder, "settlement during previs: the published tome is the settlement's");
        Check(report.tomesRefused == 0, "settlement during previs: no tome refused");
        pipeline.Stop();
        Sleep(1000);
    } else if (argc == 4 && std::wstring_view(argv[1]) == L"--previs-stale") {
        // bClassStalePrevis alone on a real load order: every block with stale previs gets a tome, none fails.
        Faults().ResetForTest();
        const fs::path work = argv[2];
        Remove(work);
        std::error_code ec;
        fs::create_directories(work, ec);
        Logger::Options logOptions;
        logOptions.countersInterval = std::chrono::seconds(0);
        Log().Open(work, L"pipeline-previs-stale", "pipeline stale previs test", logOptions);
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        Check(scan::ReadExplicitList(argv[3], plugins, &error), std::string("the load order list reads: ") + error);
        Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("")), "plugins.txt stand-in");
        Options options;
        options.cacheRoot = work / L"cache";
        options.dataRoot = plugins.empty() ? fs::path() : plugins.front().path.parent_path();
        options.pluginsTxt = work / L"plugins.txt";
        options.policy.serveFiles = options.policy.tomes = options.policy.previsStale = true;
        options.previs = true;
        options.previsThreads = 6;
        std::shared_ptr<const inject::PlanTable> table;
        const auto r = RunOnce("stale previs", options, plugins, &table, nullptr, nullptr, false);
        std::printf("stale previs: %u wanted, %u baked, %u reused, %u refused in %.1f s\n", r.tomesWanted, r.tomesBaked, r.tomesReused, r.tomesRefused, r.previsSeconds);
        Check(r.ok && r.tomesWanted > 0 && r.tomesBaked == r.tomesWanted && r.tomesRefused == 0, "stale previs: every wanted tome is baked");
        Check(table && table->VisPlans().size() == r.tomesWanted, "stale previs: the table holds them");
    } else if (argc == 4 && std::wstring_view(argv[1]) == L"--nif-info") {
        // Diagnostic: every shape of the archive entries whose name holds the text, as the baker's scene walk sees it.
        bake::Ba2Archive ba2;
        std::string error;
        if (!ba2.Open(Utf8(std::wstring_view(argv[2])), &error)) {
            std::printf("%s\n", error.c_str());
            return 1;
        }
        const std::string filter = Utf8(std::wstring_view(argv[3]));
        for (const auto& [name, entry] : ba2.Entries()) {
            if (name.find(filter) == std::string::npos) continue;
            std::vector<std::uint8_t> data;
            if (!ba2.Read(entry, data, &error)) continue;
            try {
                const auto nif = bake::NifFile::Parse(std::move(data));
                std::map<std::string, int> types;
                for (std::int32_t b = 0; b < static_cast<std::int32_t>(nif.BlockCount()); ++b) ++types[std::string(nif.BlockType(b))];
                std::string list;
                for (const auto& [t, n] : types) list += std::format(" {}x{}", t, n);
                std::printf("%s:%s\n", name.c_str(), list.c_str());
                for (const auto& sc : bake::WalkScene(nif)) {
                    std::string path;
                    for (const auto& n : sc.path) path += "/" + n;
                    std::printf("  shape %d %s '%s' skinned %d hidden %d controlled %d billboard %d, %u verts, vdesc %016llX, world scale %g t (%.1f %.1f %.1f), path %s\n", sc.block,
                                sc.type.c_str(), sc.name.c_str(), sc.skinned ? 1 : 0, sc.hidden ? 1 : 0, sc.controlled ? 1 : 0, sc.billboard ? 1 : 0, sc.shape.nverts,
                                static_cast<unsigned long long>(sc.shape.vdesc), sc.world.s, sc.world.t.x, sc.world.t.y, sc.world.t.z, path.c_str());
                }
            } catch (const std::exception& e) {
                std::printf("%s: %s\n", name.c_str(), e.what());
            }
        }
    } else if (argc >= 3 && std::wstring_view(argv[1]) == L"--chunk-check") {
        // Diagnostic: every merged chunk of these _OC.nif files (or, with "ba2=<archive>" then "filter=<text>", of the archive's
        // entries whose name holds the text): the shape's vertex format against each packed object's, where each object's vertices
        // land against its instance bounds, its triangle indices and LOD lists, and the vertex count after instancing.
        std::size_t allMixed = 0, allMixedMulti = 0, allObjects = 0, allMulti = 0, files = 0, allChunks = 0, allInstanced = 0, allHetero = 0, allHeteroInstanced = 0, allLodObjects = 0, allLod0Empty = 0, allIndexUnits = 0, allTriUnits = 0, lodSamples = 0, flagChunks = 0, leafChunks = 0, treeChunks = 0, treeNoColours = 0, treeSamples = 0, treeUnderLeaf = 0, oddInstances = 0, oddSamples = 0, nonCanonical = 0, nonCanonicalMulti = 0, canonSamples = 0;
        std::uint64_t maxInstVerts = 0, maxInstUnique = 0, maxInstInstances = 0, maxInstIndices = 0, maxInstTris = 0;
        std::size_t instScaled = 0, flatScaled = 0;
        std::size_t extentSamples = 0;
        std::size_t oddShapeXf = 0, shapeXfSeen = 0, shapeXfSamples = 0;
        std::size_t physicsSystems = 0, physicsUnreadable = 0, physicsMoving = 0, movingSamples = 0;
        std::size_t effectChunks = 0, effectInstanced = 0, effectSamples = 0;
        std::size_t meshLodChunks = 0, meshLodZero = 0, meshLodZeroFlat = 0, lodZeroSamples = 0;
        std::string maxVertsAt;
        double minScale = 1e30, maxScale = 0, worstOrtho = 0;
        std::array<std::size_t, 32> flags1Bits{}, flags2Bits{};
        const auto check = [&](const std::string& label, std::vector<std::uint8_t> data, bool quiet) {
            ++files;
            try {
                const auto nif = bake::NifFile::Parse(std::move(data));
                std::size_t shapes = 0, mixed = 0, wild = 0, badIndex = 0;
                std::size_t chunkIndex = 0;
                // The key's collision: a body that is not static moves with the physics and takes its node along.
                for (const auto& cn : bake::WalkCollision(nif)) {
                    if (cn.blob.empty()) continue;
                    ++physicsSystems;
                    std::string herr;
                    const auto sum = bake::ReadHavokSummary(cn.blob, &herr);
                    if (!sum) {
                        ++physicsUnreadable;
                        continue;
                    }
                    std::size_t moving = 0;
                    for (const auto& body : sum->bodies)
                        if (!body.Static()) ++moving;
                    if (moving) {
                        ++physicsMoving;
                        if (movingSamples < 6) {
                            ++movingSamples;
                            std::printf("  moving collision %s node %d '%s' root %d: %zu of %zu bodies not static\n", label.c_str(), cn.node, cn.name.c_str(), cn.root ? 1 : 0, moving,
                                        sum->bodies.size());
                        }
                    }
                }
                std::unordered_map<std::int32_t, bool> underLeafNode;  // shape block -> a BSLeafAnimNode above it
                for (const auto& sc : bake::WalkScene(nif)) underLeafNode[sc.block] = sc.leafNode >= 0;
                for (std::int32_t b = 0; b < static_cast<std::int32_t>(nif.BlockCount()); ++b) {
                    const auto type = nif.BlockType(b);
                    if (type != "BSTriShape" && type != "BSMeshLODTriShape") continue;
                    const auto t = bake::ReadTriShape(nif, b);
                    for (const std::int32_t x : t.av.net.extras) {
                        if (!nif.BlockType(x).starts_with("BSPackedCombined")) continue;
                        const auto pe = bake::ReadPackedExtra(nif, x);
                        ++shapes;
                        // The shape's vertex count and triangle indices are 16 bit: every instance's copy of each object counts.
                        std::uint64_t expanded = 0;
                        for (const auto& o : pe.objects) expanded += std::uint64_t{o.nverts} * o.instances.size();
                        if (expanded > 0xFFFF || t.nverts != (expanded & 0xFFFF))
                            std::printf("  %s block %d: %zu objects, %llu vertices after instancing, the shape says %u, triangles %u%s\n",
                                        label.c_str(), b, pe.objects.size(),
                                        static_cast<unsigned long long>(expanded), t.nverts, t.ntris, expanded > 0xFFFF ? "  OVER 65535" : "");
                        std::size_t objectIndex = 0;
                        if (t.meshLod) {
                            ++meshLodChunks;
                            bool multi = false;
                            for (const auto& o : pe.objects) multi = multi || o.instances.size() > 1;
                            const bool inst = pe.nverts > 63 && pe.ntris > 95 && multi;
                            if (t.lodSizes[0] == 0) {
                                ++meshLodZero;
                                if (!inst) ++meshLodZeroFlat;
                                if (lodZeroSamples < 6) {
                                    ++lodZeroSamples;
                                    std::printf("  lod0 zero %s block %d: lod sizes %u %u %u, ntris %u, %zu objects, %s\n", label.c_str(), b, t.lodSizes[0], t.lodSizes[1], t.lodSizes[2],
                                                t.ntris, pe.objects.size(), inst ? "instanced" : "flat");
                                }
                            }
                        }
                        {
                            // The chunk's world extent from its expanded vertices, and its material: an outsized chunk shows here.
                            double lo[3] = {1e30, 1e30, 1e30}, hi[3] = {-1e30, -1e30, -1e30};
                            for (const auto& o : pe.objects) {
                                const auto local = umbra::DecodePositionsCk(o.vdesc, o.vertices, o.nverts);
                                for (const auto& in : o.instances)
                                    for (std::size_t v = 0; v + 2 < local.size(); v += 3) {
                                        const double x0 = local[v], y0 = local[v + 1], z0 = local[v + 2];
                                        const double w[3] = {in.t[0] + in.s * (in.r[0] * x0 + in.r[1] * y0 + in.r[2] * z0), in.t[1] + in.s * (in.r[3] * x0 + in.r[4] * y0 + in.r[5] * z0),
                                                             in.t[2] + in.s * (in.r[6] * x0 + in.r[7] * y0 + in.r[8] * z0)};
                                        for (int k = 0; k < 3; ++k) lo[k] = std::min(lo[k], w[k]), hi[k] = std::max(hi[k], w[k]);
                                    }
                            }
                            const double extent = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]});
                            if (std::getenv("FOBJ_CHUNK_TABLE")) {
                                bool multi = false, scaled = false;
                                std::size_t lodObjects = 0, emptyLod0 = 0, instances = 0;
                                for (const auto& o : pe.objects) {
                                    multi = multi || o.instances.size() > 1;
                                    instances += o.instances.size();
                                    for (const auto& in : o.instances) scaled = scaled || std::abs(in.s - 1.0f) > 1e-3f;
                                    if (o.triCount[1] || o.triCount[2]) {
                                        ++lodObjects;
                                        if (!o.triCount[0]) ++emptyLod0;
                                    }
                                }
                                const bool inst = pe.nverts > 63 && pe.ntris > 95 && multi;
                                std::string material = "?";
                                if (nif.Valid(t.shader)) {
                                    try {
                                        material = bake::ReadShader(nif, t.shader).name;
                                    } catch (...) {
                                    }
                                }
                                const auto slash = material.find_last_of("\\/");
                                const bool hasInst = !pe.objects.empty() && !pe.objects.front().instances.empty();
                                const auto& in0 = hasInst ? pe.objects.front().instances.front() : bake::PackedInstance{};
                                std::printf("  chunk %3zu block %4d %-40s objects %2zu instances %3zu %s%s lod %zu/%zu extent %5.0f verts %u tris %u type %s | vdesc %016llX obj %016llX | shape t %.0f %.0f %.0f | inst t %.0f %.0f %.0f s %.3f\n",
                                            chunkIndex, b, (slash == std::string::npos ? material : material.substr(slash + 1)).c_str(), pe.objects.size(), instances,
                                            inst ? "INST " : "flat ", scaled ? "scaled" : "      ", emptyLod0, lodObjects, extent, pe.nverts, pe.ntris, std::string(nif.BlockType(b)).c_str(),
                                            static_cast<unsigned long long>(t.vdesc), static_cast<unsigned long long>(pe.objects.empty() ? 0 : pe.objects.front().vdesc), t.av.xf.t.x,
                                            t.av.xf.t.y, t.av.xf.t.z, in0.t[0], in0.t[1], in0.t[2], in0.s);
                            }
                            ++chunkIndex;
                            // The shape's own transform and bound as written: instance data is world space, so anything but a plain
                            // transform moves the chunk.
                            {
                                const auto& sx = t.av.xf;
                                double rotErr = 0;
                                for (int i = 0; i < 3; ++i)
                                    for (int j = 0; j < 3; ++j) rotErr = std::max(rotErr, std::abs(sx.r[i * 3 + j] - (i == j ? 1.0 : 0.0)));
                                const bool plain = std::abs(sx.s - 1.0) < 1e-4 && rotErr < 1e-4;
                                if (!plain) ++oddShapeXf;
                                ++shapeXfSeen;
                                if (!plain && shapeXfSamples < 6) {
                                    ++shapeXfSamples;
                                    std::printf("  shape transform %s block %d: scale %g, rotation off identity by %.4f, translation (%.1f %.1f %.1f), bound centre (%.1f %.1f %.1f) radius %.1f\n",
                                                label.c_str(), b, sx.s, rotErr, sx.t.x, sx.t.y, sx.t.z, t.centre[0], t.centre[1], t.centre[2], t.radius);
                                }
                            }
                            std::string material = "?";
                            if (nif.Valid(t.shader)) {
                                try {
                                    material = bake::ReadShader(nif, t.shader).name;
                                } catch (...) {
                                }
                            }
                            if (extent > 2000 || (!quiet && extentSamples < 4 && extent > 1000)) {
                                ++extentSamples;
                                std::printf("  large chunk %s block %d: extent %.0f (%.0f..%.0f, %.0f..%.0f, %.0f..%.0f), %zu objects, material %s, AV flags %08X\n", label.c_str(), b,
                                            extent, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], pe.objects.size(), material.c_str(), t.av.flags);
                            }
                        }
                        {
                            // Shader flags and the leaf animation floats of each chunk (the header's two values after the counts).
                            ++flagChunks;
                            float leaf[2]{};
                            std::memcpy(&leaf[0], &pe.unknown1, 4);
                            std::memcpy(&leaf[1], &pe.unknown2, 4);
                            if (leaf[0] != 0.0f || leaf[1] != 0.0f) ++leafChunks;
                            const bool colours = ((pe.vdesc >> 44) & 0x20) != 0;
                            if (nif.Valid(t.shader) && nif.BlockType(t.shader) == "BSEffectShaderProperty") {
                                ++effectChunks;
                                const auto sh = bake::ReadShader(nif, t.shader);
                                bool multi = false;
                                for (const auto& o : pe.objects) multi = multi || o.instances.size() > 1;
                                const bool inst = pe.nverts > 63 && pe.ntris > 95 && multi;
                                if (inst) ++effectInstanced;
                                if (effectSamples < 10) {
                                    ++effectSamples;
                                    std::printf("  effect chunk %s block %d: material %s, flags %08X %08X, shape vdesc %016llX, object vdesc %016llX, %zu objects, header %u verts %u tris%s, alpha %d\n",
                                                label.c_str(), b, sh.name.c_str(), sh.flags1, sh.flags2, static_cast<unsigned long long>(t.vdesc),
                                                static_cast<unsigned long long>(pe.objects.empty() ? 0 : pe.objects.front().vdesc), pe.objects.size(), pe.nverts, pe.ntris,
                                                inst ? " INSTANCED" : "", nif.Valid(t.alpha) ? 1 : 0);
                                }
                            }
                            if (nif.Valid(t.shader) && nif.BlockType(t.shader) == "BSLightingShaderProperty") {
                                const auto sh = bake::ReadShader(nif, t.shader);
                                for (int bit = 0; bit < 32; ++bit) {
                                    if (sh.flags1 & (1u << bit)) ++flags1Bits[bit];
                                    if (sh.flags2 & (1u << bit)) ++flags2Bits[bit];
                                }
                                const bool treeAnim = (sh.flags2 & (1u << 29)) != 0;
                                if (treeAnim) {
                                    ++treeChunks;
                                    if (underLeafNode[b]) ++treeUnderLeaf;
                                    if (!colours) ++treeNoColours;
                                    if (treeSamples < 8) {
                                        ++treeSamples;
                                        std::printf("  tree-anim chunk %s block %d: material %s, leaf %.4f %.4f, colours %d, %zu objects, header %u verts\n", label.c_str(), b,
                                                    sh.name.c_str(), leaf[0], leaf[1], colours ? 1 : 0, pe.objects.size(), pe.nverts);
                                    }
                                }
                            }
                        }
                        {
                            // The instanced build (ShouldUseMergeInstancing: header counts over 63 and 95, an object with more than one
                            // instance) copies each object's vertices as they are into one buffer of one format.
                            std::set<std::uint64_t> descs;
                            bool multi = false;
                            for (const auto& o : pe.objects) {
                                descs.insert(o.vdesc);
                                multi = multi || o.instances.size() > 1;
                            }
                            const bool instanced = pe.nverts > 63 && pe.ntris > 95 && multi;
                            if (instanced) {
                                std::uint64_t unique = 0, instances = 0, indices = 0;
                                for (const auto& o : pe.objects) {
                                    unique += o.nverts;
                                    instances += o.instances.size();
                                    indices += std::uint64_t{o.triCount[0] + o.triCount[1] + o.triCount[2]} * 3 * o.instances.size();
                                }
                                if (pe.nverts > maxInstVerts) { maxInstVerts = pe.nverts; maxVertsAt = label + std::format(" block {}", b); }
                                maxInstUnique = std::max<std::uint64_t>(maxInstUnique, unique);
                                maxInstInstances = std::max<std::uint64_t>(maxInstInstances, instances);
                                maxInstIndices = std::max<std::uint64_t>(maxInstIndices, indices);
                                maxInstTris = std::max<std::uint64_t>(maxInstTris, pe.ntris);
                                bool scaled = false;
                                for (const auto& o : pe.objects)
                                    for (const auto& in : o.instances) scaled = scaled || std::abs(in.s - 1.0f) > 1e-3f;
                                if (scaled) ++instScaled;
                            } else {
                                bool scaled = false;
                                for (const auto& o : pe.objects)
                                    for (const auto& in : o.instances) scaled = scaled || std::abs(in.s - 1.0f) > 1e-3f;
                                if (scaled) ++flatScaled;
                            }
                            ++allChunks;
                            if (instanced) ++allInstanced;
                            if (descs.size() > 1) {
                                ++allHetero;
                                if (instanced) ++allHeteroInstanced;
                                if (!quiet || instanced) {
                                    std::string list;
                                    for (const auto d : descs) list += std::format(" {:016X}", d);
                                    std::printf("  %s block %d: %zu objects in %zu vertex formats:%s%s (header %u verts %u tris)\n", label.c_str(), b, pe.objects.size(), descs.size(),
                                                list.c_str(), instanced ? "  INSTANCED" : "", pe.nverts, pe.ntris);
                                }
                            }
                        }
                        for (const auto& o : pe.objects) {
                            const bool formatDiffers = o.vdesc != t.vdesc;
                            if (formatDiffers) ++mixed;
                            ++allObjects;
                            if (o.instances.size() > 1) ++allMulti;
                            if (formatDiffers) ++allMixed;
                            if (formatDiffers && o.instances.size() > 1) ++allMixedMulti;
                            const auto asDrawn = umbra::DecodePositionsCk(t.vdesc, o.vertices, o.nverts);
                            const auto asOwn = umbra::DecodePositionsCk(o.vdesc, o.vertices, o.nverts);
                            double worst = 0.0;
                            for (const auto& in : o.instances) {
                                for (std::size_t v = 0; v + 2 < asOwn.size(); v += 3) {
                                    const double x0 = asOwn[v], y0 = asOwn[v + 1], z0 = asOwn[v + 2];
                                    const double wx = in.t[0] + in.s * (in.r[0] * x0 + in.r[1] * y0 + in.r[2] * z0);
                                    const double wy = in.t[1] + in.s * (in.r[3] * x0 + in.r[4] * y0 + in.r[5] * z0);
                                    const double wz = in.t[2] + in.s * (in.r[6] * x0 + in.r[7] * y0 + in.r[8] * z0);
                                    const double d = std::sqrt((wx - in.bound[0]) * (wx - in.bound[0]) + (wy - in.bound[1]) * (wy - in.bound[1]) +
                                                               (wz - in.bound[2]) * (wz - in.bound[2]));
                                    worst = std::max(worst, d / std::max(1.0, double(in.bound[3])));
                                }
                            }
                            // Triangle indices are the object's own (0 .. nverts-1); the LOD lists sit at their offsets in one buffer.
                            std::uint32_t maxIndex = 0;
                            const std::size_t ntri = o.triangles.size() / 6;
                            for (std::size_t q = 0; q < ntri * 3; ++q) {
                                std::uint16_t ix = 0;
                                std::memcpy(&ix, o.triangles.data() + q * 2, 2);
                                maxIndex = std::max<std::uint32_t>(maxIndex, ix);
                            }
                            bool lodOk = true;
                            for (std::size_t k = 0; k < 3; ++k)
                                if (o.triCount[k] && (o.triOffset[k] % 3 != 0 || std::uint64_t{o.triOffset[k]} / 3 + o.triCount[k] > ntri)) lodOk = false;  // offsets count indices
                            if (ntri && maxIndex >= o.nverts) {
                                ++badIndex;
                                std::printf("  %s block %d object %zu: triangle index %u, the object has %u vertices\n",
                                            label.c_str(), b, objectIndex, maxIndex, o.nverts);
                            }
                            if (!lodOk) {
                                ++badIndex;
                                std::printf("  %s block %d object %zu: LOD lists %u+%u %u+%u %u+%u past its %zu triangles (levels %u)\n",
                                            label.c_str(), b, objectIndex, o.triOffset[0], o.triCount[0],
                                            o.triOffset[1], o.triCount[1], o.triOffset[2], o.triCount[2], ntri, o.lodLevels);
                            }
                            // LOD lists: offset units as written (index units are 3 x the triangles before; triangle units 1 x).
                            if (o.triCount[1] || o.triCount[2]) {
                                ++allLodObjects;
                                if (o.triCount[0] == 0) ++allLod0Empty;
                                const std::uint64_t t0 = o.triCount[0], t1 = o.triCount[1];
                                if (o.triCount[1] && o.triOffset[1] == t0 * 3) ++allIndexUnits;
                                else if (o.triCount[1] && o.triOffset[1] == t0) ++allTriUnits;
                                else if (!o.triCount[1] && o.triCount[2] && o.triOffset[2] == (t0 + t1) * 3) ++allIndexUnits;
                                else if (!o.triCount[1] && o.triCount[2] && o.triOffset[2] == t0 + t1) ++allTriUnits;
                                if (lodSamples < 6 && (!quiet || allLodObjects <= 6)) {
                                    ++lodSamples;
                                    std::printf("  lod sample %s object %zu: levels %u counts %u %u %u offsets %u %u %u, %zu instances\n", label.c_str(), objectIndex, o.lodLevels,
                                                o.triCount[0], o.triCount[1], o.triCount[2], o.triOffset[0], o.triOffset[1], o.triOffset[2], o.instances.size());
                                }
                            }
                            // Instance transforms: scale, rotation orthonormality, finite values, palette scale.
                            for (const auto& in : o.instances) {
                                bool finite = std::isfinite(in.s) && std::isfinite(in.paletteScale);
                                for (const float v : in.r) finite = finite && std::isfinite(v);
                                for (const float v : in.t) finite = finite && std::isfinite(v);
                                double ortho = 0;
                                for (int i = 0; i < 3; ++i)
                                    for (int j = 0; j < 3; ++j) {
                                        double dot = 0;
                                        for (int k = 0; k < 3; ++k) dot += double(in.r[i * 3 + k]) * in.r[j * 3 + k];
                                        ortho = std::max(ortho, std::abs(dot - (i == j ? 1.0 : 0.0)));
                                    }
                                minScale = std::min(minScale, double(in.s));
                                maxScale = std::max(maxScale, double(in.s));
                                worstOrtho = std::max(worstOrtho, ortho);
                                if (!finite || ortho > 0.01 || in.s <= 0.001 || in.s > 50) {
                                    ++oddInstances;
                                    if (oddSamples < 8) {
                                        ++oddSamples;
                                        std::printf("  odd instance %s block %d object %zu: scale %g, orthonormality error %.4f, finite %d, palette %g, t (%.0f %.0f %.0f)\n", label.c_str(), b,
                                                    objectIndex, in.s, ortho, finite ? 1 : 0, in.paletteScale, in.t[0], in.t[1], in.t[2]);
                                    }
                                }
                            }
                            // The object's vertex layout against the standard one for its attributes: the instanced build copies the
                            // bytes into a buffer laid out by the chunk's (standard) desc.
                            {
                                const std::uint64_t canon = bake::vdesc::Canonical(bake::vdesc::Attributes(o.vdesc));
                                if (o.vdesc != canon) {
                                    ++nonCanonical;
                                    if (o.instances.size() > 1) ++nonCanonicalMulti;
                                    if (canonSamples < 8) {
                                        ++canonSamples;
                                        std::printf("  non-standard layout %s block %d object %zu: vdesc %016llX, standard %016llX, %zu instances, %u verts\n", label.c_str(), b, objectIndex,
                                                    static_cast<unsigned long long>(o.vdesc), static_cast<unsigned long long>(canon), o.instances.size(), o.nverts);
                                    }
                                }
                            }
                            if (worst > 1.5) ++wild;
                            if (worst > 1.5 || asOwn.size() / 3 != o.nverts)
                                std::printf("  %s block %d object %zu: %u verts, %zu instances, shape vdesc %016llX object vdesc %016llX, decoded %zu/%zu, worst %.1fx its bound\n",
                                            label.c_str(), b, objectIndex, o.nverts, o.instances.size(),
                                            static_cast<unsigned long long>(t.vdesc), static_cast<unsigned long long>(o.vdesc), asDrawn.size() / 3, asOwn.size() / 3, worst);
                            ++objectIndex;
                        }
                    }
                }
                if (!quiet || wild || badIndex) std::printf("%s: %zu chunks, %zu objects with another vertex format than their chunk, %zu objects drawn far outside their bound, %zu with bad triangles\n",
                            label.c_str(), shapes, mixed, wild, badIndex);
            } catch (const std::exception& e) {
                std::printf("%s: %s\n", label.c_str(), e.what());
            }
        };
        std::string archive, filter;
        for (int a = 2; a < argc; ++a) {
            const std::wstring_view arg(argv[a]);
            if (arg.starts_with(L"ba2=")) {
                archive = Utf8(arg.substr(4));
                continue;
            }
            if (arg.starts_with(L"filter=")) {
                filter = Utf8(arg.substr(7));
                bake::Ba2Archive ba2;
                std::string error;
                if (!ba2.Open(archive, &error)) {
                    std::printf("%s: %s\n", archive.c_str(), error.c_str());
                    continue;
                }
                std::vector<std::string> names;
                for (const auto& [name, entry] : ba2.Entries())
                    if (name.find(filter) != std::string::npos && name.ends_with("_oc.nif")) names.push_back(name);
                std::sort(names.begin(), names.end());
                for (const auto& name : names) {
                    std::vector<std::uint8_t> data;
                    if (ba2.Read(ba2.Entries().at(name), data, &error)) check(name, std::move(data), true);
                }
                continue;
            }
            const auto bytes = ReadWholeFile(argv[a], 256u << 20);
            if (!bytes) {
                std::printf("%s: not readable\n", Utf8(arg).c_str());
                continue;
            }
            check(Utf8(std::wstring_view(fs::path(argv[a]).filename().wstring())), std::vector<std::uint8_t>(bytes->begin(), bytes->end()), false);
        }
        std::printf("LOD shapes: %zu, %zu with LOD0 size 0 (%zu of them flat)\n", meshLodChunks, meshLodZero, meshLodZeroFlat);
        std::printf("effect-shader chunks: %zu, %zu of them built instanced\n", effectChunks, effectInstanced);
        std::printf("collision: %zu physics systems, %zu with a body that is not static, %zu unreadable\n", physicsSystems, physicsMoving, physicsUnreadable);
        std::printf("shape transforms: %zu of %zu chunks not plain (scale 1, identity rotation)\n", oddShapeXf, shapeXfSeen);
        std::printf("chunks with a scaled instance: %zu instanced, %zu built flat\n", instScaled, flatScaled);
        std::printf("instanced chunks, largest: %llu header verts (%s), %llu unique verts, %llu header tris, %llu instances, %llu indices\n", static_cast<unsigned long long>(maxInstVerts), maxVertsAt.c_str(), static_cast<unsigned long long>(maxInstUnique), static_cast<unsigned long long>(maxInstTris), static_cast<unsigned long long>(maxInstInstances), static_cast<unsigned long long>(maxInstIndices));
        std::printf("%zu objects with a non-standard vertex layout, %zu of them with more than one instance\n", nonCanonical, nonCanonicalMulti);
        std::printf("instances: scale %g..%g, worst orthonormality error %.5f, %zu odd\n", minScale, maxScale, worstOrtho, oddInstances);
        std::printf("%zu chunks: %zu with leaf floats, %zu with tree animation (flags2 bit 29), %zu of those without vertex colours\n", flagChunks, leafChunks, treeChunks, treeNoColours);
        std::printf("tree-animated chunks under a BSLeafAnimNode: %zu of %zu\n", treeUnderLeaf, treeChunks);
        std::string bits1, bits2;
        for (int bit = 0; bit < 32; ++bit) {
            if (flags1Bits[bit]) bits1 += std::format(" {}:{}", bit, flags1Bits[bit]);
            if (flags2Bits[bit]) bits2 += std::format(" {}:{}", bit, flags2Bits[bit]);
        }
        std::printf("flags1 bits (bit:chunks)%s\nflags2 bits (bit:chunks)%s\n", bits1.c_str(), bits2.c_str());
        std::printf("%zu objects with LOD lists (%zu with an empty LOD0); offsets in index units %zu, in triangle units %zu\n", allLodObjects, allLod0Empty, allIndexUnits, allTriUnits);
        std::printf("%zu chunks, %zu built instanced; %zu with objects in more than one vertex format, %zu of those instanced\n", allChunks, allInstanced, allHetero, allHeteroInstanced);
        std::printf("%zu files: %zu packed objects, %zu with more than one instance; %zu in another vertex format than their chunk, %zu of those with more than one instance\n",
                    files, allObjects, allMulti, allMixed, allMixedMulti);
    } else if (argc == 6 && std::wstring_view(argv[1]) == L"--early-plans") {
        // Diagnostic: the plans served before the data load from a real game folder and cache, as the plugin builds its options (the
        // INI's switches), with a budget long enough to finish: how long the source check takes, how many rows and tomes it serves.
        // Arguments: Data folder, RuntimeBaker.ini, local app data folder (plugins.txt under its Fallout4), Fallout4.ccc.
        GameSetup setup;
        setup.dataRoot = argv[2];
        setup.runtime = GameOf("og", setup.dataRoot);
        setup.localAppData = argv[4];
        setup.tomesServable = TomesMapped(setup.runtime);
        const auto loaded = LoadSettings(argv[3]);
        auto made = OptionsForGame(loaded.settings, setup);
        if (!made.error.empty()) {
            std::printf("options: %s\n", made.error.c_str());
            return 1;
        }
        Options& options = made.options;
        options.cccFile = argv[5];
        options.cacheRoot = fs::path(argv[4]) / L"RuntimeBaker";  // the lab's local app data (iCacheLocation=1), not this user's
        std::printf("cache %s, plugins.txt %s\n", Utf8(options.cacheRoot).c_str(), Utf8(options.pluginsTxt).c_str());
        for (const int budget : {250, 60000}) {
            options.earlySourceBudget = std::chrono::milliseconds(budget);
            const auto begin = std::chrono::steady_clock::now();
            const auto early = LoadEarlyPlans(options);
            const double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
            std::printf("early plans (budget %d ms): %zu rows, %zu tomes, session %s, source check %.3f s over %u folders, %.3f s in all; %s\n", budget, early.plans.size(),
                        early.tomes.size(), early.sessionKey.substr(0, 12).c_str(), early.sourceSeconds, early.sourceFolders, total, early.why.c_str());
            // Settlement rows and the tome that would pin each (inject::PinSettlements takes a row only with its block's tome).
            for (const auto& plan : early.plans) {
                if (!inject::AddsKeys(plan)) continue;
                const inject::VisPlan* cover = nullptr;
                for (const auto& tome : early.tomes)
                    if (std::find(tome.cells.begin(), tome.cells.end(), plan.cell) != tome.cells.end()) cover = &tome;
                std::printf("  settlement row %08X %s: tome %s\n", plan.cell, plan.folder.c_str(), cover ? cover->folder.c_str() : "NONE served");
            }
        }
    } else if ((argc == 3 || argc == 4) && std::wstring_view(argv[1]) == L"--settlement-dump") {
        // Diagnostic: the settlement rows of a cache's last session. Per new key, the box of its merged chunk file's shapes (world
        // space, as precombined meshes are) beside the box of the positions of the objects merged into it, and the tome that covers
        // the row's cell. A chunk far from its objects, or a row with no tome, shows here.
        const fs::path root = argv[2];
        CachePaths paths;
        paths.root = root;
        const auto last = ReadWholeFile(paths.Last(), 1u << 20);
        if (!last) {
            std::printf("no last-session file under %s\n", Utf8(root).c_str());
            return 1;
        }
        const std::string key = last->substr(0, last->find('\n'));
        Session session;
        std::string why;
        if (!LoadSession(paths.SessionFile(key), session, &why)) {
            std::printf("session %s: %s\n", key.c_str(), why.c_str());
            return 1;
        }
        std::printf("session %s: %zu rows, %zu tomes, complete %d servable %d\n", key.substr(0, 12).c_str(), session.rows.size(), session.tomes.size(), session.complete,
                    session.servable);
        scan::ArchiveModelSource models;
        std::string error;
        (void)models.Open({}, root, &error);
        // With a load order list: the engine's own key files (meshes\precombined\<cell>_<key>_oc.nif in the load order's archives) give
        // the chunk count before the row's own keys, so the covering tome's chunk ids for the cell can be checked against both.
        std::unique_ptr<scan::ArchiveModelSource> game;
        if (argc == 4) {
            std::vector<scan::PluginEntry> plugins;
            if (scan::ReadExplicitList(argv[3], plugins, &error) && !plugins.empty()) {
                game = std::make_unique<scan::ArchiveModelSource>();
                if (!game->Open(scan::ArchivesForLoadOrder(plugins), plugins.front().path.parent_path(), &error)) std::printf("archives: %s\n", error.c_str());
            }
        }
        for (const auto& row : session.rows) {
            if (row.refused || row.repair != RepairClass::Settlement) continue;
            const auto& p = row.plan;
            const inject::VisPlan* cover = nullptr;
            for (const auto& t : session.tomes)
                if (std::find(t.cells.begin(), t.cells.end(), p.cell) != t.cells.end()) cover = &t;
            std::printf("cell %08X folder %s: %zu keys (own from %u), %zu refs, %zu files; tome %s\n", p.cell, p.folder.c_str(), p.keys.size(), p.addedFrom, p.refs.size(),
                        p.files.size(), cover ? cover->folder.c_str() : "NONE");
            if (game && cover && !p.refs.empty()) {
                std::size_t engineShapes = 0, ownShapes = 0;
                for (std::size_t k = 0; k < p.keys.size(); ++k) {
                    if (k < p.addedFrom) {
                        engineShapes += game->Get(std::format("precombined/{:08x}_{:08x}_oc.nif", p.cell & 0x00FFFFFFu, p.keys[k])).shapes.size();
                    } else {
                        for (const auto& f : p.files)
                            if (!f.physics && f.key == p.keys[k]) ownShapes += models.Get(std::format("precombined/fobj/{}/{}", p.folder, f.DiskName())).shapes.size();
                    }
                }
                const auto gx = static_cast<std::int32_t>(std::floor(p.refs.front().position[0] / 4096.0f));
                const auto gy = static_cast<std::int32_t>(std::floor(p.refs.front().position[1] / 4096.0f));
                const auto base = umbra::ChunkId(gx, gy, 0);
                const auto bytes = ReadWholeFile(paths.TomeFolder(cover->folder) / Wide(cover->disk), 256u << 20);
                umbra::Tome tome;
                std::string tomeError;
                if (!bytes || !umbra::ReadTome(std::span(reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size()), tome, &tomeError)) {
                    std::printf("  tome %s not read: %s\n", cover->folder.c_str(), tomeError.c_str());
                } else {
                    std::size_t inEngine = 0, inOwn = 0, beyond = 0;
                    std::uint32_t top = 0;
                    for (const auto id : tome.userIds) {
                        if ((id & 0xFFFFC000u) != base) continue;
                        const auto index = id & 0x3FFFu;
                        top = std::max(top, index);
                        if (index < engineShapes) ++inEngine;
                        else if (index < engineShapes + ownShapes) ++inOwn;
                        else ++beyond;
                    }
                    std::printf("  grid (%d %d): engine keys %zu chunks, own keys %zu chunks; tome holds %zu engine, %zu own, %zu beyond (top index %u)\n", gx, gy,
                                engineShapes, ownShapes, inEngine, inOwn, beyond, top);
                }
            }
            for (const auto& f : p.files) {
                if (f.physics) continue;
                std::array<double, 3> rlo{1e30, 1e30, 1e30}, rhi{-1e30, -1e30, -1e30}, clo = rlo, chi = rhi;
                int refs = 0;
                for (const auto& r : p.refs) {
                    if (r.key != f.key || !r.hasPlacement) continue;
                    for (int i = 0; i < 3; ++i) rlo[i] = std::min(rlo[i], double(r.position[i])), rhi[i] = std::max(rhi[i], double(r.position[i]));
                    ++refs;
                }
                const auto& info = models.Get(std::format("precombined/fobj/{}/{}", p.folder, f.DiskName()));
                for (const auto& shape : info.shapes) {
                    const auto c = scan::Apply(shape.xf, shape.centre);
                    const double radius = shape.radius * shape.xf.s;
                    for (int i = 0; i < 3; ++i) clo[i] = std::min(clo[i], c[i] - radius), chi[i] = std::max(chi[i], c[i] + radius);
                }
                std::printf("  key %08X %s: %s, %zu shapes, chunks (%.0f %.0f %.0f)..(%.0f %.0f %.0f); %d objects at (%.0f %.0f %.0f)..(%.0f %.0f %.0f)\n", f.key,
                            f.DiskName().c_str(), info.status.c_str(), info.shapes.size(), clo[0], clo[1], clo[2], chi[0], chi[1], chi[2], refs, rlo[0], rlo[1], rlo[2], rhi[0],
                            rhi[1], rhi[2]);
            }
        }
    } else if (argc == 4 && std::wstring_view(argv[1]) == L"--previs-overlap") {
        // bClassStalePrevis on a real load order, twice into fresh caches: one tome at a time, then the pipeline's own limit (a new
        // bake starts while the running ones finish their last tiles). The same tomes come out, byte for byte.
        Faults().ResetForTest();
        const fs::path work = argv[2];
        Remove(work);
        std::error_code ec;
        fs::create_directories(work, ec);
        Logger::Options logOptions;
        logOptions.countersInterval = std::chrono::seconds(0);
        Log().Open(work, L"pipeline-previs-overlap", "pipeline previs overlap test", logOptions);
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        Check(scan::ReadExplicitList(argv[3], plugins, &error), std::string("the load order list reads: ") + error);
        Check(!AtomicWriteFile(work / L"plugins.txt", std::string_view("")), "plugins.txt stand-in");
        Options options;
        options.dataRoot = plugins.empty() ? fs::path() : plugins.front().path.parent_path();
        options.pluginsTxt = work / L"plugins.txt";
        options.policy.serveFiles = options.policy.tomes = options.policy.previsStale = true;
        options.previs = true;
        options.previsThreads = options.previsMenuThreads = 4;
        std::map<std::string, std::pair<std::uint64_t, std::uint32_t>> made[2];  // folder -> (size, crc)
        RunReport reports[2];
        for (int pass = 0; pass < 2; ++pass) {
            options.cacheRoot = work / (pass == 0 ? L"cache-one" : L"cache-overlap");
            options.testTomesAtOnce = pass == 0 ? 1 : 0;
            std::shared_ptr<const inject::PlanTable> table;
            reports[pass] = RunOnce(pass == 0 ? "previs one at a time" : "previs overlapped", options, plugins, &table, nullptr, nullptr, false);
            const auto& r = reports[pass];
            std::printf("%s: %u wanted, %u baked, %u reused, %u refused, up to %u at once, in %.1f s\n", pass == 0 ? "one at a time" : "overlapped", r.tomesWanted, r.tomesBaked,
                        r.tomesReused, r.tomesRefused, r.tomesAtOnce, r.previsSeconds);
            Check(r.ok && r.tomesWanted > 1 && r.tomesBaked == r.tomesWanted && r.tomesRefused == 0, "previs overlap: every wanted tome is baked");
            if (table)
                for (const auto& t : table->VisPlans()) made[pass][t.folder] = {t.size, t.crc};
        }
        Check(reports[0].tomesAtOnce == 1, "previs overlap: the first pass bakes one tome at a time");
        Check(reports[1].tomesAtOnce >= 2, "previs overlap: the second pass has more than one tome baking at once");
        Check(!made[0].empty() && made[0] == made[1], std::format("previs overlap: the same {} tomes, byte for byte ({} and {})", made[0].size(), made[0].size(), made[1].size()));
    } else if (argc == 4 && std::wstring_view(argv[1]) == L"--replaced-meshes") {
        Faults().ResetForTest();
        Stats().ResetForTest();
        TestReplacedReal(argv[2], argv[3]);
    } else if (argc == 5 && std::wstring_view(argv[1]) == L"--previs") {
        Faults().ResetForTest();
        TestPrevisReal(argv[2], argv[3], static_cast<std::uint32_t>(std::wcstoul(argv[4], nullptr, 16)));
    } else if (argc != 1) {
        std::printf("usage: FasterObjectsFO4PipelineTest [--real <work folder> <load order list>] [--previs <work folder> <load order list> <cell hex>]\n");
        return 2;
    }
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
