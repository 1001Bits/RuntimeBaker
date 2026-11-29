// Faster Objects FO4 scanner self test: synthetic plugins for the reader, the load order, model E, the key model, the plan
// writer and the scan cache. No game data needed. Exit code 0 = pass.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "AssetDrift.h"
#include "Baker.h"
#include "Classify.h"
#include "KeyModel.h"
#include "LoadOrder.h"
#include "NifBounds.h"
#include "NifWriter.h"
#include "PlanWriter.h"
#include "PluginReader.h"
#include "ReportJson.h"
#include "Scan.h"
#include "ScanCache.h"
#include "World.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <Windows.h>
#include <zlib.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

using namespace fobj;
using namespace fobj::scan;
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
template <class A, class B>
void CheckEq(const A& a, const B& b, std::string_view what) {
    Check(a == b, what);
}

// A scratch folder with characters outside every ANSI code page (lesson: one accented letter broke all cells).
fs::path Scratch(std::wstring_view name) {
    auto root = fs::temp_directory_path() / L"FObjScanSelfTest Ünïcødé 日本 Ωmega 😀" / std::wstring(name);
    std::error_code e;
    fs::remove_all(root, e);
    fs::create_directories(root, e);
    return root;
}

// ---- plugin builder -------------------------------------------------------------------------------------------------

using Bytes = std::string;

template <class T>
Bytes Raw(const T& v) {
    return Bytes(reinterpret_cast<const char*>(&v), sizeof v);
}
Bytes Sig4(const char* s) { return Bytes(s, 4); }

Bytes Sub(const char* sig, const Bytes& body) {
    if (body.size() >= 0xFFFF) {
        return Sig4("XXXX") + Raw(u16{4}) + Raw(static_cast<u32>(body.size())) + Sig4(sig) + Raw(u16{0}) + body;
    }
    return Sig4(sig) + Raw(static_cast<u16>(body.size())) + body;
}
Bytes Zs(std::string_view s) { return Bytes(s) + '\0'; }
Bytes F32s(std::initializer_list<float> list) {
    Bytes out;
    for (const float f : list) out += Raw(f);
    return out;
}
Bytes U32s(std::initializer_list<u32> list) {
    Bytes out;
    for (const u32 v : list) out += Raw(v);
    return out;
}

Bytes Rec(const char* sig, u32 flags, u32 fid, u16 date, const Bytes& body, bool compress = false) {
    Bytes data = body;
    if (compress) {
        uLongf size = compressBound(static_cast<uLong>(body.size()));
        Bytes packed(size, '\0');
        compress2(reinterpret_cast<Bytef*>(packed.data()), &size, reinterpret_cast<const Bytef*>(body.data()), static_cast<uLong>(body.size()), 6);
        packed.resize(size);
        data = Raw(static_cast<u32>(body.size())) + packed;
        flags |= kFlagCompressed;
    }
    return Sig4(sig) + Raw(static_cast<u32>(data.size())) + Raw(flags) + Raw(fid) + Raw(static_cast<u32>(date)) + Raw(u16{131}) + Raw(u16{0}) + data;
}

Bytes Grup(u32 label, i32 type, const Bytes& body) {
    return Sig4("GRUP") + Raw(static_cast<u32>(body.size() + 24)) + Raw(label) + Raw(type) + Raw(u32{0}) + Raw(u32{0}) + body;
}
Bytes Top(const char* label, const Bytes& body) {
    u32 l = 0;
    std::memcpy(&l, label, 4);
    return Grup(l, 0, body);
}

Bytes Plugin(u32 flags, std::initializer_list<const char*> masters, const Bytes& body) {
    Bytes subs = Sub("HEDR", Raw(1.0f) + Raw(i32{100}) + Raw(u32{0x800}));
    for (const char* m : masters) subs += Sub("MAST", Zs(m)) + Sub("DATA", Raw(std::uint64_t{0}));
    return Rec("TES4", flags, 0, 0, subs) + body;
}

Bytes Stat(u32 fid, std::string_view edid, std::string_view model, u32 flags = 0, u16 date = 50, const Bytes& extra = {}) {
    return Rec("STAT", flags, fid, date, Sub("EDID", Zs(edid)) + (model.empty() ? Bytes{} : Sub("MODL", Zs(model))) + extra);
}

struct RefSpec {
    u32 fid = 0, base = 0;
    u16 date = 50;
    u32 flags = 0;
    std::array<float, 6> data{0, 0, 0, 0, 0, 0};
    Bytes extra;
};
Bytes Ref(const RefSpec& r, const char* sig = "REFR", bool compress = false) {
    Bytes b = Sub("NAME", Raw(r.base)) + r.extra + Sub("DATA", F32s({r.data[0], r.data[1], r.data[2], r.data[3], r.data[4], r.data[5]}));
    return Rec(sig, r.flags, r.fid, r.date, b, compress);
}

Bytes Xcri(std::initializer_list<u32> keys, std::initializer_list<std::pair<u32, u32>> pairs) {
    Bytes b = Raw(static_cast<u32>(keys.size())) + Raw(static_cast<u32>(pairs.size() * 2));
    for (const u32 k : keys) b += Raw(k);
    for (const auto& [ref, key] : pairs) b += Raw(ref) + Raw(key);
    return Sub("XCRI", b);
}

struct CellSpec {
    u32 fid = 0;
    std::string edid;
    u16 pcmb = 0, visi = 0;
    Bytes xcri;
    u32 flags = 0;
    u16 date = 50;
    Bytes extra;
    bool interior = true;
    i32 x = 0, y = 0;
};
Bytes CellRecord(const CellSpec& c) {
    Bytes b = c.edid.empty() ? Bytes{} : Sub("EDID", Zs(c.edid));
    b += Sub("DATA", Bytes(1, c.interior ? '\x01' : '\x02') + Bytes(1, '\0'));
    if (!c.interior) b += Sub("XCLC", Raw(c.x) + Raw(c.y) + Raw(u32{0}));
    b += c.xcri;
    if (c.pcmb) b += Sub("PCMB", Raw(c.pcmb) + Raw(u16{0}));
    if (c.visi) b += Sub("VISI", Raw(c.visi) + Raw(u16{0}));
    b += c.extra;
    return Rec("CELL", c.flags, c.fid, c.date, b);
}
Bytes CellChildren(u32 cell, const Bytes& persistent, const Bytes& temporary) {
    Bytes kids;
    if (!persistent.empty()) kids += Grup(cell, 8, persistent);
    if (!temporary.empty()) kids += Grup(cell, 9, temporary);
    return kids.empty() ? Bytes{} : Grup(cell, 6, kids);
}
Bytes InteriorCell(const CellSpec& c, const Bytes& persistent, const Bytes& temporary) {
    return Top("CELL", Grup(0, 2, Grup(0, 3, CellRecord(c) + CellChildren(c.fid, persistent, temporary))));
}
Bytes WorldTop(const Bytes& wrld, u32 world, const Bytes& cellsBody, const Bytes& persistentCell = {}) {
    return Top("WRLD", wrld + Grup(world, 1, persistentCell + Grup(0, 4, Grup(0, 5, cellsBody))));
}
Bytes Wrld(u32 fid, std::string_view edid, float landHeight = -2048.0f, u32 parent = 0, std::optional<u16> pnam = std::nullopt) {
    Bytes b = Sub("EDID", Zs(edid));
    if (parent) b += Sub("WNAM", Raw(parent));
    if (pnam) b += Sub("PNAM", Raw(*pnam));
    b += Sub("DNAM", F32s({landHeight, 0.0f}));
    return Rec("WRLD", 0, fid, 50, b);
}
Bytes Land(u32 fid, u16 date, float base, int rowDrop = 0, bool heights = true, bool compress = false) {
    Bytes vhgt = Raw(base);
    std::string deltas(33 * 33, '\0');
    if (rowDrop) deltas[33 * 2] = static_cast<char>(rowDrop);
    deltas[33 * 2 + 5] = static_cast<char>(rowDrop ? -2 : 0);
    vhgt += deltas + std::string(3, '\0');
    Bytes b = Sub("DATA", Raw(heights ? u32{1} : u32{0}));
    b += Sub("VNML", Bytes(3267, 'n')) + Sub("VHGT", vhgt) + Sub("VCLR", Bytes(3267, 'c'));
    return Rec("LAND", 0, fid, date, b, compress);
}

struct TestFile {
    std::string name;
    Bytes bytes;
};

class TestOrder {
public:
    explicit TestOrder(std::wstring_view folder) : folder_(Scratch(folder)) {}
    TestOrder& Add(const std::string& name, const Bytes& bytes) {
        const fs::path p = folder_ / Wide(name);
        AtomicWriteFile(p, std::string_view(bytes));
        request.plugins.push_back({name, p});
        return *this;
    }
    ScanRequest request;
    const fs::path& Folder() const { return folder_; }

private:
    fs::path folder_;
};

const CellReport* Find(const ScanResult& r, u32 cell) {
    for (const auto& c : r.cells) {
        if (c.cell == cell) return &c;
    }
    return nullptr;
}

// Model E on a cell: base master with one precombined interior.
constexpr u32 kBase = 0x1000, kCell = 0x2000, kRef = 0x3000, kKey = 0x0ABCDEF0;
constexpr u16 kBuilt = 100;
constexpr u32 kEsmFlag = 1;

Bytes BaseMaster(bool exterior = false, const Bytes& extraTemp = {}, const Bytes& extraTop = {}) {
    const Bytes stat = Top("STAT", Stat(kBase, "Wall", "Set\\Wall.nif") + extraTop);
    const RefSpec r{kRef, kBase, 50};
    const CellSpec c{kCell, "TestCell", kBuilt, kBuilt, Xcri({kKey}, {{kRef, kKey}}), 0, 50, {}, !exterior, 2, 3};
    if (!exterior) return Plugin(kEsmFlag, {}, stat + InteriorCell(c, {}, Ref(r) + extraTemp));
    return Plugin(kEsmFlag, {}, stat + WorldTop(Wrld(0x500, "TestWorld"), 0x500, CellRecord(c) + CellChildren(kCell, {}, Ref(r) + extraTemp)));
}

// A plugin's full copy of the base cell: refs given. Ids in plugins with master Fallout4.esm stay as they are (index 0).
Bytes OverrideCell(u32 flags, bool exterior, u16 pcmb, bool xcri, const Bytes& temp, u32 cellFlags = 0, const std::vector<const char*>& masters = {"Fallout4.esm"}) {
    const CellSpec c{kCell, "TestCell", pcmb, pcmb, xcri ? Xcri({kKey}, {{kRef, kKey}}) : Bytes{}, cellFlags, 50, {}, !exterior, 2, 3};
    Bytes body;
    if (!exterior) {
        body = InteriorCell(c, {}, temp);
    } else {
        body = WorldTop(Wrld(0x500, "TestWorld"), 0x500, CellRecord(c) + CellChildren(kCell, {}, temp));
    }
    Bytes subs = Sub("HEDR", Raw(1.0f) + Raw(i32{10}) + Raw(u32{0x800}));
    for (const char* m : masters) subs += Sub("MAST", Zs(m)) + Sub("DATA", Raw(std::uint64_t{0}));
    return Rec("TES4", flags, 0, 0, subs) + body;
}

ScanResult Classify(TestOrder& order, bool guardian = false) {
    order.request.guardian = guardian;
    ScanResult r = RunScan(order.request);
    Check(r.ok, "scan runs: " + r.error);
    return r;
}

// ---- reader --------------------------------------------------------------------------------------------------------

