// Faster Objects FO4: self test of the injection against a fake engine (state machines, queue order, verification, plans,
// NIF check). No game needed. Exit code 0 = pass.
//   FasterObjectsFO4InjectTest               all tests
//   FasterObjectsFO4InjectTest <folder>      also checks every .nif under <folder> with the load-time check
//   FasterObjectsFO4InjectTest --plan <cache folder> <cell>   prints the plan the plugin would load for a cell (lab staging check)
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Cache.h"
#include "core/Counters.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Settings.h"
#include "core/WorkQueue.h"
#include "inject/Injector.h"
#include "inject/NifCheck.h"
#include "inject/Plan.h"

#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace fobj;
using namespace fobj::inject;
namespace fs = std::filesystem;

namespace {
int g_failures = 0, g_checks = 0;
void Check(bool ok, std::string_view what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %.*s\n", static_cast<int>(what.size()), what.data());
    }
}

// ---- a fake cell world ----------------------------------------------------------------------------------------------------
struct FakeNode {
    std::uint32_t flags{0};
    std::uintptr_t parent{0};
};
std::uint32_t FakeRead(std::uintptr_t n) noexcept { return reinterpret_cast<FakeNode*>(n)->flags; }
void FakeWrite(std::uintptr_t n, std::uint32_t f) noexcept { reinterpret_cast<FakeNode*>(n)->flags = f; }
std::uintptr_t FakeParent(std::uintptr_t n) noexcept { return reinterpret_cast<FakeNode*>(n)->parent; }
// The scene-graph-change bit the next FakeEngine's registry marks (0: none, as the tests written before it expect).
std::uint32_t g_fakeChangedBit = 0;

class FakeEngine final : public IEngine {
public:
    std::map<std::uint32_t, CellFacts> cells;
    std::map<std::uint32_t, RefFacts> refs;
    std::map<std::uint32_t, std::vector<std::uint32_t>> keys;
    std::map<std::uint32_t, std::vector<DrawnShape>> shapes;
    std::map<std::uint32_t, std::vector<std::uint32_t>> loadedKeys;  // a cell listed here answers ReadLoadedKeys
    std::vector<std::string> calls;
    bool failCreate{false}, changedRef{false};
    FlagRegistry flags{NodeAccess{&FakeRead, &FakeWrite, &FakeParent, g_fakeChangedBit}};

    bool ReadCell(std::uint32_t cell, CellFacts& out) noexcept override {
        const auto it = cells.find(cell);
        out = it == cells.end() ? CellFacts{} : it->second;
        return true;
    }
    bool ReadRef(std::uint32_t form, std::uint32_t cell, RefFacts& out) noexcept override {
        const auto it = refs.find(form);
        out = it == refs.end() ? RefFacts{} : it->second;
        if (it != refs.end() && cell == 0) out.inCell = false;
        return true;
    }
    bool ReadKeys(std::uint32_t cell, std::vector<std::uint32_t>& out) noexcept override {
        out = keys[cell];
        return true;
    }
    bool ReadLoadedKeys(std::uint32_t cell, std::vector<std::uint32_t>& out) noexcept override {
        const auto it = loadedKeys.find(cell);
        out = it == loadedKeys.end() ? std::vector<std::uint32_t>{} : it->second;
        return it != loadedKeys.end();
    }
    bool HasChangedCombinedRef(std::uint32_t) noexcept override { return changedRef; }
    bool CreateCombinedExtra(std::uint32_t cell, std::span<const std::uint32_t> k, std::span<const PlanRef>) noexcept override {
        if (!AssertSceneThread("fake create")) return false;
        calls.push_back("create");
        if (failCreate) return false;
        cells[cell].hasExtra = true;
        cells[cell].mapCount = 10;
        keys[cell].assign(k.begin(), k.end());
        return true;
    }
    bool QueueArt(std::uint32_t cell) noexcept override {
        calls.push_back("queue");
        cells[cell].artRequested = true;
        cells[cell].artAttached = false;
        return true;
    }
    bool UnloadLooseRef(std::uint32_t form) noexcept override {
        calls.push_back(std::format("unload {:X}", form));
        return true;
    }
    bool DropCell(std::uint32_t cell, DropOutcome& out) noexcept override {
        if (!AssertSceneThread("fake drop")) return false;
        calls.push_back(std::format("drop {:X}", cell));
        cells[cell].hasExtra = false;
        cells[cell].artRequested = false;
        out.refsReAdded = 7;
        return true;
    }
    bool WriteVisCalcDate(std::uint32_t cell, std::uint16_t date) noexcept override {
        calls.push_back(std::format("date {}", date));
        cells[cell].visCalcDate = date;
        return true;
    }
    bool CollectDrawnShapes(std::uint32_t form, std::vector<DrawnShape>& out) noexcept override {
        out = shapes[form];
        return true;
    }
    FlagRegistry* Flags() noexcept override { return &flags; }
    // Settlement rows: the root node of each key's file, which tomes and files the engine got from us this load.
    std::map<std::uint32_t, FakeNode*> keyRoots;
    std::set<std::uint32_t> tomesServed;
    std::set<std::uint32_t> filesServed;  // keys whose _OC file was ours
    bool SetKeyArtHidden(std::uint32_t cell, std::span<const std::uint32_t> k, bool hidden) noexcept override {
        for (const auto key : k)
            if (!keyRoots.contains(key)) return false;
        for (const auto key : k) {
            const auto node = reinterpret_cast<std::uintptr_t>(keyRoots[key]);
            if (hidden) (void)flags.Set(node, 1, true, cell, 1);
            else (void)flags.UndoNode(node, 1);
        }
        calls.push_back(std::format("hide {}", k.size()));
        return true;
    }
    bool TomeServed(std::uint32_t cell) noexcept override { return tomesServed.contains(cell); }
    std::set<std::uint32_t> previsData;  // cells whose own tome handle is loaded (HasPrecomputedVisibilityData)
    bool PrevisDataIn(std::uint32_t cell) noexcept override { return previsData.contains(cell); }
    bool KeyFileServed(std::uint32_t, std::uint32_t key) noexcept override { return filesServed.contains(key); }
    // Exterior cells' places (world, x, y); a cell not listed is an interior. The attached cells, as the plugin records them.
    std::map<std::uint32_t, std::tuple<std::uint32_t, std::int32_t, std::int32_t>> places;
    std::vector<std::uint32_t> attached;
    bool CellPlace(std::uint32_t cell, std::uint32_t& world, std::int32_t& x, std::int32_t& y) noexcept override {
        const auto it = places.find(cell);
        if (it == places.end()) return false;
        std::tie(world, x, y) = it->second;
        return true;
    }
    void AttachedCells(std::vector<std::uint32_t>& out) noexcept override { out = attached; }
    bool Called(std::string_view what) const { return std::find(calls.begin(), calls.end(), what) != calls.end(); }
    std::size_t CountOf(std::string_view what) const { return std::count(calls.begin(), calls.end(), what); }
};

constexpr std::uint32_t kCell = 0x0000E12E;

CellPlan MakePlan(std::size_t refs = 3) {
    CellPlan plan;
    plan.cell = kCell;
    plan.cls = CellClass::Wiped;
    plan.keys = {0x11, 0x22};
    for (std::size_t i = 0; i < refs; ++i) {
        PlanRef ref;
        ref.form = static_cast<std::uint32_t>(0x1000 + i);
        ref.key = i % 2 ? 0x22 : 0x11;
        ref.swapKnown = true;
        plan.refs.push_back(ref);
    }
    return plan;
}

void SetRefs(FakeEngine& engine, const CellPlan& plan) {
    for (const auto& ref : plan.refs) {
        RefFacts facts;
        facts.exists = facts.inCell = true;
        facts.swapRead = true;  // the swap the bake applied, as the engine made it from the plugin's XMSP
        facts.materialSwap = ref.materialSwap;
        engine.refs[ref.form] = facts;
    }
}

CellFacts AttachedCell(bool withExtra) {
    CellFacts facts;
    facts.exists = facts.hasLoadedData = facts.attached = true;
    facts.hasExtra = withExtra;
    facts.mapCount = withExtra ? 10 : 0;
    return facts;
}

// A harness around the real WorkQueue: one Tick is one safe point.
struct Rig {
    FakeEngine engine;
    WorkQueue queue;
    Injector injector;
    std::shared_ptr<const PlanTable> plans;

    explicit Rig(InjectOptions options)
        : injector(engine, options, [this](std::uint32_t cell, std::uint64_t ticket) {
              struct Payload {
                  Injector* injector;
                  std::uint32_t cell;
                  std::uint64_t ticket;
                  void operator()() const noexcept { injector->Step(cell, ticket); }
              };
              queue.Push("step", Payload{&injector, cell, ticket});
          }) {}
    void Plan(CellPlan plan) {
        std::vector<CellPlan> rows;
        rows.push_back(std::move(plan));
        plans = std::make_shared<const PlanTable>(std::move(rows));
        injector.SetPlans(plans);
    }
    void Tick(int frames = 1) {
        for (int i = 0; i < frames; ++i) {
            injector.OnFrame();
            queue.Drain(1000.0);
        }
    }
};

InjectOptions Options() {
    InjectOptions options;
    options.artTimeoutFrames = 5;
    options.verifyBatch = 2;
    return options;
}

// ---- tests ------------------------------------------------------------------------------------------------------------------
void TestDecideKeep() {
    const auto plan = MakePlan();
    const std::uint32_t right[] = {0x22, 0x11}, wrong[] = {0x22, 0x33}, shortList[] = {0x11};
    Check(!DecideKeep(nullptr, {true, right, 5}).keep, "no plan: the wipe goes ahead");
    Check(DecideKeep(nullptr, {true, right, 5}).refusal == Refusal::Count, "no plan: nothing to report");
    Check(!DecideKeep(&plan, {false, {}, 0}).keep, "no extra: nothing to keep");
    Check(DecideKeep(&plan, {false, {}, 0}).refusal == Refusal::NoExtraData, "no extra: reason");
    Check(DecideKeep(&plan, {true, right, 5}).keep, "same keys in another order: keep (XCRI order wins)");
    Check(!DecideKeep(&plan, {true, wrong, 5}).keep, "another key: fail closed");
    Check(!DecideKeep(&plan, {true, shortList, 5}).keep, "fewer keys: fail closed");
    Check(!DecideKeep(&plan, {true, right, 0}).keep, "an empty map: fail closed");
    CellPlan keepOnly;
    keepOnly.cell = kCell;
    Check(DecideKeep(&keepOnly, {true, right, 5}).keep, "a plan without keys (engine art): keeps what is there");
}

void TestPlanTable() {
    auto plan = MakePlan();
    plan.folder = "0000e12e-ab12";
    plan.files.push_back({"0000e12e_00000011_oc.nif", 0x11, false, 10});
    plan.files.push_back({"0000e12e_physics.nif", 0, true, 10});
    Check(EnginePath(plan, "0000e12e_00000011_oc.nif") == "precombined\\0000e12e_00000011_oc.nif", "engine path, master cell");
    Check(RewrittenPath(plan, "x.nif") == "PreCombined\\FObj\\0000e12e-ab12\\x.nif", "rewritten path");
    Check(RegisteredName(plan, "X.NIF") == "meshes\\precombined\\fobj\\0000e12e-ab12\\x.nif", "registered name, lower case");
    auto dlc = plan;
    dlc.cell = 0x0100E12E;
    dlc.plugin = "DLCCoast.esm";
    Check(EnginePath(dlc, "0000e12e_00000011_oc.nif") == "precombined\\dlccoast.esm\\0000e12e_00000011_oc.nif", "engine path, plugin cell");
    std::vector<CellPlan> rows{plan};
    const PlanTable table(std::move(rows));
    const char* rewritten = table.Rewrite("PreCombined\\0000E12E_00000011_OC.NIF");
    Check(rewritten && std::string_view(rewritten) == "PreCombined\\FObj\\0000e12e-ab12\\0000e12e_00000011_oc.nif", "the engine's upper-case path is rewritten");
    Check(table.Rewrite("PreCombined/0000e12e_physics.nif") != nullptr, "slashes and case do not matter");
    Check(table.Rewrite("PreCombined\\0000E12E_00000099_OC.NIF") == nullptr, "a key without a baked file stays with the engine");
    Check(table.Rewrite("meshes\\foo.nif") == nullptr, "any other file stays with the engine");
    Check(table.Find(kCell) != nullptr && table.Find(1) == nullptr, "find by cell");
    Check(table.IsPlanRef(0x1001) && !table.IsPlanRef(0x9999), "plan refs");
    Check(!table.WasKept(kCell), "not kept yet");
    table.NoteKept(kCell);
    Check(table.WasKept(kCell), "kept");
    table.ClearKept();
    Check(!table.WasKept(kCell), "reset");
    std::vector<std::string> bad;
    const auto cells = ParseCellList("0000E12E, 0x1F2A3;zz 0000E12E", &bad);
    Check(cells.size() == 2 && cells[0] == kCell && cells[1] == 0x1F2A3, "cell list");
    Check(bad.size() == 1 && bad[0] == "zz", "bad cell list entry reported");
}

