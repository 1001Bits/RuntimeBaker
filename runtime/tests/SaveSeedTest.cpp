// Faster Objects FO4: self test of the bake order's seed from the newest saves (src/pipeline/SaveLocations). Exit code 0 = pass.
//   FasterObjectsFO4SaveSeedTest [sample folder]
// The sample folder holds real saves copied into the build folder (never the source tree): their Player Location must come out as
// a reader of the format independent of this one found it. Without the folder those checks are skipped; everything else (built and
// broken saves, the seed's order, the INI and the recent-cells file) needs no game data.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/SaveLocations.h"

#include "Scan.h"
#include "World.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

using namespace fobj;
using namespace fobj::pipeline::saves;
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

// ---- a save built in memory, field by field as SaveLocations.cpp documents the format ----------------------------------------------
struct Synth {
    std::uint32_t version{15};
    std::uint8_t formVersion{68};
    std::vector<std::string> plugins{"Fallout4.esm", "DLCRobot.esm", "DLCCoast.esm"};
    std::vector<std::string> light;
    bool lightList{true};
    std::uint32_t ws1{1u << 22 | 0x3C}, ws2{1u << 22 | 0x3C};  // RefIDs: type << 22 | value
    std::int32_t coorX{-20}, coorY{21};
    float pos[3]{-80352.0f, 89600.0f, 7784.0f};
    std::vector<std::uint32_t> formIds;
    bool zeroTable{false};
    std::uint32_t shotWidth{4}, shotHeight{3};
};
template <class T>
void Put(std::vector<std::uint8_t>& out, T value) {
    const auto at = out.size();
    out.resize(at + sizeof value);
    std::memcpy(out.data() + at, &value, sizeof value);
}
void PutW(std::vector<std::uint8_t>& out, std::string_view text) {
    Put(out, static_cast<std::uint16_t>(text.size()));
    out.insert(out.end(), text.begin(), text.end());
}
void PutRef(std::vector<std::uint8_t>& out, std::uint32_t ref) {
    out.push_back(static_cast<std::uint8_t>(ref >> 16));
    out.push_back(static_cast<std::uint8_t>(ref >> 8));
    out.push_back(static_cast<std::uint8_t>(ref));
}
void Patch32(std::vector<std::uint8_t>& out, std::size_t at, std::uint32_t value) { std::memcpy(out.data() + at, &value, 4); }

std::vector<std::uint8_t> Build(const Synth& s) {
    std::vector<std::uint8_t> out(12);
    std::memcpy(out.data(), "FO4_SAVEGAME", 12);
    std::vector<std::uint8_t> header;
    Put(header, s.version);
    Put(header, std::uint32_t{7});
    PutW(header, "Tester");
    Put(header, std::uint32_t{3});
    PutW(header, "Sanctuary Hills");
    PutW(header, "0d.1h.2m.0 days.1 hours.2 minutes");
    PutW(header, "HumanRace");
    Put(header, std::uint16_t{1});
    Put(header, 1.0f);
    Put(header, 2.0f);
    Put(header, std::uint64_t{0x01DD000000000000ull});
    Put(header, s.shotWidth);
    Put(header, s.shotHeight);
    Put(out, static_cast<std::uint32_t>(header.size()));
    out.insert(out.end(), header.begin(), header.end());
    out.resize(out.size() + std::size_t(s.shotWidth) * s.shotHeight * 4, 0x7F);
    Put(out, s.formVersion);
    PutW(out, "1.10.163.0");
    std::vector<std::uint8_t> info;
    Put(info, static_cast<std::uint8_t>(s.plugins.size()));
    for (const auto& p : s.plugins) PutW(info, p);
    if (s.lightList) {
        Put(info, static_cast<std::uint16_t>(s.light.size()));
        for (const auto& p : s.light) PutW(info, p);
    }
    Put(out, static_cast<std::uint32_t>(info.size()));
    out.insert(out.end(), info.begin(), info.end());
    const auto table = out.size();
    out.resize(out.size() + 100, 0);
    const auto global1 = out.size();
    Put(out, std::uint32_t{0});  // misc stats
    Put(out, std::uint32_t{4});
    Put(out, std::uint32_t{0x63});
    Put(out, std::uint32_t{1});  // Player Location
    Put(out, std::uint32_t{30});
    Put(out, std::uint32_t{0xFF002328u});
    PutRef(out, s.ws1);
    Put(out, s.coorX);
    Put(out, s.coorY);
    PutRef(out, s.ws2);
    for (const float f : s.pos) Put(out, f);
    Put(out, std::uint32_t{2});  // TES
    Put(out, std::uint32_t{2});
    Put(out, std::uint16_t{0});
    const auto formIds = out.size();
    Put(out, static_cast<std::uint32_t>(s.formIds.size()));
    for (const auto id : s.formIds) Put(out, id);
    Put(out, std::uint32_t{0});  // visited worldspaces
    const auto table3 = out.size();
    Put(out, std::uint32_t{0});
    if (!s.zeroTable) {
        Patch32(out, table + 0, static_cast<std::uint32_t>(formIds));
        Patch32(out, table + 4, static_cast<std::uint32_t>(table3));
        Patch32(out, table + 8, static_cast<std::uint32_t>(global1));
        Patch32(out, table + 24, 3);
    }
    return out;
}