void TestReader() {
    const auto dir = Scratch(L"reader");
    RefSpec r{0x01000801, 0x01000800, 0xABCD, 0x800, {1.5f, -2.5f, 3.5f, 0.25f, 0.5f, 0.75f}};
    r.extra = Sub("XSCL", Raw(2.5f)) + Sub("XESP", U32s({0x123, 0})) + Sub("XMSP", Raw(u32{0x77})) + Sub("XLKR", U32s({0x00195411, 0x88})) + Sub("XATR", Raw(u32{1})) + Sub("XEMI", Raw(u32{2})) +
              Sub("XLRT", Raw(u32{3})) + Sub("VMAD", Bytes(4, 'v')) + Sub("XPRM", F32s({1, 2, 3, 0, 0, 0, 0, 0}) + Raw(u32{1})) + Sub("XRMR", Bytes("\x01\x00\x01\x00", 4)) + Sub("XLRM", U32s({0x90, 0x91})) +
              Sub("XPOD", U32s({0x92, 0x93}));
    const RefSpec persistent{0x01000802, 0x01000800, 7, 0x400};
    // The big subrecord travels through XXXX; DNAM after it must still be read.
    const Bytes wrld = Rec("WRLD", 0, 0x01000900, 5, Sub("EDID", Zs("BigWorld")) + Sub("OFST", Bytes(70000, 'o')) + Sub("WNAM", Raw(u32{0x01000901})) + Sub("PNAM", Raw(u16{1})) + Sub("DNAM", F32s({-500.0f, 1.0f})), true);
    const CellSpec cell{0x01000700, "Caf\xC9", 1234, 1235, Xcri({0x11, 0x22}, {{0x01000801, 0x11}, {0x01000802, 0x22}}), 0, 50, Sub("RVIS", Raw(u32{0x44})) + Sub("XLCN", Raw(u32{0x55})) + Sub("XPRI", U32s({0x66, 0x67}))};
    const Bytes scol = Rec("SCOL", 0x80, 0x01000850, 9, Sub("EDID", Zs("Coll")) + Sub("MODL", Zs("SCOL\\A/B.NIF")) + Sub("MODS", Raw(u32{0x70})) + Sub("ONAM", Raw(u32{0x1000})) + Sub("DATA", F32s({1, 2, 3, 0.1f, 0.2f, 0.3f, 2, 4, 5, 6, 0, 0, 0, 1})) + Sub("ONAM", Raw(u32{0})) + Sub("DATA", F32s({7, 8, 9, 0, 0, 0, 1})));
    const Bytes statExtra = Sub("MODC", Raw(0.5f)) + Sub("DNAM", Raw(0.0f) + Raw(u32{0}) + Raw(1.5f) + Raw(2.5f));
    const Bytes mswp = Rec("MSWP", 0, 0x01000860, 3, Sub("EDID", Zs("Swap")) + Sub("BNAM", Zs("Rock*.BGSM")) + Sub("SNAM", Zs("Other*.BGSM")) + Sub("FNAM", Zs("x")) + Sub("CNAM", Raw(0.25f)) + Sub("BNAM", Zs("*")) + Sub("SNAM", Zs("Temp.bgsm")));
    const Bytes bytes = Plugin(0x201, {"Fallout4.esm"},
                               Top("QUST", Rec("QUST", 0, 0x01000111, 1, Bytes(50, 'q'))) + Top("STAT", Stat(0x01000800, "Thing", "Dir/Thing.NIF", 0x10, 50, statExtra)) + Top("SCOL", scol) + Top("MSWP", mswp) +
                                   Top("LCTN", Rec("LCTN", 0, 0x01000870, 1, Sub("EDID", Zs("Loc")))) + Top("COBJ", Rec("COBJ", 0, 0x01000880, 1, Sub("CNAM", Raw(u32{0x01000800})))) +
                                   InteriorCell(cell, Ref(persistent), Ref(r, "REFR", true) + Ref(RefSpec{0x01000803, 0, 2, 0x20}, "ACHR")) +
                                   WorldTop(wrld, 0x01000900, CellRecord(CellSpec{0x01000701, "", 0, 0, {}, 0, 50, {}, false, -3, 7}) + Grup(0x01000701, 6, Grup(0x01000701, 9, Land(0x01000705, 321, 10.0f, -3, true, true)))));
    const fs::path file = dir / L"Lïght 日本.esp";
    AtomicWriteFile(file, std::string_view(bytes));

    PluginHeader h;
    std::string why;
    Check(ReadPluginHeader(file, h, &why), "header through a non-ANSI path: " + why);
    Check(h.master && h.light, "ESM and ESL flags");
    CheckEq(h.masters.size(), 1u, "masters");
    CheckEq(h.masters[0], "Fallout4.esm", "master name");
    CheckEq(h.numRecords, 100, "HEDR record count");

    PluginExtract x;
    std::vector<RefRec> refs;
    Check(ExtractPlugin(file, x, refs, &why), "extract: " + why);
    CheckEq(refs.size(), 3u, "three refs");
    if (refs.size() == 3) {
        const RefRec& p = refs[0];
        CheckEq(p.GroupType(), 8, "persistent group");
        CheckEq(p.date, 7, "ref date");
        const RefRec& t = refs[1];
        CheckEq(t.GroupType(), 9, "temporary group");
        CheckEq(t.date, 0xABCD, "date from a compressed record's header");
        CheckEq(t.base, 0x01000800u, "NAME from a compressed record");
        CheckEq(t.pos[1], -2.5f, "DATA position");
        CheckEq(t.rot[2], 0.75f, "DATA rotation");
        CheckEq(t.scale, 2.5f, "XSCL");
        CheckEq(t.xesp, 0x123u, "XESP");
        CheckEq(t.xmsp, 0x77u, "XMSP");
        Check((t.bits & refbits::kLinked) && (t.bits & refbits::kAttach) && (t.bits & refbits::kEmit) && (t.bits & refbits::kLocRefType) && (t.bits & refbits::kScript) && (t.bits & refbits::kHasXesp), "presence bits");
        CheckEq(t.flags & kFlagDisabled, kFlagDisabled, "ref flags");
        Check(refs[2].Sig() == RefSig::ACHR && (refs[2].flags & kFlagDeleted), "a deleted ACHR with its signature");
        Check(p.scale == 1.0f, "default scale");
    }
    CheckEq(x.links.size(), 1u, "XLKR side table");
    Check(x.links.size() == 1 && x.links[0].keyword == 0x00195411 && x.links[0].target == 0x88, "XLKR keyword and target");
    Check(x.prm.size() == 1 && x.prm[0].half[2] == 3.0f && x.prm[0].type == 1, "XPRM half extents and type");
    Check(x.rmr.size() == 1 && x.rmr[0].byte2 == 1, "XRMR master byte");
    CheckEq(x.lrm.size(), 2u, "XLRM list");
    Check(x.pod.size() == 1 && x.pod[0].b == 0x93, "XPOD");
    CheckEq(x.cells.size(), 2u, "two cells");
    if (x.cells.size() == 2) {
        const CellRec& c = x.cells[0];
        CheckEq(c.pcmb, 1234, "PCMB");
        CheckEq(c.visi, 1235, "VISI");
        CheckEq(c.rvis, 0x44u, "RVIS");
        CheckEq(c.xlcn, 0x55u, "XLCN");
        CheckEq(c.xpriCount, 2u, "XPRI");
        const XcriView v = ParseXcri(x.xcri.data() + c.xcriOff, c.xcriBytes);
        Check(v.Valid() && v.lenOk && v.meshes == 2 && v.refCount == 2 && v.Key(1) == 0x22 && v.PairRef(1) == 0x01000802 && v.PairKey(0) == 0x11, "XCRI layout");
        CheckEq(std::string(&x.strings[c.edidOff]), "Caf\xC9", "EDID bytes kept");
        const CellRec& e = x.cells[1];
        Check((e.bits & cellbits::kHasGrid) && e.gridX == -3 && e.gridY == 7 && e.world == 0x01000900, "exterior grid and world");
    }
    CheckEq(x.lands.size(), 1u, "LAND");
    if (x.lands.size() == 1) {
        // base 10, row 2 starts 3 lower (7), from column 5 two lower (5): minimum 5 * 8; compressed, inflated only partly.
        Check(x.lands[0].hasHeight && x.lands[0].minHeight == 40.0 && x.lands[0].date == 321 && x.lands[0].dflags == 1 && x.lands[0].cell == 0x01000701, "LAND minimum from a partial inflate");
    }
    CheckEq(x.worlds.size(), 1u, "WRLD");
    if (x.worlds.size() == 1) {
        const WorldRec& w = x.worlds[0];
        Check(w.parent == 0x01000901 && w.hasPnam && w.pnam == 1 && w.hasDnam && w.landHeight == -500.0f, "WRLD fields after an XXXX subrecord, compressed");
    }
    CheckEq(x.bases.size(), 2u, "bases");
    if (x.bases.size() == 2) {
        const BaseRec& s = x.bases[0];
        Check(s.sig == FourCC("STAT") && s.flags == 0x10 && (s.bits & basebits::kHasModc) && s.modc == 0.5f && (s.bits & basebits::kHasLeaf) && s.leafAmp == 1.5f && s.leafFreq == 2.5f, "STAT flags, MODC, DNAM");
        CheckEq(std::string(&x.strings[s.modlOff]), "dir\\thing.nif", "model path normalized");
        const BaseRec& c = x.bases[1];
        Check(c.sig == FourCC("SCOL") && c.partsCount == 2 && c.mods == 0x70, "SCOL parts and MODS");
        Check(x.parts.size() == 2 && x.parts[0].base == 0x1000 && x.parts[0].placeCount == 2 && x.parts[1].base == 0 && x.parts[1].placeCount == 1, "SCOL placements");
        Check(x.floats.size() == 21 && x.floats[7] == 4.0f && x.floats[14] == 7.0f, "SCOL placement floats");
    }
    Check(x.mswp.size() == 1 && x.mswp[0].subCount == 2 && x.mswpSubs.size() == 2 && x.mswpSubs[0].hasC && x.mswpSubs[0].c == 0.25f && !x.mswpSubs[1].hasC, "MSWP entries");
    Check(x.lctn.size() == 1 && x.cobj.size() == 1 && x.cobj[0] == 0x01000800, "LCTN and COBJ");

    // Fail closed, with a reason, no exception.
    const fs::path shortFile = dir / L"short.esp";
    AtomicWriteFile(shortFile, std::string_view(bytes).substr(0, bytes.size() - 40));
    {
        PluginExtract y;
        std::vector<RefRec> rr;
        std::string e;
        Check(!ExtractPlugin(shortFile, y, rr, &e) && !e.empty(), "a truncated plugin is refused");
    }
    const fs::path junk = dir / L"junk.esp";
    AtomicWriteFile(junk, std::string_view("this is not a plugin at all, at all"));
    {
        PluginExtract y;
        std::vector<RefRec> rr;
        std::string e;
        Check(!ExtractPlugin(junk, y, rr, &e) && !e.empty(), "not a plugin is refused");
        Check(!ExtractPlugin(dir / L"nope.esp", y, rr, &e) && !e.empty(), "a missing plugin is refused");
    }
    const fs::path badGroup = dir / L"badgroup.esp";
    Bytes gb = Plugin(0, {}, Top("CELL", Bytes(8, 'x')));
    std::memcpy(gb.data() + gb.size() - 8 - 24 + 4, "\xFF\xFF\xFF\x7F", 4);
    AtomicWriteFile(badGroup, std::string_view(gb));
    {
        PluginExtract y;
        std::vector<RefRec> rr;
        std::string e;
        Check(!ExtractPlugin(badGroup, y, rr, &e) && !e.empty(), "a group leaving the file is refused");
    }
    // One damaged record: the cell is marked, the rest of the plugin is read.
    Bytes damaged = Rec("REFR", kFlagCompressed, 0x900, 1, Raw(u32{100}) + Bytes(20, 'z'));
    const fs::path badRec = dir / L"badrec.esp";
    AtomicWriteFile(badRec, std::string_view(Plugin(0, {}, InteriorCell(CellSpec{0x2222, "Bad"}, {}, damaged + Ref(RefSpec{0x901, 0x1000})))));
    {
        PluginExtract y;
        std::vector<RefRec> rr;
        std::string e;
        Check(ExtractPlugin(badRec, y, rr, &e), "a damaged record does not stop the reader");
        Check(y.badRecords == 1 && y.badCells.size() == 1 && y.badCells[0] == 0x2222 && rr.size() == 2 && (rr[0].bits & refbits::kBad), "the damaged record marks its cell");
    }
    // A compressed record whose stream ends before its declared size. The record before it left an XESP and an XSCL in the
    // reader's buffer exactly where the missing bytes would be: none of that may be read as this record's data.
    {
        const Bytes head = Sub("NAME", Raw(u32{0x1000})) + Sub("DATA", F32s({0, 0, 0, 0, 0, 0}));
        const Bytes tail = Sub("XESP", U32s({0x123, 0})) + Sub("XSCL", Raw(2.5f));
        uLongf packedSize = compressBound(static_cast<uLong>(head.size()));
        Bytes packed(packedSize, '\0');
        compress2(reinterpret_cast<Bytef*>(packed.data()), &packedSize, reinterpret_cast<const Bytef*>(head.data()), static_cast<uLong>(head.size()), 6);
        packed.resize(packedSize);
        const Bytes whole = Rec("REFR", 0, 0x911, 1, head + tail, true);
        const Bytes cut = Rec("REFR", kFlagCompressed, 0x912, 1, Raw(static_cast<u32>(head.size() + tail.size())) + packed);
        const fs::path shortStream = dir / L"shortstream.esp";
        AtomicWriteFile(shortStream, std::string_view(Plugin(0, {}, InteriorCell(CellSpec{0x2223, "Short"}, {}, whole + cut))));
        PluginExtract y;
        std::vector<RefRec> rr;
        std::string e;
        Check(ExtractPlugin(shortStream, y, rr, &e), "a short compressed stream does not stop the reader");
        Check(rr.size() == 2 && !(rr[0].bits & refbits::kBad) && (rr[0].bits & refbits::kHasXesp) && rr[0].scale == 2.5f, "the whole record before it reads as it is");
        Check(rr.size() == 2 && (rr[1].bits & refbits::kBad) && !(rr[1].bits & refbits::kHasXesp) && rr[1].xesp == 0 && rr[1].scale == 1.0f,
              "a stream shorter than its declared size is a bad record: nothing of the record before it is read as its data");
        Check(y.badRecords == 1 && y.badCells.size() == 1 && y.badCells[0] == 0x2223, "and its cell is marked");
    }
}

// ---- load order ------------------------------------------------------------------------------------------------------