// A minimal valid header + one NiNode root, built here so the test needs no game file.
std::string MakeNif(std::string_view blockType, std::string_view trailing = {}, std::uint32_t roots = 1) {
    std::string out = "Gamebryo File Format, Version 20.2.0.7\n";
    const auto put32 = [&](std::uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); };
    const auto put16 = [&](std::uint16_t v) { out.append(reinterpret_cast<const char*>(&v), 2); };
    put32(0x14020007);
    out.push_back(1);
    put32(12);
    put32(1);
    put32(130);
    for (int i = 0; i < 4; ++i) out.push_back(0);
    put16(1);
    put32(static_cast<std::uint32_t>(blockType.size()));
    out += blockType;
    put16(0);
    put32(4);
    put32(0);
    put32(0);
    put32(0);
    out += "abcd";
    put32(roots);
    for (std::uint32_t i = 0; i < roots; ++i) put32(0);
    out += trailing;
    return out;
}
std::span<const std::byte> B(std::string_view s) { return std::as_bytes(std::span(s.data(), s.size())); }

// A NIF with these block types and bodies, block 0 the root.
std::string MakeNifBlocks(const std::vector<std::pair<std::string, std::string>>& blocks) {
    std::string out = "Gamebryo File Format, Version 20.2.0.7\n";
    const auto put32 = [&](std::uint32_t v) { out.append(reinterpret_cast<const char*>(&v), 4); };
    const auto put16 = [&](std::uint16_t v) { out.append(reinterpret_cast<const char*>(&v), 2); };
    put32(0x14020007);
    out.push_back(1);
    put32(12);
    put32(static_cast<std::uint32_t>(blocks.size()));
    put32(130);
    for (int i = 0; i < 4; ++i) out.push_back(0);
    put16(static_cast<std::uint16_t>(blocks.size()));
    for (const auto& [type, body] : blocks) {
        put32(static_cast<std::uint32_t>(type.size()));
        out += type;
    }
    for (std::size_t i = 0; i < blocks.size(); ++i) put16(static_cast<std::uint16_t>(i));
    for (const auto& [type, body] : blocks) put32(static_cast<std::uint32_t>(body.size()));
    put32(0);
    put32(0);
    put32(0);
    for (const auto& [type, body] : blocks) out += body;
    put32(1);
    put32(0);
    return out;
}

// A BSLightingShaderProperty block as the baker writes it: `typeBytes` after the wetness block.
std::string MakeLighting(std::uint32_t type, std::uint32_t f1, std::uint32_t f2, std::size_t typeBytes, bool backlight = true) {
    std::string b;
    const auto put32 = [&](std::uint32_t v) { b.append(reinterpret_cast<const char*>(&v), 4); };
    const auto putf = [&](float v) { b.append(reinterpret_cast<const char*>(&v), 4); };
    put32(type);
    put32(0);
    put32(0);
    put32(0xFFFFFFFF);
    put32(f1);
    put32(f2);
    for (int i = 0; i < 4; ++i) putf(0.0f);  // UV
    put32(0xFFFFFFFF);                       // texture set
    for (int i = 0; i < 4; ++i) putf(0.0f);  // emissive
    put32(0);                                // wet material
    for (int i = 0; i < 9; ++i) putf(0.0f);  // clamp, alpha, refraction, smoothness, specular 3 + 1, subsurface
    putf(backlight ? std::numeric_limits<float>::max() : 0.0f);
    if (backlight) putf(0.0f);
    for (int i = 0; i < 8; ++i) putf(0.0f);  // grayscale, fresnel, wetness
    b.append(typeBytes, '\0');
    return b;
}

void TestNifShaderRule() {
    const std::string root(4, 'a');
    const auto check = [&](const std::string& body) { return CheckOcNif(B(MakeNifBlocks({{"NiNode", root}, {"BSLightingShaderProperty", body}}))); };
    constexpr std::uint32_t plain = 0x80400201, env = 1u << 7, face = 1u << 10, hair = 1u << 18, skin = 1u << 21, glow = 1u << 6;
    Check(check(MakeLighting(0, plain, 0x81, 0)).ok, "type 0, plain flags passes");
    Check(check(MakeLighting(0, plain, 0x81, 0, false)).ok, "without the backlight value too");
    Check(check(MakeLighting(1, plain | env, 0x81, 6)).ok, "type 1 with the environment map flag passes");
    Check(check(MakeLighting(2, plain, 0x81 | glow, 0)).ok, "type 2 with the glow map flag passes");
    Check(check(MakeLighting(4, plain | face, 0x81, 0)).ok, "type 4 with the face flag passes");
    Check(check(MakeLighting(5, plain | skin, 0x81, 16)).ok, "type 5 with the skin tint flag passes");
    Check(check(MakeLighting(6, plain | hair, 0x81, 12)).ok, "type 6 with the hair flag passes");
    Check(check(MakeLighting(1, plain | env, 0x81 | glow, 6)).ok, "both flags: the environment map class, as the engine builds it");
    const auto crash = check(MakeLighting(0, plain | env, 0x81, 0));
    Check(!crash.ok && crash.detail.find("disagrees") != std::string::npos, "the crash: environment map flag on type 0 is refused");
    Check(!check(MakeLighting(1, plain, 0x81, 6)).ok, "type 1 without the flag is refused");
    Check(!check(MakeLighting(0, plain, 0x81 | glow, 0)).ok, "glow map flag on type 0 is refused");
    Check(!check(MakeLighting(2, plain, 0x81, 0)).ok, "type 2 without the flag is refused");
    Check(!check(MakeLighting(6, plain, 0x81, 12)).ok, "type 6 without the flag is refused");
    Check(!check(MakeLighting(0, plain | hair, 0x81, 0)).ok, "hair flag on type 0 is refused");
    Check(!check(MakeLighting(3, plain, 0x81, 0)).ok, "a type vanilla chunks never have is refused");
    Check(!check(MakeLighting(16, plain | (1u << 17), 0x81, 28)).ok, "an eye shader is refused");
    Check(!check(MakeLighting(0, plain | (1u << 1), 0x81, 0)).ok, "a skinned technique is refused");
    Check(!check(MakeLighting(0, plain | (1u << 14), 0x81, 0)).ok, "a landscape technique is refused");
    Check(!check(MakeLighting(0, plain, 0x81 | (1u << 1), 0)).ok, "a landscape LOD technique is refused");
    Check(!check(MakeLighting(11, plain, 0x81 | (1u << 24), 20)).ok, "a multi-layer technique is refused");
    const auto wrong = check(MakeLighting(1, plain | env, 0x81, 0));
    Check(!wrong.ok && wrong.detail.find("size") != std::string::npos, "type 1 without its 6 bytes is refused");
    Check(!check(MakeLighting(0, plain, 0x81, 6)).ok, "type 0 with bytes left over is refused");
    Check(!check(std::string(10, 'x')).ok, "a truncated lighting shader is refused");
    const auto textures = [&](std::uint32_t count, std::size_t extra) {
        std::string body(reinterpret_cast<const char*>(&count), 4);
        body.append(extra, '\0');
        return CheckOcNif(B(MakeNifBlocks({{"NiNode", root}, {"BSShaderTextureSet", body}})));
    };
    Check(textures(10, 40).ok, "a texture set of 10 names passes");
    Check(!textures(11, 44).ok, "a texture set of 11 names is refused (the engine has 10 slots)");
    Check(!textures(9, 36).ok, "a texture set of 9 names is refused");
}

void TestNifCheck() {
    Check(CheckOcNif(B(MakeNif("NiNode"))).ok, "a whitelisted node root passes");
    Check(CheckOcNif(B(MakeNif("BSFadeNode"))).ok, "a fade node root passes");
    Check(!CheckOcNif(B(MakeNif("BSTriShape"))).ok, "a shape root fails");
    const auto stray = CheckOcNif(B(MakeNif("NiTorchController")));
    Check(!stray.ok && stray.detail.find("whitelist") != std::string::npos, "a stray block type fails with its reason");
    Check(!CheckOcNif(B(MakeNif("NiNode", "x"))).ok, "trailing bytes fail");
    Check(!CheckOcNif(B(MakeNif("NiNode", {}, 2))).ok, "two roots fail");
    const auto whole = MakeNif("NiNode");
    Check(!CheckOcNif(B(std::string_view(whole).substr(0, whole.size() - 2))).ok, "a truncated file fails");
    Check(!CheckOcNif(B("hello")).ok, "not a NIF fails");
    Check(OcBlockWhitelist().size() == 13, "the whitelist has the baker's 13 types");
}