SaveLocation Parse(std::span<const std::uint8_t> bytes) {
    MemorySource source(bytes);
    return ParseSave(source);
}

void TestBuilt() {
    Synth s;
    auto bytes = Build(s);
    auto loc = Parse(bytes);
    Check(loc.Ok(), "a built exterior save parses: " + loc.why);
    Check(loc.version == 15 && loc.formVersion == 68 && loc.gameVersion == "1.10.163.0" && loc.place == "Sanctuary Hills", "header fields");
    Check(loc.space == PluginForm{"Fallout4.esm", 0x3C} && loc.lastWorld == PluginForm{"Fallout4.esm", 0x3C}, "type 1 RefIDs are Fallout4.esm forms");
    Check(loc.coorX == -20 && loc.coorY == 21 && loc.gridX == -20 && loc.gridY == 21, "the grid from the position");

    // Through the form-id array (type 0, value - 1), into a full and a light plugin.
    s.light = {"First.esl", "Second.esl"};
    s.formIds = {0x02001234u, 0xFE001ABCu};
    s.ws1 = 0;
    s.ws2 = 1;  // formIDArray[0]
    loc = Parse(Build(s));
    Check(loc.Ok() && loc.space == PluginForm{"DLCCoast.esm", 0x001234} && loc.lastWorld.Empty() && loc.spaceId == 0x02001234u, "type 0 RefID: formIDArray[value - 1]: " + loc.why);
    s.ws2 = 2;
    loc = Parse(Build(s));
    Check(loc.Ok() && loc.space == PluginForm{"Second.esl", 0xABC}, "a light plugin's form: FE, slot, 12 bit id: " + loc.why);
    s.ws2 = 3;  // past the array
    Check(!Parse(Build(s)).Ok(), "a RefID past the form-id array: no location");
    s.ws2 = 0;  // none
    Check(!Parse(Build(s)).Ok(), "a null RefID: no location");
    s.formIds = {0x0A000800u};  // a plugin index the save does not list
    s.ws2 = 1;
    Check(!Parse(Build(s)).Ok(), "a form of a plugin the save does not list: no location");
    s.formIds.clear();
    s.ws2 = 2u << 22 | 0x2328;  // created
    loc = Parse(Build(s));
    Check(!loc.Ok() && loc.spaceId == 0xFF002328u, "a created form is no plugin's: no location");
    s.ws2 = 3u << 22 | 5;
    Check(!Parse(Build(s)).Ok(), "RefID type 3: no location");

    // A zeroed file location table: table 1 right after it; type 1 still resolves, type 0 cannot.
    Synth z;
    z.zeroTable = true;
    loc = Parse(Build(z));
    Check(loc.Ok() && loc.space == PluginForm{"Fallout4.esm", 0x3C}, "a zeroed file location table: table 1 follows it: " + loc.why);
    z.formIds = {0x01000800u};
    z.ws2 = 1;
    loc = Parse(Build(z));
    Check(!loc.Ok() && loc.why.find("form-id array") != std::string::npos, "a zeroed table and a type 0 RefID: no location");

    // No light list (form version 67, VR), and a list whose size disagrees with pluginInfoSize.
    Synth vr;
    vr.formVersion = 67;
    vr.lightList = false;
    loc = Parse(Build(vr));
    Check(loc.Ok() && loc.formVersion == 67, "no light plugin list (VR): " + loc.why);

    // A position that is not finite: the stored coordinates.
    Synth nan;
    nan.pos[0] = std::nanf("");
    nan.pos[1] = INFINITY;
    loc = Parse(Build(nan));
    Check(loc.Ok() && loc.gridX == -20 && loc.gridY == 21, "a position that is not finite: the stored grid");
    Synth lag;
    lag.coorX = -7;
    lag.coorY = -8;
    lag.pos[0] = -28665.6f;
    lag.pos[1] = -33095.8f;
    loc = Parse(Build(lag));
    Check(loc.gridX == -7 && loc.gridY == -9 && loc.coorY == -8, "the cell under the position, not the stored grid that lags it");
}