void TestLoadOrder() {
    const auto names = ParsePluginsTxt("\xEF\xBB\xBF# comment\r\n*First.esp\r\nInactive.esp\r\n*Second.esm\n\n  *Third.esp  \n");
    Check(names.size() == 3 && names[0] == "First.esp" && names[1] == "Second.esm" && names[2] == "Third.esp", "plugins.txt: BOM, comments, inactive lines, spaces");
    const auto ansi = ParsePluginsTxt("*Caf\xE9.esp\n");
    Check(ansi.size() == 1 && ansi[0].size() == 9, "plugins.txt in the ANSI code page converts to UTF-8");

    const auto dir = Scratch(L"order");
    const auto put = [&](const std::string& name, u32 flags, std::initializer_list<const char*> masters) {
        AtomicWriteFile(dir / Wide(name), std::string_view(Plugin(flags, masters, {})));
    };
    put("Fallout4.esm", 1, {});
    put("DLCRobot.esm", 1, {"Fallout4.esm"});
    put("Early.esp", 0, {"Fallout4.esm"});
    put("Lib.esm", 1, {"Fallout4.esm"});
    put("Small.esl", 0x201, {"Fallout4.esm"});
    put("cc.esl", 0x201, {"Fallout4.esm"});
    AtomicWriteFile(dir / L"plugins.txt", std::string_view("*Early.esp\n*Lib.esm\n*Small.esl\n*NotThere.esp\nOff.esp\n"));
    AtomicWriteFile(dir / L"Fallout4.ccc", std::string_view("cc.esl\nccMissing.esl\n"));
    PluginsTxtRequest req{dir / L"plugins.txt", dir, dir / L"Fallout4.ccc"};
    std::vector<PluginEntry> list;
    std::vector<std::string> warnings;
    std::string error;
    Check(BuildLoadOrder(req, list, warnings, &error), "load order from plugins.txt: " + error);
    std::string joined;
    for (const auto& p : list) joined += p.name + ";";
    CheckEq(joined, "Fallout4.esm;DLCRobot.esm;cc.esl;Lib.esm;Small.esl;Early.esp;", "implicit masters, CC list, then masters before plugins");
    Check(!warnings.empty(), "missing plugins are named");

    AtomicWriteFile(dir / L"list.txt", std::string_view("# comment\nFallout4.esm|" + Utf8(dir / L"Fallout4.esm") + "\n*Early.esp|" + Utf8(dir / L"Early.esp") + "\n"));
    std::vector<PluginEntry> explicitList;
    Check(ReadExplicitList(dir / L"list.txt", explicitList, &error) && explicitList.size() == 2 && explicitList[1].name == "Early.esp", "the census list format");

    FormMap forms;
    Check(forms.Assign({false, true, false, true}, &error), "slots assigned");
    CheckEq(forms.Slot(0).Compose(0x123456), 0x00123456u, "first full plugin");
    CheckEq(forms.Slot(2).Compose(0x05123456), 0x01123456u, "lights take no full index");
    CheckEq(forms.Slot(1).Compose(0x01000ABC), 0xFE000ABCu, "first light slot");
    CheckEq(forms.Slot(3).Compose(0x01000ABC), 0xFE001ABCu, "second light slot");
    CheckEq(forms.FileOf(0xFE001ABC), 3, "file of a light form");
    CheckEq(forms.FileOf(0x01123456), 2, "file of a full form");
    CheckEq(forms.FileOf(0x55000001), -1, "unknown top byte");
    CheckEq(forms.Positional(0xFE001ABC), 0x03000ABCu, "positional id of a light form");
    FormMap tooMany;
    Check(!tooMany.Assign(std::vector<bool>(255, false), &error), "more full plugins than the id space holds");

    // Masters mapped through the plugin's own list; light masters land in FE; a plugin with a missing master is dropped
    // with its dependents.
    TestOrder order(L"masters");
    order.Add("Fallout4.esm", Plugin(1, {}, Top("STAT", Stat(0x1000, "A", "a.nif"))));
    order.Add("Light.esl", Plugin(0x201, {"Fallout4.esm"}, Top("STAT", Stat(0x01000801, "L", "l.nif"))));
    order.Add("Full.esm", Plugin(1, {"Fallout4.esm"}, Top("STAT", Stat(0x01000900, "F", "f.nif"))));
    const RefSpec viaLight{0x03000810, 0x01000801};  // master 1 = Light.esl
    const RefSpec viaFull{0x03000811, 0x02000900};   // master 2 = Full.esm
    order.Add("Patch.esp", Plugin(0, {"Fallout4.esm", "Light.esl", "Full.esm"}, InteriorCell(CellSpec{0x03000700, "PatchCell"}, {}, Ref(viaLight) + Ref(viaFull))));
    order.Add("Orphan.esp", Plugin(0, {"Fallout4.esm", "NotLoaded.esm"}, {}));
    order.Add("Child.esp", Plugin(0, {"Orphan.esp"}, {}));
    std::string e;
    ScanStats stats;
    auto world = LoadWorld(order.request, &stats, &e);
    Check(world != nullptr, "world loads without the unloadable plugins: " + e);
    if (world) {
        CheckEq(world->files.size(), 4u, "plugins with missing masters left out");
        const i32 a = world->WinnerOf(0x02000810);  // Patch.esp is the third full plugin: index 2
        Check(a >= 0, "a plugin's own form takes its load index");
        if (a >= 0) CheckEq(world->refs[static_cast<std::size_t>(a)].base, 0xFE000801u, "a form of a light master maps to its FE slot");
        const i32 b = world->WinnerOf(0x02000811);
        if (b >= 0) CheckEq(world->refs[static_cast<std::size_t>(b)].base, 0x01000900u, "a form of a full master maps to its index");
        CheckEq(world->FileOfForm(0xFE000801), 1, "the light file");
        Check(world->BaseWinner(0xFE000801) != nullptr, "the base of a light plugin is found");
    }
    const ScanResult res = RunScan(order.request);
    Check(res.ok && res.plugins.size() == 4, "the scan runs on what can load");
    Check(res.warnings.size() >= 2, "both skipped plugins are named");
    const CellReport* patch = Find(res, 0x02000700);
    Check(patch && patch->cls == CellClass::Missing && patch->origin == 3, "a cell of a plugin after a light plugin");

    TestOrder noFile(L"nofile");
    noFile.request.plugins.push_back({"Gone.esm", noFile.Folder() / L"Gone.esm"});
    const ScanResult gone = RunScan(noFile.request);
    Check(!gone.ok && !gone.error.empty(), "a missing listed plugin fails the scan with a reason");
}

// ---- model E ---------------------------------------------------------------------------------------------------------