void TestPrevis() {
    CellPlan engineArt;
    engineArt.visCalcDate = 900;
    CellPlan baked = engineArt;
    baked.files.push_back({"a", 1, false, 1});
    CellPlan proven = baked;
    proven.previsIdsMatch = true;
    Check(DecidePrevis(baked, 0, 500) == PrevisAction::Leave, "mode 0 leaves everything");
    Check(DecidePrevis(baked, 1, 500) == PrevisAction::ForceOff, "unproven baked art: previs off");
    Check(DecidePrevis(baked, 1, 0) == PrevisAction::Leave, "already off stays off, no write");
    Check(DecidePrevis(proven, 1, 500) == PrevisAction::Leave, "proven ids: the date stays");
    Check(DecidePrevis(proven, 1, 0) == PrevisAction::RestoreDate, "proven ids: a dateless copy gets the date back");
    Check(DecidePrevis(engineArt, 1, 0) == PrevisAction::RestoreDate, "engine art: a dateless copy gets the date back");
    Check(DecidePrevis(engineArt, 2, 500) == PrevisAction::ForceOff, "mode 2 turns it off");

    // Our tome covers the cell: its baked art is proven by the table, never by the row.
    VisPlan tome;
    tome.root = 0x0002A728;
    tome.plugin = "Fallout4.esm";
    tome.folder = "0002a728-00112233aabbccdd";
    tome.disk = "0002a728.uvd";
    tome.cells = {0x0002A728};
    Check(DecidePrevis(baked, 1, 500, &tome) == PrevisAction::Leave, "tome: baked art keeps its date");
    Check(DecidePrevis(baked, 1, 0, &tome) == PrevisAction::RestoreDate, "tome: a dateless copy gets the date back");
    Check(DecidePrevis(baked, 2, 500, &tome) == PrevisAction::ForceOff, "tome: mode 2 still turns it off");
    CellPlan root = baked;
    root.cell = 0x0002A728;
    root.visCalcDate = 0;
    Check(DecidePrevis(root, 1, 0, &tome) == PrevisAction::RestoreDate && RestoreDateOf(root, &tome) == kOwnVisDate, "tome: the root without a date gets ours");
    CellPlan other = root;
    other.cell = 0x0002A729;
    Check(RestoreDateOf(other, &tome) == 0 && DecidePrevis(other, 1, 0, &tome) == PrevisAction::Leave, "tome: another dateless cell gets none");

    // The table's rewrite of the engine's tome name, as BSResource::PrepareName cuts it.
    root.files.clear();
    PlanTable table({root}, {tome});
    const std::string served = VisRewrittenPath(tome);
    Check(served == "Vis\\FObj\\0002a728-00112233aabbccdd\\0002a728.uvd", "tome: the served name");
    Check(VisRegisteredName(tome) == "vis\\fobj\\0002a728-00112233aabbccdd\\0002a728.uvd", "tome: the registered name");
    for (const char* asked : {"Data\\Vis\\Fallout4.esm\\0002A728.uvd", "data/vis/fallout4.esm/0002a728.uvd", "Vis\\Fallout4.esm\\0002A728.UVD"}) {
        const char* r = table.RewriteVis(asked);
        Check(r && served == r, std::format("tome: {} is rewritten", asked));
    }
    Check(!table.RewriteVis("Data\\Vis\\Fallout4.esm\\0002A729.uvd"), "tome: another cell's name is not");
    Check(!table.RewriteVis("Data\\Vis\\DLCCoast.esm\\0002A728.uvd"), "tome: another plugin's name is not");
    Check(!table.RewriteVis("Data\\Meshes\\0002A728.uvd"), "tome: a name without vis\\ is not");
    Check(table.FindVis(0x0002A728) == &table.VisPlans()[0] && !table.FindVis(0x0002A729), "tome: FindVis by covered cell");
    Check(!table.Rewrite("Data\\Vis\\Fallout4.esm\\0002A728.uvd"), "tome: the mesh rewrite leaves tomes alone");
    std::uint32_t asker = 1;
    Check(table.RewriteVis("Data\\Vis\\Fallout4.esm\\0002A728.uvd", &asker) && asker == 0x0002A728, "tome: the root's name is asked by the root");
    Check(!table.RewriteVis("Data\\Vis\\Fallout4.esm\\0002A729.uvd", &asker) && asker == 0, "tome: no asker for a name that is not ours");

    // Members: cells we built without RVIS ask under their own id (and their own plugin); they get the root's tome.
    VisPlan block;
    block.root = 0x01000A00;
    block.plugin = "NewLands.esp";
    block.folder = "00000a00-0102030405060708";
    block.disk = "00000a00.uvd";
    block.cells = {0x01000A00, 0x01000A01, 0x01000A02, 0x02000B03};
    block.members = {{0x01000A01, "NewLands.esp"}, {0x02000B03, "NewLandsExtra.esp"}};
    CellPlan member = baked;
    member.cell = 0x01000A01;
    member.visCalcDate = 0;
    member.cls = CellClass::Missing;
    member.needsOwnTome = true;
    Check(block.HasMember(0x01000A01) && !block.HasMember(0x01000A02) && !block.HasMember(block.root), "members: HasMember, never the root");
    Check(RestoreDateOf(member, &block) == kOwnVisDate && DecidePrevis(member, 1, 0, &block) == PrevisAction::RestoreDate, "members: a member without a date gets ours");
    Check(DecidePrevis(member, 1, 500, &block) == PrevisAction::Leave, "members: a member with a date keeps it");
    CellPlan notNeeding = member;
    notNeeding.needsOwnTome = false;
    Check(RestoreDateOf(notNeeding, &block) == 0, "members: only a row that needs our tome (EnterActive's TomeServed gate) gets ours");
    CellPlan plainCell = member;
    plainCell.cell = 0x01000A02;
    Check(RestoreDateOf(plainCell, &block) == 0 && DecidePrevis(plainCell, 1, 0, &block) == PrevisAction::Leave, "members: a block cell that is no member gets none");
    CellPlan dated = member;
    dated.visCalcDate = 777;
    Check(RestoreDateOf(dated, &block) == 777, "members: a member's own date comes first");

    // A second tome whose member names the first tome's root: the member never takes it (try_emplace after every root).
    VisPlan rival;
    rival.root = 0x01000C00;
    rival.plugin = "NewLands.esp";
    rival.folder = "00000c00-1111111111111111";
    rival.disk = "00000c00.uvd";
    rival.cells = {0x01000C00, 0x01000A00, 0x01000C01};
    rival.members = {{0x01000A00, "NewLands.esp"}, {0x01000C01, "NewLands.esp"}, {0x01000C00, "NewLands.esp"}};
    // And a member the table gives the other tome (FindVis, the first tome to list the cell): it is served that one only.
    rival.members.push_back({0x01000A01, "NewLands.esp"});
    PlanTable members({member}, {rival, block});
    const std::string blockServed = VisRewrittenPath(block), rivalServed = VisRewrittenPath(rival);
    const char* got = members.RewriteVis("Data\\Vis\\NewLands.esp\\00000A00.uvd", &asker);
    Check(got && blockServed == got && asker == 0x01000A00, "members: a root's name stays its own tome's, though an earlier tome lists it as a member");
    got = members.RewriteVis("data/vis/newlands.esp/00000a01.uvd", &asker);
    Check(got && blockServed == got && asker == 0x01000A01, "members: a member's own name is rewritten to its root's tome");
    got = members.RewriteVis("Data\\Vis\\NewLandsExtra.esp\\00000B03.uvd", &asker);
    Check(got && blockServed == got && asker == 0x02000B03, "members: under the member's own plugin and its id's low 24 bits");
    Check(!members.RewriteVis("Data\\Vis\\NewLands.esp\\00000B03.uvd") && !members.RewriteVis("Data\\Vis\\NewLandsExtra.esp\\00000A01.uvd"),
          "members: another plugin's folder is not the member's");
    got = members.RewriteVis("Data\\Vis\\NewLands.esp\\00000C01.uvd", &asker);
    Check(got && rivalServed == got && asker == 0x01000C01, "members: the other tome's member gets the other tome");
    got = members.RewriteVis("Data\\Vis\\NewLands.esp\\00000C00.uvd", &asker);
    Check(got && rivalServed == got && asker == 0x01000C00, "members: a root listed as its own member stays the root");
    Check(members.FindVis(0x01000A01) == &members.VisPlans()[1], "members: the table gives the member its block's tome");
    Check(!members.RewriteVis("Data\\Vis\\NewLands.esp\\00000A02.uvd"), "members: a block cell that is no member is not rewritten");
    Check(!members.RewriteVis("Data\\Vis\\NewLands.esp\\00000A03.uvd"), "members: a cell of no block is not");
    // No members: a block cell's own name is not rewritten (the engine zeroes its date, as before).
    VisPlan bare = block;
    bare.members.clear();
    PlanTable noMembers({member}, {bare});
    Check(!noMembers.RewriteVis("Data\\Vis\\NewLands.esp\\00000A01.uvd") && noMembers.RewriteVis("Data\\Vis\\NewLands.esp\\00000A00.uvd"),
          "members: without the list only the root's name is ours");
}

// A member reaching Active gets our date only once its own previs data is in (HasPrecomputedVisibilityData): a date without it turns
// nothing on, and IsTeleportAreaLoaded would hold its area as never loaded.
void TestMemberDate() {
    Stats().ResetForTest();
    auto options = Options();
    options.lateInject = true;
    options.previsMode = 1;
    auto plan = MakePlan(2);
    plan.cell = 0x01000A01;
    plan.cls = CellClass::Missing;
    plan.needsOwnTome = true;
    plan.files.push_back({"00000a01_00000011_oc.nif", 0x11, false, 1});
    VisPlan block;
    block.root = 0x01000A00;
    block.plugin = "NewLands.esp";
    block.folder = "00000a00-0102030405060708";
    block.disk = "00000a00.uvd";
    block.cells = {0x01000A00, 0x01000A01};
    block.members = {{0x01000A01, "NewLands.esp"}};
    const auto run = [&](bool dataIn, bool served) {
        auto rig = std::make_unique<Rig>(options);
        SetRefs(rig->engine, plan);
        rig->plans = std::make_shared<const PlanTable>(std::vector<CellPlan>{plan}, std::vector<VisPlan>{block});
        rig->injector.SetPlans(rig->plans);
        if (served) rig->engine.tomesServed.insert(plan.cell);
        if (dataIn) rig->engine.previsData.insert(plan.cell);
        rig->engine.cells[plan.cell] = AttachedCell(false);
        rig->injector.OnCellEvent(EventKind::CellPostAttach, plan.cell);
        rig->queue.Drain(1000.0);
        rig->engine.cells[plan.cell].artAttached = true;
        rig->engine.cells[plan.cell].artNodes = 40;
        rig->engine.loadedKeys[plan.cell] = plan.keys;
        rig->Tick(2);
        return rig;
    };
    const auto ok = run(true, true);
    Check(ok->injector.StateOf(plan.cell) == CellState::Active && ok->engine.Called(std::format("date {}", kOwnVisDate)) &&
              ok->engine.cells[plan.cell].visCalcDate == kOwnVisDate,
          "member date: served and its previs data in: active with our date");
    Check(Stats().Get(Counter::PrevisRestored) == 1, "member date: counted");
    const auto noData = run(false, true);
    Check(noData->injector.StateOf(plan.cell) == CellState::Active && !noData->engine.Called(std::format("date {}", kOwnVisDate)) &&
              noData->engine.cells[plan.cell].visCalcDate == 0,
          "member date: its previs data not in: active, the date stays 0");
    const auto unserved = run(true, false);
    Check(unserved->injector.RefusalOf(plan.cell) == Refusal::TomeNotServed && !unserved->engine.Called(std::format("date {}", kOwnVisDate)),
          "member date: our tome not in the game: refused as before, no date");
    // The root's own date takes the same test.
    auto rootPlan = plan;
    rootPlan.cell = block.root;
    rootPlan.files[0].name = "00000a00_00000011_oc.nif";
    plan = rootPlan;
    const auto rootNoData = run(false, true);
    Check(rootNoData->injector.StateOf(plan.cell) == CellState::Active && !rootNoData->engine.Called(std::format("date {}", kOwnVisDate)),
          "member date: the root without its previs data gets no date either");
    const auto rootOk = run(true, true);
    Check(rootOk->engine.Called(std::format("date {}", kOwnVisDate)), "member date: the root with it gets ours");
}

void TestCheckRef() {
    PlanRef plan;
    plan.form = 1;
    plan.hasPlacement = true;
    plan.position[0] = 100.0f;
    plan.swapKnown = true;
    RefFacts live;
    live.swapRead = true;
    Check(CheckRef(plan, live) == Refusal::RefMissing, "missing");
    live.exists = true;
    Check(CheckRef(plan, live) == Refusal::RefNotInCell, "other cell");
    live.inCell = true;
    live.position[0] = 100.0f;
    Check(CheckRef(plan, live) == Refusal::Count, "fits");
    live.position[0] = 100.005f;
    Check(CheckRef(plan, live) == Refusal::Count, "a float round trip fits");
    live.position[0] = 101.0f;
    Check(CheckRef(plan, live) == Refusal::RefMoved, "moved");
    live.position[0] = 100.0f;
    live.rotation[2] = 0.5f;
    Check(CheckRef(plan, live) == Refusal::RefMoved, "rotated");
    live.rotation[2] = 0.0f;
    live.disabled = true;
    Check(CheckRef(plan, live) == Refusal::RefStale, "disabled");
    plan.hasPlacement = false;
    live.disabled = false;
    live.position[0] = 500.0f;
    Check(CheckRef(plan, live) == Refusal::Count, "without placement: position is not checked");

    // Material swaps and object mods (parity B).
    plan.materialSwap = 0x900;
    live.materialSwap = 0x900;
    Check(CheckRef(plan, live) == Refusal::Count, "swap: the bake's swap fits");
    live.materialSwap = 0x901;
    Check(CheckRef(plan, live) == Refusal::RefMaterialChanged && CheckSwap(plan, live) == Refusal::RefMaterialChanged, "swap: another swap");
    live.materialSwap = 0;
    Check(CheckRef(plan, live) == Refusal::RefMaterialChanged, "swap: the swap taken away");
    Check(CheckRef(plan, live, false) == Refusal::Count, "swap: not compared when switched off");
    live.materialSwap = 0x900;
    live.objectMods = true;
    Check(CheckRef(plan, live) == Refusal::RefObjectMods, "object mods");
    live.objectMods = false;
    live.swapRead = false;
    Check(CheckRef(plan, live) == Refusal::RefSwapUnknown, "an unreadable swap fails closed");
    live.swapRead = true;
    plan.swapKnown = false;
    Check(CheckRef(plan, live) == Refusal::RefSwapUnknown, "a plan that does not know the bake's swap fails closed");
    plan.swapKnown = true;
    live.materialSwap = 0x901;
    live.disabled = true;
    Check(CheckRef(plan, live) == Refusal::RefStale, "a disabled ref is stale before its swap counts");
}