// Every prefix of a save, and bytes broken one at a time: never a crash, never a location from a save cut before it.
void TestBroken(const std::vector<std::uint8_t>& good, std::string_view name, std::size_t step, std::size_t locationEnd) {
    std::size_t parsedShort = 0;
    for (std::size_t n = 0; n < good.size(); n += step) {
        const auto loc = Parse(std::span<const std::uint8_t>(good).first(n));
        if (loc.Ok() && n < locationEnd) ++parsedShort;
    }
    Check(parsedShort == 0, std::format("{}: no prefix cut before the Player Location gives one ({} did)", name, parsedShort));
    // Broken bytes where the structure is: the header, and the last KiB before the Player Location ends (plugin info, file location
    // table, table 1). A crash ends the test; reaching the check is the pass.
    std::uint32_t seed = 12345;
    const std::size_t headEnd = std::min<std::size_t>(good.size(), 256);
    const std::size_t tailEnd = std::min(good.size(), locationEnd + 64), tailBegin = tailEnd > 1024 ? tailEnd - 1024 : 0;
    std::size_t located = 0;
    for (int round = 0; round < 4000 && !good.empty(); ++round) {
        auto bad = good;
        for (int k = 0; k < 1 + round % 4; ++k) {
            seed = seed * 1664525u + 1013904223u;
            const std::size_t at = (round & 1) ? (seed >> 8) % headEnd : tailBegin + (seed >> 8) % std::max<std::size_t>(1, tailEnd - tailBegin);
            seed = seed * 1664525u + 1013904223u;
            bad[at] = static_cast<std::uint8_t>(seed >> 24);
        }
        located += Parse(bad).Ok() ? 1 : 0;
    }
    std::printf("%.*s: %zu of 4000 broken copies still gave a location\n", static_cast<int>(name.size()), name.data(), located);
    Check(true, std::format("{}: broken bytes never crash", name));
}

void TestBrokenBuilt() {
    Synth s;
    s.light = {"A.esl"};
    s.formIds = {0x01000800u, 0xFE000801u};
    s.ws2 = 1;
    const auto good = Build(s);
    Check(Parse(good).Ok(), "the broken-input base parses");
    TestBroken(good, "built save", 1, good.size() - 4 * 5);  // the form-id array and what follows
    // Fields out of range.
    auto bad = good;
    bad[0] = 'X';
    Check(!Parse(bad).Ok(), "bad magic");
    bad = good;
    Patch32(bad, 12, 0xFFFFFFF0u);
    Check(!Parse(bad).Ok(), "a huge header size");
    bad = good;
    Patch32(bad, 12, 10);
    Check(!Parse(bad).Ok(), "a header size below its fields");
    bad = good;
    const std::uint32_t headerSize = [&] {
        std::uint32_t v = 0;
        std::memcpy(&v, good.data() + 12, 4);
        return v;
    }();
    Patch32(bad, 16 + headerSize - 8, 60000);  // screenshot width
    Check(!Parse(bad).Ok(), "a screenshot larger than the file");
    bad = good;
    Patch32(bad, 16, 3);  // header version
    Check(!Parse(bad).Ok(), "an unknown header version");
    const std::size_t shot = 16 + headerSize + 4 * 3 * 4;
    const std::size_t infoSizeAt = shot + 1 + 2 + 10;
    bad = good;
    Patch32(bad, infoSizeAt, 0x7FFFFFFFu);
    Check(!Parse(bad).Ok(), "a huge plugin info size");
    bad = good;
    std::uint32_t infoSize = 0;
    std::memcpy(&infoSize, good.data() + infoSizeAt, 4);
    const std::size_t table = infoSizeAt + 4 + infoSize;
    Patch32(bad, table + 8, static_cast<std::uint32_t>(good.size() + 100));
    Check(!Parse(bad).Ok(), "table 1 past the end of the file");
    bad = good;
    Patch32(bad, table + 0, static_cast<std::uint32_t>(good.size() - 2));
    Check(!Parse(bad).Ok(), "the form-id array past the end: a type 0 RefID has no location");
    bad = good;
    Patch32(bad, table + 100 + 4, 0x7FFFFFFFu);  // the first entry's length
    Check(!Parse(bad).Ok(), "a table 1 entry longer than the file");
    bad = good;
    Patch32(bad, table + 100 + 8 + 4 + 4, 12);  // Player Location's length below its fields
    Check(!Parse(bad).Ok(), "a short Player Location");
    std::vector<std::uint8_t> empty;
    Check(!Parse(empty).Ok(), "an empty file");
}

// ---- real saves ------------------------------------------------------------------------------------------------------------------
struct Expect {
    const wchar_t* file;
    std::uint32_t formVersion;
    const char* game;
    const char* place;
    PluginForm space;
    bool lastWorld;
    std::int32_t gridX, gridY, coorX, coorY;
};