void TestModelE() {
    {
        TestOrder o(L"e1");
        o.Add("Fallout4.esm", BaseMaster());
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Intact && c->combinedRefs == 1 && c->builtBy == 0 && c->xcriFile == 0 && !c->unguarded, "untouched precombines are intact");
        CheckEq(r.totals[static_cast<std::size_t>(CellClass::Intact)], 1u, "totals");
    }
    {
        // A plugin edits a combined ref with a date newer than the build: wiped at startup.
        TestOrder o(L"e2");
        o.Add("Fallout4.esm", BaseMaster());
        o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 200})));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Wiped, "a newer ref date wipes");
        if (c) {
            Check(c->rules == (1u << static_cast<int>(WipeRule::Ref)) && c->by.size() == 1 && c->by[0] == 1 && c->refs3d == 1 && c->eventCounts[0] == 1, "rule REF by the plugin");
            Check(c->events.size() == 1 && c->events[0].ref == kRef && c->events[0].date == 200 && c->events[0].stage == WipeStage::Startup, "the event names the ref and the date");
            CheckEq(c->lostFile, 1, "what was lost is the plugin's own copy");
        }
        const std::string reason = c ? ReasonText(*c, r.FileNames()) : "";
        Check(reason.find("Mod.esp") != std::string::npos && reason.find("REF") != std::string::npos, "the reason names plugin and rule");
        // Guardian blocks the reference branch only.
        const ScanResult g = Classify(o, true);
        const CellReport* gc = Find(g, kCell);
        Check(gc && gc->cls != CellClass::Wiped && gc->guardianBlocked == 1, "Guardian blocks the REF rule");
    }
    {
        // The same edit with an older date: no wipe, the moved ref makes it stale.
        TestOrder o(L"e3");
        o.Add("Fallout4.esm", BaseMaster());
        o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 99, 0, {100.0f, 0, 0, 0, 0, 0}})));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Stale && c->staleRefs == 1 && c->staleBy.size() == 1 && c->staleBy[0].file == 1, "an older date does not wipe; the move is stale");
        Check(c && c->staleKinds.size() == 1 && c->staleKinds[0].first == StaleKind::Position, "stale kind position");
    }
    {
        // Under 5 cm and under the angle limit: nothing.
        TestOrder o(L"e3b");
        o.Add("Fallout4.esm", BaseMaster());
        o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 99, 0, {0.04f, 0, 0, 0.0004f, 0, 0}})));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Intact, "a tiny move is not stale");
    }
    {
        // Date 0 always counts; a plugin's own new ref does not (not in XCRI), and adds to the cell.
        TestOrder o(L"e4");
        o.Add("Fallout4.esm", BaseMaster());
        o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 0})));
        Check(Find(Classify(o), kCell)->cls == CellClass::Wiped, "date 0 wipes");
        TestOrder o2(L"e4b");
        o2.Add("Fallout4.esm", BaseMaster());
        o2.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{0x01000800, kBase, 200})));
        const ScanResult cRes = Classify(o2);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Augmented && c->addedTotal == 1 && c->addedBy.size() == 1 && c->addedBy[0].file == 1 && c->added.size() == 1 && c->added[0].sig == FourCC("STAT"), "a new ref does not wipe, it augments");
    }
    {
        // A non-master's copy without PCMB: the final check wipes, interior and exterior.
        for (const bool exterior : {false, true}) {
            TestOrder o(exterior ? L"e5x" : L"e5i");
            o.Add("Fallout4.esm", BaseMaster(exterior));
            o.Add("Light.esp", OverrideCell(0, exterior, 0, false, {}));
            const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
            Check(c && c->cls == CellClass::Wiped && c->rules == (1u << static_cast<int>(WipeRule::EspCell)), "a dateless non-master copy wipes at the final check");
            Check(c && c->by.size() == 1 && c->by[0] == 1 && c->lostFile == 0, "the copy's plugin is named; the master's XCRI is lost");
        }
        // The same copy from a master: never wiped; preCombineDate 0 makes it immune; VISI gone turns previs off.
        TestOrder o(L"e6");
        o.Add("Fallout4.esm", BaseMaster(true));
        o.Add("Dlc.esm", OverrideCell(1, true, 0, false, {}));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Intact && c->unguarded && c->previsOffByCopy && c->finalPcmb == 0, "a dateless master copy leaves the precombines, unguarded, previs off");
    }
    {
        // Interior: a master's temp ref is checked once against the final state and never undone.
        TestOrder o(L"e7");
        o.Add("Fallout4.esm", BaseMaster(false));
        o.Add("Dlc.esm", OverrideCell(1, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 200})));
        o.Add("Later.esm", OverrideCell(1, false, kBuilt, true, {}));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Wiped && c->undoneCount == 0, "interior master temp ref: no later copy undoes it");
        Check(c && c->events.size() == 1 && c->events[0].stage == WipeStage::Load, "stage load");
        // Exterior: every copy reloads at LoadCell, so a later copy undoes the wipe.
        TestOrder x(L"e7x");
        x.Add("Fallout4.esm", BaseMaster(true));
        x.Add("Dlc.esm", OverrideCell(1, true, kBuilt, true, Ref(RefSpec{kRef, kBase, 200})));
        x.Add("Later.esm", OverrideCell(1, true, kBuilt, true, {}));
        const ScanResult xr = Classify(x);
        const CellReport* xc = Find(xr, kCell);
        Check(xc && xc->cls == CellClass::Intact && xc->undoneCount == 1 && xc->undoneWipes.size() == 1, "exterior: a later copy undoes the wipe");
        Check(xc && xc->undoneWipes[0].byFile == 2 && xc->undoneWipes[0].file == 1 && xc->undoneWipes[0].rule == WipeRule::Ref, "the undo names who wiped and who re-armed");
        // Without the later copy it stays wiped; a later copy without XCRI does not re-arm.
        TestOrder y(L"e7y");
        y.Add("Fallout4.esm", BaseMaster(true));
        y.Add("Dlc.esm", OverrideCell(1, true, kBuilt, true, Ref(RefSpec{kRef, kBase, 200})));
        y.Add("Later.esm", OverrideCell(1, true, kBuilt, false, {}));
        const ScanResult ycRes = Classify(y);
        const CellReport* yc = Find(ycRes, kCell);
        Check(yc && yc->cls == CellClass::Wiped && yc->undoneCount == 0, "a copy without XCRI does not re-arm");
    }
    {
        // LAND: the master's own, newer than the build; a plugin's at startup.
        TestOrder o(L"e8");
        o.Add("Fallout4.esm", BaseMaster(true, Land(0x4000, 200, 1.0f)));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Wiped && c->rules == (1u << static_cast<int>(WipeRule::Land)) && c->refs3d == 1, "a newer LAND wipes");
        TestOrder ok(L"e8b");
        ok.Add("Fallout4.esm", BaseMaster(true, Land(0x4000, 99, 1.0f)));
        Check(Find(Classify(ok), kCell)->cls == CellClass::Intact, "an older LAND does not");
    }
    {
        // Partial and deleted copies neither reset nor load: in an interior the master's date stands.
        TestOrder o(L"e9");
        o.Add("Fallout4.esm", BaseMaster(false));
        o.Add("Part.esp", OverrideCell(0, false, 0, false, {}, kFlagPartialForm));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Intact && c->partialOverrides.size() == 1 && c->partialOverrides[0] == 1, "a partial interior copy is ignored");
        TestOrder d(L"e9d");
        d.Add("Fallout4.esm", BaseMaster(false));
        d.Add("Del.esp", OverrideCell(0, false, 0, false, {}, kFlagDeleted));
        const ScanResult dRes = Classify(d);
        const CellReport* dc = Find(dRes, kCell);
        Check(dc && dc->cls == CellClass::Intact, "a deleted interior copy is ignored");
        // In an exterior the startup date comes from non-masters only, so a winning partial copy trips the final check.
        TestOrder x(L"e9x");
        x.Add("Fallout4.esm", BaseMaster(true));
        x.Add("Part.esp", OverrideCell(0, true, 0, false, {}, kFlagPartialForm));
        const ScanResult xRes = Classify(x);
        const CellReport* xc = Find(xRes, kCell);
        Check(xc && xc->cls == CellClass::Wiped && xc->rules == (1u << static_cast<int>(WipeRule::EspCell)), "a winning partial exterior copy wipes at the final check");
    }
    {
        // Rebuilt by one plugin, an older build put back by a later copy.
        TestOrder o(L"e10");
        o.Add("Fallout4.esm", BaseMaster());
        const CellSpec rebuilt{kCell, "TestCell", 300, 300, Xcri({0x77}, {{kRef, 0x77}})};
        o.Add("Rebuild.esp", Plugin(0, {"Fallout4.esm"}, InteriorCell(rebuilt, {}, {})));
        o.Add("Lights.esp", OverrideCell(0, false, kBuilt, true, {}));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Stale && c->overwrite.has_value(), "an overwritten rebuild is stale");
        if (c && c->overwrite) {
            const OverwriteInfo& w = *c->overwrite;
            Check(w.rebuiltBy == 1 && w.restoredBy == 2 && w.restoredBuildOf == 0 && w.rebuiltPcmb == 300 && w.restoredPcmb == kBuilt && w.meshKeysShared == 0, "who rebuilt, who restored, which build");
        }
    }
    {
        // A collection saved again with the same placements (another order, 2 pi for 0, -pi for pi, float noise, a value on either side
        // of a rounding step: 20.00501 against 20.00499) is no edit of it; a part
        // moved by 5 units is one (28 Nov 2026: all 349 of Scrap Everything's SCOL overrides are re-saves, which made 3,724 builds stale).
        constexpr u32 kScol = 0x1010;
        const auto scolRec = [&](std::initializer_list<float> placements) {
            return Top("SCOL", Rec("SCOL", 0, kScol, 1, Sub("EDID", Zs("Coll")) + Sub("MODL", Zs("scol\\cm.nif")) + Sub("ONAM", Raw(u32{kBase})) +
                                                       Sub("DATA", F32s(placements))));
        };
        const RefSpec r{kRef, kScol, 50};
        const CellSpec c{kCell, "TestCell", kBuilt, kBuilt, Xcri({kKey}, {{kRef, kKey}}), 0, 50, {}, true, 2, 3};
        const Bytes master = Plugin(kEsmFlag, {}, Top("STAT", Stat(kBase, "Wall", "Set\\Wall.nif")) +
                                                      scolRec({100, 0, 0, 0, 3.14159265f, 0, 1, -50, 20.00501f, 5, 0, 0, 1.5f, 1}) + InteriorCell(c, {}, Ref(r)));
        TestOrder same(L"e11s");
        same.Add("Fallout4.esm", master);
        same.Add("Resave.esp", Plugin(0, {"Fallout4.esm"}, scolRec({-50.00004f, 20.00499f, 5, 6.2831853f, 0, 1.5f, 1, 100, 0, 0, 0, -3.14159265f, 0, 0.99999994f})));
        const ScanResult sameRes = Classify(same);
        const CellReport* s = Find(sameRes, kCell);
        Check(s && s->cls == CellClass::Intact, "a SCOL saved again with the same placements leaves its builds intact");
        TestOrder moved(L"e11m");
        moved.Add("Fallout4.esm", master);
        moved.Add("Moved.esp", Plugin(0, {"Fallout4.esm"}, scolRec({105, 0, 0, 0, 3.14159265f, 0, 1, -50, 20.00501f, 5, 0, 0, 1.5f, 1})));
        const ScanResult movedRes = Classify(moved);
        const CellReport* m = Find(movedRes, kCell);
        Check(m && m->cls == CellClass::Stale && !m->staleKinds.empty() && m->staleKinds[0].first == StaleKind::BaseModelEdit,
              "a SCOL part moved by 5 units makes its builds stale");
    }
    {
        // Base edits after the build.
        TestOrder o(L"e11");
        o.Add("Fallout4.esm", BaseMaster());
        o.Add("Mesh.esp", Plugin(0, {"Fallout4.esm"}, Top("STAT", Stat(kBase, "Wall", "Set\\Other.nif"))));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Stale && !c->staleKinds.empty() && c->staleKinds[0].first == StaleKind::BaseModelEdit && c->staleBy[0].file == 1, "a base model edit is stale");
        TestOrder m(L"e11b");
        m.Add("Fallout4.esm", BaseMaster());
        m.Add("Mat.esp", Plugin(0, {"Fallout4.esm"}, Top("STAT", Stat(kBase, "Wall", "Set\\Wall.nif", 0, 50, Sub("MODS", Raw(u32{0x99}))))));
        const ScanResult mcRes = Classify(m);
        const CellReport* mc = Find(mcRes, kCell);
        Check(mc && mc->cls == CellClass::Stale && mc->staleKinds[0].first == StaleKind::BaseMaterialEdit, "a base material edit is stale");
    }
    {
        // A later plugin disables / deletes a combined ref (without a newer date).
        TestOrder o(L"e12");
        o.Add("Fallout4.esm", BaseMaster());
        o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 50, kFlagDisabled})));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, kCell);
        Check(c && c->cls == CellClass::Stale && c->staleKinds[0].first == StaleKind::InitiallyDisabled, "a disabled combined ref is stale");
    }
    {
        // Missing: eligible statics only.
        const RefSpec plain{0x3100, 0x1100};
        const RefSpec disabled{0x3101, 0x1100, 50, kFlagDisabled};
        RefSpec parented{0x3102, 0x1100};
        parented.extra = Sub("XESP", U32s({0x3100, 0}));
        RefSpec linked{0x3103, 0x1100};
        linked.extra = Sub("XLKR", U32s({0x77, 0x3100}));
        const RefSpec marker{0x3104, 0x1101};
        const RefSpec crafted{0x3105, 0x1102};
        const RefSpec persistent{0x3106, 0x1100};
        const RefSpec door{0x3107, 0x1103};
        const Bytes bases = Top("STAT", Stat(0x1100, "S", "s.nif") + Stat(0x1101, "M", "m.nif", kFlagMarker) + Stat(0x1102, "C", "c.nif")) + Top("DOOR", Rec("DOOR", 0, 0x1103, 1, Sub("MODL", Zs("d.nif")))) +
                            Top("COBJ", Rec("COBJ", 0, 0x1110, 1, Sub("CNAM", Raw(u32{0x1102}))));
        TestOrder o(L"e13");
        o.Add("Fallout4.esm", Plugin(1, {}, bases + InteriorCell(CellSpec{0x2100, "Plain"}, Ref(persistent), Ref(plain) + Ref(disabled) + Ref(parented) + Ref(linked) + Ref(marker) + Ref(crafted) + Ref(door))));
        const ScanResult cRes = Classify(o);
        const CellReport* c = Find(cRes, 0x2100);
        Check(c && c->cls == CellClass::Missing && c->eligibleRefs == 1, "missing counts only eligible statics");
        Check(c && c->eligibleBy.size() == 1 && c->eligibleBy[0].file == 0 && c->eligibleBy[0].count == 1, "per plugin");
        TestOrder none(L"e14");
        none.Add("Fallout4.esm", Plugin(1, {}, bases + InteriorCell(CellSpec{0x2100, "Plain"}, {}, Ref(door))));
        const ScanResult nr = Classify(none);
        Check(Find(nr, 0x2100) == nullptr && nr.totals[static_cast<std::size_t>(CellClass::None)] == 1, "nothing eligible: class none");
    }
    {
        // A persistent ref in the world's persistent cell, placed by position, augments the exterior cell.
        const Bytes stat = Top("STAT", Stat(kBase, "Wall", "wall.nif"));
        const CellSpec persistentCell{0x2FFF, "", 0, 0, {}, 0, 50, {}, false, 0, 0};
        const CellSpec exterior{kCell, "", kBuilt, kBuilt, Xcri({kKey}, {{kRef, kKey}}), 0, 50, {}, false, 2, 3};
        const Bytes pcellRecord = Rec("CELL", 0, 0x2FFF, 50, Sub("DATA", Bytes("\x02\x00", 2)));
        (void)persistentCell;
        TestOrder o(L"e15");
        o.Add("Fallout4.esm", Plugin(1, {}, stat + WorldTop(Wrld(0x500, "TestWorld"), 0x500, CellRecord(exterior) + CellChildren(kCell, {}, Ref(RefSpec{kRef, kBase})), pcellRecord)));
        const RefSpec placed{0x01000900, kBase, 50, 0, {2.0f * 4096.0f + 10.0f, 3.0f * 4096.0f + 10.0f, 0, 0, 0, 0}};
        o.Add("Mod.esp", Plugin(0, {"Fallout4.esm"}, WorldTop(Wrld(0x500, "TestWorld"), 0x500, {}, pcellRecord + CellChildren(0x2FFF, Ref(placed), {}))));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Augmented && c->addedTotal == 1, "a persistent ref placed by position augments its cell");
        Check(Find(r, 0x2FFF) == nullptr, "the world's persistent cell is not classified");
    }
    {
        // A damaged record leaves the cell marked; plans refuse it.
        TestOrder o(L"e16");
        Bytes damaged = Rec("REFR", kFlagCompressed, 0x3200, 1, Raw(u32{100}) + Bytes(20, 'z'));
        o.Add("Fallout4.esm", Plugin(1, {}, Top("STAT", Stat(0x1100, "S", "s.nif")) + InteriorCell(CellSpec{0x2200, "Bad"}, {}, damaged + Ref(RefSpec{0x3201, 0x1100}))));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, 0x2200);
        Check(c && c->unreliable, "a damaged record marks the cell unreliable");
        Check(r.badRecords == 1 && !r.warnings.empty(), "and is reported");
    }
    Check(DateText(0) == "0" && DateText((uint16_t)((23u << 9) | (8u << 5) | 22u)) == "2023-08-22", "date text");
    Check(RefDiff(RefRec{}, RefRec{}) == 0, "equal refs do not differ");
}

// ---- key model -------------------------------------------------------------------------------------------------------

class FakeModels : public ModelSource {
public:
    std::unordered_map<std::string, ModelInfo> models;
    const ModelInfo& Get(const std::string& model) override {
        const auto it = models.find(model);
        if (it != models.end()) return it->second;
        static const ModelInfo missing{false, "missing", {}, false};
        return missing;
    }
    void Add(const std::string& model, std::array<double, 3> centre, double radius, bool marker = false) {
        ModelInfo& info = models[model];
        info.ok = true;
        info.status = "ok";
        ShapeBound s;
        s.centre = centre;
        s.radius = radius;
        s.marker = marker;
        info.shapes.push_back(s);
        if (!marker) info.drawable = true;
    }
};

void TestKeyMath() {
    CheckEq(CrcRaw("123456789", 9), 0x2DFD2D88u, "BSCRC32: seed 0, no final xor");
    CheckEq(ExteriorKeyFromLocal(100.0, 200.0, 300.0, 50.0, 0), 0x5959CED1u, "exterior key golden");
    CheckEq(ExteriorKeyFromLocal(3000.5, 1000.25, 1500.0, 500.0, kFlagNonOccluder), 0xBBB2127Fu, "exterior key golden, big, non-occluder");
    CheckEq(ExteriorKeyFromLocal(-10.0, -10.0, -10.0, 5.0, 0), 0x40000000u, "outside the tile: empty mask, small");
    CheckEq(LatticeKey(123.5, -456.25, 1024.0, 0), 0x048C8841u, "interior lattice golden");
    CheckEq(LatticeKey(-1.0, -512.0, -513.0, kFlagNonOccluder), 0xB540891Bu, "negative coordinates convert as unsigned");
    CheckEq(LatticeKey(3000000.0, -3000000.0, 0.0, 0), 0x27C147DFu, "far lattice golden");
    // Far from the origin, doubles keep what a float position would round away (lesson hiz-float-precision).
    const double x = 999424.0 + 2049.03;
    CheckEq(ExteriorKeyFromLocal(x - 244 * 4096.0, 100.0, 100.0, 1.0, 0), 0x6776F5ACu, "far from the origin in doubles");
    CheckEq(ExteriorKeyFromLocal(static_cast<double>(static_cast<float>(x)) - 244 * 4096.0, 100.0, 100.0, 1.0, 0), 0x7E2F3B7Du, "the float-rounded position lands in another box");

    const float rot[3] = {0.5f, -1.25f, 2.75f};
    const auto m = EulerToMatrix(rot);
    const double want[9] = {-0.2914532095979545, 0.12034624564806311, 0.9489846193555862, 0.08558847638991818, -0.9847949823999583, 0.15117359342530137, 0.9527484659259774, 0.12528217669837144, 0.27672140661216443};
    bool close = true;
    for (int i = 0; i < 9; ++i) close = close && std::abs(m[static_cast<std::size_t>(i)] - want[i]) < 1e-6;
    Check(close, "the rotation convention (X*Y*Z with negated angles; float, DirectXMath sine and cosine)");
    // Bit for bit as vanilla: REFR 00157540 (EmergencyLightOff01, z = 2.3561949), its precombined instance rotation in 0000DDA0 5CC4E7D3.
    const float z[3] = {0.0f, -0.0f, 2.3561949729919434f};
    const auto mz = EulerToMatrix(z);
    std::uint32_t b0 = 0, b1 = 0;
    const float f0 = static_cast<float>(mz[0]), f1 = static_cast<float>(mz[1]);
    std::memcpy(&b0, &f0, 4);
    std::memcpy(&b1, &f1, 4);
    CheckEq(b0, 0xBF3504F8u, "rotation bits as the CK writes them: cos(3pi/4) = -0.70710707");
    CheckEq(b1, 0x3F3504EFu, "rotation bits as the CK writes them: sin(3pi/4) = 0.70710653");

    Bound a;
    a.c = {0, 0, 0};
    a.r = 10;
    Bound b;
    b.c = {30, 0, 0};
    b.r = 10;
    const Bound ab = MergeBound(a, b);
    Check(ab.r == 25.0 && ab.c[0] == 15.0, "two spheres merge");
    Bound inner;
    inner.c = {1, 0, 0};
    inner.r = 1;
    Check(MergeBound(a, inner).r == 10.0, "a sphere inside stays");
    Check(MergeBound(Bound{}, a).r == 10.0, "an empty bound takes the other");

    Xf p;
    p.t = {1, 2, 3};
    p.s = 2;
    Xf c;
    c.t = {1, 0, 0};
    c.s = 3;
    const Xf w = Compose(p, c);
    Check(w.t[0] == 3 && w.t[1] == 2 && w.t[2] == 3 && w.s == 6, "compose");
}