void TestKeepFlow() {
    Stats().ResetForTest();
    Rig rig(Options());
    auto plan = MakePlan(5);
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.plans->NoteKept(kCell);

    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    Check(rig.injector.StateOf(kCell) == CellState::Verifying, "attach starts a run");
    Check(rig.engine.calls.empty(), "nothing changes on the event itself");
    rig.queue.Drain(1000.0);
    Check(rig.injector.StateOf(kCell) == CellState::WaitingArt, "verify runs in batches through the queue, then waits for art");
    Check(Stats().Get(Counter::CellsVerified) == 1, "verified counter");
    rig.Tick();
    Check(rig.injector.StateOf(kCell) == CellState::WaitingArt, "art not attached yet");
    rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
    rig.engine.cells[kCell].artNodes = 8;
    rig.Tick();
    Check(rig.injector.StateOf(kCell) == CellState::Active, "active once art is attached");
    Check(Stats().Get(Counter::CellsRepaired) == 1, "repaired counter");
    Check(rig.engine.calls.empty(), "a kept cell: the safe point changes nothing");

    // Buffered: detach, then attach again without a reload.
    rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
    Check(rig.injector.StateOf(kCell) == CellState::Idle, "detach ends the attach");
    rig.engine.cells[kCell].artAttached = false;
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.queue.Drain(1000.0);
    rig.engine.cells[kCell].artAttached = true;
    rig.Tick();
    Check(rig.injector.StateOf(kCell) == CellState::Active, "re-attach of a buffered cell verifies again and goes active");
    Check(Stats().Get(Counter::CellsRepaired) == 1, "counted once per session");
}

void TestStaleTickets() {
    Stats().ResetForTest();
    Rig rig(Options());
    auto plan = MakePlan(5);
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
    rig.queue.Drain(1000.0);
    Check(rig.injector.StateOf(kCell) == CellState::Idle, "a step queued before the detach does nothing");
    Check(Stats().Get(Counter::CellsVerified) == 0, "no verify ran");

    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.injector.Reset();
    rig.queue.Drain(1000.0);
    Check(rig.injector.StateOf(kCell) == CellState::Idle, "load start: queued work of the old session does nothing");
    Check(rig.engine.calls.empty(), "reset touches nothing in the engine");

    rig.engine.cells[kCell].attached = false;
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.queue.Drain(1000.0);
    Check(rig.injector.StateOf(kCell) == CellState::Idle, "an unattached cell waits for its next attach");
    Check(Stats().Get(Refusal::CellNotAttached) == 1, "reason counted");

    rig.engine.cells[kCell].attached = true;
    rig.injector.OnInjectionOpened();
    Check(rig.injector.StateOf(kCell) == CellState::Verifying, "when injection opens, attached plan cells start");
}

void TestFailClosed() {
    Stats().ResetForTest();
    {
        Rig rig(Options());
        auto plan = MakePlan(5);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1003].disabled = true;
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.StateOf(kCell) == CellState::Refused, "a disabled ref refuses the cell");
        Check(rig.injector.RefusalOf(kCell) == Refusal::RefStale, "with its reason");
        rig.Tick();
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "not kept by us and not built by us: the engine's state stays");
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        Check(rig.injector.StateOf(kCell) == CellState::Refused, "a refused cell is not retried this session");
    }
    {
        // The same refusal with our files served for data the engine kept itself: what the cell shows is our art, so it goes back to its originals,
        // and again when it re-attaches (the engine can hand the same art back), until the next load.
        Rig rig(Options());
        auto plan = MakePlan(5);
        plan.folder = "0000e12e";
        plan.files.push_back({"0000e12e_00000011_oc.nif", 0x11, false, 10});
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1003].disabled = true;
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.RefusalOf(kCell) == Refusal::RefStale, "our files on the engine's data, a disabled ref: refused");
        rig.Tick();
        Check(rig.engine.CountOf(std::format("drop {:X}", kCell)) == 1, "and dropped: the engine's state there was our art");
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick();
        Check(rig.engine.CountOf(std::format("drop {:X}", kCell)) == 2, "back with its data: dropped again");
        rig.injector.Reset();
        rig.engine.refs[0x1003].disabled = false;
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        rig.Tick();
        Check(rig.engine.CountOf(std::format("drop {:X}", kCell)) == 2 && rig.injector.RefusalOf(kCell) == Refusal::Count, "after a load it is verified afresh");
    }
    {
        Rig rig(Options());
        auto plan = MakePlan(5);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1003].exists = false;
        rig.Plan(plan);
        rig.plans->NoteKept(kCell);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(2);
        Check(rig.engine.Called(std::format("drop {:X}", kCell)), "we stopped its wipe and it does not fit: the safe drop runs");
        Check(Stats().Get(Counter::CacheRebakesNeeded) == 0, "a refusal asks for no rebake");
    }
    {
        Rig rig(Options());
        auto plan = MakePlan(2);
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x99};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.RefusalOf(kCell) == Refusal::KeyMismatch, "another mod's keys: refused");
    }
    {
        Rig rig(Options());  // no late injection
        auto plan = MakePlan(2);
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(false);
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.RefusalOf(kCell) == Refusal::NoExtraData, "no data and no late injection: refused");
        Check(rig.engine.calls.empty(), "nothing touched");
    }
    {
        CellOwners owners;
        owners.ClaimForOther(kCell, "F4FS");
        auto options = Options();
        options.owners = &owners;
        Rig rig(options);
        auto plan = MakePlan(2);
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.RefusalOf(kCell) == Refusal::OtherCombinerOwnsCell, "another combiner owns the cell: refused");
    }
}

void TestRefElsewhere() {
    // A ref whose form sits in another cell: the engine's own data lists it, so a kept cell goes on; a build of ours does not.
    Stats().ResetForTest();
    {
        Rig rig(Options());
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1001].inCell = false;
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.StateOf(kCell) == CellState::WaitingArt, "kept cell: a ref elsewhere is only counted");
        Check(Stats().Get(Refusal::RefNotInCell) == 1, "counted");
    }
    {
        auto options = Options();
        options.lateInject = true;
        Rig rig(options);
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1001].inCell = false;
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(false);
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.queue.Drain(1000.0);
        Check(rig.injector.RefusalOf(kCell) == Refusal::RefNotInCell, "building it ourselves: refused");
        Check(rig.engine.calls.empty(), "and nothing built");
    }
}

void TestLateInject() {
    Stats().ResetForTest();
    auto options = Options();
    options.lateInject = true;
    Rig rig(options);
    auto plan = MakePlan(5);
    plan.refs[1].keep3d = true;
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(false);
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.queue.Drain(1000.0);
    Check(rig.injector.StateOf(kCell) == CellState::WaitingArt, "verified, data built, art queued");
    Check(rig.engine.Called("create") && rig.engine.Called("queue"), "create then queue");
    Check(rig.engine.calls[0] == "create" && rig.engine.calls[1] == "queue", "in that order");
    Check(!rig.engine.Called("unload 1000"), "the loose copies stay until the art draws");
    Check(Stats().Get(Counter::ExtrasCreated) == 1 && Stats().Get(Counter::KeysInjected) == 2, "counters");
    rig.engine.cells[kCell].artAttached = true;
    rig.engine.cells[kCell].artNodes = 2;
    rig.Tick();
    Check(rig.injector.StateOf(kCell) == CellState::Active, "active after the loose copies went");
    Check(rig.engine.Called("unload 1000") && rig.engine.Called("unload 1004"), "loose copies unloaded");
    Check(!rig.engine.Called("unload 1001"), "a keep3d ref keeps its 3D");
    Check(Stats().Get(Counter::RefsHidden) == 4 && Stats().Get(Counter::CellsRebuilt) == 1, "counters");

    // A timeout puts the originals back.
    Stats().ResetForTest();
    Rig slow(options);
    SetRefs(slow.engine, plan);
    slow.Plan(plan);
    slow.engine.cells[kCell] = AttachedCell(false);
    slow.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    slow.queue.Drain(1000.0);
    slow.Tick(6);
    Check(slow.injector.RefusalOf(kCell) == Refusal::ArtTimeout, "art never attached: timeout");
    slow.Tick();
    Check(slow.engine.Called(std::format("drop {:X}", kCell)), "and the data we built goes again");

    // A missing file: fewer nodes than keys means refs without 3D.
    Rig hole(options);
    SetRefs(hole.engine, plan);
    hole.Plan(plan);
    hole.engine.cells[kCell] = AttachedCell(false);
    hole.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    hole.queue.Drain(1000.0);
    hole.engine.cells[kCell].artAttached = true;
    hole.engine.cells[kCell].artNodes = 1;
    hole.Tick(2);
    Check(hole.injector.RefusalOf(kCell) == Refusal::ArtIncomplete, "fewer art nodes than keys: refused");
    Check(hole.engine.Called(std::format("drop {:X}", kCell)), "and dropped");

    // One missing file among many chunks: the node count is far above the key count, the engine's own table names the key without a model.
    Rig oneGone(options);
    SetRefs(oneGone.engine, plan);
    oneGone.Plan(plan);
    oneGone.engine.cells[kCell] = AttachedCell(false);
    oneGone.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    oneGone.queue.Drain(1000.0);
    oneGone.engine.cells[kCell].artAttached = true;
    oneGone.engine.cells[kCell].artNodes = 40;
    oneGone.engine.loadedKeys[kCell] = {plan.keys.front()};
    oneGone.Tick(2);
    Check(oneGone.injector.RefusalOf(kCell) == Refusal::ArtIncomplete, "a key without a model among many nodes: refused");
    Check(oneGone.engine.Called(std::format("drop {:X}", kCell)), "and dropped");

    // Every key has its model: the cell goes on as before.
    Rig allThere(options);
    SetRefs(allThere.engine, plan);
    allThere.Plan(plan);
    allThere.engine.cells[kCell] = AttachedCell(false);
    allThere.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    allThere.queue.Drain(1000.0);
    allThere.engine.cells[kCell].artAttached = true;
    allThere.engine.cells[kCell].artNodes = 40;
    allThere.engine.loadedKeys[kCell] = plan.keys;
    allThere.Tick(2);
    Check(allThere.injector.RefusalOf(kCell) == Refusal::Count && allThere.injector.StateOf(kCell) == CellState::Active, "every key has its model: active");

    Rig broken(options);
    SetRefs(broken.engine, plan);
    broken.Plan(plan);
    broken.engine.failCreate = true;
    broken.engine.cells[kCell] = AttachedCell(false);
    broken.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    broken.queue.Drain(1000.0);
    Check(broken.injector.RefusalOf(kCell) == Refusal::EngineCallFailed, "a failed build refuses the cell");
    Check(!broken.engine.Called("queue"), "nothing queued after it");
}

// An exterior built from nothing (a mod's cell without precombines): its chunk ids are new, so it is used only with our tome of its block.
void TestOwnTome() {
    Stats().ResetForTest();
    auto options = Options();
    options.lateInject = true;
    auto plan = MakePlan(4);
    plan.cls = CellClass::Missing;
    plan.needsOwnTome = true;
    PlanFile file;
    file.name = "0000e12e_00000011_oc.nif";
    file.key = 0x11;
    plan.files.push_back(file);
    const auto run = [&](bool tome) {
        auto rig = std::make_unique<Rig>(options);
        SetRefs(rig->engine, plan);
        rig->Plan(plan);
        if (tome) rig->engine.tomesServed.insert(kCell);
        rig->engine.cells[kCell] = AttachedCell(false);
        rig->injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig->queue.Drain(1000.0);
        rig->engine.cells[kCell].artAttached = true;
        rig->engine.cells[kCell].artNodes = 40;
        rig->engine.loadedKeys[kCell] = plan.keys;
        rig->Tick(2);
        return rig;
    };
    const auto without = run(false);
    Check(without->injector.RefusalOf(kCell) == Refusal::TomeNotServed, "own tome: without our tome of the block the exterior is refused");
    without->Tick();
    Check(without->engine.Called(std::format("drop {:X}", kCell)), "own tome: and the cell goes back to what the mod made");
    Check(Stats().Get(Counter::CellsRebuilt) == 0, "own tome: nothing counted as rebuilt");
    const auto with = run(true);
    Check(with->injector.RefusalOf(kCell) == Refusal::Count && with->injector.StateOf(kCell) == CellState::Active, "own tome: with it the cell is active");
    auto interior = plan;
    interior.needsOwnTome = false;
    plan = interior;
    const auto plain = run(false);
    Check(plain->injector.StateOf(kCell) == CellState::Active, "own tome: a row that does not need it (an interior) goes on without");
    Check(Name(Refusal::TomeNotServed) == "refused.tomeNotServed", "own tome: the refusal's counter name");
}