void TestReal(const fs::path& folder) {
    std::error_code e;
    if (!fs::is_directory(folder, e)) {
        std::printf("real saves: %s missing, skipped\n", Utf8(folder).c_str());
        return;
    }
    // Expected values from a separate reader of the format (a Python probe), and the cells checked against the plugins' records.
    const Expect expected[] = {
        {L"og-lab-sanctuary.fos", 68, "1.10.163.0", "Commonwealth", {"Fallout4.esm", 0x00003C}, true, -20, 21, -20, 21},
        {L"ae240-diamondcity.fos", 69, "1.11.240.0", "Diamond City", {"Fallout4.esm", 0x000F94}, true, 0, 0, 0, 0},
        {L"vr-commonwealth.fos", 67, "1.2.72.0", "Commonwealth", {"Fallout4.esm", 0x00003C}, true, -7, -9, -7, -9},
        {L"og-light-commonwealth.fos", 68, "1.10.163.0", "Commonwealth", {"Fallout4.esm", 0x00003C}, true, -7, -9, -7, -8},
        {L"og-nukaworld-interior.fos", 68, "1.10.163.0", "The Parlor", {"DLCNukaWorld.esm", 0x018597}, false, 0, 0, 0, 0},
        {L"vr-zero-table.fos", 67, "1.2.72.0", "Commonwealth", {"Fallout4.esm", 0x00003C}, true, -17, 19, -17, 19},
    };
    std::vector<SaveLocation> locations;
    for (const auto& x : expected) {
        const auto path = folder / x.file;
        const auto t0 = GetTickCount64();
        const auto loc = ParseSaveFile(path);
        const auto ms = GetTickCount64() - t0;
        const auto name = Utf8(fs::path(x.file));
        std::printf("real save %s: %s %s:%06X grid %d,%d coor %d,%d form version %u game %s place '%s' (%llu ms)\n", name.c_str(), loc.Ok() ? "ok" : loc.why.c_str(),
                    loc.space.plugin.c_str(), loc.space.local, loc.gridX, loc.gridY, loc.coorX, loc.coorY, loc.formVersion, loc.gameVersion.c_str(), loc.place.c_str(),
                    static_cast<unsigned long long>(ms));
        Check(loc.Ok(), name + " parses: " + loc.why);
        Check(loc.version == 15 && loc.formVersion == x.formVersion && loc.gameVersion == x.game, name + ": versions");
        Check(loc.place == x.place, name + ": the header's location");
        Check(loc.space == x.space, name + ": the location form");
        Check(loc.lastWorld.Empty() != x.lastWorld, name + ": the first RefID");
        if (x.lastWorld) Check(loc.gridX == x.gridX && loc.gridY == x.gridY && loc.coorX == x.coorX && loc.coorY == x.coorY, name + ": the grid");
        locations.push_back(loc);
        // Cut and broken copies of a real save: a prefix up to past its Player Location, and broken bytes in that part.
        if (std::wstring_view(x.file) == L"og-lab-sanctuary.fos" || std::wstring_view(x.file) == L"og-nukaworld-interior.fos") {
            const auto bytes = ReadWholeFile(path, 64u << 20);
            Check(bytes.has_value(), name + ": readable for the broken copies");
            if (bytes) {
                const std::vector<std::uint8_t> good(bytes->begin(), bytes->end());
                // Prefixes through the header, plugin info, file location table and table 1 (step 997), then the form-id array's end.
                TestBroken(std::vector<std::uint8_t>(good.begin(), good.begin() + std::min<std::size_t>(good.size(), 1u << 20)), name + " (first MB)", 997, 983000);
                // The interior's RefID needs the form-id array, which ends 24 bytes before the end of that file (the visited
                // worldspaces and table 3 follow): a cut into the array loses the location, a cut after it does not.
                const bool interior = std::wstring_view(x.file) == L"og-nukaworld-interior.fos";
                std::size_t wrong = 0;
                for (std::size_t back = 1; back < 64; ++back) {
                    const bool ok = Parse(std::span<const std::uint8_t>(good).first(good.size() - back)).Ok();
                    if (ok != (!interior || back <= 24)) ++wrong;
                }
                Check(wrong == 0, std::format("{}: cuts at the end: a location only while its form-id array is whole ({} wrong)", name, wrong));
            }
        }
    }
    // The newest saves of the folder: all of them, newest first by write time.
    const auto newest = NewestSaves(folder, 3);
    Check(newest.size() == 3, "the three newest saves listed");
    for (std::size_t i = 1; i < newest.size(); ++i) Check(fs::last_write_time(newest[i - 1], e) >= fs::last_write_time(newest[i], e), "newest first");
    Check(NewestSaves(folder, 0).empty() && NewestSaves(folder / L"none", 5).empty(), "no count or no folder: nothing");

    // The seed of these saves in a load order of our own (another order than theirs: DLCNukaWorld.esm at 03 instead of 06).
    LoadOrderNames names;
    names.Add("Fallout4.esm", false, 0, 0);
    names.Add("DLCRobot.esm", false, 1, 0);
    names.Add("Mod.esl", true, 0, 0);
    names.Add("DLCCoast.esm", false, 2, 0);
    names.Add("DLCNukaWorld.esm", false, 3, 0);
    std::vector<KnownCell> cells;
    for (int y = -30; y <= 30; ++y)
        for (int x = -30; x <= 30; ++x) cells.push_back({0x00100000u + static_cast<std::uint32_t>((y + 30) * 61 + (x + 30)), 0x3C, x, y, true});
    cells.push_back({0x03018597u, 0, 0, 0, false});
    SeedInput input;
    input.cells = cells;
    input.names = &names;
    input.saves = locations;
    const auto seed = SeedCells(input);
    const auto cellAt = [](int x, int y) { return 0x00100000u + static_cast<std::uint32_t>((y + 30) * 61 + (x + 30)); };
    // Sanctuary's 25 (-22..-18, 19..23); Diamond City's worldspace is not in this list; the VR save's 25 around -7,-9; the light
    // save's: the same place, no new cells; the interior; the zeroed table's 5x5 around -17,19, of which 6 are Sanctuary's.
    Check(!seed.cells.empty() && seed.cells.front() == cellAt(-20, 21), "the newest save's own cell first");
    Check(seed.cells.size() == 25 + 25 + 1 + 19, std::format("each save's 5x5, the interior, each cell once ({} cells)", seed.cells.size()));
    Check(seed.cells[25] == cellAt(-7, -9), "the next save's own cell after the first save's rings");
    Check(seed.savesUsed == 5 && seed.newest == 0 && !seed.newestInterior && seed.newestX == -20 && seed.newestY == 21, "five saves in this load order, the first the newest");
    Check(std::find(seed.cells.begin(), seed.cells.end(), 0x03018597u) == seed.cells.begin() + 50, "the interior, through the plugin's name in another load order");
}