void TestKeyModel() {
    TestOrder o(L"keys");
    // World with a parent (uses parent land), one without, cells with and without LAND; interior rooms.
    const Bytes stat = Top("STAT", Stat(0x1000, "Plain", "plain.nif") + Stat(0x1001, "Far", "far.nif") + Stat(0x1002, "NonOcc", "nonocc.nif", kFlagNonOccluder) + Stat(0x1003, "Disabled", "plain.nif") +
                                       Stat(0x1004, "MarkerOnly", "mo.nif") + Stat(0x1005, "RoomMarker", "m1.nif") + Stat(0x1006, "PortalMarker", "m2.nif") + Stat(0x1007, "NoModel", "") + Stat(0x1008, "Marker", "plain.nif", kFlagMarker) +
                                       Stat(0x1009, "BaseNoCollect", "plain.nif", kFlagNoCollect));
    const Bytes scol = Top("SCOL", Rec("SCOL", 0, 0x1010, 1, Sub("EDID", Zs("Coll")) + Sub("MODL", Zs("scol\\cm.nif")) + Sub("ONAM", Raw(u32{0x1000})) + Sub("DATA", F32s({100, 0, 0, 0, 0, 0, 1, -100, 0, 0, 0, 0, 0, 1})) + Sub("ONAM", Raw(u32{0})) + Sub("DATA", F32s({5, 5, 5, 0, 0, 0, 1}))));
    const CellSpec w1c{0x2001, "", 0, 0, {}, 0, 50, {}, false, 1, 1};
    const CellSpec w1noland{0x2002, "", 0, 0, {}, 0, 50, {}, false, 2, 2};
    const CellSpec w1noheight{0x2003, "", 0, 0, {}, 0, 50, {}, false, 3, 3};
    const CellSpec w2c{0x2011, "", 0, 0, {}, 0, 50, {}, false, 1, 1};
    const CellSpec w2nop{0x2012, "", 0, 0, {}, 0, 50, {}, false, 2, 2};
    const RefSpec nearRef{0x3001, 0x1000, 50, 0, {4096.0f + 100.0f, 4096.0f + 200.0f, 1000.0f, 0, 0, 0}};
    const Bytes parentWorld = WorldTop(Wrld(0x500, "Parent", -111.0f), 0x500,
                                       CellRecord(w1c) + CellChildren(0x2001, {}, Land(0x4001, 50, 10.0f, -3, true, true) + Ref(nearRef)) + CellRecord(w1noland) + CellRecord(w1noheight) + CellChildren(0x2003, {}, Land(0x4003, 50, 10.0f, 0, false)));
    const Bytes childWorld = WorldTop(Wrld(0x510, "Child", -222.0f, 0x500, u16{1}), 0x510, CellRecord(w2c) + CellRecord(w2nop));
    const Bytes noUseWorld = WorldTop(Wrld(0x520, "NoUse", -333.0f, 0x500, u16{0}), 0x520, CellRecord(CellSpec{0x2021, "", 0, 0, {}, 0, 50, {}, false, 1, 1}));

    // Interior: a big room (non-master, links to the master), a small room, a portal; ref at the origin of each.
    RefSpec bigRoom{0x3101, 0x1005, 50, 0, {0, 0, 0, 0, 0, 0}};
    bigRoom.extra = Sub("XPRM", F32s({1000, 1000, 1000, 0, 0, 0, 0, 0}) + Raw(u32{1})) + Sub("XRMR", Bytes("\x00\x00\x00\x00", 4)) + Sub("XLRM", U32s({0x3103}));
    RefSpec smallRoom{0x3102, 0x1005, 50, 0, {0, 0, 0, 0, 0, 0}};
    smallRoom.extra = Sub("XPRM", F32s({10, 10, 10, 0, 0, 0, 0, 0}) + Raw(u32{1})) + Sub("XRMR", Bytes("\x00\x00\x01\x00", 4));
    RefSpec masterRoom{0x3103, 0x1005, 50, 0, {50000, 0, 0, 0, 0, 0}};
    masterRoom.extra = Sub("XPRM", F32s({1, 1, 1, 0, 0, 0, 0, 0}) + Raw(u32{1})) + Sub("XRMR", Bytes("\x00\x00\x01\x00", 4));
    RefSpec portal{0x3104, 0x1006, 50, 0, {500, 0, 0, 0, 0, 0}};
    portal.extra = Sub("XPRM", F32s({50, 50, 50, 0, 0, 0, 0, 0}) + Raw(u32{1}));
    const Bytes interior = InteriorCell(CellSpec{0x2100, "Rooms"}, Ref(bigRoom) + Ref(smallRoom) + Ref(masterRoom) + Ref(portal), {});

    // Eligibility cases in one interior.
    const auto with = [](RefSpec r, const Bytes& extra) {
        r.extra = extra;
        return r;
    };
    const RefSpec good{0x3200, 0x1000};
    const RefSpec safeLink = with(RefSpec{0x3201, 0x1000}, Sub("XLKR", U32s({kSafeLinkKeyword, 0x3200})));
    const RefSpec badLink = with(RefSpec{0x3202, 0x1000}, Sub("XLKR", U32s({0x1234, 0x3200})));
    const RefSpec xesp = with(RefSpec{0x3203, 0x1000}, Sub("XESP", U32s({0x3200, 0})));
    const RefSpec xatr = with(RefSpec{0x3204, 0x1000}, Sub("XATR", Raw(u32{1})));
    const RefSpec xemi = with(RefSpec{0x3205, 0x1000}, Sub("XEMI", Raw(u32{1})));
    const RefSpec xlrt = with(RefSpec{0x3206, 0x1000}, Sub("XLRT", Raw(u32{1})));
    const RefSpec vmad = with(RefSpec{0x3207, 0x1000}, Sub("VMAD", Bytes(4, 'v')));
    const RefSpec disabled{0x3208, 0x1000, 50, kFlagDisabled};
    const RefSpec deleted{0x3209, 0x1000, 50, kFlagDeleted};
    const RefSpec refFlag{0x320A, 0x1000, 50, kFlagNoCollect};
    const RefSpec noModel{0x320B, 0x1007};
    const RefSpec markerBase{0x320C, 0x1008};
    const RefSpec baseFlag{0x320D, 0x1009};
    const RefSpec markerOnly{0x320E, 0x1004};
    const RefSpec missingNif{0x320F, 0x1003};  // same model as plain: replaced below by a missing one
    const RefSpec coll{0x3210, 0x1010, 50, 0, {1000, 2000, 3000, 0, 0, 0}};
    const RefSpec persistentRef{0x3211, 0x1000};
    const Bytes eligCell = InteriorCell(CellSpec{0x2200, "Elig"}, Ref(persistentRef),
                                        Ref(good) + Ref(safeLink) + Ref(badLink) + Ref(xesp) + Ref(xatr) + Ref(xemi) + Ref(xlrt) + Ref(vmad) + Ref(disabled) + Ref(deleted) + Ref(refFlag) + Ref(noModel) + Ref(markerBase) + Ref(baseFlag) + Ref(markerOnly) + Ref(missingNif) + Ref(coll));
    o.Add("Fallout4.esm", Plugin(1, {}, stat + scol + parentWorld + childWorld + noUseWorld + interior + eligCell));
    std::string error;
    auto world = LoadWorld(o.request, nullptr, &error);
    Check(world != nullptr, "key world: " + error);
    if (!world) return;
    FakeModels models;
    models.Add("plain.nif", {0, 0, 0}, 50.0);
    models.Add("mo.nif", {0, 0, 0}, 5.0, true);
    KeyModel model(*world, models);

    CheckEq(model.LandMin(0x2001), 40.0, "LAND minimum");
    CheckEq(model.LandMin(0x2002), -111.0, "no LAND: the world's default height");
    CheckEq(model.LandMin(0x2003), -111.0, "LAND without heights: the world's default height");
    CheckEq(world->WorldParentLand(0x510), 0x500u, "parent land from WNAM + PNAM bit 0");
    CheckEq(world->WorldParentLand(0x520), 0u, "no PNAM bit: no parent land");
    CheckEq(model.LandMin(0x2011), 40.0, "no LAND, world uses parent land: the parent's LAND at the same grid");
    CheckEq(model.LandMin(0x2012), -111.0 + 0.0 + (-222.0 + 111.0), "no LAND at the parent either: the child world's default");
    CheckEq(model.LandMin(0x2021), -333.0, "a parent not used for land: own default");

    const i32 wi = world->WinnerOf(0x3001);
    Check(wi >= 0, "the ref exists");
    if (wi >= 0) {
        const auto key = model.KeyOf(0x2001, world->refs[static_cast<std::size_t>(wi)]);
        CheckEq(key.value_or(0), ExteriorKeyFromLocal(100.0, 200.0, 1000.0 - 40.0, 50.0, 0), "exterior key: grid and land relative");
    }

    Bound atSmall;
    atSmall.c = {0, 0, 0};
    atSmall.r = 1;
    CheckEq(model.RoomFor(0x2100, atSmall), 0x3103u, "the largest room holding the centre, mapped to its master");
    Bound atPortal;
    atPortal.c = {500, 0, 0};
    atPortal.r = 1;
    CheckEq(model.RoomFor(0x2100, atPortal), 0x3104u, "a portal box wins over the room around it");
    Bound outside;
    outside.c = {5000, 5000, 5000};
    outside.r = 1;
    CheckEq(model.RoomFor(0x2100, outside), 0u, "outside every box");
    CheckEq(model.Key(0x2100, atPortal, kFlagNonOccluder), 0x80003104u, "room key carries the non-occluder bit");
    CheckEq(model.Key(0x2100, outside, 0), LatticeKey(5000, 5000, 5000, 0), "no room: the lattice");

    const auto check = [&](u32 ref, Eligibility want, std::string_view what) {
        const i32 i = world->WinnerOf(ref);
        Check(i >= 0 && model.Check(world->refs[static_cast<std::size_t>(i)]) == want, what);
    };
    check(0x3200, Eligibility::Eligible, "plain static");
    check(0x3201, Eligibility::Eligible, "linked with the safe keyword");
    check(0x3202, Eligibility::UnsafeLink, "linked with another keyword");
    check(0x3203, Eligibility::EnableParent, "enable parent");
    check(0x3204, Eligibility::AttachRef, "attach ref");
    check(0x3205, Eligibility::Emittance, "emittance");
    check(0x3206, Eligibility::LocRefType, "location ref type");
    check(0x3207, Eligibility::Scripted, "scripted");
    check(0x3208, Eligibility::Disabled, "disabled");
    check(0x3209, Eligibility::Deleted, "deleted");
    check(0x320A, Eligibility::RefFlag400000, "ref flag");
    check(0x320B, Eligibility::NoModel, "no model");
    check(0x320C, Eligibility::MarkerFlag, "marker flag");
    check(0x320D, Eligibility::BaseFlag400000, "base flag");
    check(0x320E, Eligibility::NoDrawableShape, "only marker shapes");
    check(0x3211, Eligibility::Persistent, "persistent group");
    // A SCOL ref: parts expanded (null part left out), bound merged from the placed parts.
    const i32 ci = world->WinnerOf(0x3210);
    Check(ci >= 0, "the SCOL ref");
    if (ci >= 0) {
        const RefRec& r = world->refs[static_cast<std::size_t>(ci)];
        const auto parts = model.Parts(r);
        Check(parts.size() == 2 && parts[0].base == 0x1000 && parts[0].scol == 0x1010 && parts[0].model == "plain.nif", "SCOL parts expanded, null part left out");
        Check(parts.size() == 2 && parts[0].xf.t[0] == 1100.0 && parts[1].xf.t[0] == 900.0 && parts[1].xf.t[2] == 3000.0, "part placement composed with the ref");
        const auto bound = model.RefBound(r);
        Check(bound && bound->r == 150.0 && bound->c[0] == 1000.0, "SCOL bound merged from its parts");
        check(0x3210, Eligibility::Eligible, "SCOL with a drawable part");
        // Without NIF: no bound and no key, and not eligible as drawable.
        FakeModels empty;
        KeyModel noModels(*world, empty);
        Check(!noModels.RefBound(r).has_value() && !noModels.KeyOf(0x2200, r).has_value(), "no model file: no bound, no key");
        Check(noModels.Check(r) == Eligibility::NoDrawableShape, "no model file: not eligible");
    }
}

// ---- plans -----------------------------------------------------------------------------------------------------------