void TestChanges() {
    Stats().ResetForTest();
    auto options = Options();
    options.changes = true;
    options.maxDropsPerFrame = 2;
    Rig rig(options);
    auto plan = MakePlan(3);
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.queue.Drain(1000.0);

    rig.injector.OnRefChange(EventKind::RefDisabled, 0x1001, kCell);
    Check(rig.engine.calls.empty(), "the change itself only queues");
    rig.injector.OnFrame();
    Check(rig.engine.Called(std::format("drop {:X}", kCell)), "the drop runs at the same safe point");
    Check(rig.injector.StateOf(kCell) == CellState::Dropped, "dropped");
    Check(Stats().Get(Counter::Drops) == 1 && Stats().Get(Counter::RefsReAdded) == 7, "counters");
    Check(Stats().Get(Counter::CacheRebakesNeeded) == 1, "a rebake is due");
    Check(Stats().Get(Counter::ChangesOnPlanRefs) == 1, "plan ref counted");

    // A step queued before the change does nothing afterwards.
    rig.queue.Drain(1000.0);
    Check(rig.injector.StateOf(kCell) == CellState::Dropped, "stays dropped");

    // Coming back in the same session with its data: dropped again, no new rebake.
    rig.engine.cells[kCell].hasExtra = true;
    rig.engine.calls.clear();
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.injector.OnFrame();
    Check(rig.engine.Called(std::format("drop {:X}", kCell)), "it stays with the originals this session");
    Check(Stats().Get(Counter::CacheRebakesNeeded) == 1, "no second rebake for the same change");

    // Several changes in one frame (scripts and the player's workshop alike): one drop per cell, and the frame's limit holds.
    Stats().ResetForTest();
    Rig many(options);
    for (std::uint32_t cell = 1; cell <= 3; ++cell) many.engine.cells[cell] = AttachedCell(true);
    many.injector.OnRefChange(EventKind::RefMoved, 0x2000, 1);
    many.injector.OnRefChange(EventKind::WorkshopDestroyed, 0x2001, 1);
    many.injector.OnRefChange(EventKind::RefMoved, 0x2002, 2);
    many.injector.OnRefChange(EventKind::RefDisabled, 0x2003, 3);
    many.injector.OnFrame();
    Check(many.engine.CountOf("drop 1") == 1 && many.engine.CountOf("drop 2") == 1 && many.engine.CountOf("drop 3") == 0, "two cells per frame here");
    many.injector.OnFrame();
    Check(many.engine.CountOf("drop 1") == 1 && many.engine.CountOf("drop 3") == 1, "the third follows next frame; no cell twice");

    // An attach of a cell without a plan: a saved scrap is found.
    Stats().ResetForTest();
    Rig saved(options);
    saved.engine.cells[0x55] = AttachedCell(true);
    saved.engine.changedRef = true;
    saved.injector.OnCellEvent(EventKind::CellPostAttach, 0x55);
    saved.injector.OnFrame();
    Check(saved.engine.Called("drop 55"), "a disabled side-set ref at attach drops the cell");

    // The feature off: counted, nothing else.
    Stats().ResetForTest();
    Rig off(Options());
    off.engine.cells[kCell] = AttachedCell(true);
    off.injector.OnRefChange(EventKind::RefDisabled, 0x1001, kCell);
    off.injector.OnFrame();
    Check(off.engine.calls.empty(), "bRuntimeChanges off: no drop");
    Check(Stats().Get(Counter::ChangesSeen) == 1, "but counted");
}

void TestTwoTier() {
    Stats().ResetForTest();
    auto options = Options();
    options.twoTier = true;
    options.changes = true;
    Rig rig(options);
    auto plan = MakePlan(3);
    plan.refs[0].keep3d = true;
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    FakeNode root, drawn, owner, hiddenParent, underHidden;
    drawn.parent = reinterpret_cast<std::uintptr_t>(&root);
    owner.parent = reinterpret_cast<std::uintptr_t>(&root);
    hiddenParent.flags = 1;  // another plugin hides this subtree
    underHidden.parent = reinterpret_cast<std::uintptr_t>(&hiddenParent);
    rig.engine.shapes[plan.refs[0].form] = {{reinterpret_cast<std::uintptr_t>(&drawn), false},
                                            {reinterpret_cast<std::uintptr_t>(&owner), true},
                                            {reinterpret_cast<std::uintptr_t>(&underHidden), false}};
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
    rig.engine.cells[kCell].artNodes = 4;
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.Tick(2);
    Check(rig.injector.StateOf(kCell) == CellState::Active, "active");
    Check(drawn.flags == 1, "a drawn shape is hidden");
    Check(owner.flags == 0, "a collision owner never is");
    Check(underHidden.flags == 0, "a shape under another plugin's hidden node is held");
    Check(Stats().Get(Counter::TwoTierCulled) == 1, "culled counter");
    Check(Stats().Get(Refusal::ExcludedCollisionOwner) == 1, "collision owner refusal counted");

    // Detach: the shape comes back; its record is gone even if the node died with the 3D.
    rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
    Check(drawn.flags == 0, "detach un-hides");
    Check(rig.engine.flags.Size() == 0, "no record stays for a node that may die");
    drawn.flags = 0;
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.Tick(2);
    Check(drawn.flags == 1, "re-attach hides again");

    // Any change un-hides at once.
    rig.injector.OnRefChange(EventKind::RefMoved, plan.refs[0].form, kCell);
    Check(drawn.flags == 0, "a change to the two-tier ref un-hides at once");
    Check(Stats().Get(Counter::TwoTierUncullEvents) == 1, "counted");
    rig.injector.OnFrame();
    Check(rig.engine.Called(std::format("drop {:X}", kCell)), "and its cell drops, because the chunk holds the old copy");
}

// The sun-shadow pass (and every other) draws a reference's meshes from its fade node's geometry array, which the engine rebuilds only
// while the node carries the scene-graph-change bit (NiAVObject::SetAppCulled sets it up the parents, OG 0x141BA3D30). Hiding marks it
// the same way; a mesh no chunk holds is never hidden.
void TestTwoTierMarksFadeNode() {
    Stats().ResetForTest();
    constexpr std::uint32_t kChanged = 0x20000000;
    g_fakeChangedBit = kChanged;
    auto options = Options();
    options.twoTier = true;
    options.changes = true;
    Rig rig(options);
    g_fakeChangedBit = 0;
    auto plan = MakePlan(3);
    plan.refs[0].keep3d = true;
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    FakeNode cellNode, fade, mesh, skinned;
    cellNode.flags = kChanged;  // already marked: the walk stops there
    fade.parent = reinterpret_cast<std::uintptr_t>(&cellNode);
    mesh.parent = reinterpret_cast<std::uintptr_t>(&fade);
    skinned.parent = reinterpret_cast<std::uintptr_t>(&fade);
    DrawnShape unbaked{reinterpret_cast<std::uintptr_t>(&skinned), false};
    unbaked.chunkable = false;
    rig.engine.shapes[plan.refs[0].form] = {{reinterpret_cast<std::uintptr_t>(&mesh), false}, unbaked};
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
    rig.engine.cells[kCell].artNodes = 4;
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.Tick(2);
    Check(rig.injector.StateOf(kCell) == CellState::Active, "marks: active");
    Check(mesh.flags == (1u | kChanged), "a hidden mesh carries the change bit");
    Check(fade.flags == kChanged, "so its fade node rebuilds the geometry array every pass draws from");
    Check(skinned.flags == 0, "a mesh no chunk holds keeps drawing (and casting) from the object's own 3D");
    Check(Stats().Get(Counter::TwoTierCulled) == 1 && Stats().Get(Counter::TwoTierKeptUnbaked) == 1, "one hidden, one kept, both counted");

    fade.flags = 0;  // the engine rebuilt the array
    mesh.flags = 1;
    rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
    Check(mesh.flags == kChanged && fade.flags == kChanged, "showing it again marks the fade node too");
}

// A settlement row (Recipe::Added): keys 0x11, 0x22 are the engine's, 0x33 a new one. Object 0x2000 is in the new key; object
// 0x2001 in the engine's key 0x22, which the row rebuilt. Both keep their own 3D.
// The keys a settlement row puts on the cell's key array before the engine copies it into its load request. The queue hook and the attach
// hook (TES::GridArrayLoad -> AttachCombinedObjectArt, the first load's path) run the same step: whichever comes first, the request holds
// the row's keys, and running it again changes nothing.
// A plan whose cell the engine kept, attached with its data and its art: verify runs and the cell goes active.
void AttachKeptForPoll(Rig& rig, const CellPlan& plan) {
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
    rig.engine.cells[kCell].artNodes = 4;
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.plans->NoteKept(kCell);
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.Tick(3);
}

// Settlement rows and their blocks' tomes stay as the session started with them (SS2 lab, 29 Nov 2026).
void TestSettlementPins() {
    const auto row = [](std::uint32_t cell, std::vector<std::uint32_t> keys, std::uint32_t addedFrom, std::string folder) {
        CellPlan p;
        p.cell = cell;
        p.keys = std::move(keys);
        p.addedFrom = addedFrom;
        p.folder = std::move(folder);
        return p;
    };
    const auto tome = [](std::uint32_t root, std::vector<std::uint32_t> cells, std::string folder) {
        VisPlan t;
        t.root = root;
        t.cells = std::move(cells);
        t.folder = std::move(folder);
        t.plugin = "Fallout4.esm";
        return t;
    };
    // The first table: settlement A (cell 0xA1) in block 0xA0 with its tome, a main row in the same block (0xA2), settlement B (0xB1)
    // whose block has no tome in the table, and an unrelated main row (0xC1).
    const PlanTable first({row(0xA1, {1, 2, 3}, 2, "a1-v1"), row(0xA2, {7}, 0, "a2-v1"), row(0xB1, {4, 5}, 1, "b1-v1"), row(0xC1, {9}, 0, "c1-v1")},
                          {tome(0xA0, {0xA0, 0xA1, 0xA2}, "a0-v1")});
    const auto pins = PinSettlements(first);
    Check(pins.roots.size() == 1 && pins.roots.contains(0xA0) && pins.rows.size() == 2 && pins.tomes.size() == 1,
          "pins: the settlement with its block's tome pins that block (its row, the block's main row, the tome)");
    std::size_t held = 0;
    const auto served = WithPinnedSettlements(first, pins, &held);
    Check(served->Find(0xA1) && served->Find(0xA2) && !served->Find(0xB1) && served->Find(0xC1) && held == 1,
          "pins: a settlement row without its tome is not served this session at all");
    // A later table: every row and the tome changed, settlement A rebaked, a new settlement D, B now with a tome.
    const PlanTable next({row(0xA1, {1, 2, 3, 8}, 2, "a1-v2"), row(0xA2, {7}, 0, "a2-v2"), row(0xB1, {4, 5}, 1, "b1-v2"), row(0xC1, {9}, 0, "c1-v2"),
                          row(0xD1, {6, 7}, 1, "d1-v1")},
                         {tome(0xA0, {0xA0, 0xA1, 0xA2}, "a0-v2"), tome(0xB0, {0xB0, 0xB1}, "b0-v1"), tome(0xC0, {0xC0, 0xC1}, "c0-v2")});
    const auto later = WithPinnedSettlements(next, pins, &held);
    Check(later->Find(0xA1) && later->Find(0xA1)->folder == "a1-v1" && later->Find(0xA2) && later->Find(0xA2)->folder == "a2-v1",
          "pins: the pinned block's rows stay as the session started with them");
    Check(later->FindVis(0xA1) && later->FindVis(0xA1)->folder == "a0-v1", "pins: and so does its tome");
    Check(!later->Find(0xB1) && !later->Find(0xD1) && held == 2, "pins: settlement rows the session did not start with wait for the next start");
    Check(later->Find(0xC1) && later->Find(0xC1)->folder == "c1-v2" && later->FindVis(0xC1) && later->FindVis(0xC1)->folder == "c0-v2" && later->FindVis(0xB1),
          "pins: everything else follows the new table");
    const auto none = WithPinnedSettlements(next, SettlementPins{}, &held);
    Check(!none->Find(0xA1) && !none->Find(0xB1) && !none->Find(0xD1) && none->Find(0xA2) && held == 3,
          "pins: with no plans before the data load, no settlement row is served in the session");
}