// ---- the seed's order --------------------------------------------------------------------------------------------------------------
void TestSeedOrder() {
    LoadOrderNames names;
    names.Add("Fallout4.esm", false, 0, 0);
    names.Add("Light.esl", true, 0, 5);
    names.Add("Other.esp", false, 1, 0);
    Check(names.Join({"fallout4.ESM", 0x3C}) == 0x3C && names.Join({"Light.esl", 0x1801}) == 0xFE005801u && names.Join({"Missing.esp", 1}) == 0,
          "join: case-insensitive, light ids keep 12 bits, a missing plugin is 0");
    Check(names.Split(0xFE005801u) == PluginForm{"Light.esl", 0x801} && names.Split(0x01000800u) == PluginForm{"Other.esp", 0x800} && names.Split(0xFF000001u).Empty() &&
              names.Split(0x05000001u).Empty(),
          "split: light, full, created, unknown");
    std::vector<KnownCell> cells;
    for (int y = -5; y <= 5; ++y)
        for (int x = -5; x <= 5; ++x) cells.push_back({0x0000A000u + static_cast<std::uint32_t>((y + 5) * 11 + (x + 5)), 0x3C, x, y, true});
    cells.push_back({0x000016D8u, 0, 0, 0, false});          // an interior
    cells.push_back({0x01000900u, 0x01000800u, 0, 0, true});  // another worldspace's cell
    cells.push_back({0x0000B000u, 0x3C, 0, 0, false});        // a persistent cell: never in a ring
    const auto at = [](int x, int y) { return 0x0000A000u + static_cast<std::uint32_t>((y + 5) * 11 + (x + 5)); };
    std::vector<SaveLocation> saves(5);
    saves[0].space = {"Fallout4.esm", 0x3C};
    saves[0].gridX = 4;
    saves[0].gridY = 4;
    saves[1].why = "broken";
    saves[2].space = {"Missing.esp", 0x800};
    saves[3].space = {"Fallout4.esm", 0x16D8};
    saves[4].space = {"Other.esp", 0x800};
    const std::vector<PluginForm> recent{{"Fallout4.esm", 0x16D8}, {"Other.esp", 0x900}, {"Gone.esp", 1}, {"Fallout4.esm", 0xA000}};
    SeedInput input;
    input.cells = cells;
    input.names = &names;
    input.saves = saves;
    input.recent = recent;
    auto seed = SeedCells(input);
    // (4,4): itself, ring 1 inside the grid (x and y up to 5): 8 cells, ring 2: 4..6 out of range on two sides.
    std::vector<std::uint32_t> ring1, ring2;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const int x = 4 + dx, y = 4 + dy;
            if (x > 5 || y > 5) continue;
            (std::max(std::abs(dx), std::abs(dy)) == 1 ? ring1 : std::max(std::abs(dx), std::abs(dy)) == 2 ? ring2 : ring1).push_back(at(x, y));
        }
    std::erase(ring1, at(4, 4));
    Check(seed.cells.size() >= 1 + ring1.size() + ring2.size() && seed.cells[0] == at(4, 4), "the player's cell first");
    Check(std::is_permutation(seed.cells.begin() + 1, seed.cells.begin() + 1 + static_cast<std::ptrdiff_t>(ring1.size()), ring1.begin(), ring1.end()), "then ring 1");
    Check(std::is_permutation(seed.cells.begin() + 1 + static_cast<std::ptrdiff_t>(ring1.size()), seed.cells.begin() + 1 + static_cast<std::ptrdiff_t>(ring1.size() + ring2.size()),
                              ring2.begin(), ring2.end()),
          "then ring 2, at the grid's edge only the cells that exist");
    const std::size_t exterior = 1 + ring1.size() + ring2.size();
    Check(seed.cells.size() == exterior + 1 + 1 + 1, std::format("the interior, the other worldspace's cell, one recent cell ({} cells)", seed.cells.size()));
    Check(seed.cells.size() > exterior + 2 && seed.cells[exterior] == 0x16D8u && seed.cells[exterior + 1] == 0x01000900u,
          "the next saves after the first save's cells: the interior, then the other worldspace through its plugin's name");
    Check(std::find(seed.cells.begin(), seed.cells.end(), 0x0000B000u) == seed.cells.end(), "a persistent cell is never in a ring");
    Check(seed.savesUsed == 3, "broken and missing-plugin saves are left out");
    Check(seed.fromRecent == 1 && seed.cells.back() == at(-5, -5), "the last session's cells after the saves: those named already and missing plugins left out");
    input.cap = 3;
    seed = SeedCells(input);
    Check(seed.cells.size() == 3, "the cap");
    input.cap = 256;
    input.radius = 0;
    seed = SeedCells(input);
    Check(seed.cells.size() == 1 + 1 + 1 + 1 && seed.cells[0] == at(4, 4), "radius 0: the player's cell only");
    input.names = nullptr;
    Check(SeedCells(input).cells.empty(), "no names: no seed");
}