void TestPlans() {
    const Bytes mswp = Top("MSWP", Rec("MSWP", 0, 0x900, 1, Sub("EDID", Zs("Swap")) + Sub("BNAM", Zs("Rocks\\Rock*.BGSM")) + Sub("SNAM", Zs("Other\\Wet*.BGSM")) + Sub("CNAM", Raw(0.5f)) + Sub("BNAM", Zs("*")) + Sub("SNAM", Zs("Temp.bgsm"))) +
                                  Rec("MSWP", 0, 0x901, 1, Sub("BNAM", Zs("materials\\Plain.bgsm")) + Sub("SNAM", Zs("Data\\Materials\\Next.BGSM"))) + Rec("MSWP", 0, 0x902, 1, Sub("BNAM", Zs("*")) + Sub("SNAM", Zs("OnlyStar.bgsm"))));
    const Bytes statExtra = Sub("MODS", Raw(u32{0x900})) + Sub("MODC", Raw(0.75f)) + Sub("DNAM", Raw(0.0f) + Raw(u32{0}) + Raw(1.5f) + Raw(2.5f));
    // Plain has a MODS of its own: the swapped ref's XMSP replaces it (the ref's chain holds only the XMSP).
    const Bytes stats = Top("STAT", Stat(0x1000, "Wall", "Set\\Wall.NIF", 0x200, 50, statExtra) + Stat(0x1001, "Plain", "plain.nif", 0, 50, Sub("MODS", Raw(u32{0x900}))));
    const Bytes scol = Top("SCOL", Rec("SCOL", 0, 0x1010, 1, Sub("EDID", Zs("Coll")) + Sub("MODL", Zs("SCOL\\cm1.nif")) + Sub("MODS", Raw(u32{0x902})) + Sub("ONAM", Raw(u32{0x1000})) + Sub("DATA", F32s({10, 0, 0, 0, 0, 0, 2}))));
    RefSpec swapped{0x3001, 0x1001, 50, 0, {1, 2, 3, 0, 0, 0}};
    swapped.extra = Sub("XMSP", Raw(u32{0x901})) + Sub("XSCL", Raw(2.0f));
    const RefSpec wall{0x3002, 0x1000};
    const RefSpec coll{0x3003, 0x1010};
    const RefSpec gone{0x3004, 0x1001};
    const RefSpec outside{0x3005, 0x1001};  // not in the XCRI
    const CellSpec cell{0x2000, "Plan \xC9", 100, 100, Xcri({0xB, 0xA}, {{0x3001, 0xA}, {0x3002, 0xB}, {0x3003, 0xA}, {0x3004, 0xA}})};
    TestOrder o(L"plans");
    o.Add("Fallout4.esm", Plugin(1, {}, mswp + stats + scol + InteriorCell(cell, {}, Ref(swapped) + Ref(wall) + Ref(coll) + Ref(gone) + Ref(outside))));
    // A plugin disables one combined ref (older date, so no wipe; the plan must leave it out) and wipes nothing.
    o.Add("Mod.esp", OverrideCell(0, false, 100, false, {}, kFlagPartialForm));
    Bytes disable = Plugin(0, {"Fallout4.esm"}, InteriorCell(CellSpec{0x2000, "Plan \xC9", 100, 100, Xcri({0xB, 0xA}, {{0x3001, 0xA}, {0x3002, 0xB}, {0x3003, 0xA}, {0x3004, 0xA}})}, {}, Ref(RefSpec{0x3004, 0x1001, 50, kFlagDisabled})));
    o.request.plugins.pop_back();
    o.Add("Mod.esp", disable);
    // A missing cell, an augmented cell and a cell of a light plugin.
    const RefSpec lone{0x01000810, 0x1001, 50, 0, {100, 0, 0, 0, 0, 0}};
    o.Add("Light.esl", Plugin(0x201, {"Fallout4.esm"}, InteriorCell(CellSpec{0x01000801, "LightCell"}, {}, Ref(lone))));

    ScanRequest req = o.request;
    const ScanResult res = RunScan(req);
    Check(res.ok, "plan scan: " + res.error);
    std::string error;
    auto world = LoadWorld(req, nullptr, &error);
    Check(world != nullptr, "plan world: " + error);
    if (!world) return;
    FakeModels models;
    models.Add("plain.nif", {0, 0, 0}, 50.0);
    models.Add("set/wall.nif", {0, 0, 0}, 50.0);
    KeyModel model(*world, models);

    PlanPolicy policy;
    policy.stale = true;
    policy.missing = true;
    policy.cells = {0x2000};
    policy.maxCellsPerPlan = 1;
    PlanSetup setup;
    setup.archives = {"C:/Games/Data/A - Main.ba2"};
    setup.outFolder = o.Folder() / L"plän";
    const PlanOutcome out = WritePlans(*world, res.cells, model, policy, setup);
    Check(out.ok, "plans written: " + out.error);
    CheckEq(out.files.size(), 2u, "one plan file per cell with maxCellsPerPlan 1");
    CheckEq(out.cells.size(), 2u, "two cells planned");

    const auto load = [&](std::size_t i) -> bake::Plan {
        const auto text = ReadWholeFile(out.files.at(i));
        return bake::LoadPlan(bake::Json::Parse(text.value_or("{}")));
    };
    try {
        const bake::Plan restore = load(0);
        Check(restore.archives.size() == 1 && restore.dataRoot.empty() && restore.cells.size() == 1, "the baker's loader reads a plan");
        const bake::PlanCell& c = restore.cells.at(0);
        CheckEq(c.cell, 0x2000u, "cell id");
        CheckEq(c.dir, "", "Fallout4.esm cells have no subfolder");
        Check(c.keys.size() == 2 && c.keys[0].key == 0xB && c.keys[1].key == 0xA, "keys in XCRI order");
        Check(out.cells[0].droppedRefs == 1 && out.cells[0].refs == 3 && !out.cells[0].computed, "the disabled ref is dropped; keys come from the XCRI");
        const bake::PlanKey& ka = c.keys.at(1);
        Check(ka.refs.size() == 2 && ka.refs[0].ref == 0x3001 && ka.refs[1].ref == 0x3003, "refs in XCRI order, the dropped one gone");
        Check(ka.refs.size() == 2 && ka.refs[0].ckRank && ka.refs[1].ckRank && *ka.refs[1].ckRank < *ka.refs[0].ckRank,
              "ck_rank: the later record comes first (the CK walks the cell's reference array backwards)");
        {
            bake::BakeOptions ck;
            ck.ckRefOrder = true;
            const auto walked = bake::RefsInOrder(ka, ck);
            const auto plain = bake::RefsInOrder(ka, bake::BakeOptions{});
            Check(walked.size() == 2 && walked[0]->ref == 0x3003 && walked[1]->ref == 0x3001 && plain.size() == 2 &&
                      plain[0]->ref == 0x3001, "the baker walks the refs by ck_rank only with ckRefOrder");
        }
        const bake::PlanRef& swap = ka.refs.at(0);
        const bake::PlanPart& part = swap.parts.at(0);
        CheckEq(part.model, "meshes/plain.nif", "model path");
        Check(part.xf.t.x == 1.0 && part.xf.t.y == 2.0 && part.xf.t.z == 3.0 && part.xf.s == 2.0, "placement and XSCL");
        Check(part.swapChain.size() == 1 && part.swapChain[0].size() == 1 && part.swapChain[0][0].from == "materials/plain.bgsm" && part.swapChain[0][0].swap.to == "materials/next.bgsm" && part.swapChain[0][0].swap.toRaw == "Data\\Materials\\Next.BGSM", "ref XMSP chain with a normalized path; the XMSP replaces the base's MODS");
        Check(!part.hidden && !part.colorRemap && !part.leaf, "no base extras on the plain ref");

        const bake::PlanRef& w = c.keys.at(0).refs.at(0);
        Check(w.type == "STAT" && !w.keep3d && w.edid == "Wall", "ref type and base EDID");
        const bake::PlanPart& wp = w.parts.at(0);
        CheckEq(wp.model, "meshes/set/wall.nif", "model lower case, forward slashes");
        Check(wp.hidden, "hidden-from-local-map from the base");
        Check(wp.colorRemap && *wp.colorRemap == 0.75f && wp.leaf && (*wp.leaf)[0] == 1.5f && (*wp.leaf)[1] == 2.5f, "MODC and STAT DNAM");
        Check(wp.swapChain.size() == 1 && wp.swapChain[0].size() == 1, "base MODS chain: the bare '*' is left out");
        if (!wp.swapChain.empty() && !wp.swapChain[0].empty()) {
            const auto& e = wp.swapChain[0][0];
            CheckEq(e.from, "materials/rocks/rock*.bgsm", "wildcard pattern kept");
            Check(e.swap.colorRemap && *e.swap.colorRemap == 0.5f, "CNAM");
            const auto hit = bake::ApplySwapChain(wp.swapChain, "materials/rocks/rock12.bgsm");
            Check(hit && hit->to == "materials/other/wet12.bgsm", "the baker applies the wildcard, the target takes the match");
            Check(!bake::ApplySwapChain(wp.swapChain, "materials/plain.bgsm"), "a non-matching material stays");
        }
        const bake::PlanRef& sc = ka.refs.at(1);
        Check(sc.type == "SCOL" && sc.collisionModel == "meshes/scol/cm1.nif" && sc.parts.size() == 1, "SCOL ref with its collision model and parts");
        Check(sc.refScale == 1.0, "the ref's own scale reaches the plan");
        if (!sc.parts.empty()) {
            const bake::PlanPart& sp = sc.parts[0];
            Check(sp.xf.t.x == 10.0 && sp.xf.s == 2.0 && sp.edid == "Wall", "the part's placement and base");
            Check(sp.swapChain.size() == 1, "part MODS applies; the SCOL's bare '*' swap adds no list");
        }
        const bake::Plan computed = load(1);
        const bake::PlanCell& lc = computed.cells.at(0);
        CheckEq(lc.cell, 0xFE000801u, "a light plugin's cell id");
        CheckEq(lc.dir, "light.esl", "a plugin cell's subfolder");
        Check(lc.keys.size() == 1 && lc.keys[0].refs.size() == 1 && lc.keys[0].refs[0].ref == 0xFE000810, "computed keys for a missing cell");
        CheckEq(lc.keys.at(0).key, LatticeKey(100, 0, 0, 0), "the model's key");
        Check(out.cells[1].computed, "marked computed");
    } catch (const std::exception& e) {
        Check(false, std::string("plan parse threw: ") + e.what());
    }

    // XCRI forced on a cell without one, an unknown cell, a bad cell.
    {
        PlanPolicy only;
        only.keys = PlanPolicy::Keys::Xcri;
        PlannedCell info;
        const CellReport* lr = Find(res, 0xFE000801);
        const std::string j = PlanCellJson(*world, lr, 0xFE000801, model, only, info);
        Check(j.empty() && !info.refused.empty(), "XCRI forced where there is none: refused");
        PlannedCell unknown;
        Check(PlanCellJson(*world, nullptr, 0x123456, model, PlanPolicy{}, unknown).empty() && !unknown.refused.empty(), "an unknown cell is refused");
        PlannedCell computedFromXcri;
        PlanPolicy computedPolicy;
        computedPolicy.keys = PlanPolicy::Keys::Computed;
        const CellReport* cr = Find(res, 0x2000);
        const std::string cj = PlanCellJson(*world, cr, 0x2000, model, computedPolicy, computedFromXcri);
        Check(computedFromXcri.computed && !cj.empty(), "computed keys can be asked for on a precombined cell");
    }
    TestOrder bad(L"plans-bad");
    Bytes damaged = Rec("REFR", kFlagCompressed, 0x3200, 1, Raw(u32{100}) + Bytes(20, 'z'));
    bad.Add("Fallout4.esm", Plugin(1, {}, Top("STAT", Stat(0x1100, "S", "s.nif")) + InteriorCell(CellSpec{0x2200, "Bad"}, {}, damaged + Ref(RefSpec{0x3201, 0x1100}))));
    const ScanResult badRes = RunScan(bad.request);
    auto badWorld = LoadWorld(bad.request, nullptr, &error);
    if (badWorld) {
        FakeModels fm;
        fm.Add("s.nif", {0, 0, 0}, 1.0);
        KeyModel bm(*badWorld, fm);
        PlannedCell info;
        const std::string j = PlanCellJson(*badWorld, Find(badRes, 0x2200), 0x2200, bm, PlanPolicy{}, info);
        Check(j.empty() && info.refused.find("read") != std::string::npos, "a cell with a damaged record is refused (fail closed)");
    }

    // Augmented: only the keys that gain refs are rebuilt.
    TestOrder aug(L"plans-aug");
    aug.Add("Fallout4.esm", BaseMaster());
    aug.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{0x01000800, kBase, 200})));
    const ScanResult ar = RunScan(aug.request);
    auto aw = LoadWorld(aug.request, nullptr, &error);
    if (aw) {
        FakeModels fm;
        fm.Add("set/wall.nif", {0, 0, 0}, 50.0);
        KeyModel am(*aw, fm);
        PlannedCell info;
        const std::string j = PlanCellJson(*aw, Find(ar, kCell), kCell, am, PlanPolicy{}, info);
        Check(info.augmentOnly && info.refused.empty() && j.find("01000800") != std::string::npos, "augmented: the added ref is planned");
    }

    // JSON and paths.
    CheckEq(MaterialPath("Foo\\Bar.BGSM"), "materials/foo/bar.bgsm", "relative material path");
    CheckEq(MaterialPath("  C:\\Data\\Materials\\X.bgsm "), "materials/x.bgsm", "everything before materials\\ dropped");
    CheckEq(MaterialPath(""), "", "an empty path stays empty");
    CheckEq(JsonText("a\"b\\c\n"), "\"a\\\"b\\\\c\\u000a\"", "JSON escapes");
    CheckEq(JsonNumber(0.1), "0.1", "shortest number text");
    CheckEq(JsonNumber(1.0 / 3.0), "0.3333333333333333", "round-trip digits");
}