void TestPlanKeyAppend() {
    CellPlan plan;
    plan.cell = kCell;
    plan.keys = {0x11, 0x22, 0x33, 0x44};
    plan.addedFrom = 2;
    const auto apply = [&](std::vector<std::uint32_t>& array, std::optional<std::uint32_t>& known) {
        const auto step = PlanKeyAppend(&plan, array, known);
        if (step.rememberEngine) known = step.engine;
        array.resize(std::min<std::size_t>(array.size(), step.keep));
        array.insert(array.end(), step.append.begin(), step.append.end());
    };
    {
        std::vector<std::uint32_t> array{0x11, 0x22};
        std::optional<std::uint32_t> known;
        apply(array, known);  // the load's attach makes the request first
        Check(array == plan.keys && known == 2u, "append: the first hook (the load's attach) puts the row's keys on and remembers the engine's 2");
        apply(array, known);  // then the queue of the same attach
        Check(array == plan.keys, "append: the second hook changes nothing");
        const auto again = PlanKeyAppend(&plan, array, known);
        Check(again.keep == 4 && again.append.empty(), "append: a complete array is not written at all (no cut another thread could see)");
    }
    {
        const std::vector<std::uint32_t> tail{0x11, 0x22, 0x33};
        const auto step = PlanKeyAppend(&plan, tail, 2u);
        Check(step.keep == 2 && step.append == std::vector<std::uint32_t>{0x33, 0x44} && !step.rememberEngine,
              "append: an earlier row's tail is cut back to the engine's keys before this row's go on");
    }
    {
        const std::vector<std::uint32_t> other{0x11, 0x99};
        const auto step = PlanKeyAppend(&plan, other, std::nullopt);
        Check(step.keep == 2 && step.append.empty() && !step.rememberEngine, "append: another build's keys: nothing is appended");
    }
    {
        const std::vector<std::uint32_t> ours{0x11, 0x22, 0x33, 0x44};
        const auto step = PlanKeyAppend(nullptr, ours, 2u);
        Check(step.keep == 2 && step.append.empty(), "append: no row for the cell any more: our tail goes");
        const auto unknown = PlanKeyAppend(&plan, std::vector<std::uint32_t>{0x11, 0x22}, 5u);
        Check(unknown.engine == 2 && unknown.append.size() == 2, "append: a remembered count beyond the array is not trusted");
    }
    // The index preload hook skips exactly the cells whose row adds keys (d2-settle-diag, 21 Nov).
    Check(AddsKeys(plan), "preload: a row with keys past addedFrom adds keys (its cell skips the engine's index preload)");
    CellPlan repair;
    repair.cell = kCell;
    repair.keys = {0x11, 0x22};
    PlanRef merged;
    merged.form = 0x2000;
    merged.key = 0x22;
    repair.refs.push_back(merged);
    Check(!AddsKeys(repair), "preload: a repair row (every key the engine's, refs merged) keeps the engine's preload");
    merged.keep3d = true;
    repair.refs.push_back(merged);
    repair.refs.front().keep3d = true;
    Check(AddsKeys(repair), "preload: a row without addedFrom whose key holds only objects that keep their own 3D adds that key");
}

void TestSettlementKeys() {
    const auto makePlan = [](bool rebuilt) {
        CellPlan plan;
        plan.cell = kCell;
        plan.cls = CellClass::Intact;
        plan.keys = {0x11, 0x22, 0x33};
        plan.addedFrom = 2;
        plan.folder = "0000e12e-5e771e";
        plan.files.push_back({"0000e12e_00000033_oc.nif", 0x33, false, 10});
        PlanRef added;
        added.form = 0x2000;
        added.key = 0x33;
        added.keep3d = true;
        added.swapKnown = added.own3dInGame = true;
        plan.refs.push_back(added);
        if (rebuilt) {
            plan.files.push_back({"0000e12e_00000022_oc.nif", 0x22, false, 10});
            PlanRef inEngineKey = added;
            inEngineKey.form = 0x2001;
            inEngineKey.key = 0x22;
            plan.refs.push_back(inEngineKey);
        }
        return plan;
    };
    struct Scene {
        FakeNode root11, root22, root33, shape2000, shape2001;
    };
    const auto attach = [](Rig& rig, Scene& scene, const CellPlan& plan) {
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.keyRoots = {{0x11, &scene.root11}, {0x22, &scene.root22}, {0x33, &scene.root33}};
        rig.engine.shapes[0x2000] = {{reinterpret_cast<std::uintptr_t>(&scene.shape2000), false}};
        rig.engine.shapes[0x2001] = {{reinterpret_cast<std::uintptr_t>(&scene.shape2001), false}};
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
        rig.engine.cells[kCell].artNodes = 6;
        rig.engine.keys[kCell] = plan.keys;  // the queue hook appended the new key
        rig.engine.loadedKeys[kCell] = plan.keys;
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(2);
    };
    auto options = Options();
    options.twoTier = true;
    options.changes = true;

    {  // The engine kept its own tome (an in-place load): the new key hides, the object keeps its own 3D, nothing drops.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        attach(rig, scene, makePlan(false));
        Check(scene.root33.flags == 1, "without our tome the added key's art hides");
        Check(scene.root11.flags == 0 && scene.root22.flags == 0, "the engine's own keys are never hidden");
        Check(scene.shape2000.flags == 0, "the object keeps its own 3D");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "and the cell does not drop");
        Check(Stats().Get(Counter::AddedKeysHeld) == 1, "held counter");

        // Scrapped while held: the object drew with its own 3D only, so nothing is undone (lab u7e-edit11 dropped 3 cells here).
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kCell);
        rig.injector.OnFrame();
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "a scrap while held keeps vanilla's precombines");
        Check(Stats().Get(Counter::ChangesOwn3D) == 1, "counted as a change of an object with its own 3D");
    }
    {  // The hide cannot be done yet: vanilla's keys are untouched, so no drop; it is tried again at each frame until it works.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        auto plan = makePlan(false);
        SetRefs(rig.engine, plan);
        attach(rig, scene, plan);
        rig.engine.keyRoots.erase(0x33);
        rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(3);
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "a failed hide keeps vanilla's precombines: no drop");
        const auto hides = [&] { return std::count(rig.engine.calls.begin(), rig.engine.calls.end(), std::string("hide 1")); };
        const auto before = hides();
        rig.engine.keyRoots[0x33] = &scene.root33;
        rig.Tick(2);
        Check(hides() == before + 1, "the hide is tried again and done once the key's node is there");
    }
    {  // Cached art of an earlier row: one of the two added keys has no model. The cell keeps the engine's art, and the key of ours that
       // is in hides (its chunks would draw beside the objects' own 3D). No drop.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        auto plan = makePlan(false);
        plan.keys.push_back(0x44);
        plan.files.push_back({"0000e12e_00000044_oc.nif", 0x44, false, 10});
        rig.engine.tomesServed.insert(kCell);
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.keyRoots = {{0x11, &scene.root11}, {0x22, &scene.root22}, {0x33, &scene.root33}};
        rig.engine.shapes[0x2000] = {{reinterpret_cast<std::uintptr_t>(&scene.shape2000), false}};
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
        rig.engine.cells[kCell].artNodes = 6;
        rig.engine.keys[kCell] = plan.keys;
        rig.engine.loadedKeys[kCell] = {0x11, 0x22, 0x33};
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(3);
        Check(rig.injector.StateOf(kCell) == CellState::Refused, "a missing added key: the cell keeps the engine's art");
        Check(scene.root33.flags == 1 && scene.root11.flags == 0 && scene.root22.flags == 0, "the added key of ours that is in hides, the engine's do not");
        Check(scene.shape2000.flags == 0, "the object keeps its own 3D");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "no drop");
    }
    {  // The row is stale (an object of it was scrapped and saved): verify refuses, the added art hides, nothing drops.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(false));
        Check(scene.shape2000.flags == 1, "first attach: ours throughout");
        rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
        rig.engine.refs.erase(0x2000);
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(3);
        Check(rig.injector.StateOf(kCell) == CellState::Refused, "refused");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "a stale settlement row drops nothing");
        Check(scene.root33.flags == 1, "its added art hides");
    }
    {  // Our tome is in: the object's drawn shape hides, the chunk draws it.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(false));
        Check(rig.injector.StateOf(kCell) == CellState::Active, "active with our tome");
        Check(scene.root33.flags == 0 && scene.shape2000.flags == 1, "with our tome the object's shape hides and the chunk shows");

        // Scrapped: the added key's art hides, the object shows (gone with its own 3D in game), no whole-cell drop.
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kCell);
        rig.injector.OnFrame();
        Check(scene.shape2000.flags == 0, "a scrapped added-key object un-hides at once");
        Check(scene.root33.flags == 1, "and the added key's art hides");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "vanilla's precombines stay: no drop");
    }
    {  // Rebuilt engine key, all cached (an in-place load): vanilla stays, the added key hides.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        attach(rig, scene, makePlan(true));
        Check(scene.root33.flags == 1 && scene.root22.flags == 0, "cached art: only the added key hides, never the rebuilt engine key");
        Check(scene.shape2000.flags == 0 && scene.shape2001.flags == 0, "both objects keep their own 3D");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "no drop");

        // The engine's own art holds none of the player's objects: a scrap in the rebuilt key needs no drop either.
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2001, kCell);
        rig.injector.OnFrame();
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "a scrap in a key the engine kept its own art for: no drop");
    }
    {  // Our rebuilt file with the engine's tome: chunk ids would not fit the previs, back to the originals.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.filesServed.insert(0x22);
        attach(rig, scene, makePlan(true));
        rig.Tick();
        Check(rig.engine.Called(std::format("drop {:X}", kCell)), "our art with the engine's tome drops the cell");
    }
    {  // Ours throughout: both objects' shapes hide.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.filesServed.insert(0x22);
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(true));
        Check(rig.injector.StateOf(kCell) == CellState::Active, "active with our files and tome");
        Check(scene.shape2000.flags == 1 && scene.shape2001.flags == 1, "every player-built object's shape hides");
        Check(scene.root22.flags == 0 && scene.root33.flags == 0, "no key art hides");

        // Our rebuilt chunk holds the object: a scrap there still has to take our art away.
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2001, kCell);
        rig.injector.OnFrame();
        Check(rig.engine.Called(std::format("drop {:X}", kCell)), "a scrap in our rebuilt chunk drops the cell");
    }
    {  // Detached: our art went with the cell, so a change to one of its objects needs nothing.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(false));
        rig.injector.OnCellEvent(EventKind::CellPreDetach, kCell);
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kCell);
        rig.injector.OnFrame();
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "a change after the detach drops nothing");
    }
    {  // Repainted during play (no event): the poll finds it. The added key's art hides, the object shows with its own 3D, no drop.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(false));
        Check(rig.injector.StateOf(kCell) == CellState::Active && scene.shape2000.flags == 1, "repaint: active with our tome");
        rig.engine.refs[0x2000].materialSwap = 0x901;
        rig.Tick(3);
        Check(Stats().Get(Counter::SwapChanges) == 1, "repaint: the poll finds the new swap");
        Check(scene.shape2000.flags == 0 && scene.root33.flags == 1, "repaint: the object shows with its own 3D, the added key's art hides");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "repaint: vanilla's precombines stay, no drop");
    }
    {  // Moved by a path no hook sees: the poll compares the placement and reacts as to a hooked move.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        auto plan = makePlan(false);
        plan.refs[0].hasPlacement = true;
        attach(rig, scene, plan);
        Check(rig.injector.StateOf(kCell) == CellState::Active && scene.shape2000.flags == 1, "unhooked move: active with our tome");
        rig.engine.refs[0x2000].position[0] = 64.0f;
        rig.Tick(3);
        Check(rig.injector.StateOf(kCell) == CellState::Refused, "unhooked move: the poll refuses the row");
        Check(scene.shape2000.flags == 0 && scene.root33.flags == 1, "unhooked move: the object shows where it is, the chunk that held it hides");
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "unhooked move: no drop");
    }
    {  // Scrapped while our art is being loaded again: the hide waits for the art however long it takes (no time limit), then hides.
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(false));
        rig.engine.cells[kCell].artAttached = false;
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kCell);
        rig.Tick(options.artTimeoutFrames + 4);
        Check(scene.root33.flags == 0 && !rig.engine.Called(std::format("drop {:X}", kCell)), "late art: nothing to hide yet, nothing dropped");
        rig.engine.cells[kCell].artAttached = true;
        rig.Tick();
        Check(scene.root33.flags == 1, "late art: the chunk that held the scrapped object hides when it comes in, past the old time limit");
    }
    {  // Scrapped, and the chunk cannot be hidden: tried at each frame, then the cell drops (it would show the scrapped object).
        Stats().ResetForTest();
        Rig rig(options);
        Scene scene;
        rig.engine.tomesServed.insert(kCell);
        attach(rig, scene, makePlan(false));
        rig.engine.keyRoots.erase(0x33);
        rig.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kCell);
        rig.Tick(2);
        Check(!rig.engine.Called(std::format("drop {:X}", kCell)), "unhidable: tried again first");
        rig.Tick(options.artTimeoutFrames + 2);
        Check(rig.engine.Called(std::format("drop {:X}", kCell)), "unhidable: then back to the originals (fail closed)");
    }
}