// ---- the bake's order: NearestFirst against the rule picked one job at a time (the old NearestJob) --------------------------------
std::size_t ReferencePick(const std::vector<Place>& jobs, const std::vector<bool>& taken, const std::vector<std::uint32_t>& lately,
                          const NearestFirst::PlaceOf& placeOf) {
    std::unordered_map<std::uint32_t, std::int64_t> recent;
    for (std::size_t i = 0; i < lately.size(); ++i) recent.try_emplace(lately[i], static_cast<std::int64_t>(i) - static_cast<std::int64_t>(lately.size()) - 1);
    Place here;
    bool haveHere = false;
    for (const auto cell : lately)
        if (Place p; placeOf(cell, p) && p.exterior) {
            here = p;
            haveHere = true;
            break;
        }
    std::size_t best = jobs.size();
    std::int64_t bestScore = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        if (taken[i]) continue;
        std::int64_t score = std::numeric_limits<std::int64_t>::max() - 1;
        if (const auto it = recent.find(jobs[i].cell); it != recent.end()) score = it->second;
        else if (haveHere && jobs[i].exterior && jobs[i].world == here.world)
            score = std::max(std::abs(std::int64_t(jobs[i].x) - here.x), std::abs(std::int64_t(jobs[i].y) - here.y));
        if (score < bestScore) {
            bestScore = score;
            best = i;
        }
    }
    return best;
}