// ---- material swaps (parity B) ---------------------------------------------------------------------------------------
// The master: MSWP 0x900 (a -> b) and 0x901 (a -> c), the wall with MODS 0x900, one combined ref (`refExtra` on it) and a plain
// one outside the build.
Bytes SwapMaster(const Bytes& refExtra = {}) {
    const Bytes swaps = Top("MSWP", Rec("MSWP", 0, 0x900, 1, Sub("EDID", Zs("SwapB")) + Sub("BNAM", Zs("Set\\A.bgsm")) + Sub("SNAM", Zs("Set\\B.bgsm"))) +
                                        Rec("MSWP", 0, 0x901, 1, Sub("EDID", Zs("SwapC")) + Sub("BNAM", Zs("Set\\A.bgsm")) + Sub("SNAM", Zs("Set\\C.bgsm"))));
    const Bytes stat = Top("STAT", Stat(kBase, "Wall", "Set\\Wall.nif", 0, 50, Sub("MODS", Raw(u32{0x900}))));
    RefSpec combined{kRef, kBase, 50};
    combined.extra = refExtra;
    const RefSpec plain{0x3001, kBase, 50, 0, {300, 0, 0, 0, 0, 0}};
    const CellSpec c{kCell, "TestCell", kBuilt, kBuilt, Xcri({kKey}, {{kRef, kKey}})};
    return Plugin(kEsmFlag, {}, swaps + stat + InteriorCell(c, {}, Ref(combined) + Ref(plain)));
}

void TestSwaps() {
    std::string error;
    const auto kindOf = [](const CellReport* c, StaleKind k) {
        if (!c) return false;
        for (const auto& [kind, n] : c->staleKinds)
            if (kind == k && n > 0) return true;
        return false;
    };
    {
        // A later plugin gives the combined ref another swap (XMSP): stale, collision still fits.
        TestOrder o(L"swap1");
        o.Add("Fallout4.esm", SwapMaster());
        RefSpec swapped{kRef, kBase, 50};
        swapped.extra = Sub("XMSP", Raw(u32{0x901}));
        o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(swapped)));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Stale && kindOf(c, StaleKind::RefSwapEdit) && c->staleBy.size() == 1 && c->staleBy[0].file == 1, "swaps: a ref's XMSP edit is stale (ref-swap-edit)");
        auto world = LoadWorld(o.request, nullptr, &error);
        Check(world != nullptr, "swaps: world " + error);
        if (world) {
            const XcriDrift d = CheckXcriDrift(*world, kCell, 0);
            Check(d.found && d.changed == 1 && (d.kinds & Bit(StaleKind::RefSwapEdit)) && d.kinds == Bit(StaleKind::RefSwapEdit), "swaps: the drift of the build names the XMSP edit only");
        }
        RefRec a{}, b{};
        b.xmsp = 0x901;
        Check(RefDiff(a, b) == Bit(StaleKind::RefSwapEdit) && RefDiff(b, b) == 0, "swaps: RefDiff compares XMSP");
    }
    {
        // A later plugin edits the MSWP record the wall's MODS names: stale (swap-edit), by that plugin.
        TestOrder o(L"swap2");
        o.Add("Fallout4.esm", SwapMaster());
        o.Add("Mod.esp", Plugin(0, {"Fallout4.esm"}, Top("MSWP", Rec("MSWP", 0, 0x900, 1, Sub("EDID", Zs("SwapB")) + Sub("BNAM", Zs("Set\\A.bgsm")) + Sub("SNAM", Zs("Set\\D.bgsm"))))));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Stale && kindOf(c, StaleKind::SwapEdit) && c->staleBy.size() == 1 && c->staleBy[0].file == 1, "swaps: an MSWP edit after the build is stale (swap-edit)");
        auto world = LoadWorld(o.request, nullptr, &error);
        if (world) {
            Check(world->MswpEdited(0x900) && !world->MswpEdited(0x901) && world->MswpVersions(0x900).size() == 2, "swaps: the world knows the edited swap and its versions");
            const XcriDrift d = CheckXcriDrift(*world, kCell, 0);
            Check(d.changed == 1 && d.kinds == Bit(StaleKind::SwapEdit), "swaps: the drift names the swap edit");
        }
    }
    {
        // The same substitutions again (other case and slashes), and an edit of a swap the build does not use: intact.
        TestOrder o(L"swap3");
        o.Add("Fallout4.esm", SwapMaster());
        o.Add("Same.esp", Plugin(0, {"Fallout4.esm"}, Top("MSWP", Rec("MSWP", 0, 0x900, 1, Sub("EDID", Zs("SwapB")) + Sub("BNAM", Zs("set/a.BGSM")) + Sub("SNAM", Zs("SET\\b.bgsm"))))));
        o.Add("Other.esp", Plugin(0, {"Fallout4.esm"}, Top("MSWP", Rec("MSWP", 0, 0x901, 1, Sub("BNAM", Zs("Set\\A.bgsm")) + Sub("SNAM", Zs("Set\\E.bgsm"))))));
        const ScanResult r = Classify(o);
        const CellReport* c = Find(r, kCell);
        Check(c && c->cls == CellClass::Intact, "swaps: an equal MSWP copy or an edit of an unused swap leaves the build intact");
    }
    {
        // A swap the plugins do not hold. The build's own ref refuses a restore; a computed plan leaves it out (it keeps its 3D).
        TestOrder o(L"swap4");
        o.Add("Fallout4.esm", SwapMaster(Sub("XMSP", Raw(u32{0x950}))));
        const ScanResult r = Classify(o);
        auto world = LoadWorld(o.request, nullptr, &error);
        Check(world != nullptr, "swaps: unknown world " + error);
        if (!world) return;
        FakeModels models;
        models.Add("set/wall.nif", {0, 0, 0}, 50.0);
        KeyModel model(*world, models);
        PlannedCell restore;
        const std::string rj = PlanCellJson(*world, Find(r, kCell), kCell, model, PlanPolicy{}, restore);
        Check(rj.empty() && restore.refused.find("material swap 00000950") != std::string::npos, "swaps: an unknown swap on a ref of the build refuses the cell: " + restore.refused);
        PlanPolicy computed;
        computed.keys = PlanPolicy::Keys::Computed;
        PlannedCell built;
        const std::string cj = PlanCellJson(*world, Find(r, kCell), kCell, model, computed, built);
        Check(!cj.empty() && built.refs == 1 && built.unknownSwaps == 1 && built.skipReasons.find("material swap not in the plugins 1") != std::string::npos &&
                  cj.find("00003001") != std::string::npos && cj.find("\"ref\":\"00003000\"") == std::string::npos,
              "swaps: computed keys leave the ref with an unknown swap out, with its reason");

        // A settlement's objects: one with a swap the plugins hold (its chain is written), one with none they hold (left out).
        const auto lastFile = static_cast<u16>(world->files.size() - 1);
        const auto record = [&](u32 fid, u32 xmsp, float x) {
            RefRec rec{};
            rec.fid = fid;
            rec.cell = kCell;
            rec.base = kBase;
            rec.xmsp = xmsp;
            rec.pos[0] = x;
            rec.scale = 1.0f;
            rec.file = lastFile;
            rec.bits = static_cast<u16>(static_cast<u16>(RefSig::REFR) << refbits::kSigShift);
            return rec;
        };
        const std::vector<RefRec> built2{record(0xFF000001, 0x901, 1000.0f), record(0xFF000002, 0x950, 2000.0f), record(0xFF000003, 0, 3000.0f)};
        PlannedCell extra;
        const std::string ej = ExtraRefsPlanJson(*world, kCell, built2, model, {}, extra);
        Check(!ej.empty() && extra.refs == 2 && extra.unknownSwaps == 1 && extra.skipReasons.find("material swap not in the plugins 1") != std::string::npos,
              "swaps: settlement objects: the one with an unknown swap is left out, with its reason: " + extra.skipReasons + extra.refused);
        Check(ej.find("FF000002") == std::string::npos && ej.find("\"materials/set/c.bgsm\"") != std::string::npos && ej.find("\"materials/set/b.bgsm\"") != std::string::npos,
              "swaps: the object's own swap replaces its base's MODS in its chain, the plain one keeps the base's");
        try {
            std::string doc = "{\"archives\":[],\"cells\":[" + ej + "]}";
            const bake::Plan plan = bake::LoadPlan(bake::Json::Parse(doc));
            bool swappedC = false, swappedB = false;
            for (const auto& k : plan.cells.at(0).keys)
                for (const auto& ref : k.refs) {
                    const auto hit = bake::ApplySwapChain(ref.parts.at(0).swapChain, "materials/set/a.bgsm");
                    if (ref.ref == 0xFF000001) swappedC = hit && hit->to == "materials/set/c.bgsm";
                    if (ref.ref == 0xFF000003) swappedB = hit && hit->to == "materials/set/b.bgsm";
                }
            Check(swappedC && swappedB, "swaps: the baker applies each object's chain");
        } catch (const std::exception& e) {
            Check(false, std::string("swaps: plan parse threw: ") + e.what());
        }
    }
}

// ---- cache -----------------------------------------------------------------------------------------------------------

// ---- replaced meshes under a build ------------------------------------------------------------------------------------
// The resolver's rule with made-up archives: per model the (file, content) copies in archive order, and loose copies that win.
class FakeAssets : public AssetResolver {
public:
    std::map<std::string, std::vector<std::pair<u32, int>>> archives;
    std::map<std::string, int> loose;
    int calls = 0;
    AssetState Compare(const std::string& model, u32, const std::vector<u8>& set) override {
        ++calls;
        int baseline = -1, now = -1;
        if (const auto it = archives.find(model); it != archives.end()) {
            for (const auto& [file, content] : it->second) {
                now = content;
                if (file < set.size() && set[file]) baseline = content;
            }
        }
        if (const auto it = loose.find(model); it != loose.end()) now = it->second;
        if (baseline < 0) return AssetState::Unknown;
        return now == baseline ? AssetState::Same : AssetState::Replaced;
    }
};