void TestPollCatchesUnhookedRemoval() {
    // A plain row (a wiped cell kept with our data): a combined reference disabled by a path no hook sees. The poll finds it and the
    // cell drops, as for a hooked change: the chunk would show the object.
    Stats().ResetForTest();
    auto options = Options();
    options.changes = true;
    Rig rig(options);
    auto plan = MakePlan(3);
    SetRefs(rig.engine, plan);
    AttachKeptForPoll(rig, plan);
    Check(rig.injector.StateOf(kCell) == CellState::Active, "poll: active");
    rig.engine.refs[0x1001].disabled = true;
    rig.Tick(3);
    Check(rig.engine.Called(std::format("drop {:X}", kCell)), "poll: an unhooked disable drops the cell");
}

// ---- material swaps and object mods (parity B) ---------------------------------------------------------------------------
// A plan whose cell the engine kept, attached with its data: verify runs, and a kept cell that fails drops.
void AttachKept(Rig& rig, const CellPlan& plan) {
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.plans->NoteKept(kCell);
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.Tick(3);
}

void TestSwaps() {
    const auto dropped = [](const Rig& rig) { return rig.engine.Called(std::format("drop {:X}", kCell)); };
    // Another swap on an object refuses the cell at verify, whether the object would draw its own 3D without us or is 3D-less in a
    // vanilla build as well (owner rule, 18 Nov: a chunk never shows the old material, even where vanilla would). The kept cell drops.
    for (const bool own3d : {true, false}) {
        Stats().ResetForTest();
        Rig rig(Options());
        auto plan = MakePlan(4);
        plan.refs[2].own3dInGame = own3d;
        plan.refs[2].materialSwap = 0x900;
        SetRefs(rig.engine, plan);
        rig.engine.refs[plan.refs[2].form].materialSwap = 0x901;
        AttachKept(rig, plan);
        Check(rig.injector.StateOf(kCell) == CellState::Refused && rig.injector.RefusalOf(kCell) == Refusal::RefMaterialChanged,
              own3d ? "swap: another swap on an own-3D object refuses its cell" : "swap: another swap on a 3D-less precombined object refuses its cell too");
        Check(Stats().Get(Refusal::RefMaterialChanged) == 1 && dropped(rig), "swap: counted, and the cell the engine kept goes back to its originals");
        Check(Stats().Get(Counter::SwapsChecked) == 2, "swap: the refs before it were compared");
    }
    {   // The bake's own swap on the object: verify goes through.
        Stats().ResetForTest();
        Rig rig(Options());
        auto plan = MakePlan(4);
        plan.refs[1].materialSwap = 0x900;
        SetRefs(rig.engine, plan);
        rig.engine.refs[plan.refs[1].form].materialSwap = 0x900;
        AttachKept(rig, plan);
        Check(rig.injector.StateOf(kCell) == CellState::WaitingArt && Stats().Get(Counter::SwapsChecked) == 4, "swap: the bake's swap passes, every ref compared");
    }
    {   // Object mods.
        Stats().ResetForTest();
        Rig rig(Options());
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1001].objectMods = true;
        AttachKept(rig, plan);
        Check(rig.injector.RefusalOf(kCell) == Refusal::RefObjectMods && dropped(rig), "object mods refuse the cell");
    }
    {   // A swap this game version cannot read, and a plan that does not know the bake's swap: fail closed.
        Stats().ResetForTest();
        Rig rig(Options());
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1000].swapRead = false;
        AttachKept(rig, plan);
        Check(rig.injector.RefusalOf(kCell) == Refusal::RefSwapUnknown, "an unreadable swap refuses the cell");
        Rig manifest(Options());
        auto unknown = MakePlan(3);
        unknown.refs[2].swapKnown = false;
        SetRefs(manifest.engine, unknown);
        AttachKept(manifest, unknown);
        Check(manifest.injector.RefusalOf(kCell) == Refusal::RefSwapUnknown, "a plan without the bake's swap refuses the cell");
    }
    {   // bCheckMaterialSwaps=0: nothing compared, the old behaviour.
        Stats().ResetForTest();
        auto options = Options();
        options.checkSwaps = false;
        Rig rig(options);
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1001].materialSwap = 0x901;
        rig.engine.refs[0x1002].swapRead = false;
        AttachKept(rig, plan);
        Check(rig.injector.StateOf(kCell) == CellState::WaitingArt && Stats().Get(Counter::SwapsChecked) == 0, "bCheckMaterialSwaps=0: not compared");
    }
    {   // A ref the cell's data names from elsewhere (a persistent one) is drawn from the chunk all the same: its swap still counts.
        Stats().ResetForTest();
        Rig rig(Options());
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.engine.refs[0x1001].inCell = false;
        rig.engine.refs[0x1001].materialSwap = 0x901;
        AttachKept(rig, plan);
        Check(rig.injector.RefusalOf(kCell) == Refusal::RefMaterialChanged && Stats().Get(Refusal::RefNotInCell) == 1, "a ref elsewhere with another swap refuses the cell");
    }
    // The poll while the cell is active: a repaint during play (no event) takes the cell back to its originals. Only with bRuntimeChanges.
    for (const bool changes : {true, false}) {
        Stats().ResetForTest();
        auto options = Options();
        options.changes = changes;
        Rig rig(options);
        auto plan = MakePlan(5);
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
        rig.engine.cells[kCell].artNodes = 8;
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(2);
        Check(rig.injector.StateOf(kCell) == CellState::Active, "poll: the cell is active");
        rig.Tick(4);
        Check(changes ? Stats().Get(Counter::SwapsPolled) >= 5 : Stats().Get(Counter::SwapsPolled) == 0, changes ? "poll: every ref of the active cell is read, a batch a frame" : "poll: off without bRuntimeChanges");
        Check(Stats().Get(Counter::SwapChanges) == 0 && !dropped(rig), "poll: nothing changed, nothing done");
        rig.engine.refs[0x1003].materialSwap = 0x901;
        rig.Tick(6);
        if (changes) {
            Check(Stats().Get(Counter::SwapChanges) == 1 && dropped(rig) && rig.injector.StateOf(kCell) == CellState::Dropped, "poll: a repaint drops the cell, once");
        } else {
            Check(Stats().Get(Counter::SwapChanges) == 0 && !dropped(rig) && rig.injector.StateOf(kCell) == CellState::Active, "poll: without bRuntimeChanges the cell stays");
        }
    }
    {   // Object mods put on during play: the same.
        Stats().ResetForTest();
        auto options = Options();
        options.changes = true;
        Rig rig(options);
        auto plan = MakePlan(3);
        SetRefs(rig.engine, plan);
        rig.Plan(plan);
        rig.engine.cells[kCell] = AttachedCell(true);
        rig.engine.keys[kCell] = {0x11, 0x22};
        rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
        rig.engine.cells[kCell].artNodes = 8;
        rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
        rig.Tick(2);
        rig.engine.refs[0x1000].objectMods = true;
        rig.Tick(4);
        Check(Stats().Get(Counter::SwapChanges) == 1 && dropped(rig), "poll: object mods drop the cell");
    }
}

void TestPrevisInFlow() {
    Stats().ResetForTest();
    auto options = Options();
    options.previsMode = 1;
    Rig rig(options);
    auto plan = MakePlan(1);
    plan.files.push_back({"a.nif", 0x11, false, 1});
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.cells[kCell].visCalcDate = 700;
    rig.engine.cells[kCell].artRequested = rig.engine.cells[kCell].artAttached = true;
    rig.engine.cells[kCell].artNodes = 4;
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.Tick(2);
    Check(rig.engine.Called("date 0"), "unproven baked art: previs off in this cell");
    Check(Stats().Get(Counter::PrevisForcedOff) == 1, "counted");
}

void TestPrevisSuspend() {
    // The blocks: roots at multiples of 3, each the root and its 8 neighbours; a scene reads the cells within 2 of its root.
    Check(PrevisBlockOf(7, 1, 0) == PrevisBlock{7, 0, 0} && PrevisBlockOf(7, 2, -2) == PrevisBlock{7, 3, -3} && PrevisBlockOf(7, -1, 4) == PrevisBlock{7, 0, 3},
          "a cell's block");
    Check(PrevisBlockOf(7, -2, 0) == PrevisBlock{7, -3, 0} && PrevisBlockOf(7, -4, 0) == PrevisBlock{7, -3, 0} && PrevisBlockOf(7, -5, 0) == PrevisBlock{7, -6, 0},
          "negative grids round down");
    Check(PrevisBlocksAround(7, 0, 0) == std::vector<PrevisBlock>{{7, 0, 0}}, "a root: only its own block reads it");
    Check(PrevisBlocksAround(7, 1, 0) == std::vector<PrevisBlock>{{7, 0, 0}, {7, 3, 0}}, "next to a root: two blocks");
    Check(PrevisBlocksAround(7, -1, -2) == std::vector<PrevisBlock>{{7, -3, -3}, {7, -3, 0}, {7, 0, -3}, {7, 0, 0}}, "a corner: four blocks");
    Check(PrevisBlocksAround(7, 5, 3) == std::vector<PrevisBlock>{{7, 3, 3}, {7, 6, 3}}, "two in x, one in y");

    CellPlan proven;
    proven.visCalcDate = 900;
    proven.previsIdsMatch = true;
    proven.files.push_back({"a", 1, false, 1});
    Check(DecidePrevis(proven, 1, 500, nullptr, true) == PrevisAction::ForceOff, "suspended: previs off whatever the proof");
    Check(DecidePrevis(proven, 1, 0, nullptr, true) == PrevisAction::Leave, "suspended and already off: no write, no date back");
    Check(DecidePrevis(proven, 0, 500, nullptr, true) == PrevisAction::Leave, "mode 0 leaves everything");

    // A drop: the attached cells of the blocks around lose their date at once, a cell that attaches there later at its attach.
    Stats().ResetForTest();
    auto options = Options();
    options.changes = true;
    options.previsMode = 1;
    Rig rig(options);
    auto plan = MakePlan(3);
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    constexpr std::uint32_t kWorld = 0x3C, kNear = 0x60, kFar = 0x61, kLater = 0x62, kOtherWorld = 0x63, kInterior = 0x64;
    rig.engine.places[kCell] = {kWorld, 1, 0};        // blocks (0,0) and (3,0) read it
    rig.engine.places[kNear] = {kWorld, 2, 1};        // block (3,0)
    rig.engine.places[kFar] = {kWorld, 7, 0};         // block (6,0)
    rig.engine.places[kLater] = {kWorld, -1, 1};      // block (0,0)
    rig.engine.places[kOtherWorld] = {0x99, 2, 1};    // block (3,0) of another worldspace
    for (const auto cell : {kCell, kNear, kFar}) {
        rig.engine.cells[cell] = AttachedCell(cell == kCell);
        rig.engine.cells[cell].visCalcDate = 500;
        rig.engine.attached.push_back(cell);
    }
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.queue.Drain(1000.0);
    rig.injector.OnRefChange(EventKind::RefDisabled, 0x1001, kCell);
    rig.injector.OnFrame();
    Check(rig.engine.Called(std::format("drop {:X}", kCell)), "the change drops the cell");
    Check(rig.engine.cells[kCell].visCalcDate == 0 && rig.engine.cells[kNear].visCalcDate == 0, "previs off in the cell and its neighbour block's cell");
    Check(rig.engine.cells[kFar].visCalcDate == 500, "a block whose scene never read the cell keeps its previs");
    Check(Stats().Get(Counter::PrevisSuspendedBlocks) == 2 && Stats().Get(Counter::PrevisSuspendedCells) == 2, "two blocks, two dates");

    for (const auto cell : {kLater, kOtherWorld}) {
        rig.engine.cells[cell] = AttachedCell(false);
        rig.engine.cells[cell].visCalcDate = 500;
        rig.injector.OnCellEvent(EventKind::CellPostAttach, cell);
    }
    Check(rig.engine.cells[kLater].visCalcDate == 0, "a cell of a suspended block that attaches later loses its date");
    Check(rig.engine.cells[kOtherWorld].visCalcDate == 500, "the same grid in another worldspace keeps its previs");

    // The dropped cell attaches again: dropped again, and no second suspension of the same blocks.
    rig.engine.cells[kCell].hasExtra = true;
    rig.engine.cells[kCell].visCalcDate = 500;  // its record's date again
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    rig.injector.OnFrame();
    Check(rig.engine.cells[kCell].visCalcDate == 0, "back with its record's date: off again");
    Check(Stats().Get(Counter::PrevisSuspendedBlocks) == 2, "the blocks were suspended already");

    // A load: every date comes from its record again and nothing stays suspended.
    rig.injector.Reset();
    rig.engine.cells[kLater].visCalcDate = 500;
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kLater);
    Check(rig.engine.cells[kLater].visCalcDate == 500, "after a load the block's previs is back");

    // An interior (no place): only its own previs goes off.
    Stats().ResetForTest();
    Rig inside(options);
    inside.engine.cells[kInterior] = AttachedCell(true);
    inside.engine.cells[kInterior].visCalcDate = 500;
    inside.engine.cells[kNear] = AttachedCell(false);
    inside.engine.cells[kNear].visCalcDate = 500;
    inside.engine.places[kNear] = {kWorld, 2, 1};
    inside.engine.attached = {kInterior, kNear};
    inside.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kInterior);
    inside.injector.OnFrame();
    Check(inside.engine.Called(std::format("drop {:X}", kInterior)), "the interior drops");
    Check(inside.engine.cells[kInterior].visCalcDate == 0 && inside.engine.cells[kNear].visCalcDate == 500, "only the interior's own previs goes off");
    Check(Stats().Get(Counter::PrevisSuspendedBlocks) == 1 && Stats().Get(Counter::PrevisSuspendedCells) == 1, "one interior, one date");

    // A row with baked art refused at verify (lab p1-suspend: refNotInCell, nothing combined yet): no drop, but the tomes around were
    // baked with its chunks, so previs goes off around it all the same.
    Stats().ResetForTest();
    auto building = options;
    building.lateInject = true;  // a row built from nothing, as the lab's mod exteriors
    Rig refused(building);
    auto baked = MakePlan(2);
    baked.files.push_back({"a.nif", 0x11, false, 1});
    SetRefs(refused.engine, baked);
    refused.engine.refs[0x1001].inCell = false;  // one object stands in another cell
    refused.Plan(baked);
    refused.engine.places[kCell] = {kWorld, 1, 0};
    refused.engine.places[kNear] = {kWorld, 2, 1};
    refused.engine.cells[kCell] = AttachedCell(false);
    refused.engine.cells[kCell].visCalcDate = 500;
    refused.engine.cells[kNear] = AttachedCell(false);
    refused.engine.cells[kNear].visCalcDate = 500;
    refused.engine.attached = {kCell, kNear};
    refused.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    refused.Tick(3);
    Check(refused.injector.RefusalOf(kCell) == Refusal::RefNotInCell, "refused at verify");
    Check(!refused.engine.Called(std::format("drop {:X}", kCell)), "nothing combined: no drop");
    Check(refused.engine.cells[kCell].visCalcDate == 0 && refused.engine.cells[kNear].visCalcDate == 0, "previs off around the refused row all the same");
    Check(Stats().Get(Counter::PrevisSuspendedBlocks) == 2, "its two blocks");

    // iPrevisMode 0: previs is the engine's alone.
    Stats().ResetForTest();
    auto off = options;
    off.previsMode = 0;
    Rig engineOnly(off);
    engineOnly.engine.cells[kInterior] = AttachedCell(true);
    engineOnly.engine.cells[kInterior].visCalcDate = 500;
    engineOnly.engine.attached = {kInterior};
    engineOnly.injector.OnRefChange(EventKind::RefDisabled, 0x2000, kInterior);
    engineOnly.injector.OnFrame();
    Check(engineOnly.engine.cells[kInterior].visCalcDate == 500 && Stats().Get(Counter::PrevisSuspendedBlocks) == 0, "mode 0: the date stays");
}