void TestBakeOrder() {
    // 121 exterior cells of a worldspace in a shuffled list order, an interior the seed names, one it does not, another worldspace's cell.
    const auto at = [](int x, int y) { return 0x0000A000u + static_cast<std::uint32_t>((y + 5) * 11 + (x + 5)); };
    std::vector<KnownCell> cells;
    std::vector<Place> jobs;
    for (int y = -5; y <= 5; ++y)
        for (int x = -5; x <= 5; ++x) {
            cells.push_back({at(x, y), 0x3C, x, y, true});
            jobs.push_back({at(x, y), 0x3C, x, y, true});
        }
    std::uint32_t lcg = 77;
    for (std::size_t i = jobs.size() - 1; i > 0; --i) {
        lcg = lcg * 1664525u + 1013904223u;
        std::swap(jobs[i], jobs[(lcg >> 8) % (i + 1)]);
    }
    jobs.insert(jobs.begin() + 7, Place{0x000016D8u, 0, 0, 0, false});
    jobs.insert(jobs.begin() + 3, Place{0x00002000u, 0, 0, 0, false});
    jobs.push_back({0x01000900u, 0x01000800u, 0, 0, true});
    cells.push_back({0x000016D8u, 0, 0, 0, false});
    cells.push_back({0x00002000u, 0, 0, 0, false});
    cells.push_back({0x01000900u, 0x01000800u, 0, 0, true});
    const NearestFirst::PlaceOf placeOf = [&](std::uint32_t cell, Place& out) {
        for (const auto& c : cells)
            if (c.id == cell && c.grid) {
                out = {c.id, c.world, c.x, c.y, true};
                return true;
            }
        return false;
    };
    const auto run = [&](const std::vector<std::vector<std::uint32_t>>& phases, std::size_t perPhase, std::vector<std::size_t>& got,
                         std::vector<std::size_t>& want, std::size_t& reorders) {
        NearestFirst order(jobs);
        std::vector<bool> taken(jobs.size(), false);
        for (std::size_t n = 0; n < jobs.size(); ++n) {
            const auto& lately = phases[std::min(n / perPhase, phases.size() - 1)];
            const auto ref = ReferencePick(jobs, taken, lately, placeOf);
            want.push_back(ref);
            taken[ref] = true;
            got.push_back(order.Next(lately, placeOf));
        }
        Check(order.Next(phases.back(), placeOf) == jobs.size(), "every job handed out once, then the list's size");
        reorders = order.Reorders();
    };

    // No host cells and no seed: the list's order, exactly as before.
    std::vector<std::size_t> got, want;
    std::size_t reorders = 0;
    run({{}}, jobs.size(), got, want, reorders);
    bool listOrder = true;
    for (std::size_t i = 0; i < got.size(); ++i) listOrder = listOrder && got[i] == i;
    Check(listOrder && got == want && reorders == 1, "no host cells, no seed: the list's order, ordered once");

    // The saves' seed: the newest save outside at 4,4, the next one in the interior 16D8.
    LoadOrderNames names;
    names.Add("Fallout4.esm", false, 0, 0);
    std::vector<SaveLocation> saves(2);
    saves[0].space = {"Fallout4.esm", 0x3C};
    saves[0].gridX = saves[0].gridY = 4;
    saves[1].space = {"Fallout4.esm", 0x16D8};
    SeedInput input;
    input.cells = cells;
    input.names = &names;
    input.saves = saves;
    const auto seed = SeedCells(input).cells;
    got.clear();
    want.clear();
    run({seed}, jobs.size(), got, want, reorders);
    Check(got == want, "with the seed: the same order as picking one job at a time");
    std::vector<std::uint32_t> gotCells;
    for (const auto i : got) gotCells.push_back(jobs[i].cell);
    Check(std::equal(seed.begin(), seed.end(), gotCells.begin()), "the seed's cells first, in the seed's order (the player's cell, its rings, the next save's interior)");
    Check(gotCells.front() == at(4, 4), "the newest save's cell first of all");
    bool byDistance = true;
    int last = -1;
    for (std::size_t i = seed.size(); i < gotCells.size(); ++i) {
        const auto& job = jobs[got[i]];
        if (job.world != 0x3C) continue;
        const int d = std::max(std::abs(job.x - 4), std::abs(job.y - 4));
        byDistance = byDistance && d >= last;
        last = d;
    }
    Check(byDistance, "then the worldspace's other cells by grid distance from the newest save's cell");
    Check(gotCells[gotCells.size() - 2] == 0x00002000u && gotCells.back() == 0x01000900u, "then the rest in the list's order: another interior, another worldspace");

    // Cells attach in the game after 10 bakes, at -4,-4: the rest go nearest that, the 10 never come back.
    got.clear();
    want.clear();
    run({seed, {at(-4, -4), at(-3, -4)}}, 10, got, want, reorders);
    Check(got == want, "the host's cells take over mid-way: the same order as picking one job at a time");
    Check(jobs[got[10]].cell == at(-4, -4) && jobs[got[11]].cell == at(-3, -4), "the newest attached cell next");
    Check(reorders == 2, std::format("ordered again only when the host's list changed ({} times)", reorders));
}