void TestAssetDrift() {
    // Fallout4.esm: a wall and a collection (two placements of one part, a null part) in one cell's build, a third static in the
    // cell outside the build, and a second cell built from the collection alone. DLCRobot.esm (an official master) holds nothing but
    // archives; Mod.esp rebuilds the second cell.
    const Bytes stats = Top("STAT", Stat(0x1000, "Wall", "Set\\Wall.NIF") + Stat(0x1001, "Part", "Set\\Part.nif") + Stat(0x1002, "Other", "Meshes\\Set\\Other.nif"));
    const Bytes scol = Top("SCOL", Rec("SCOL", 0, 0x1010, 1, Sub("EDID", Zs("Coll")) + Sub("MODL", Zs("SCOL\\cm1.nif")) + Sub("ONAM", Raw(u32{0x1001})) +
                                                         Sub("DATA", F32s({10, 0, 0, 0, 0, 0, 1, -10, 0, 0, 0, 0, 0, 1})) + Sub("ONAM", Raw(u32{0})) + Sub("DATA", F32s({5, 5, 5, 0, 0, 0, 1}))));
    const RefSpec wall{0x3001, 0x1000}, coll{0x3002, 0x1010}, other{0x3003, 0x1002}, coll2{0x3004, 0x1010};
    const CellSpec cell{0x2000, "Drift", 100, 100, Xcri({0xA, 0xB}, {{0x3001, 0xA}, {0x3002, 0xB}})};
    const CellSpec second{0x2001, "Drift2", 100, 100, Xcri({0xC}, {{0x3004, 0xC}})};
    const CellSpec rebuilt{0x2001, "Drift2", 200, 200, Xcri({0xD}, {{0x3004, 0xD}})};
    TestOrder o(L"assetdrift");
    o.Add("Fallout4.esm", Plugin(1, {}, stats + scol + InteriorCell(cell, {}, Ref(wall) + Ref(coll) + Ref(other)) + InteriorCell(second, {}, Ref(coll2))));
    o.Add("DLCRobot.esm", Plugin(1, {"Fallout4.esm"}, {}));
    o.Add("Mod.esp", Plugin(0, {"Fallout4.esm"}, InteriorCell(rebuilt, {}, Ref(coll2))));
    std::string error;
    auto world = LoadWorld(o.request, nullptr, &error);
    Check(world != nullptr, "asset drift world: " + error);
    Check(world && world->files.size() == 3 && world->files[1].vanilla && !world->files[2].vanilla, "the official master is file 1, the mod file 2");
    if (!world) return;

    CheckEq(MeshPathOf(*world, 0x1000), std::string("meshes/set/wall.nif"), "a base's mesh path: lower case, forward slashes, meshes/ in front");
    CheckEq(MeshPathOf(*world, 0x1002), std::string("meshes/set/other.nif"), "a model that already names meshes\\ is not doubled");
    {
        FakeAssets none;
        AssetDriftCheck check(*world, none);
        const auto& models = check.ModelsOf(0x1010);
        Check(models == std::vector<std::string>{"meshes/scol/cm1.nif", "meshes/set/part.nif"}, "a collection stands on its part models and its own (the collision), each once");
    }
    const auto vanilla = [] {
        FakeAssets a;
        for (const char* m : {"meshes/set/wall.nif", "meshes/set/part.nif", "meshes/scol/cm1.nif", "meshes/set/other.nif"}) a.archives[m] = {{0u, 1}};
        return a;
    };
    {
        auto assets = vanilla();
        AssetDriftCheck check(*world, assets);
        const auto d = check.Cell(0x2000, 0);
        Check(d.found && d.refs == 2 && d.models == 3 && d.replaced == 0 && d.unknown == 0 && d.refsUsing == 0, "nothing replaced: no drift, three models of two refs");
    }
    {
        auto assets = vanilla();
        assets.loose["meshes/set/wall.nif"] = 2;
        AssetDriftCheck check(*world, assets);
        const auto d = check.Cell(0x2000, 0);
        Check(d.replaced == 1 && d.refsUsing == 1 && d.firstRef == 0x3001 && d.first == "meshes/set/wall.nif", "a loose replacer of a base model is drift, named with its ref");
    }
    {
        auto assets = vanilla();
        assets.loose["meshes/set/wall.nif"] = 1;
        AssetDriftCheck check(*world, assets);
        Check(check.Cell(0x2000, 0).replaced == 0, "a loose copy with the same bytes is no drift");
    }
    {
        auto assets = vanilla();
        assets.archives["meshes/set/part.nif"].push_back({2u, 3});
        AssetDriftCheck check(*world, assets);
        const auto d = check.Cell(0x2000, 0);
        Check(d.replaced == 1 && d.refsUsing == 1 && d.firstRef == 0x3002, "a later plugin's archive replacing a collection's part is drift");
        const auto own = check.Cell(0x2001, 2);
        Check(own.found && own.replaced == 0, "the same file in the archive of the build's own plugin is what it was built from: no drift");
        const auto master = check.Cell(0x2001, 0);
        Check(master.found && master.replaced == 1, "the master's own build of that cell does see it");
    }
    {
        auto assets = vanilla();
        assets.archives["meshes/scol/cm1.nif"].push_back({2u, 4});
        AssetDriftCheck check(*world, assets);
        Check(check.Cell(0x2000, 0).replaced == 1, "a replaced collection model (its collision) is drift");
    }
    {
        auto assets = vanilla();
        assets.loose["meshes/set/other.nif"] = 5;
        AssetDriftCheck check(*world, assets);
        Check(check.Cell(0x2000, 0).replaced == 0, "a replaced model no ref of the build uses is no drift");
    }
    {
        auto assets = vanilla();
        assets.archives.erase("meshes/set/wall.nif");
        assets.loose["meshes/set/wall.nif"] = 6;
        AssetDriftCheck check(*world, assets);
        const auto d = check.Cell(0x2000, 0);
        Check(d.replaced == 0 && d.unknown == 1, "a model the builder's archives never held is unknown, not replaced (a mod shipping loose meshes)");
    }
    {
        auto assets = vanilla();
        assets.loose["meshes/set/part.nif"] = 7;
        AssetDriftCheck check(*world, assets);
        (void)check.Cell(0x2000, 0);
        (void)check.Cell(0x2001, 0);
        Check(assets.calls == 3 && check.Asked() == 3, "a model shared by two cells of one builder is asked about once");
        Check(check.Cell(0x2001, 2).replaced == 1 && assets.calls == 5, "another builder asks again (its archives differ)");
        Check(!check.Cell(0x2002, 0).found && !check.Cell(0x2000, 2).found, "a cell or copy without the build: not found");
    }
    {
        // An official master's later archive with other bytes (the DLC copies of Fallout4.esm's collection models): the vanilla
        // picture, not a replacement. A loose file over it still is one.
        auto assets = vanilla();
        assets.archives["meshes/scol/cm1.nif"].push_back({1u, 8});
        AssetDriftCheck check(*world, assets);
        Check(check.Cell(0x2000, 0).replaced == 0, "a later official archive's copy is what vanilla shows: no drift");
        auto loose = vanilla();
        loose.archives["meshes/scol/cm1.nif"].push_back({1u, 8});
        loose.loose["meshes/scol/cm1.nif"] = 9;
        AssetDriftCheck over(*world, loose);
        Check(over.Cell(0x2000, 0).replaced == 1, "a loose file over the official copy is drift");
    }
}

void TouchFile(const fs::path& p, int secondsAhead) {
    HANDLE h = CreateFileW(p.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME t{};
    GetFileTime(h, nullptr, nullptr, &t);
    ULARGE_INTEGER u{};
    u.LowPart = t.dwLowDateTime;
    u.HighPart = t.dwHighDateTime;
    u.QuadPart += static_cast<std::uint64_t>(secondsAhead) * 10000000ULL;
    t.dwLowDateTime = u.LowPart;
    t.dwHighDateTime = u.HighPart;
    SetFileTime(h, nullptr, nullptr, &t);
    CloseHandle(h);
}

void TestCache() {
    TestOrder o(L"cache");
    o.Add("Fallout4.esm", BaseMaster());
    o.Add("Mod.esp", OverrideCell(0, false, kBuilt, true, Ref(RefSpec{kRef, kBase, 200})));
    o.Add("Other.esp", Plugin(0, {"Fallout4.esm"}, Top("STAT", Stat(0x01000800, "New", "new.nif"))));
    const fs::path cache = o.Folder() / L"cäche";
    o.request.cacheFolder = cache;

    const ScanResult first = RunScan(o.request);
    Check(first.ok && first.stats.pluginsParsed == 3 && first.stats.pluginsFromCache == 0 && !first.stats.resultFromCache, "first run parses everything");
    const ScanResult second = RunScan(o.request);
    Check(second.ok && second.stats.resultFromCache && second.stats.pluginsParsed == 0 && second.stats.pluginsFromCache == 0, "second run: nothing parsed, nothing loaded");
    CheckEq(second.key, first.key, "the cache key is stable");
    CheckEq(CellsJson(second, ReportOptions{}), CellsJson(first, ReportOptions{}), "the cached result equals the classified one");
    CheckEq(SummaryJson(second, 0, 0).find("\"totals\""), SummaryJson(first, 0, 0).find("\"totals\""), "summaries agree");

    // A forced reclassify reads extracts without parsing.
    ScanRequest reclass = o.request;
    reclass.ignoreResultCache = true;
    const ScanResult third = RunScan(reclass);
    Check(third.ok && !third.stats.resultFromCache && third.stats.pluginsParsed == 0 && third.stats.pluginsFromCache == 3, "extracts serve a reclassify without parsing");
    CheckEq(CellsJson(third, ReportOptions{}), CellsJson(first, ReportOptions{}), "same result from the extract cache");

    // Another modification time: only that plugin is reparsed; the old extract goes.
    TouchFile(o.request.plugins[2].path, 5000);
    const ScanResult touched = RunScan(o.request);
    Check(touched.ok && !touched.stats.resultFromCache && touched.stats.pluginsParsed == 1 && touched.stats.pluginsFromCache == 2, "a touched plugin reparses alone");
    Check(touched.key != first.key, "its identity changes the key");
    std::size_t extracts = 0;
    std::error_code e;
    for (const auto& entry : fs::directory_iterator(cache, e)) {
        if (entry.path().extension() == L".fsx") ++extracts;
    }
    CheckEq(extracts, 3u, "one extract per plugin: the old one is removed");

    // Load order swapped: the same extracts, another key, reclassified without parsing.
    ScanRequest swapped = o.request;
    std::swap(swapped.plugins[1], swapped.plugins[2]);
    const ScanResult sw = RunScan(swapped);
    Check(sw.ok && sw.key != touched.key && sw.stats.pluginsParsed == 0 && sw.stats.pluginsFromCache == 3, "a changed order reclassifies from extracts");
    // Guardian is part of the key.
    ScanRequest guarded = o.request;
    guarded.guardian = true;
    const ScanResult gr = RunScan(guarded);
    Check(gr.ok && gr.key != touched.key && !gr.stats.resultFromCache, "guardian changes the key");

    // A damaged cache file is ignored and rebuilt, with a warning; the result stays right.
    fs::path extractFile;
    for (const auto& entry : fs::directory_iterator(cache, e)) {
        if (entry.path().filename().native().rfind(L"mod.esp", 0) == 0) extractFile = entry.path();
    }
    Check(!extractFile.empty(), "the plugin's extract exists");
    auto bytes = ReadWholeFile(extractFile).value_or(std::string());
    if (bytes.size() > 200) {
        bytes[bytes.size() / 2] ^= 0x55;
        AtomicWriteFile(extractFile, std::string_view(bytes));
    }
    ScanRequest again = o.request;
    again.ignoreResultCache = true;
    const ScanResult rebuilt = RunScan(again);
    Check(rebuilt.ok && rebuilt.stats.pluginsParsed == 1, "a damaged extract is reparsed");
    bool warned = false;
    for (const auto& w : rebuilt.warnings) warned = warned || w.find("rebuilt") != std::string::npos;
    Check(warned, "and says so");
    CheckEq(CellsJson(rebuilt, ReportOptions{}), CellsJson(touched, ReportOptions{}), "the result is unchanged");

    const fs::path resultFile = ResultPath(cache, touched.key);
    Check(fs::exists(resultFile, e), "the result file exists");
    auto rb = ReadWholeFile(resultFile).value_or(std::string());
    if (rb.size() > 100) {
        rb[rb.size() - 10] ^= 0x55;
        AtomicWriteFile(resultFile, std::string_view(rb));
    }
    const ScanResult fromBad = RunScan(o.request);
    Check(fromBad.ok && !fromBad.stats.resultFromCache && fromBad.stats.pluginsFromCache == 3, "a damaged result file is not read");
    CheckEq(CellsJson(fromBad, ReportOptions{}), CellsJson(touched, ReportOptions{}), "and the rebuilt result is right");

    // Cancel polls.
    std::atomic<bool> cancel{true};
    ScanRequest cancelled = o.request;
    cancelled.cacheFolder.clear();
    cancelled.cancel = &cancel;
    const ScanResult cr = RunScan(cancelled);
    Check(!cr.ok && !cr.error.empty(), "a cancelled scan stops with a reason");
}

// ---- damaged input: a count and a depth ------------------------------------------------------------------------------

void TestDamagedInput() {
    const auto dir = Scratch(L"damaged");
    // An extract whose reference table says more rows than the file holds: refused by the count, before anything is sized by it.
    {
        PluginIdentity id;
        id.lowerName = "x.esp";
        id.size = 1;
        id.mtime = 2;
        id.sampleCrc = 3;
        PluginExtract x;
        const std::vector<RefRec> refs(1);
        const fs::path file = ExtractPath(dir, id);
        std::string why;
        Check(SaveExtract(file, id, x, std::span<const RefRec>(refs), &why), "an extract is written: " + why);
        PluginExtract back;
        std::vector<RefRec> backRefs;
        Check(LoadExtract(file, id, back, backRefs, &why) && backRefs.size() == 1, "and read back: " + why);
        auto bytes = ReadWholeFile(file).value_or(std::string());
        const Bytes rows = Raw(static_cast<u32>(sizeof(RefRec))) + Raw(std::uint64_t{1});  // the table's header: row size, row count
        const auto at = bytes.find(rows);
        Check(at != std::string::npos, "the reference table's header is found");
        if (at != std::string::npos) {
            const std::uint64_t rowCount = std::uint64_t{1} << 33;
            std::memcpy(bytes.data() + at + 4, &rowCount, 8);
            AtomicWriteFile(file, std::string_view(bytes));
            backRefs.clear();
            const bool loaded = LoadExtract(file, id, back, backRefs, &why);
            Check(!loaded && why == "short or damaged tables" && backRefs.empty(), "a table count the file cannot hold is refused by the count: " + why);
        }
    }
    // A model whose node tree is deeper than any real mesh: the bounds walk refuses it as the baker's does, with a reason.
    {
        const auto chain = [](int levels) {
            bake::NifBuilder nb;
            std::vector<std::int32_t> blocks;
            for (int i = 0; i < levels; ++i) blocks.push_back(nb.AddBlock("NiNode"));
            const std::int32_t name = nb.String("n");
            for (int i = 0; i < levels; ++i) {
                bake::ByteWriter w;
                w.Put(name);
                w.Put<std::uint32_t>(0);
                w.Put<std::int32_t>(-1);
                w.Put<std::uint32_t>(0xE);
                for (const float f : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}) w.Put(f);
                w.Put<std::int32_t>(-1);
                const bool last = i + 1 == levels;
                w.Put<std::uint32_t>(last ? 0u : 1u);
                if (!last) w.Put(blocks[static_cast<std::size_t>(i) + 1]);
                nb.SetBlock(blocks[static_cast<std::size_t>(i)], std::move(w.Bytes()));
            }
            return nb.Serialize(blocks.front());
        };
        std::error_code ec;
        fs::create_directories(dir / L"meshes", ec);
        const auto putModel = [&](const wchar_t* fileName, const std::vector<std::uint8_t>& nif) {
            AtomicWriteFile(dir / L"meshes" / fileName, std::string_view(reinterpret_cast<const char*>(nif.data()), nif.size()));
        };
        putModel(L"shallow.nif", chain(20));
        putModel(L"deep.nif", chain(2000));
        ArchiveModelSource models;
        std::string why;
        Check(models.Open({}, dir, &why), "loose models open: " + why);
        const ModelInfo& shallow = models.Get("shallow.nif");
        Check(shallow.ok, "a node chain of 20 levels is read: " + shallow.status);
        const ModelInfo& deep = models.Get("deep.nif");
        Check(!deep.ok && deep.status.find("too deep") != std::string::npos, "a node tree past the depth limit is refused: " + deep.status);
    }
}

}  // namespace

int wmain() {
    TestReader();
    TestLoadOrder();
    TestModelE();
    TestKeyMath();
    TestKeyModel();
    TestPlans();
    TestSwaps();
    TestAssetDrift();
    TestCache();
    TestDamagedInput();
    std::error_code e;
    fs::remove_all(fs::temp_directory_path() / L"FObjScanSelfTest Ünïcødé 日本 Ωmega 😀", e);
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