void TestQueueBudget() {
    // Verify cuts itself into items; the queue's budget decides how many run per frame; the order per cell holds.
    Stats().ResetForTest();
    auto options = Options();
    options.verifyBatch = 8;
    Rig rig(options);
    auto plan = MakePlan(100);
    SetRefs(rig.engine, plan);
    rig.Plan(plan);
    rig.engine.cells[kCell] = AttachedCell(true);
    rig.engine.keys[kCell] = {0x11, 0x22};
    rig.injector.OnCellEvent(EventKind::CellPostAttach, kCell);
    int frames = 0;
    while (rig.queue.Pending() && frames < 100) {
        rig.queue.Drain(0.0);  // the budget is spent after one item
        ++frames;
    }
    Check(frames == 13, "100 refs in batches of 8 took 13 frames at the minimum budget");
    Check(rig.injector.StateOf(kCell) == CellState::WaitingArt, "and then verify finished");
}

void TestSettings() {
    const auto defaults = ParseSettings("");
    Check(defaults.settings.repairWipedCells && defaults.settings.rebuildMissingCells && defaults.settings.runtimeChanges && defaults.settings.moreObjectTypes &&
              defaults.settings.serveBakedFiles && defaults.settings.checkMaterialSwaps && defaults.settings.previsMode == 1 && defaults.settings.injectCells.empty(),
          "every injection switch is on by default (owner, 20 Nov), with no lab list");
    const auto text = ParseSettings("[Features]\nbRepairWipedCells=0\n[Inject]\nsInjectCells=0000E12E\nbServeBakedFiles=0\niPrevisMode=9\n");
    Check(!text.settings.repairWipedCells && !text.settings.serveBakedFiles && text.settings.injectCells == "0000E12E", "lab keys read");
    Check(text.settings.previsMode == 1 && !text.warnings.empty(), "a bad value costs only that value (it keeps the default)");
}

void TestPlanLoader(const fs::path& scratch) {
    std::error_code e;
    fs::remove_all(scratch, e);
    const auto folder = scratch / L"meshes" / L"precombined" / L"fobj" / L"0000e12e-ab12";
    fs::create_directories(folder / L"manifest", e);
    const auto nif = MakeNif("NiNode");
    const auto write = [](const fs::path& p, std::string_view text) { Check(!AtomicWriteFile(p, text), "test file written"); };
    write(folder / L"0000e12e_00000011_oc.nif", nif);
    write(folder / L"0000e12e_00000022_oc.nif", nif);
    write(folder / L"0000e12e_physics.nif", nif);
    write(folder / L"manifest" / L"a.json",
          R"({"format":"fobj-oc-manifest","version":1,"cell":"0000E12E","key":"00000011","file":"x","chunks":1,"refs":[{"ref":"0016DE31","type":"SCOL","keep3d":false,"instances":[],"collision":[]},{"ref":"0016DE25","type":"ACTI","keep3d":true,"instances":[],"collision":[]}],"sources":[]})");
    write(folder / L"fobj-plan.json", R"({"keys":["00000022","00000011"],"vis_calc_date":321,"precombine_date":123,"previs_ids_match":false})");

    auto load = LoadCellPlan(scratch, kCell, true);
    Check(load.plan.has_value(), "the plan loads: " + load.detail);
    if (load.plan) {
        Check(load.plan->folder == "0000e12e-ab12", "the content-named folder is found");
        Check(load.plan->files.size() == 3 && load.plan->BakedArt(), "files");
        Check(load.plan->keys.size() == 2 && load.plan->keys[0] == 0x22, "key order from the plan file");
        Check(load.plan->refs.size() == 2 && load.plan->refs[0].form == 0x16DE25 && load.plan->refs[0].keep3d, "refs from the manifest");
        Check(load.plan->visCalcDate == 321 && load.plan->precombineDate == 123, "dates");
    }
    const auto keepOnly = LoadCellPlan(scratch, 0x12345, false);
    Check(keepOnly.plan && keepOnly.plan->files.empty(), "serving off: a plan that keeps the engine's art");
    const auto none = LoadCellPlan(scratch, 0x12345, true);
    Check(!none.plan && none.refusal == Refusal::PlanFileMissing, "serving on and no folder: refused");

    // Any bad file refuses the whole cell.
    write(folder / L"0000e12e_00000033_oc.nif", MakeNif("NiTorchController"));
    const auto stray = LoadCellPlan(scratch, kCell, true);
    Check(!stray.plan && stray.refusal == Refusal::PlanFileBlocks, "a stray block in one file refuses the cell");
    fs::remove(folder / L"0000e12e_00000033_oc.nif", e);
    write(folder / L"0000ffff_00000033_oc.nif", nif);
    const auto foreign = LoadCellPlan(scratch, kCell, true);
    Check(!foreign.plan && foreign.refusal == Refusal::PlanFileBlocks, "another cell's file in the folder refuses the cell");
    fs::remove(folder / L"0000ffff_00000033_oc.nif", e);
    write(folder / L"fobj-plan.json", R"({"keys":["00000022"]})");
    const auto keys = LoadCellPlan(scratch, kCell, true);
    Check(!keys.plan, "a plan file whose keys differ from the files refuses the cell");
    write(folder / L"fobj-plan.json", "{not json");
    Check(!LoadCellPlan(scratch, kCell, true).plan, "a broken plan file refuses the cell");
    fs::remove_all(scratch, e);
}

int CheckFolder(const fs::path& folder) {
    std::error_code e;
    int files = 0, bad = 0;
    for (fs::recursive_directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
        if (!it->is_regular_file(e) || Lower(Utf8(it->path().extension())) != ".nif") continue;
        ++files;
        const auto bytes = ReadWholeFile(it->path(), 512u << 20);
        const auto result = bytes ? CheckOcNif(B(*bytes)) : NifCheckResult{};
        if (!result.ok) {
            ++bad;
            std::printf("  %s: %s\n", Utf8(it->path().filename()).c_str(), result.detail.c_str());
        }
    }
    std::printf("load-time check: %d files, %d failed\n", files, bad);
    Check(files > 0 && bad == 0, "every file of the folder passes");
    return bad;
}
}  // namespace

int PrintPlan(const fs::path& cache, const wchar_t* cellText) {
    const auto cell = static_cast<std::uint32_t>(std::wcstoul(cellText, nullptr, 16));
    const auto load = LoadCellPlan(cache, cell, true);
    if (!load.plan) {
        std::printf("refused: %.*s: %s\n", static_cast<int>(Name(load.refusal).size()), Name(load.refusal).data(), load.detail.c_str());
        return 1;
    }
    std::size_t keep3d = 0;
    for (const auto& ref : load.plan->refs) keep3d += ref.keep3d ? 1 : 0;
    std::printf("cell %08X: folder %s, %zu keys, %zu files, %zu refs (%zu keep3d), previs ids proven: %d\n", cell, load.plan->folder.c_str(), load.plan->keys.size(),
                load.plan->files.size(), load.plan->refs.size(), keep3d, load.plan->previsIdsMatch ? 1 : 0);
    if (!load.plan->files.empty()) {
        const auto& file = load.plan->files.front();
        std::printf("  engine asks %s\n  rewritten  %s\n  registered %s\n", EnginePath(*load.plan, file.name).c_str(), RewrittenPath(*load.plan, file.name).c_str(),
                    RegisteredName(*load.plan, file.name).c_str());
    }
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 4 && std::wstring_view(argv[1]) == L"--plan") return PrintPlan(argv[2], argv[3]);
    main_thread::Bind(GetCurrentThreadId());
    TestDecideKeep();
    TestPlanTable();
    TestNifCheck();
    TestNifShaderRule();
    TestPrevis();
    TestCheckRef();
    TestKeepFlow();
    TestStaleTickets();
    TestFailClosed();
    TestRefElsewhere();
    TestLateInject();
    TestOwnTome();
    TestMemberDate();
    TestChanges();
    TestTwoTier();
    TestTwoTierMarksFadeNode();
    TestPlanKeyAppend();
    TestSettlementPins();
    TestPollCatchesUnhookedRemoval();
    TestSettlementKeys();
    TestSwaps();
    TestPrevisInFlow();
    TestPrevisSuspend();
    TestQueueBudget();
    TestSettings();
    TestPlanLoader(fs::temp_directory_path() / L"FObjFO4InjectTest Ünïcødé 日本");
    if (argc >= 2) CheckFolder(argv[1]);
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