void TestRecentAndIni(const fs::path& temp) {
    const std::vector<PluginForm> forms{{"Fallout4.esm", 0x3C}, {"Light.esl", 0x801}, {"Bad|Name.esp", 1}};
    const auto text = RecentText(forms);
    const auto back = ParseRecent(text);
    Check(back.size() == 2 && back[0] == forms[0] && back[1] == forms[1], "recent cells: written and read back, a name with a bar left out");
    Check(ParseRecent("garbage\nFallout4.esm|00003C\n").empty(), "recent cells: another file's text is not read");
    Check(ParseRecent("FObjRecentCells 1\r\nA.esp|xyz\r\nB.esp|000123456\r\n|12\r\nC.esp|0000FF\r\n").size() == 1, "recent cells: broken lines left out");

    Check(IniValue("[General]\nsLocalSavePath=Saves\\\n", "General", "sLocalSavePath") == std::optional<std::string>("Saves\\"), "ini: a plain value");
    Check(IniValue("[Display]\nsLocalSavePath=No\\\n[general]\n ; sLocalSavePath=Comment\\\n SLOCALSAVEPATH = __MO_Saves\\ \r\n", "General", "sLocalSavePath") ==
              std::optional<std::string>("__MO_Saves\\"),
          "ini: case, spaces, comments, other sections");
    Check(!IniValue("[General]\nsOther=1\n", "General", "sLocalSavePath").has_value(), "ini: no value");

    std::error_code e;
    fs::remove_all(temp, e);
    fs::create_directories(temp, e);
    Check(GameSaveFolder(temp) == temp / L"Saves", "save folder: no INI, Saves");
    (void)AtomicWriteFile(temp / L"Fallout4.ini", std::string_view("[General]\nsLocalSavePath=Base\\\n"));
    Check(GameSaveFolder(temp) == temp / L"Base", "save folder: Fallout4.ini");
    (void)AtomicWriteFile(temp / L"Fallout4Custom.ini", std::string_view("[General]\nsLocalSavePath=__MO_Saves\\\n"));
    Check(GameSaveFolder(temp) == temp / L"__MO_Saves", "save folder: Fallout4Custom.ini wins");
    (void)AtomicWriteFile(temp / L"Fallout4Custom.ini", std::string_view("[General]\nsLocalSavePath=C:\\Elsewhere\\\n"));
    Check(GameSaveFolder(temp) == fs::path(L"C:\\Elsewhere"), "save folder: an absolute value as it is");
    (void)AtomicWriteFile(temp / L"Fallout4Custom.ini", std::string_view("[General]\nsLocalSavePath=\n"));
    Check(GameSaveFolder(temp) == temp / L"Base", "save folder: an empty value leaves the earlier one");
    Check(GameSaveFolder({}).empty(), "save folder: no My Games folder, none");

    // The recent-cells writer: on a change, not more often than its interval.
    LoadOrderNames names;
    names.Add("Fallout4.esm", false, 0, 0);
    names.Add("Light.esl", true, 0, 0);
    const auto file = temp / L"recent-cells.txt";
    RecentCells writer;
    const std::vector<std::uint32_t> near1{0x3C, 0xFE000801u, 0xFF000001u};
    writer.Remember(near1, names, file, 1000);
    auto read = ReadWholeFile(file, 1u << 16);
    Check(read && ParseRecent(*read) == std::vector<PluginForm>{{"Fallout4.esm", 0x3C}, {"Light.esl", 0x801}}, "recent writer: written, created forms left out");
    const std::vector<std::uint32_t> near2{0x16D8};
    writer.Remember(near2, names, file, 2000);
    read = ReadWholeFile(file, 1u << 16);
    Check(read && ParseRecent(*read).size() == 2, "recent writer: not again within its interval");
    writer.Remember(near2, names, file, 40000);
    read = ReadWholeFile(file, 1u << 16);
    Check(read && ParseRecent(*read) == std::vector<PluginForm>{{"Fallout4.esm", 0x16D8}}, "recent writer: after its interval");
    fs::remove_all(temp, e);
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    if (argc == 3 && std::wstring_view(argv[1]) == L"--list") {
        // Diagnostic, read only: every save of a folder (newest first), as the parser sees it.
        for (const auto& file : NewestSaves(argv[2], 100000)) {
            const auto loc = ParseSaveFile(file);
            std::printf("%s\t%s\t%u\t%s\t%s:%06X\t%d,%d\t%d,%d\t%s\n", Utf8(file.filename()).c_str(), loc.Ok() ? "ok" : loc.why.c_str(), loc.formVersion,
                        loc.gameVersion.c_str(), loc.space.plugin.c_str(), loc.space.local, loc.gridX, loc.gridY, loc.coorX, loc.coorY,
                        loc.lastWorld.Empty() ? "-" : std::format("{}:{:06X}", loc.lastWorld.plugin, loc.lastWorld.local).c_str());
        }
        return 0;
    }
    if (argc == 4 && std::wstring_view(argv[1]) == L"--world") {
        // Diagnostic, read only: the whole seed for a load order list ("Name|path" lines) and a My Games folder (its INI and saves).
        std::vector<scan::PluginEntry> plugins;
        std::string error;
        if (!scan::ReadExplicitList(argv[2], plugins, &error)) {
            std::printf("the load order list does not read: %s\n", error.c_str());
            return 1;
        }
        scan::ScanRequest request;
        request.plugins = plugins;
        scan::ScanStats stats;
        const auto world = scan::LoadWorld(request, &stats, &error);
        if (!world) {
            std::printf("the world does not load: %s\n", error.c_str());
            return 1;
        }
        SeedRequest seedRequest;
        seedRequest.myGames = argv[3];
        const auto t0 = GetTickCount64();
        const auto result = SeedFromSaves(*world, seedRequest);
        std::printf("%s\nseeded in %llu ms from %s\n", result.line.c_str(), static_cast<unsigned long long>(GetTickCount64() - t0), Utf8(GameSaveFolder(seedRequest.myGames)).c_str());
        for (std::size_t i = 0; i < result.cells.size() && i < 60; ++i) {
            const auto copies = world->CopiesOf(result.cells[i]);
            const auto& rec = world->cells[copies.back()];
            std::printf("  %2zu %08X %-32s world %08X grid %d,%d\n", i, result.cells[i], std::string(world->Str(rec.edidOff)).c_str(), rec.world, rec.gridX, rec.gridY);
        }
        return 0;
    }
    TestBuilt();
    TestBrokenBuilt();
    TestSeedOrder();
    TestBakeOrder();
    TestRecentAndIni(fs::temp_directory_path() / L"FObjFO4SaveSeedTest Ünï");
#ifdef FOBJ4_SAVE_SAMPLES
    const fs::path samples = argc > 1 ? fs::path(argv[1]) : fs::path(Wide(FOBJ4_SAVE_SAMPLES));
#else
    const fs::path samples = argc > 1 ? fs::path(argv[1]) : fs::path();
#endif
    TestReal(samples);
    std::printf("%d/%d checks passed\n", g_checks - g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
