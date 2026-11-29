// Faster Objects FO4 self test: every game-independent part of the runtime plugin. Exit code 0 = pass.
//   FasterObjectsFO4SelfTest                 run all tests
//   FasterObjectsFO4SelfTest --write-ini P   write the shipped INI generated from the code defaults to P
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Addresses.h"
#include "core/Cache.h"
#include "core/Counters.h"
#include "core/EngineSetting.h"
#include "core/Exclusions.h"
#include "core/Fault.h"
#include "core/Hash.h"
#include "core/Hooks.h"
#include "core/LoadState.h"
#include "core/Mailbox.h"
#include "core/Log.h"
#include "core/Others.h"
#include "core/Ownership.h"
#include "core/ModManagerFolders.h"
#include "core/Paths.h"
#include "core/Runtime.h"
#include "core/Settings.h"
#include "core/Version.h"
#include "core/WorkQueue.h"
#include "Json.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace fobj;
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

// A scratch folder with characters outside every ANSI code page (lesson: one accented letter broke all cells).
fs::path Scratch(std::wstring_view name) {
    auto root = fs::temp_directory_path() / L"FObjFO4SelfTest Ünïcødé 日本 Ωmega 😀" / std::wstring(name);
    std::error_code e;
    fs::remove_all(root, e);
    fs::create_directories(root, e);
    return root;
}
std::span<const std::byte> B(std::string_view s) { return std::as_bytes(std::span(s.data(), s.size())); }
std::string ReadAll(const fs::path& p) { return ReadWholeFile(p).value_or(std::string()); }
std::size_t CountFiles(const fs::path& folder) {
    std::size_t n = 0;
    std::error_code e;
    for (const auto& entry : fs::directory_iterator(folder, e))
        if (entry.is_regular_file(e)) ++n;
    return n;
}

// ---- runtime, addresses ----------------------------------------------------------------------------------------------

void TestRuntime() {
    Check(Identify({1, 10, 163, 0}) == Runtime::OG_1_10_163, "OG identified");
    Check(Identify({1, 10, 984, 0}) == Runtime::NG_1_10_984, "NG identified");
    Check(Identify({1, 11, 191, 0}) == Runtime::AE_1_11_191 && Identify({1, 11, 221, 0}) == Runtime::AE_1_11_221 &&
              Identify({1, 11, 240, 0}) == Runtime::AE_1_11_240,
          "AE builds identified");
    Check(Identify({1, 2, 72, 0}) == Runtime::VR_1_2_72 && IsVR(Runtime::VR_1_2_72) && !IsVR(Runtime::AE_1_11_240), "VR identified");
    Check(Identify({1, 2, 64, 0}) == Runtime::Unsupported, "older VR builds refused");
    Check(GameFolderName(Runtime::VR_1_2_72) == L"Fallout4VR" && GameFolderName(Runtime::OG_1_10_163) == L"Fallout4" &&
              GameFolderName(Runtime::AE_1_11_240) == L"Fallout4",
          "VR keeps its saves, logs and plugins.txt under Fallout4VR");
    Check(RuntimeName(Runtime::VR_1_2_72) == "VR 1.2.72", "VR named");
    Check(Identify({1, 10, 980, 0}) == Runtime::Unsupported && Identify({1, 11, 159, 0}) == Runtime::Unsupported, "unknown builds refused");
    for (const auto& v : kSupportedVersions) Check(GameVersion::Unpack(v.Pack()) == v, "version pack round trip " + v.ToString());
    Check(GameVersion{1, 10, 163, 0}.Pack() == 0x010A0A30, "F4SE packing of 1.10.163");
    Check(GameVersion{1, 2, 72, 0}.Pack() == 0x01020480, "F4SEVR packing of 1.2.72 (its runtimeVersion)");
}

void TestAddresses() {
    constexpr std::array runtimes{Runtime::OG_1_10_163, Runtime::NG_1_10_984, Runtime::AE_1_11_191, Runtime::AE_1_11_221, Runtime::AE_1_11_240,
                                  Runtime::VR_1_2_72};
    for (const auto r : runtimes) {
        const auto name = std::string(RuntimeName(r));
        Check(AddressTable(r).size() == static_cast<std::size_t>(Addr::Count), name + ": table complete");
        for (const auto a : {Addr::SafePointCall, Addr::WaitForThreads, Addr::CellAttachRegisterSink, Addr::WorkshopRegisterPlaced,
                             Addr::WorkshopRegisterDestroyed, Addr::WorkshopRegisterMoved}) {
            const auto* e = FindAddress(r, a);
            Check(e && e->rva && e->evidence != Evidence::Unmapped && e->evidence != Evidence::NamedOnly,
                  name + ": used entry verified: " + std::string(Name(a)));
        }
        const auto* site = FindAddress(r, Addr::SafePointCall);
        const auto* wait = FindAddress(r, Addr::WaitForThreads);
        Check(site && wait && site->target == wait->rva, name + ": safe point call targets WaitForThreads");
        Check(FindAddress(r, Addr::SafePointCall)->evidence == (r == Runtime::OG_1_10_163 ? Evidence::PdbName : Evidence::Structural),
              name + ": evidence kind");
        // The art attach that a load calls without a queue (settlement rows live at the first load): mapped everywhere, a whole
        // fingerprint, its prologue (push rbp; push ...; lea rbp,[rsp-x]; sub rsp,imm32), and right after the queue in the binary.
        const auto* attach = FindAddress(r, Addr::CellAttachCombinedObjectArt);
        const auto* queue = FindAddress(r, Addr::CellQueueCombinedObjectArt);
        Check(attach && attach->rva && attach->length == 32 && attach->bytes[0] == 0x40 && attach->bytes[1] == 0x55 && attach->evidence != Evidence::Unmapped &&
                  attach->evidence != Evidence::NamedOnly && queue && attach->rva > queue->rva && attach->rva - queue->rva == 0xB0,
              name + ": AttachCombinedObjectArt row verified, 0xB0 after QueueCombinedObjectArt");
    }
    Check(AddressTable(Runtime::Unsupported).empty(), "no table for unsupported runtimes");
    // The lab driver's rows: OG, AE 1.11.240 (26 Nov: the probe stops executing after a console load) and VR; the sites decode to one UI
    // singleton and one GetMenuOpen.
    for (const auto r : runtimes) {
        const bool mapped = r == Runtime::OG_1_10_163 || r == Runtime::AE_1_11_240 || r == Runtime::VR_1_2_72;
        bool rows = true;
        for (const auto a : {Addr::ConsoleExecute, Addr::ConsoleMenuSite, Addr::MainMenuSite, Addr::LoadingMenuSite, Addr::PlayerSingletonSite}) {
            const auto* e = FindAddress(r, a);
            rows = rows && e && (mapped ? e->rva != 0 && e->length >= 25 : e->evidence == Evidence::Unmapped);
        }
        Check(rows, std::string(RuntimeName(r)) + ": lab driver rows " + (mapped ? "mapped" : "unmapped"));
        if (!mapped) continue;
        const auto rel = [](const AddressEntry& e, int at, int next) {
            std::int32_t disp{};
            std::memcpy(&disp, e.bytes.data() + at, 4);
            return static_cast<std::int64_t>(e.rva) + next + disp;
        };
        const auto& c = *FindAddress(r, Addr::ConsoleMenuSite);
        const auto& o = *FindAddress(r, Addr::MainMenuSite);
        const auto& l = *FindAddress(r, Addr::LoadingMenuSite);
        const auto& p = *FindAddress(r, Addr::PlayerSingletonSite);
        struct Want { std::int64_t ui, player, console, mainMenu, loadingMenu, open; };
        const Want w = r == Runtime::OG_1_10_163   ? Want{0x58D0898, 0x5AA4388, 0x204AAD0, 0x204B970, 0x204B6D0, 0x2042160}
                       : r == Runtime::AE_1_11_240 ? Want{0x30E8930, 0x32DD370, 0x1A86290, 0x1A879A0, 0x1A87520, 0x1A80320}
                                                   : Want{0x5932320, 0x5B043F0, 0x20D34E0, 0x20D4320, 0x20D4080, 0x20CAC20};
        Check(rel(c, 3, 7) == rel(o, 3, 7) && rel(o, 3, 7) == rel(l, 3, 7) && rel(c, 26, 30) == rel(o, 19, 23) && rel(o, 19, 23) == rel(l, 19, 23),
              std::string(RuntimeName(r)) + ": lab driver sites agree on the UI singleton and UI::GetMenuOpen");
        Check(rel(c, 3, 7) == w.ui && rel(p, 12, 16) == w.player && rel(c, 15, 19) == w.console && rel(o, 8, 12) == w.mainMenu &&
                  rel(l, 8, 12) == w.loadingMenu && rel(c, 26, 30) == w.open,
              std::string(RuntimeName(r)) + ": lab driver sites decode to the dumped UI, player, QConsole, QMainMenu, QLoadingMenu and GetMenuOpen");
    }
    // No entry anywhere rests on a program's name and prologue alone: a hook or a call needs the structural check (versions work, 17 Nov).
    for (const auto r : runtimes) {
        bool named = false;
        for (const auto& e : AddressTable(r)) named = named || e.evidence == Evidence::NamedOnly;
        Check(!named, std::string(RuntimeName(r)) + ": no entry on name evidence only");
    }
    // An entry that is mapped has bytes or a call target to check, and an unmapped one has neither (the gate reads both).
    for (const auto r : runtimes) {
        bool consistent = true;
        for (const auto& e : AddressTable(r))
            consistent = consistent && ((e.evidence == Evidence::Unmapped) == (e.rva == 0)) && (e.rva == 0 || e.IsCallSite() || e.length > 0);
        Check(consistent, std::string(RuntimeName(r)) + ": mapped entries carry their proof");
    }

    // Verification against memory laid out like the game: base + rva holds the bytes / the call.
    const auto* wait = FindAddress(Runtime::OG_1_10_163, Addr::WaitForThreads);
    const auto* site = FindAddress(Runtime::OG_1_10_163, Addr::SafePointCall);
    auto* buffer = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 0x20000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    const auto base = reinterpret_cast<std::uintptr_t>(buffer) - wait->rva;  // wait->rva lands at buffer
    std::memcpy(buffer, wait->bytes.data(), wait->length);
    Check(VerifyAddress(base, *wait).ok, "function bytes verified");
    buffer[3] ^= 0xFF;
    const auto bad = VerifyAddress(base, *wait);
    Check(!bad.ok && bad.problem.find("+0x3") != std::string::npos, "a changed byte is reported with its offset");
    buffer[3] ^= 0xFF;
    // A call site 0x100 bytes into the buffer that calls base + target.
    AddressEntry call = *site;
    call.rva = wait->rva + 0x100;
    const auto at = base + call.rva;
    const auto rel = static_cast<std::int32_t>(static_cast<std::int64_t>(base + call.target) - static_cast<std::int64_t>(at + 5));
    buffer[0x100] = 0xE8;
    std::memcpy(buffer + 0x101, &rel, 4);
    Check(VerifyAddress(base, call).ok, "call site verified");
    const auto other = rel + 0x40;
    std::memcpy(buffer + 0x101, &other, 4);
    Check(!VerifyAddress(base, call).ok, "a redirected call site is reported");
    buffer[0x100] = 0x90;
    Check(!VerifyAddress(base, call).ok, "a non-call is reported");
    const AddressEntry unmapped{Addr::CellAddReference, 0, 0, 0, {}, Evidence::Unmapped};
    Check(!VerifyAddress(base, unmapped).ok, "unmapped entries never verify");
    VirtualFree(buffer, 0, MEM_RELEASE);
}

// The scaled-collision rows (ScaledEngine.cpp): mapped as a whole, and holding the struct facts the plugin's constants assume.
void TestScaledRows() {
    const auto has = [](const AddressEntry& e, std::string_view hex, std::optional<std::size_t> at = std::nullopt) {
        std::vector<std::uint8_t> want;
        for (std::size_t i = 0; i + 1 < hex.size(); i += 3) want.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
        if (want.size() > e.length) return false;
        for (std::size_t i = 0; i + want.size() <= e.length; ++i)
            if ((!at || i == *at) && std::equal(want.begin(), want.end(), e.bytes.begin() + static_cast<std::ptrdiff_t>(i))) return true;
        return false;
    };
    const auto target = [](Runtime r, Addr a, std::size_t dispAt, std::size_t length) {
        const auto* e = FindAddress(r, a);
        const auto t = e ? RipTarget(*e, dispAt, length) : std::nullopt;
        return t ? static_cast<std::int64_t>(*t) : -1;
    };
    constexpr std::array runtimes{Runtime::OG_1_10_163, Runtime::NG_1_10_984, Runtime::AE_1_11_191, Runtime::AE_1_11_221, Runtime::AE_1_11_240,
                                  Runtime::VR_1_2_72};
    for (const auto r : runtimes) {
        const auto name = std::string(RuntimeName(r));
        // all of the path or none of it (a half-mapped path would only log its first gap)
        std::size_t mapped = 0;
        for (const auto a : ScaledCollisionRows()) {
            const auto* e = FindAddress(r, a);
            mapped += e && e->rva && e->evidence != Evidence::Unmapped ? 1 : 0;
        }
        Check(mapped == 0 || mapped == ScaledCollisionRows().size(), name + ": the scaled-collision rows are mapped as a whole");
        if (!ScaledCollisionMapped(r)) continue;
        const auto row = [&](Addr a) -> const AddressEntry& { return *FindAddress(r, a); };
        Check(has(row(Addr::ScaledReaderSite), "48 8b be 98 03 00 00", 0) && has(row(Addr::ScaledReaderSite), "ff 50 28") &&
                  has(row(Addr::ScaledReaderSite), "48 01 47 08"),
              name + ": bhkStream reads through NiStream+0x398, vtable +0x28, and advances the stream's +8");
        Check(has(row(Addr::ScaledWriterSite), "48 8b 9f a0 03 00 00", 0) && has(row(Addr::ScaledWriterSite), "ff 50 30"),
              name + ": bhkStream writes through NiStream+0x3A0, vtable +0x30");
        Check(has(row(Addr::ScaledSaveBinary), "48 8b 59 10"), name + ": SaveBinary saves the system data at +0x10");
        Check(has(row(Addr::ScaledScaleReadSite), "f3 0f 10 43 68", 0), name + ": CopyMembers reads the cloning scale at +0x68");
        Check(has(row(Addr::CloningMapDtor), "48 8b 59 20") && has(row(Addr::CloningSetDtor), "48 8b 59 20"),
              name + ": the table destructors free the entries at the table's +0x20");
        Check(has(row(Addr::CloningMapSite), "48 8d 05", 0) && has(row(Addr::CloningSetSite), "48 8d 05", 0) && has(row(Addr::CloningCopyTypeSite), "8b 05", 0) &&
                  has(row(Addr::CloningAppendSite), "0f b6 05", 0) && has(row(Addr::ScaledLayoutSite), "8b 05", 0) &&
                  row(Addr::ScaledStaticClass).length == 8 && has(row(Addr::ScaledStaticClass), "48 8d 05", 0) && row(Addr::ScaledStaticClass).bytes[7] == 0xC3,
              name + ": each site starts with the instruction its operand is decoded from");
        const auto map = target(r, Addr::CloningMapSite, 3, 7), set = target(r, Addr::CloningSetSite, 3, 7);
        Check(map > 0 && set > 0 && (map - set == 4 || set - map == 4), name + ": the two terminators are the adjacent statics NiObject::Clone() names");
    }
    // OG decodes to the globals of the PDB names (and the layout global ScaledEngine checked before the table rows).
    const auto og = Runtime::OG_1_10_163;
    Check(target(og, Addr::CloningMapSite, 3, 7) == 0x36D8CA8 && target(og, Addr::CloningSetSite, 3, 7) == 0x36D8CAC &&
              target(og, Addr::CloningCopyTypeSite, 2, 6) == 0x5C08EA0 && target(og, Addr::CloningAppendSite, 3, 7) == 0x38488FC &&
              target(og, Addr::ScaledLayoutSite, 2, 6) == 0x65442C0,
          "OG: the cloning sites and the layout site decode to QTerminatorAddr's statics, ms_eCopyType, the append character and CurrentLayout");
    for (const auto r : runtimes) Check(ScaledCollisionMapped(r), std::string(RuntimeName(r)) + ": scaled collision is mapped");
    // AE 1.11.191, .221 and .240 share their code: the same bytes outside the RIP-relative operands, so the same row lengths.
    bool sameRows = true;
    for (const auto a : ScaledCollisionRows())
        sameRows = sameRows && FindAddress(Runtime::AE_1_11_191, a)->length == FindAddress(Runtime::AE_1_11_240, a)->length &&
                   FindAddress(Runtime::AE_1_11_221, a)->length == FindAddress(Runtime::AE_1_11_240, a)->length;
    Check(sameRows, "the scaled-collision rows have the same lengths in every AE build");
    // RipTarget: only a mapped, long enough function-type row.
    Check(!RipTarget(*FindAddress(og, Addr::SafePointCall), 1, 5) && !RipTarget(AddressEntry{Addr::CloningMapSite, 0, 0, 0, {}, Evidence::Unmapped}, 3, 7) &&
              !RipTarget(*FindAddress(og, Addr::ScaledStaticClass), 3, 9),
          "RipTarget refuses call sites, unmapped rows and rows shorter than the instruction");
}

// ---- settings --------------------------------------------------------------------------------------------------------

void TestSettings() {
    const auto shipped = ShippedIni();
    const auto onDisk = ReadWholeFile(fs::path(Wide(FOBJ4_SHIPPED_INI)));
    Check(onDisk.has_value(), "shipped INI exists");
    Check(onDisk && *onDisk == shipped, "code defaults == shipped INI (regenerate with --write-ini)");
    const auto round = ParseSettings(shipped);
    Check(round.warnings.empty(), "shipped INI parses without warnings");
    Check(Describe(round.settings) == Describe(Settings{}), "shipped INI round trip gives the code defaults");

    const auto bad = ParseSettings("[General]\nbEnabled=maybe\niLogLevel=7\n[Frame]\nfFrameBudgetMs=abc\niSettleFrames=3 ; three\n");
    Check(bad.settings.enabled, "bad bEnabled keeps the default (on), never everything off");
    Check(bad.settings.logLevel == 1 && bad.settings.frameBudgetMs == 2.0, "bad values fall back to their defaults");
    Check(bad.settings.settleFrames == 3, "a good value next to bad ones still counts (comment stripped)");
    Check(bad.warnings.size() == 3, "one warning per bad value");

    Check(!ParseSettings("[General]\nbEnabled=0\n").settings.enabled, "bEnabled=0 read");
    Check(!ParseSettings("[general]\nBENABLED = false\n").settings.enabled, "keys and sections are case-insensitive");
    const auto misplaced = ParseSettings("[Frame]\nbEnabled=0\n");
    Check(!misplaced.settings.enabled && misplaced.warnings.size() == 1, "a key in the wrong section is read with one note");
    const auto dup = ParseSettings("[Frame]\niSettleFrames=2\niSettleFrames=5\n");
    Check(dup.settings.settleFrames == 5 && dup.warnings.size() == 1, "a repeated key: the last wins, one note");
    Check(ParseSettings("[X]\nfoo=1\n").warnings.size() == 1, "unknown keys are reported");
    const auto utf16 = ParseSettings(std::string("\xFF\xFE[\0G\0", 6));
    Check(utf16.settings.enabled && utf16.warnings.size() == 1, "UTF-16 INI: defaults and one warning");
    const auto bom = ParseSettings("\xEF\xBB\xBF[Cache]\nsCacheFolder=\"C:\\Games\\Cache; x\"\n");
    Check(bom.settings.cacheFolder == "C:\\Games\\Cache; x" && bom.warnings.empty(), "UTF-8 BOM, quoted text with ';' kept");
    Check(ParseSettings("[Frame]\nfFrameBudgetMs=0.05\n").settings.frameBudgetMs == 2.0, "out of range -> default");
    Check(ParseSettings("[Frame]\nfFrameBudgetMs=nan\n").settings.frameBudgetMs == 2.0, "nan -> default");
    Check(ParseSettings("garbage without equals\n[unclosed\n").settings.enabled, "garbage never throws");
    Check(!Settings{}.labDriver && ParseSettings("[Lab]\nbLabDriver=1\n").settings.labDriver, "the lab driver is off unless [Lab] bLabDriver=1");

    const auto dir = Scratch(L"ini");
    const auto path = dir / L"FasterObjectsFO4 ini é.ini";
    AtomicWriteFile(path, std::string_view("[General]\r\nbEnabled=0\r\n"));
    const auto loaded = LoadSettings(path);
    Check(loaded.fileFound && !loaded.settings.enabled, "INI read through a non-ANSI path");
    const auto missing = LoadSettings(dir / L"none.ini");
    Check(!missing.fileFound && missing.warnings.empty() && missing.settings.enabled, "a missing INI gives the defaults silently");
    // An INI that is there and is not read must say so: the defaults (bEnabled=1) would otherwise come without a word.
    AtomicWriteFile(dir / L"empty.ini", std::string_view(""));
    const auto empty = LoadSettings(dir / L"empty.ini");
    Check(empty.fileFound && empty.warnings.empty() && empty.settings.enabled, "an empty INI gives the defaults, and that is no warning");
    const auto big = dir / L"big.ini";
    AtomicWriteFile(big, std::string_view("[General]\r\nbEnabled=0\r\n" + std::string(1u << 20, ';')));
    const auto tooLarge = LoadSettings(big);
    Check(tooLarge.fileFound && tooLarge.settings.enabled && tooLarge.warnings.size() == 1 && tooLarge.warnings[0].find("too large") != std::string::npos,
          "an INI of 1 MiB or more: the defaults, with a warning that says why");
    // A read that fails: another handle holds the file's first byte under an exclusive lock.
    HANDLE holder = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    OVERLAPPED range{};
    const bool held = holder != INVALID_HANDLE_VALUE && LockFileEx(holder, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range);
    Check(held, "test INI locked");
    if (held) {
        const auto unread = LoadSettings(path);
        Check(unread.fileFound && unread.settings.enabled && unread.warnings.size() == 1 && unread.warnings[0].find("cannot read") != std::string::npos,
              "an INI that cannot be read: the defaults, with a warning that says why");
        UnlockFileEx(holder, 0, 1, 0, &range);
    }
    if (holder != INVALID_HANDLE_VALUE) CloseHandle(holder);
    Check(!LoadSettings(path).settings.enabled && LoadSettings(path).warnings.empty(), "and reads as before once the lock is gone");
}

// ---- [Cache] iCacheLocation, the menus' file (MCM and the F4SE Menu Framework page) ---------------------------------------------

void TestCacheLocationSettings() {
    Check(Settings{}.cacheLocation == 0, "the cache is beside the game by default");
    Check(ParseSettings("[Cache]\niCacheLocation=1\n").settings.cacheLocation == 1, "iCacheLocation=1 read");
    const auto bad = ParseSettings("[Cache]\niCacheLocation=3\n");
    Check(bad.settings.cacheLocation == 0 && bad.warnings.size() == 1 && bad.present.empty(), "iCacheLocation out of range: the default, one warning, not read");
    const auto legacy = ParseSettings("[Cache]\nsCacheFolder=D:\\Old Cache\n");
    Check(legacy.settings.cacheLocation == 2 && legacy.warnings.empty(), "a folder in sCacheFolder without iCacheLocation means 2 (INIs from before 1.0.0)");
    Check(ParseSettings("[Cache]\niCacheLocation=0\nsCacheFolder=D:\\Old Cache\n").settings.cacheLocation == 0, "an iCacheLocation line wins over the folder");
    Check(ParseSettings("[Cache]\nsCacheFolder=D:\\Old Cache\niCacheLocation=1\n").settings.cacheLocation == 1, "in either order");
    Check(ParseSettings("[Cache]\nsCacheFolder=\n").settings.cacheLocation == 0, "an empty folder keeps the default");
    Check(ParseSettings("[Cache]\nsCacheFolder=D:\\x\niCacheLocation=9\n").settings.cacheLocation == 2, "an invalid iCacheLocation counts as none");
    const auto present = ParseSettings("[General]\niLogLevel=2\nbEnabled=maybe\n[X]\nfoo=1\n[Frame]\niSettleFrames=2\niSettleFrames=bad\n");
    Check(present.present.size() == 1 && present.present[0] == "iLogLevel", "present: only keys read and valid (a later bad line takes an earlier good one back)");
}

void TestMenuSettings() {
    Check(MenuKeys().size() == 6 && MenuSettingsPath(L"C:\\Games\\Fallout 4\\Data") == fs::path(L"C:\\Games\\Fallout 4\\Data\\MCM\\Settings\\RuntimeBaker.ini"),
          "the menus' keys and file");
    const auto defs = SettingDefs();
    for (const auto key : MenuKeys())
        Check(std::any_of(defs.begin(), defs.end(), [&](const SettingDef& def) { return def.key == key; }), "menu key is a setting: " + std::string(key));

    // The overlay: menu keys win, other keys stay RuntimeBaker.ini's.
    Settings s;
    s.cacheLocation = 1;
    const auto menu = ParseSettings("[Cache]\niCacheLocation=2\nsCacheFolder=E:\\RB Cache\n[Pipeline]\nbPipeline=0\n[General]\nbEnabled=0\n[Features]\nbSettlements=0\n");
    const auto overlay = ApplyMenuSettings(s, menu);
    Check(s.cacheLocation == 2 && s.cacheFolder == "E:\\RB Cache" && !s.pipeline && !s.settlements && s.enabled, "menu keys override RuntimeBaker.ini, bEnabled is not one");
    Check(overlay.applied.size() == 4 && overlay.ignored.size() == 1 && overlay.ignored[0] == "bEnabled", "the overlay says what it took and what it left");
    Settings none;
    Check(ApplyMenuSettings(none, ParseSettings("")).applied.empty() && Describe(none) == Describe(Settings{}), "no menus' file: nothing changes");
    // A folder typed in a menu without picking Custom folder: the location stays what RuntimeBaker.ini (or its legacy folder) made it.
    Settings fresh;
    ApplyMenuSettings(fresh, ParseSettings("[Cache]\nsCacheFolder=E:\\New\n"));
    Check(fresh.cacheLocation == 0 && fresh.cacheFolder == "E:\\New", "a menu folder alone leaves the location");
    auto old = ParseSettings("[Cache]\nsCacheFolder=D:\\Old\n").settings;
    ApplyMenuSettings(old, ParseSettings("[Cache]\nsCacheFolder=E:\\New\n"));
    Check(old.cacheLocation == 2 && old.cacheFolder == "E:\\New", "a legacy folder's location 2 stays, with the menu's folder");
    Settings invalid;
    ApplyMenuSettings(invalid, ParseSettings("[Cache]\niCacheLocation=7\n"));
    Check(invalid.cacheLocation == 0, "an invalid menu value is not applied");

    // One key set in INI text, everything else as it was.
    Check(SetIniValue("", "Cache", "iCacheLocation", "1") == "[Cache]\r\niCacheLocation=1\r\n", "ini edit: a new file");
    Check(SetIniValue("[Cache]\r\niCacheLocation=0\r\nsCacheFolder=\r\n", "cache", "iCacheLocation", "2") == "[Cache]\r\niCacheLocation=2\r\nsCacheFolder=\r\n",
          "ini edit: replaced in place, the section matched case-insensitively");
    Check(SetIniValue("[cache]\r\nICACHELOCATION = 0\r\n", "Cache", "iCacheLocation", "1") == "[cache]\r\niCacheLocation=1\r\n", "ini edit: the key matched case-insensitively");
    Check(SetIniValue("[Cache]\r\nsCacheFolder=\r\n\r\n[General]\r\nbNotify=0\r\n", "Cache", "iCacheLocation", "1") ==
              "[Cache]\r\nsCacheFolder=\r\niCacheLocation=1\r\n\r\n[General]\r\nbNotify=0\r\n",
          "ini edit: a new key at the end of its section, before the blank line");
    Check(SetIniValue("[General]\nbNotify=0", "General", "bNotify", "1") == "[General]\nbNotify=1", "ini edit: LF lines, a last line without a break");
    Check(SetIniValue("[General]\nbNotify=0", "Cache", "iCacheLocation", "2") == "[General]\nbNotify=0\n\n[Cache]\niCacheLocation=2\n", "ini edit: a new section, the file's line breaks");
    Check(SetIniValue("[Cache]\r\nsCacheFolder=X", "Cache", "iCacheLocation", "1") == "[Cache]\r\nsCacheFolder=X\r\niCacheLocation=1\r\n", "ini edit: the last section without a final break");
    Check(SetIniValue("; c\r\n[Cache]\r\n; iCacheLocation=1\r\n", "Cache", "iCacheLocation", "2") == "; c\r\n[Cache]\r\n; iCacheLocation=1\r\niCacheLocation=2\r\n",
          "ini edit: comments stay and are never taken for the key");
    Check(SetIniValue("[A]\r\nk=1\r\n[B]\r\nk=2\r\n", "B", "k", "3") == "[A]\r\nk=1\r\n[B]\r\nk=3\r\n", "ini edit: the same key in another section is left alone");

    // The file, as the page writes it: MCM's lines kept, folders created, UTF-8 throughout.
    const auto dir = Scratch(L"menu file");
    const auto file = dir / L"Data" / L"MCM" / L"Settings" / L"RuntimeBaker.ini";
    const MenuValue first[] = {{"bPipeline", "0"}};
    Check(!SaveMenuSettings(file, first) && ReadAll(file) == "[Pipeline]\r\nbPipeline=0\r\n", "menus' file: created with its folders");
    AtomicWriteFile(file, std::string_view("[Pipeline]\r\nbPipeline=0\r\n; a note\r\n"));
    const MenuValue cache[] = {{"iCacheLocation", "2"}, {"sCacheFolder", "D:\\\xC3\x9Cn\xC3\xAF Cache"}};
    Check(!SaveMenuSettings(file, cache), "menus' file: saved");
    Check(ReadAll(file) == "[Pipeline]\r\nbPipeline=0\r\n; a note\r\n\r\n[Cache]\r\niCacheLocation=2\r\nsCacheFolder=D:\\\xC3\x9Cn\xC3\xAF Cache\r\n",
          "menus' file: what was there stays, the new keys under their own section");
    const auto reread = LoadSettings(file);
    Check(reread.warnings.empty() && reread.settings.cacheLocation == 2 && reread.settings.cacheFolder == "D:\\\xC3\x9Cn\xC3\xAF Cache" && !reread.settings.pipeline,
          "menus' file: read back as written");
    const MenuValue notMenu[] = {{"bEnabled", "0"}};
    Check(SaveMenuSettings(file, notMenu) == std::make_error_code(std::errc::invalid_argument), "menus' file: only the menus' keys");
    const MenuValue broken[] = {{"sCacheFolder", "E:\\a\r\nbEnabled=0"}};
    Check(!SaveMenuSettings(file, broken) && LoadSettings(file).settings.cacheFolder == "E:\\abEnabled=0", "menus' file: a value stays on its line");
    AtomicWriteFile(file, std::string_view("\xEF\xBB\xBF[Features]\r\nbSettlements=0\r\n"));
    const MenuValue settlements[] = {{"bSettlements", "1"}};
    Check(!SaveMenuSettings(file, settlements) && ReadAll(file) == "[Features]\r\nbSettlements=1\r\n", "menus' file: a UTF-8 mark is dropped (Windows' INI reader would take it for text)");
    AtomicWriteFile(file, std::string_view("\xFF\xFE[\0G\0", 6));
    Check(SaveMenuSettings(file, settlements).value() != 0 && ReadAll(file) == std::string("\xFF\xFE[\0G\0", 6), "menus' file: UTF-16 is left alone");

    // The shipped MCM menu: its keys are the menus' keys, each in its own section with a control of its kind, its defaults the code's.
    const fs::path mcm(Wide(FOBJ4_MCM_CONFIG));
    const auto defaults = ReadWholeFile(mcm / L"settings.ini");
    Check(defaults.has_value(), "MCM settings.ini shipped");
    const auto parsed = ParseSettings(defaults.value_or(""));
    auto keys = parsed.present;
    std::vector<std::string_view> menuKeys(MenuKeys().begin(), MenuKeys().end());
    std::sort(keys.begin(), keys.end());
    std::sort(menuKeys.begin(), menuKeys.end());
    Check(parsed.warnings.empty() && keys == menuKeys, "MCM settings.ini: exactly the menus' keys, each in its section");
    Check(Describe(parsed.settings) == Describe(Settings{}), "MCM settings.ini: the code's defaults");
    try {
        const auto config = bake::Json::Parse(ReadWholeFile(mcm / L"config.json").value_or(""));
        Check(config.StringOr("modName", "") == Utf8(MenuSettingsPath(L"D").stem()) && mcm.filename() == L"RuntimeBaker",
              "MCM config.json: modName, its folder and the menus' file name agree");
        std::vector<std::string_view> ids;
        for (const auto& control : config.At("content").AsArray()) {
            const auto id = control.StringOr("id", "");
            if (id.empty()) continue;
            const auto colon = id.find(':');
            const auto key = id.substr(0, colon);
            const auto* def = [&]() -> const SettingDef* {
                for (const auto& d : SettingDefs())
                    if (d.key == key) return &d;
                return nullptr;
            }();
            Check(def && colon != std::string::npos && id.substr(colon + 1) == def->section, "MCM control " + id + ": a setting in its own section");
            if (!def) continue;
            ids.push_back(def->key);
            const auto type = control.StringOr("type", "");
            const auto source = control.At("valueOptions").StringOr("sourceType", "");
            const bool fits = def->kind == SettingDef::Kind::Bool     ? type == "switcher" && source == "ModSettingBool"
                              : def->kind == SettingDef::Kind::Int    ? type == "dropdown" && source == "ModSettingInt" &&
                                                                         control.At("valueOptions").At("options").AsArray().size() == static_cast<std::size_t>(def->maximum + 1)
                              : def->kind == SettingDef::Kind::String ? type == "textinput" && source == "ModSettingString"
                                                                      : false;
            Check(fits, "MCM control " + id + ": a control and value source of its kind");
            Check(control.StringOr("help", "").find("restart") != std::string::npos, "MCM control " + id + ": its help says when it applies");
        }
        std::sort(ids.begin(), ids.end());
        Check(ids == menuKeys, "MCM config.json: exactly the menus' keys");
    } catch (const std::exception& error) {
        Check(false, std::string("MCM config.json reads: ") + error.what());
    }
}

void TestCacheLocation() {
    // The plan alone (no file touched).
    const fs::path data = L"C:\\Games\\Fallout 4\\Data", local = L"C:\\Users\\Player\\AppData\\Local";
    const fs::path beside = L"C:\\Games\\Fallout 4\\Runtime Baker Cache";
    auto plan = PlanCacheRoot(0, L"", false, data, local);
    Check(!plan.error && plan.candidates.size() == 2 && plan.candidates[0] == beside && plan.candidates[1] == local / L"RuntimeBaker" && plan.note.empty(),
          "cache plan 0: Runtime Baker Cache beside the game, then local app data");
    Check(!IsUnder(beside, data), "cache plan 0: beside the game is outside Data");
    plan = PlanCacheRoot(0, L"D:\\Ignored", true, L"D:\\Fallout 4 VR\\Data\\", local);
    Check(plan.candidates.size() == 2 && plan.candidates[0] == fs::path(L"D:\\Fallout 4 VR\\Runtime Baker Cache") && plan.candidates[1] == local / L"RuntimeBakerVR",
          "cache plan 0 for VR: beside Fallout4VR.exe, then RuntimeBakerVR; sCacheFolder ignored; a trailing separator on Data");
    plan = PlanCacheRoot(1, L"D:\\Ignored", false, data, local);
    Check(!plan.error && plan.candidates.size() == 1 && plan.candidates[0] == local / L"RuntimeBaker", "cache plan 1: local app data only");
    Check(PlanCacheRoot(1, L"", false, data, {}).error.value() != 0, "cache plan 1 without local app data: no cache");
    plan = PlanCacheRoot(2, L"E:\\RB Cache", false, data, local);
    Check(!plan.error && plan.candidates.size() == 1 && plan.candidates[0] == fs::path(L"E:\\RB Cache"), "cache plan 2: the folder only");
    Check(PlanCacheRoot(2, L"relative\\cache", false, data, local).error == std::make_error_code(std::errc::invalid_argument), "cache plan 2: a relative folder is refused");
    Check(PlanCacheRoot(2, L"c:\\games\\FALLOUT 4\\data\\cache", false, data, local).error == std::make_error_code(std::errc::permission_denied),
          "cache plan 2: a folder inside Data is refused");
    plan = PlanCacheRoot(2, L"", false, data, local);
    Check(!plan.error && plan.candidates.size() == 2 && plan.candidates[0] == beside && !plan.note.empty(), "cache plan 2 without a folder: beside the game, with a note");
    plan = PlanCacheRoot(0, L"", false, {}, local);
    Check(!plan.error && plan.candidates.size() == 1 && plan.candidates[0] == local / L"RuntimeBaker", "cache plan 0 without a game folder: local app data");
    Check(PlanCacheRoot(0, L"", false, {}, {}).error.value() != 0, "cache plan 0 with no folder known: no cache");
    plan = PlanCacheRoot(7, L"", false, data, local);
    Check(plan.candidates.size() == 2 && plan.candidates[0] == beside, "cache plan: an unknown location is read as beside the game");

    // On disk, with a game folder of the test's own (the self test's GameDataFolder would put the folder beside the test program).
    const auto dir = Scratch(L"cache location");
    const auto game = dir / L"G\xE4me";
    const auto found = ResolveCacheRoot(0, L"", false, game / L"Data");
    Check(!found.error && found.path == game / L"Runtime Baker Cache" && fs::is_directory(found.path) && found.note.empty(),
          "cache 0: Runtime Baker Cache created beside the game's Data");
    const auto unnamed = ResolveCacheRoot(2, L"", false, game / L"Data");
    Check(!unnamed.error && unnamed.path == found.path && !unnamed.note.empty(), "cache 2 without a folder: beside the game, and the note says so");
    // A file holds the folder's name: local app data, and the note says why.
    const auto blocked = dir / L"Blocked";
    fs::create_directories(blocked / L"Data");
    AtomicWriteFile(blocked / L"Runtime Baker Cache", std::string_view("not a folder"));
    const auto fallback = ResolveCacheRoot(0, L"", false, blocked / L"Data");
    Check(!fallback.error && Lower(fallback.path.filename().native()) == L"runtimebaker" && fallback.note.find("Runtime Baker Cache") != std::string::npos,
          "cache 0 that cannot be created beside the game: local app data, with the reason (" + fallback.note + ")");
    // The session keeps the folder its choice found first: free again, the same choice still gives local app data.
    std::error_code e;
    fs::remove(blocked / L"Runtime Baker Cache", e);
    Check(ResolveCacheRoot(0, L"", false, blocked / L"Data").path == fallback.path, "cache: a choice keeps its first folder for the session");
    Check(ResolveCacheRoot(1, L"", false, game / L"Data").path == fallback.path, "cache 1: local app data whatever the game folder");
}

// ---- paths, files, cache ---------------------------------------------------------------------------------------------

void TestPaths() {
    const std::wstring wide = L"Ünïcødé 日本 Ωmega 😀";
    Check(Wide(Utf8(std::wstring_view(wide))) == wide, "UTF-8 round trip (incl. a non-BMP character)");
    Check(Utf8(fs::path(L"a\\é")) == "a\\\xC3\xA9", "path to UTF-8");
    Check(IsUnder(L"C:\\Games\\Fallout 4\\Data\\Meshes\\x.nif", L"c:\\games\\fallout 4\\data"), "IsUnder is case-insensitive");
    Check(!IsUnder(L"C:\\Games\\Fallout 4\\DataX\\x.nif", L"C:\\Games\\Fallout 4\\Data"), "IsUnder compares whole components");
    Check(!F4seLogFolder(L"Fallout4").empty(), "F4SE log folder resolves");
    const auto dir = Scratch(L"cache root");
    const auto root = ResolveCacheRoot(2, (dir / L"Çache").native());
    Check(!root.error && fs::is_directory(root.path), "cache root override in a non-ANSI folder");
    Check(ResolveCacheRoot(2, L"relative\\path").error.value() != 0, "relative cache folder refused");
    const auto data = GameDataFolder() / L"FasterObjectsCache";
    Check(ResolveCacheRoot(2, data.native()).error.value() != 0, "cache folder under Data refused");
    const auto def = ResolveCacheRoot(1, L"");
    Check(!def.error && Lower(def.path.filename().native()) == L"runtimebaker", "iCacheLocation=1 is %LOCALAPPDATA%\\RuntimeBaker");
}

void TestAtomicWrite() {
    const auto dir = Scratch(L"atomic");
    const auto target = dir / L"manifest ü.json";
    Check(!AtomicWriteFile(target, std::string_view("first")), "atomic write");
    Check(ReadAll(target) == "first", "content written");
    Check(!AtomicWriteFile(target, std::string_view("second, longer")), "atomic replace");
    Check(ReadAll(target) == "second, longer", "content replaced");
    Check(CountFiles(dir) == 1, "no temp file left next to it");
    Check(AtomicWriteFile(GameDataFolder() / L"x.txt", std::string_view("no")).value() != 0, "writes under Data are refused");
    Check(!fs::exists(GameDataFolder() / L"x.txt"), "nothing written under Data");
    // The rename refused while someone holds the target (a scanner, a reader): tried again a few times. Refused throughout: the error, the old content, no temp file.
    HANDLE holder = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(holder != INVALID_HANDLE_VALUE, "target held open by a reader");
    if (holder != INVALID_HANDLE_VALUE) {
        Check(AtomicWriteFile(target, std::string_view("refused")).value() != 0, "a rename that stays refused reports its error");
        Check(ReadAll(target) == "second, longer" && CountFiles(dir) == 1, "and leaves the old content and no temp file");
        std::thread release([holder] {
            Sleep(30);
            CloseHandle(holder);
        });
        Check(!AtomicWriteFile(target, std::string_view("third")), "a rename refused for a moment succeeds on a later try");
        release.join();
        Check(ReadAll(target) == "third" && CountFiles(dir) == 1, "content replaced after the retry, no temp file left");
    }
}

void TestContentStore() {
    const auto dir = Scratch(L"content");
    ContentStore store(dir);
    const auto a = store.Write(B("mesh bytes A"), ".nif");
    Check(!a.error && fs::exists(a.path) && IsContentName(a.name), "content-addressed write");
    Check(ReadAll(a.path) == "mesh bytes A", "content-addressed bytes");
    const auto again = store.Write(B("mesh bytes A"), ".nif");
    Check(again.reused && again.name == a.name, "same content -> same name, reused");
    const auto b = store.Write(B("mesh bytes B"), ".nif");
    Check(b.name != a.name, "other content -> other name (a name is never reused for other content)");
    ContentStore later(dir);  // the next session finds the identical file and keeps it
    const auto next = later.Write(B("mesh bytes A"), ".nif");
    Check(next.reused && !next.error, "identical file from an earlier session reused after a byte check");
    store.Refuse(b.name, "block not in whitelist");
    Check(store.IsRefused(b.name) && store.RefusalReason(b.name) == "block not in whitelist", "refusal remembered");
    Check(store.Write(B("mesh bytes B"), ".nif").error.value() != 0, "a refused file is never written again this session");
    Check(!IsContentName("index.json") && !IsContentName("0123456789abcdef0123456789abcdeg-1.nif"), "foreign names are not ours");
}

void TestCacheKeys() {
    const auto build = [](bool reversed) {
        CacheKeyBuilder k("cell-rebuild");
        std::vector<std::function<void()>> rows{
            [&] { k.Form("cell", "Fallout4.esm", 0x0001F3A2); },
            [&] { k.Form("ref", "MyMod.esp", 0x05000801); },  // top byte (load order) dropped
            [&] { k.Plugin("Fallout4.esm", 330000000, 0xABCDEF); },
            [&] { k.Source("Data\\Meshes\\Architecture\\Wall01.NIF", 12345, "ABCDEF0123"); },
            [&] { k.Placement("ref:05000801", 1024.004, -2048.0, -0.001, 0, 0.5, 3.14159, 1.0); },
            [&] { k.Value("chunkSize", 2048); },
        };
        if (reversed) std::reverse(rows.begin(), rows.end());
        for (auto& r : rows) r();
        return k;
    };
    const auto a = build(false), b = build(true);
    Check(a.Key() == b.Key(), "cache key independent of insertion order");
    Check(a.Text().find(std::format("baker={}", kBakerVersion)) != std::string::npos, "baker version is part of the key");
    Check(a.Text().find("F|ref|myplugin") == std::string::npos && a.Text().find("F|ref|mymod.esp|000801") != std::string::npos,
          "forms keyed by plugin + local id, never the load-order id");
    Check(a.Text().find("S|meshes/architecture/wall01.nif|12345|abcdef0123") != std::string::npos, "source paths normalized");
    Check(a.Text().find("|1024.00,-2048.00,0.00|") != std::string::npos, "placement text stable (-0.00 -> 0.00)");
    // Stability across runs and builds: a golden key. Changing it means every player's cache rebakes: bump kBakerVersion
    // or kCacheKeyFormat on purpose and update this value.
    Check(a.Key() == "41b8e4faf5f90533036a3be6c3ccb2e175cf6df6cc6e03a549210a9049c1d036", std::format("cache key golden value (got {})", a.Key()));
    CacheKeyBuilder other("cell-rebuild");
    other.Form("cell", "Fallout4.esm", 0x0001F3A3);
    Check(other.Key() != a.Key(), "different inputs -> different key");
    Check(CacheKeyBuilder::NormalizePath(".\\DATA//Meshes\\x.nif") == "meshes/x.nif", "NormalizePath");
}

void TestVerifyAndSweep() {
    const auto dir = Scratch(L"sweep");
    ContentStore store(dir);
    std::vector<CachedFile> cell;
    std::unordered_set<std::string> keep;
    for (int i = 0; i < 5; ++i) {
        const auto text = std::format("chunk {}", i);
        const auto w = store.Write(B(text), ".nif");
        if (i < 2) {
            keep.insert(w.name);
            cell.push_back({w.name, text.size(), Crc32(B(text))});
        }
    }
    AtomicWriteFile(dir / L"index.json", std::string_view("{}"));                    // not ours by name: never swept
    AtomicWriteFile(dir / L"x.nif.99999-1.tmp", std::string_view("crashed session"));  // a dead session's temp file
    Check(VerifyCellFiles(dir, cell) == CacheCheck::Ok, "cell files verify (size + CRC)");
    auto broken = cell;
    broken[1].crc32 ^= 1;
    std::string bad;
    Check(VerifyCellFiles(dir, broken, &bad) == CacheCheck::CrcMismatch && bad == cell[1].name, "a CRC mismatch makes the cell rebake");
    broken = cell;
    broken[0].size += 1;
    Check(VerifyCellFiles(dir, broken) == CacheCheck::SizeMismatch, "a size mismatch makes the cell rebake");
    broken = cell;
    broken.push_back({"0123456789abcdef0123456789abcdef-9.nif", 9, 0});
    Check(VerifyCellFiles(dir, broken) == CacheCheck::Missing, "a partial cache makes the cell rebake");

    const auto sweep = SweepOrphans(dir, keep);
    Check(!sweep.error && sweep.before == 5 && sweep.removed == 3 && sweep.after == 2 && sweep.countOk, "orphan sweep + file-count check");
    Check(sweep.tempRemoved == 1, "a dead session's temp file is swept");
    Check(fs::exists(dir / L"index.json"), "files we did not name are never deleted");
    const auto again = SweepOrphans(dir, keep);
    Check(again.removed == 0 && again.after == 2 && again.countOk, "second sweep: file count flat");
    // Re-merge: the same chunks written again produce no new files.
    for (int i = 0; i < 2; ++i) store.Write(B(std::format("chunk {}", i)), ".nif");
    Check(CountFiles(dir) == 3, "re-merge leaves the file count flat");
}

// ---- log --------------------------------------------------------------------------------------------------------------

void TestLog() {
    const auto dir = Scratch(L"log");
    Logger::Options options;
    options.flushInterval = std::chrono::milliseconds(200);
    options.countersInterval = std::chrono::seconds(1);
    {
        Logger first;
        first.Info("before open");
        Check(first.Open(dir, L"FasterObjectsFO4", "HEADER one", options), "log opens in a non-ANSI folder");
        first.Info("session one");
        first.Close();
    }
    Logger log;
    Check(log.Open(dir, L"FasterObjectsFO4", "HEADER two", options), "log reopens");
    const auto previous = ReadAll(dir / L"FasterObjectsFO4.1.log");
    Check(previous.starts_with("HEADER one\r\n") && previous.find("before open") != std::string::npos &&
              previous.find("session one") != std::string::npos,
          "previous session kept as .1.log, header first, early lines after it");
    log.SetCountersProvider([] { return std::string("frames=42"); });
    log.Warn("a warning");
    Check(ReadAll(dir / L"FasterObjectsFO4.log").find("a warning") != std::string::npos, "warnings flush at once");
    log.Info("an info line");
    std::this_thread::sleep_for(std::chrono::milliseconds(1400));
    const auto current = ReadAll(dir / L"FasterObjectsFO4.log");
    Check(current.starts_with("HEADER two\r\n"), "first line is the header");
    Check(current.find("an info line") != std::string::npos, "periodic flush");
    Check(current.find("[Counters] frames=42") != std::string::npos, "counters line every N seconds");
    Check(log.First("refused.water", 0x1234) && !log.First("refused.water", 0x1234) && log.First("refused.water", 0x1235),
          "each reason once per cell");
    Check(log.Suppressed("refused.water") == 1 && log.SuppressedSummary() == "refused.water=1", "repeats counted");
    log.ResetRateLimits();
    Check(log.First("refused.water", 0x1234), "rate limits reset at load start");
    log.Close();
}

// OG's F4SE calls the plugin's Query and Load inside its own DllMain, under the Windows loader lock: a thread created there cannot start before the lock is let go, so
// waiting for one never returns. The plugin's two early ways out (bEnabled=0, a refused game version) open the log without a flush thread, write and close it; the
// same is done here with the loader lock held (ntdll's own call for it), and the lines must be in the file. A watchdog ends the test if that ever hangs.
void TestLogUnderLoaderLock() {
    using LockFn = LONG(NTAPI*)(ULONG flags, ULONG* disposition, ULONG_PTR* cookie);
    using UnlockFn = LONG(NTAPI*)(ULONG flags, ULONG_PTR cookie);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto lockLoader = ntdll ? reinterpret_cast<LockFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrLockLoaderLock"))) : nullptr;
    const auto unlockLoader = ntdll ? reinterpret_cast<UnlockFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrUnlockLoaderLock"))) : nullptr;
    const auto dir = Scratch(L"log loader lock");
    Logger::Options options;
    options.flushThread = false;
    std::atomic<int> stage{0};  // 1: the watchdog runs, 2: done
    std::thread watchdog([&stage] {
        stage.store(1);
        for (int i = 0; i < 2000 && stage.load() != 2; ++i) Sleep(10);
        if (stage.load() != 2) {
            std::printf("FAIL: a log without a flush thread hangs under the loader lock\n");
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 1);
        }
    });
    while (stage.load() == 0) Sleep(1);  // running before the lock is taken: under it no thread starts
    Logger quiet;
    ULONG_PTR cookie = 0;
    const bool locked = lockLoader && unlockLoader && lockLoader(0, nullptr, &cookie) >= 0;
    const bool opened = quiet.Open(dir, L"FasterObjectsFO4", "HEADER locked", options);
    quiet.Info("bEnabled=0: nothing installed this session");
    quiet.Warn("not supported; nothing installed");
    quiet.Close();
    if (locked) unlockLoader(0, cookie);
    stage.store(2);
    watchdog.join();
    if (!locked) std::printf("NOTE: the loader lock could not be taken; the log without a flush thread was tested without it\n");
    const auto text = ReadAll(dir / L"FasterObjectsFO4.log");
    Check(opened && text.starts_with("HEADER locked\r\n") && text.find("nothing installed this session") != std::string::npos && text.find("not supported") != std::string::npos,
          "a log without a flush thread: opened, written and closed under the loader lock, every line in the file");
}

// ---- counters, snapshot -----------------------------------------------------------------------------------------------

void TestCounters() {
    Counters c;
    c.Add(Counter::CellsRebuilt, 3);
    c.Refuse(Refusal::ExcludedWater);
    Check(c.Get(Counter::CellsRebuilt) == 3 && c.GetByName("cells.rebuilt") == 3u, "counter by name");
    Check(c.GetByName("refused.water") == 1u && !c.GetByName("no.such"), "refusal by name, unknown name");
    c.SetFeatureEnabled(Feature::RebuildMissing, true);
    c.SetFeatureActivity(Feature::RebuildMissing, {Counter::KeysInjected});
    c.SetFeatureEnabled(Feature::RepairWiped, true);
    c.SetFeatureActivity(Feature::RepairWiped, {Counter::CellsRepaired});
    c.Add(Counter::KeysInjected);
    const auto idle = c.IdleEnabledFeatures();
    Check(idle.size() == 1 && idle[0] == "repairWiped", "an enabled feature that did nothing is reported");
    const auto text = c.SnapshotText("plugin=test");
    Check(text.starts_with("plugin=test\n") && text.find("cells.rebuilt=3\n") != std::string::npos &&
              text.find("idleEnabledFeatures=repairWiped\n") != std::string::npos,
          "snapshot text");
    Check(c.Line().find("cells.rebuilt=3") != std::string::npos && c.Line().find("cells.repaired") == std::string::npos,
          "counters line lists non-zero values");

    const auto dir = Scratch(L"snapshot");
    SnapshotPublisher publisher;
    Check(publisher.Open(GetCurrentProcessId(), dir / L"counters.txt"), "snapshot mapping opens");
    publisher.Publish(text);
    const auto shared = ReadSnapshot(GetCurrentProcessId());
    Check(shared && *shared == text, "snapshot readable from shared memory");
    Check(ReadAll(dir / L"counters.txt") == text, "snapshot file written");
    publisher.Close();
    Check(!ReadSnapshot(GetCurrentProcessId()), "mapping gone after close");
}

// ---- work queue, threads, events, load phases -------------------------------------------------------------------------

std::atomic<int> g_ran{0};
void Spin(double ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double, std::milli>(ms);
    while (std::chrono::steady_clock::now() < end) {
    }
}

void TestWorkQueue() {
    main_thread::Bind(GetCurrentThreadId());
    WorkQueue q;
    for (int i = 0; i < 10; ++i) {
        const double ms = 0.6;
        q.Push("spin", [ms]() noexcept {
            Spin(ms);
            g_ran.fetch_add(1);
        });
    }
    const auto first = q.Drain(2.0);
    Check(first.run >= 3 && first.run <= 5 && first.overBudget && first.deferred == 10 - first.run, "per-frame budget respected");
    int frames = 1;
    while (q.Pending() && frames < 20) q.Drain(2.0), ++frames;
    Check(g_ran.load() == 10 && frames >= 3, "deferred work runs on later frames");
    const auto worst = q.TakeWorst();
    Check(worst.frameMs >= 1.5 && worst.item && std::string(worst.item) == "spin", "worst frame and its longest item recorded");
    q.Push("slow", []() noexcept { Spin(3.0); });
    q.Push("next", []() noexcept {});
    const auto one = q.Drain(0.5);
    Check(one.run == 1 && q.Pending() == 1, "at least one item per frame, even over budget");
    q.Clear();
    Check(q.Pending() == 0, "load start clears queued work");

    Check(AssertSceneThread("test main"), "scene change on the main thread allowed");
    const auto before = Stats().Get(Counter::ThreadViolations);
    bool offThread = true;
    std::thread([&] { offThread = AssertSceneThread("test worker"); }).join();
    Check(!offThread && Stats().Get(Counter::ThreadViolations) == before + 1, "scene change off the main thread refused and counted");
}

void TestEvents() {
    EventQueue events;
    events.capacity = 100;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&events, t] {
            for (int i = 0; i < 20; ++i) events.Push(EventKind::CellPostAttach, static_cast<std::uint32_t>(t * 100 + i), 0);
        });
    for (auto& t : threads) t.join();
    auto taken = events.Take();
    Check(taken.size() == 80 && !events.TakeOverflow(), "events from several threads queued");
    for (int i = 0; i < 120; ++i) events.Push(EventKind::WorkshopPlaced, 1, 2);
    Check(events.Take().size() == 100 && events.Dropped() == 20 && events.TakeOverflow(), "overflow drops, counts and flags a rescan");
}

void TestLoadState() {
    LoadState s;
    s.OnDataReady();
    Check(s.Current() == LoadState::Phase::NoGame, "data ready -> no game");
    const auto g0 = s.Generation();
    Check(s.OnLoadStart() && s.Current() == LoadState::Phase::Loading && s.Generation() == g0 + 1, "load start: reset + new generation");
    Check(!s.OnFrame(1) && !s.InjectionAllowed(), "nothing opens while loading");
    s.OnLoadEnd(true);
    Check(!s.InjectionAllowed(), "not open right after the load");
    Check(s.OnFrame(2) == false && s.OnFrame(2) == true && s.InjectionAllowed(), "open after the settle frames ran");
    s.OnLoadStart();
    s.OnLoadEnd(false);
    Check(s.Current() == LoadState::Phase::NoGame && !s.OnFrame(1), "a failed load opens nothing");
    s.OnCellAttached();
    Check(s.Current() == LoadState::Phase::Settling && s.OnFrame(1), "coc from the main menu opens after a frame");
    s.OnNewGame();
    Check(s.Current() == LoadState::Phase::Settling, "new game settles first");
}

// ---- hooks ---------------------------------------------------------------------------------------------------------------

std::string g_trace;
__declspec(noinline) int Callee(int x) {
    g_trace += "engine;";
    return x * 3 + 1;
}
__declspec(noinline) int Caller(int x) {
    volatile int y = x;
    const int r = Callee(y);
    return r + 1000;
}
using IntFn = int (*)(int);
IntFn g_calleeOriginalForeign = nullptr, g_calleeOriginalOurs = nullptr;
int ForeignCallReplacement(int x) {
    g_trace += "foreign;";
    return g_calleeOriginalForeign(x) + 10;
}
int OurCallReplacement(int x) {
    g_trace += "ours;";
    return g_calleeOriginalOurs(x) + 100;
}

__declspec(noinline) int EntryTarget(int x) {
    g_trace += "entry;";
    volatile int acc = 0;
    for (int i = 0; i < x; ++i) acc = acc + i;
    return acc + 7;
}
IntFn g_entryOriginalForeign = nullptr, g_entryOriginalOurs = nullptr;
int ForeignEntry(int x) {
    g_trace += "foreignEntry;";
    return g_entryOriginalForeign(x) * 2;
}
int OurEntry(int x) {
    g_trace += "ourEntry;";
    return g_entryOriginalOurs(x) + 1;
}
__declspec(noinline) int UntouchedTarget(int x) {
    volatile int v = x * 5;
    return v - 3;
}

std::uintptr_t FindCall(const void* function, const void* target) {
    const auto* code = static_cast<const std::uint8_t*>(function);
    for (int i = 0; i < 96; ++i) {
        if (code[i] != 0xE8) continue;
        std::int32_t rel{};
        std::memcpy(&rel, code + i + 1, 4);
        if (reinterpret_cast<std::uintptr_t>(code + i + 5) + rel == reinterpret_cast<std::uintptr_t>(target))
            return reinterpret_cast<std::uintptr_t>(code + i);
    }
    return 0;
}

// The guarded copy answers only for a read that faults. Any other exception goes on to the caller's handler: here a guard page's, caught and told apart.
// 1: copied, 0: the copy said no, 2: the guard page's exception came through. No C++ objects in this frame (C2712).
int GuardedCopyOutcome(std::uintptr_t address) noexcept {
    std::uint32_t value = 0;
    __try {
        return CopyIfReadable(&value, address, sizeof value) ? 1 : 0;
    } __except (GetExceptionCode() == EXCEPTION_GUARD_PAGE ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 2;
    }
}

void TestHooks() {
    volatile IntFn caller = &Caller;
    const auto site = FindCall(reinterpret_cast<const void*>(&Caller), reinterpret_cast<const void*>(&Callee));
    Check(site != 0, "test call site found");
    if (!site) return;
    g_trace.clear();
    Check(caller(2) == 1007 && g_trace == "engine;", "unhooked call");

    const auto foreign = HookCallSite(site, reinterpret_cast<std::uintptr_t>(&Callee), reinterpret_cast<const void*>(&ForeignCallReplacement), true);
    Check(foreign.status == HookResult::Status::Installed, "call-site hook installed over the engine target");
    g_calleeOriginalForeign = reinterpret_cast<IntFn>(foreign.original);
    const auto refusedNoChain = HookCallSite(site, reinterpret_cast<std::uintptr_t>(&Callee), reinterpret_cast<const void*>(&OurCallReplacement), false);
    Check(!refusedNoChain, "a redirected call is refused when chaining is off");
    const auto ours = HookCallSite(site, reinterpret_cast<std::uintptr_t>(&Callee), reinterpret_cast<const void*>(&OurCallReplacement), true);
    Check(ours.status == HookResult::Status::Chained && !ours.owner.empty(), "call-site hook chained onto the previous hook, owner named");
    g_calleeOriginalOurs = reinterpret_cast<IntFn>(ours.original);
    g_trace.clear();
    Check(caller(2) == 1117 && g_trace == "ours;foreign;engine;", "chain order ours -> previous -> engine, return values forwarded");
    const auto twice = HookCallSite(site, reinterpret_cast<std::uintptr_t>(&Callee), reinterpret_cast<const void*>(&OurCallReplacement), true);
    Check(!twice, "the same replacement is not installed twice");
    Check(!HookCallSite(reinterpret_cast<std::uintptr_t>(&UntouchedTarget), 0, reinterpret_cast<const void*>(&OurCallReplacement), true),
          "a place without a call is refused");

    // Entry hooks: the verified prologue -> Detours; another hook's jump there -> chained.
    std::array<std::uint8_t, 8> prologue{};
    std::memcpy(prologue.data(), reinterpret_cast<const void*>(&EntryTarget), prologue.size());
    volatile IntFn entry = &EntryTarget;
    const auto first = HookEntry(reinterpret_cast<std::uintptr_t>(&EntryTarget), prologue, reinterpret_cast<const void*>(&ForeignEntry), true);
    Check(first.status == HookResult::Status::Installed, "entry hook on the verified prologue");
    g_entryOriginalForeign = reinterpret_cast<IntFn>(first.original);
    const auto second = HookEntry(reinterpret_cast<std::uintptr_t>(&EntryTarget), prologue, reinterpret_cast<const void*>(&OurEntry), true);
    Check(second.status == HookResult::Status::Chained, "entry hook chained onto another hook's jump");
    g_entryOriginalOurs = reinterpret_cast<IntFn>(second.original);
    g_trace.clear();
    Check(entry(4) == ((0 + 1 + 2 + 3 + 7) * 2) + 1 && g_trace == "ourEntry;foreignEntry;entry;", "entry chain order and return values");
    std::array<std::uint8_t, 8> wrong{};
    std::memcpy(wrong.data(), reinterpret_cast<const void*>(&UntouchedTarget), wrong.size());
    wrong[0] ^= 0x01;
    const auto refused = HookEntry(reinterpret_cast<std::uintptr_t>(&UntouchedTarget), wrong, reinterpret_cast<const void*>(&OurEntry), true);
    Check(!refused && refused.detail.find("differs") != std::string::npos, "unknown bytes at an entry are refused");
    Check(FollowJumps(reinterpret_cast<std::uintptr_t>(&EntryTarget)) != reinterpret_cast<std::uintptr_t>(&EntryTarget), "jumps followed");
    Check(ModuleOf(reinterpret_cast<std::uintptr_t>(&Callee)).ends_with(".exe"), "owner module of code");

    // The guarded copy: readable memory is copied; memory that cannot be read says so, and nothing faults. One committed page with a reserved one behind it.
    const float source[3] = {1.5f, -2.f, 3.25f};
    float copy[3]{};
    Check(CopyIfReadable(copy, reinterpret_cast<std::uintptr_t>(&source[0]), sizeof source) && std::memcmp(copy, source, sizeof source) == 0, "a guarded copy of readable memory");
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const std::size_t page = info.dwPageSize;
    auto* block = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 2 * page, MEM_RESERVE, PAGE_NOACCESS));
    const bool committed = block && VirtualAlloc(block, page, MEM_COMMIT, PAGE_READWRITE) == block;
    Check(committed, "test pages for the guarded copy");
    if (committed) {
        const auto at = reinterpret_cast<std::uintptr_t>(block);
        std::memcpy(block + page - sizeof source, source, sizeof source);
        float last[3]{};
        Check(CopyIfReadable(last, at + page - sizeof source, sizeof source) && std::memcmp(last, source, sizeof source) == 0, "a guarded copy up to the end of a page");
        Check(!IsReadable(at + page, sizeof copy) && !CopyIfReadable(copy, at + page, sizeof copy), "a guarded copy of memory that is not committed fails");
        Check(!CopyIfReadable(copy, at + page - 4, sizeof copy), "a guarded copy that runs into such memory fails");
    }
    if (block) VirtualFree(block, 0, MEM_RELEASE);
    Check(!CopyIfReadable(copy, 8, sizeof copy), "a guarded copy from a null structure's field fails");
    // Not every exception is a failed read: a guard page raises its own, once, and the copy must let it through.
    auto* guarded = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD));
    Check(guarded != nullptr, "test guard page");
    if (guarded) {
        Check(GuardedCopyOutcome(reinterpret_cast<std::uintptr_t>(guarded)) == 2, "a guard page's exception is not swallowed by the guarded copy");
        Check(GuardedCopyOutcome(reinterpret_cast<std::uintptr_t>(guarded)) == 1, "and the page reads as any other afterwards");
        VirtualFree(guarded, 0, MEM_RELEASE);
    }
}

// ---- flags, cells, exclusions, others --------------------------------------------------------------------------------

struct FakeNode {
    std::uint32_t flags;
    FakeNode* parent;
};
NodeAccess FakeAccess() {
    return {[](std::uintptr_t n) noexcept { return reinterpret_cast<FakeNode*>(n)->flags; },
            [](std::uintptr_t n, std::uint32_t f) noexcept { reinterpret_cast<FakeNode*>(n)->flags = f; },
            [](std::uintptr_t n) noexcept { return reinterpret_cast<std::uintptr_t>(reinterpret_cast<FakeNode*>(n)->parent); }};
}

void TestFlags() {
    constexpr std::uint32_t kCulled = 0x1;
    FakeNode root{0, nullptr}, chunk{0, &root}, source{0x10, &root}, other{0, &root};
    FlagRegistry flags(FakeAccess());
    const auto n = [](FakeNode& f) { return reinterpret_cast<std::uintptr_t>(&f); };
    Check(flags.Set(n(source), kCulled, true, 7, kCulled) == FlagRegistry::SetResult::Set && source.flags == 0x11, "flag set and recorded");
    Check(flags.Set(n(source), kCulled, true, 7, kCulled) == FlagRegistry::SetResult::AlreadyOurs, "second set is a no-op");
    Check(flags.Set(n(other), kCulled, true, 8, kCulled) == FlagRegistry::SetResult::Set, "second cell");
    other.flags = 0;  // another plugin unhid it after us
    Check(flags.UndoCell(7) == 1 && source.flags == 0x10, "undo restores our own flag only");
    Check(flags.UndoCell(8) == 0 && other.flags == 0, "a flag another plugin changed since is left alone");
    root.flags = kCulled;  // another plugin hides the whole subtree (Tailor, LooksMenu, photo mode, workshop highlight)
    Check(flags.Set(n(chunk), kCulled, true, 9, kCulled) == FlagRegistry::SetResult::Held && chunk.flags == 0, "held under another's hidden ancestor");
    root.flags = 0;
    Check(flags.Set(n(chunk), kCulled, true, 9, kCulled) == FlagRegistry::SetResult::Set, "set once the other plugin shows it again");
    flags.ForgetAll();
    Check(flags.Size() == 0 && chunk.flags == kCulled, "load start forgets records without touching nodes");
    bool refused = false;
    std::thread([&] { refused = flags.Set(n(chunk), kCulled, false, 9, 0) == FlagRegistry::SetResult::Refused; }).join();
    Check(refused, "flag changes off the main thread are refused");

    // The engine's scene-graph-change bit (NiAVObject::SetAppCulled, OG 0x141BA3D30): a change marks the node and its ancestors up to
    // the first already marked, so the fade node above rebuilds its geometry array and every pass sees the hidden mesh as hidden.
    {
        constexpr std::uint32_t kChanged = 0x20000000;
        auto access = FakeAccess();
        access.changedBit = kChanged;
        FlagRegistry marked(access);
        FakeNode world{0, nullptr}, cellNode{kChanged, &world}, fade{0, &cellNode}, mid{0, &fade}, mesh{0, &mid}, hiddenInFile{kCulled, &mid};
        Check(marked.Set(n(mesh), kCulled, true, 3, kCulled) == FlagRegistry::SetResult::Set && mesh.flags == (kCulled | kChanged),
              "a hidden mesh carries the change bit");
        Check(mid.flags == kChanged && fade.flags == kChanged, "and so does every node above it, the fade node included");
        Check(world.flags == 0, "the walk stops at the first ancestor already marked, as the engine's");
        fade.flags = mid.flags = 0;  // the engine rebuilt the array and cleared the bits
        mesh.flags = kCulled;
        Check(marked.Set(n(mesh), kCulled, true, 3, kCulled) == FlagRegistry::SetResult::AlreadyOurs && fade.flags == 0 && mesh.flags == kCulled,
              "nothing changes, nothing is marked");
        Check(marked.Set(n(hiddenInFile), kCulled, true, 3, kCulled) == FlagRegistry::SetResult::Set && hiddenInFile.flags == kCulled &&
                  fade.flags == 0,
              "a mesh the file already hides is recorded but not marked: its bits do not change");
        Check(marked.UndoNode(n(mesh), kCulled) && mesh.flags == kChanged && mid.flags == kChanged && fade.flags == kChanged,
              "showing it again marks the change too");
        mid.flags = fade.flags = 0;
        Check(marked.UndoCell(3) == 1 && hiddenInFile.flags == kCulled && fade.flags == 0, "undoing bits that never changed marks nothing");
        FlagRegistry plain(FakeAccess());
        FakeNode top{0, nullptr}, leaf{0, &top};
        Check(plain.Set(n(leaf), kCulled, true, 4, kCulled) == FlagRegistry::SetResult::Set && leaf.flags == kCulled && top.flags == 0,
              "without a change bit only the flag is written");
    }

    CellOwners owners;
    Check(owners.Claim(5), "a free cell is ours");
    owners.ClaimForOther(6, "F4FS");
    Check(!owners.Claim(6) && owners.OwnerOf(6) == "F4FS", "one owner per cell");
    owners.SetGlobalOwner("Runtime Combiner (BROC)");
    Check(!owners.Claim(5), "a global owner holds every cell");
}

void TestExclusions() {
    const ExclusionPolicy policy;
    MergeCandidate wall;
    Check(CanMerge(wall, policy) && CanCull(wall, policy), "a plain static merges");
    auto water = wall;
    water.water = true;
    Check(!CanMerge(water, policy) && !CanCull(water, policy) && CanMerge(water, policy).reason == Refusal::ExcludedWater,
          "water is never merged or culled (lesson 24)");
    auto sky = wall;
    sky.kind = ObjectKind::Sky;
    auto cloud = wall;
    cloud.cloud = true;
    auto lod = wall;
    lod.lod = true;
    auto distant = wall;
    distant.distance = policy.farDistance + 1;
    for (const auto* c : {&sky, &cloud, &lod, &distant})
        Check(!CanMerge(*c, policy) && !CanCull(*c, policy), "sky, clouds, LOD and far objects are never merged or culled (lesson 23)");
    auto glass = wall;
    glass.needsSorting = true;
    auto fx = wall;
    fx.effectShader = true;
    Check(!CanMerge(glass, policy) && !CanMerge(fx, policy) && CanMerge(fx, policy).reason == Refusal::ExcludedSortedEffect,
          "sorted and effect-shader shapes are not merged");
    auto torch = wall;
    torch.hasLight = true;
    torch.particles = true;
    auto skinned = wall;
    skinned.skinned = true;
    Check(!CanMerge(torch, policy) && !CanMerge(skinned, policy), "odd meshes (lights, particles, skinned) refused");
    auto door = wall;
    door.kind = ObjectKind::Door;
    door.ownsCollision = true;
    Check(!CanMerge(door, policy) && !CanHide(door) && CanHide(wall), "non-STAT collision owners are never hidden");
    auto a = wall, b = wall;
    a.room = 1;
    b.room = 2;
    Check(CanMergeTogether(a, b, policy).reason == Refusal::CrossRoom, "never merge across rooms (lesson 21)");
    b.room = 1;
    a.portal = 3;
    Check(CanMergeTogether(a, b, policy).reason == Refusal::CrossPortal, "never merge across portals (lesson 21)");
    a.portal = 0;
    a.previsCluster = 4;
    Check(CanMergeTogether(a, b, policy).reason == Refusal::CrossPrevisCluster, "never merge across previs clusters (lesson 21)");
    a.previsCluster = 0;
    a.forwardLit = b.forwardLit = true;
    a.lightSet = 0x11;
    b.lightSet = 0x22;
    Check(CanMergeTogether(a, b, policy).reason == Refusal::LightSetMismatch, "forward-lit shapes need the same light set (lesson 21)");
    b.lightSet = 0x11;
    Check(CanMergeTogether(a, b, policy).allowed, "same room, cluster and light set merge");
    Check(CanMergeTogether(a, water, policy).reason == Refusal::ExcludedWater, "a pair with water is refused");
    const auto before = Stats().Get(Refusal::CrossRoom);
    a.room = 9;
    Record(CanMergeTogether(a, b, policy));
    Check(Stats().Get(Refusal::CrossRoom) == before + 1, "refusals are counted by reason");
}

void TestOthers() {
    std::map<std::wstring, std::string> files;
    const auto read = [&](const fs::path& p) -> std::optional<std::string> {
        const auto it = files.find(Lower(p.filename().native()));
        if (it == files.end()) return std::nullopt;
        return it->second;
    };
    const fs::path f4fs = L"C:\\Games\\Data\\F4SE\\Plugins\\F4FS.dll";
    files[L"f4fs.toml"] = "[OptimizedRendering]\nbEnabled = false\n\n[Precombines]\nbEnabled = false\niGroupTileSize = 512\n";
    auto r = DetectOthers(std::span(&f4fs, 1), read);
    Check(r.found.size() == 1 && !r.precombinesOwnedElsewhere, "F4FS with precombines off owns nothing");
    files[L"f4fs.toml"] = "[Precombines]\nbEnabled = true # on\n";
    r = DetectOthers(std::span(&f4fs, 1), read);
    Check(r.precombinesOwnedElsewhere && r.precombineOwner == "F4FS", "F4FS [Precombines] bEnabled = true owns precombines");
    files[L"f4fs.toml"] = "[OptimizedRendering]\nbEnabled = true\n[Precombines]\nbEnabled = false\n";
    r = DetectOthers(std::span(&f4fs, 1), read);
    Check(r.precombinesOwnedElsewhere && r.found[0].ownsVisibility, "F4FS [OptimizedRendering] bEnabled = true owns precombines");
    files[L"f4fs.toml"] = "[Precombines]\nbEnabled = maybe\n";
    Check(DetectOthers(std::span(&f4fs, 1), read).precombinesOwnedElsewhere, "an unreadable switch counts as on (fail closed)");
    files.erase(L"f4fs.toml");
    Check(DetectOthers(std::span(&f4fs, 1), read).precombinesOwnedElsewhere, "an unreadable F4FS.toml counts as owning");
    const std::vector<fs::path> mods{L"X:\\p\\RuntimeCombiner.dll", L"X:\\p\\CBRO.dll", L"X:\\p\\SomethingElse.dll"};
    files[L"runtimecombiner.ini"] = "[General]\nbEnabled=0\n";
    r = DetectOthers(mods, read);
    Check(r.found.size() == 2 && !r.precombinesOwnedElsewhere && r.found[1].ownsVisibility, "BROC off; CBRO is a culler only");
    files[L"runtimecombiner.ini"] = "[General]\nbEnabled=1\n";
    Check(DetectOthers(mods, read).precombineOwner == "Runtime Combiner (BROC)", "BROC on owns precombines");
    const fs::path pbg = L"X:\\p\\PrecombinesBeGone.dll";
    Check(DetectOthers(std::span(&pbg, 1), read).precombinesOwnedElsewhere, "Precombines Be Gone owns precombines");
    // [SizeCull] yields to F4FS's size culling and to Draw Calls Reducer's grass cull.
    files[L"f4fs.toml"] = "[SizeCulling]\nbEnabled = false\nfGrassPixels = 12.0\n";
    Check(DetectOthers(std::span(&f4fs, 1), read).sizeCuller.empty(), "F4FS with size culling off culls nothing by size");
    files[L"f4fs.toml"] = "[SizeCulling]\nbEnabled = true\n";
    r = DetectOthers(std::span(&f4fs, 1), read);
    Check(r.sizeCuller == "F4FS" && !r.precombinesOwnedElsewhere && !r.found[0].ownsVisibility, "F4FS [SizeCulling] bEnabled = true culls by size and owns nothing else");
    files.erase(L"f4fs.toml");
    Check(DetectOthers(std::span(&f4fs, 1), read).sizeCuller == "F4FS", "an unreadable F4FS.toml counts as culling by size");
    std::map<std::wstring, std::string> byPath;
    const auto readPath = [&](const fs::path& p) -> std::optional<std::string> {
        const auto it = byPath.find(Lower(p.native()));
        if (it == byPath.end()) return std::nullopt;
        return it->second;
    };
    const fs::path dcr = L"X:\\Data\\F4SE\\Plugins\\DrawCallsReducer.dll";
    const std::wstring dcrIni = L"x:\\data\\f4se\\plugins\\drawcallsreducer.ini", dcrMcm = L"x:\\data\\mcm\\settings\\drawcallsreducer.ini";
    Check(DetectOthers(std::span(&dcr, 1), readPath).sizeCuller == "Draw Calls Reducer", "an unreadable DrawCallsReducer.ini counts as culling grass");
    byPath[dcrIni] = "[Features]\nbOcclusionCull=1\nbGrassCull=0\n";
    Check(DetectOthers(std::span(&dcr, 1), readPath).sizeCuller.empty(), "Draw Calls Reducer with bGrassCull=0 culls no grass");
    byPath[dcrIni] = "[Features]\nbOcclusionCull=0\nbGrassCull=1\n";
    Check(DetectOthers(std::span(&dcr, 1), readPath).sizeCuller.empty(), "its grass cull needs its occlusion cull");
    byPath[dcrIni] = "[Features]\nbOcclusionCull=1\n";
    r = DetectOthers(std::span(&dcr, 1), readPath);
    Check(r.sizeCuller == "Draw Calls Reducer" && !r.found[0].ownsVisibility && !r.precombinesOwnedElsewhere, "its grass cull is on unless switched off, and it owns nothing else of ours");
    byPath[dcrIni] = "[Features]\nbGrassCull=0\n";
    byPath[dcrMcm] = "[Features]\nbGrassCull=1\n";
    Check(DetectOthers(std::span(&dcr, 1), readPath).sizeCuller == "Draw Calls Reducer", "its MCM settings switching the grass cull on count too");
    Check(ReadBoolSetting("[A]\nk=1\n[B]\nk=0\n", "b", "K") == false, "setting reader: sections and case");
    Check(!LoadedModules().empty(), "loaded modules listed");
}

void TestFaults() {
    Faults().ResetForTest();
    Check(Faults().Ok(Feature::RebuildMissing), "feature ok by default");
    const bool ran = Guarded("test", Feature::RebuildMissing, [] { throw std::runtime_error("boom"); });
    Check(!ran && !Faults().Ok(Feature::RebuildMissing) && Faults().Reason(Feature::RebuildMissing).find("boom") != std::string::npos,
          "an exception at a callback boundary is caught and turns the feature off");
    Check(Faults().BakingAllowed(), "baking allowed before a fault");
    Faults().BakerFault("first");
    Faults().BakerFault("second");
    Check(!Faults().BakingAllowed(), "baking stops for the session after the first baker fault");
    Faults().ResetForTest();
}

void TestHash() {
    Check(Hex(HashSha256(std::string_view("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256");
    Check(Crc32(B("123456789")) == 0xCBF43926u, "CRC-32");
    const auto dir = Scratch(L"hash");
    AtomicWriteFile(dir / L"f.bin", std::string_view("abc"));
    const auto d = HashFile(dir / L"f.bin");
    Check(d && d->size == 3 && Hex(d->sha256).starts_with("ba7816bf"), "file hash through a non-ANSI path");
}
}  // namespace

// The lab driver's mailbox (LAB ONLY; the bench probe's protocol, census_run.Runner.command): batches, acks, the hand-over rules.
void TestMailbox() {
    using namespace fobj::mailbox;
    const auto parse = [](std::string_view text, std::uint64_t last = 0) { return ParseBatch(text, last); };
    // A batch as the harness writes it: the number, then console lines; comments and empty lines skipped, CRLF taken.
    auto b = parse("7\r\ncoc Vault81\r\n# a note\r\n\r\nset timescale to 0\r\n@status\r\n");
    Check(b && b->valid && b->sequence == 7 && b->lines.size() == 3 && b->lines[0] == "coc Vault81" && b->lines[1] == "set timescale to 0" &&
              b->lines[2] == "@status",
          "mailbox: batch parsed (sequence, lines, comments and CRLF)");
    Check(!parse("7\ncoc Vault81\n", 7) && !parse("3\ncoc Vault81\n", 7), "mailbox: a sequence at or below the last one never runs again");
    Check(!parse("") && !parse("x7\nqqq\n") && !parse("7 8\nqqq\n") && !parse("-1\nqqq\n") && !parse("0\nqqq\n"), "mailbox: no number, no batch");
    Check(parse(" 12 \nfw 0001\n").value_or(Batch{}).sequence == 12, "mailbox: blanks around the number");
    Check(SequenceOf("41\n@status\n") == 41 && SequenceOf("") == 0 && SequenceOf("abc") == 0, "mailbox: the sequence an earlier run left");
    std::string many = "9\n";
    for (int i = 0; i < 65; ++i) many += "tgm\n";
    const auto tooMany = parse(many);
    Check(tooMany && !tooMany->valid && tooMany->lines.empty(), "mailbox: more than 64 lines is an invalid batch (acked, nothing runs)");
    std::string sixtyFour = "9\n";
    for (int i = 0; i < 64; ++i) sixtyFour += "tgm\n";
    Check(parse(sixtyFour).value_or(Batch{}).lines.size() == 64, "mailbox: 64 lines run");
    const auto longLine = parse("10\n" + std::string(2049, 'x') + "\n");
    Check(longLine && !longLine->valid, "mailbox: a line over 2048 bytes is an invalid batch");
    Check(parse("10\n" + std::string(2048, 'x')).value_or(Batch{}).lines.size() == 1, "mailbox: 2048 bytes and no final newline");
    Check(!parse(std::string(300 * 1024, '1')), "mailbox: an oversized file is no batch");
    Check(parse("11\n").value_or(Batch{.valid = false}).valid && parse("11\n")->lines.empty(), "mailbox: an empty batch acks at once");

    Check(Classify("@status") == LineKind::Status && Classify("  @status ") == LineKind::Status, "mailbox: @status");
    Check(Classify("@capture shot.ppm") == LineKind::Directive && Classify("@walk 1") == LineKind::Directive, "mailbox: other directives");
    Check(Classify("coc Vault81") == LineKind::Console && Classify("player.setangle z 90") == LineKind::Console, "mailbox: console lines");
    Check(MovesPlayer("coc GeneralAtomicsFactoryExt") && MovesPlayer("COC Vault81") && MovesPlayer("cow Commonwealth 0 0") &&
              MovesPlayer("centeroncell x") && MovesPlayer("  coc x"),
          "mailbox: coc and cow move the player");
    Check(!MovesPlayer("cocx") && !MovesPlayer("set timescale to 0") && !MovesPlayer("player.moveto 14") && !MovesPlayer("co"),
          "mailbox: other lines do not");

    // The JSON the harness reads: valid, the probe's key names, world_ready as the probe computes it.
    State s;
    s.player = s.player3d = s.cellAttached = true;
    s.cell = 0x2A728;
    s.hasPosition = true;
    s.position[0] = 1.5f, s.position[1] = -2.25f, s.position[2] = 64.0f;
    s.menusRead = true;
    const auto ack = bake::Json::Parse(AckJson(5, 2, 2, "", StateJson(s)));
    const auto& st = ack.At("state");
    Check(ack.At("sequence").AsNumber() == 5 && ack.At("executed").AsNumber() == 2 && ack.At("requested").AsNumber() == 2 &&
              ack.At("error").AsString().empty(),
          "mailbox: ack JSON (sequence, executed, requested, empty error)");
    Check(st.At("world_ready").AsBool() && !st.At("main_menu").AsBool() && !st.At("loading").AsBool() && !st.At("console").AsBool() &&
              st.At("cell_id").AsNumber() == 0x2A728 && st.At("player").AsBool() && st.At("player_3d").AsBool() &&
              st.At("menus_read").AsBool() && st.At("driver").AsString() == "RuntimeBaker",
          "mailbox: state JSON keys and values");
    const auto& pos = st.At("position").AsArray();
    Check(pos.size() == 3 && pos[0].AsNumber() == 1.5 && pos[1].AsNumber() == -2.25 && pos[2].AsNumber() == 64.0, "mailbox: position");
    for (const auto change : {+[](State& x) { x.mainMenu = true; }, +[](State& x) { x.loading = true; }, +[](State& x) { x.cell = 0; },
                              +[](State& x) { x.cellAttached = false; }, +[](State& x) { x.player3d = false; }, +[](State& x) { x.player = false; }}) {
        State t = s;
        change(t);
        Check(!WorldReady(t) && !bake::Json::Parse(StateJson(t)).At("world_ready").AsBool(), "mailbox: world not ready without each part");
    }
    State noPlayer;
    noPlayer.position[0] = std::numeric_limits<float>::quiet_NaN();
    const auto empty = bake::Json::Parse(StateJson(noPlayer));
    Check(empty.At("position").IsNull() && empty.At("angles_radians").IsNull() && empty.At("cell_id").AsNumber() == 0, "mailbox: no player, no position");
    State nan = s;
    nan.position[1] = std::numeric_limits<float>::infinity();
    Check(bake::Json::Parse(StateJson(nan)).At("position").IsNull(), "mailbox: a non-finite position is null, the JSON stays valid");
    const auto failed = bake::Json::Parse(AckJson(6, 1, 3, "Unknown probe directive @walk \"x\"\\\n", StateJson(s)));
    Check(failed.At("executed").AsNumber() == 1 && failed.At("requested").AsNumber() == 3 &&
              failed.At("error").AsString() == "Unknown probe directive @walk \"x\"\\\n",
          "mailbox: an error with quotes, backslashes and a newline survives the JSON");
    const auto loading = bake::Json::Parse(ErrorAckJson(8, kLoadingError));
    Check(loading.At("sequence").AsNumber() == 8 && loading.At("error").AsString() == "loading menu still open after 40 s" && !loading.Get("state"),
          "mailbox: the probe's loading answer, word for word (census_run.wait_world waits on it)");
    const auto ready = bake::Json::Parse(ReadyJson(4242, "VR 1.2.72"));
    Check(ready.At("ok").AsBool() && ready.At("driver").AsString() == "RuntimeBaker" && ready.At("pid").AsNumber() == 4242 &&
              ready.At("runtime").AsString() == "VR 1.2.72",
          "mailbox: ready.json");
    Check(bake::Json::Parse(AckJson(1, 0, 0, "", "")).At("state").IsNull(), "mailbox: an ack without a state");

    // Who answers: the probe's own ready (ok true) or probe-loaded keeps us out; its refusal (ok false) or our own ready does not.
    Check(!OtherDriverAnswers("", ""), "mailbox: no files, nobody answers");
    Check(!OtherDriverAnswers("", R"({"ok":false,"error":"unsupported runtime"})"), "mailbox: the probe's refusal leaves the mailbox to us");
    Check(OtherDriverAnswers(R"({"ok":true,"pid":1})", ""), "mailbox: probe-loaded.json keeps us out");
    Check(OtherDriverAnswers("", R"({"ok":true,"pid":77,"runtime":"1.10.163"})"), "mailbox: the probe's ready keeps us out");
    Check(OtherDriverAnswers("", R"({"ok":true,"driver":"Other"})"), "mailbox: another driver keeps us out");
    Check(!OtherDriverAnswers("", ReadyJson(5, "VR 1.2.72")), "mailbox: our own ready.json is ours");
    Check(!OtherDriverAnswers("{\"ok\":tr", "{\"ok\":"), "mailbox: half-written files say nothing (checked again later)");
    Check(!OtherDriverAnswers(R"({"ok":false})", R"({"ok":"true"})"), "mailbox: only a JSON true counts");

    // A coc: loading until the player stands ready in another cell (or the same one after a gap), 2 s more; 120 s at most.
    MoveWatch move;
    State here = s;
    Check(!move.Update(here, 0), "move: nothing in flight");
    move.Start(here.cell, 1000);
    Check(move.Update(here, 1100), "move: the console has not run it yet (same cell, no gap): still loading");
    State gone = here;
    gone.loading = true;
    Check(move.Update(gone, 1500), "move: loading menu up");
    State there = here;
    there.cell = 0xE12E;
    Check(move.Update(there, 3000) && move.Update(there, 4900), "move: arrived, settling");
    Check(!move.Update(there, 5000) && !move.Active(), "move: done 2 s after arriving");
    move.Start(there.cell, 10000);
    Check(move.Update(there, 10100), "move: coc into the cell the player stands in");
    Check(move.Update(gone, 11000) && move.Update(there, 12000) && !move.Update(there, 14000), "move: same cell after a gap counts");
    move.Start(there.cell, 20000);
    State back = there;
    back.cell = 0x2A728;
    Check(move.Update(back, 21000) && move.Update(gone, 22000) && move.Update(back, 23000), "move: a gap after arriving starts the settle again");
    Check(move.Update(back, 24999) && !move.Update(back, 25000), "move: settled 2 s after the last arrival");
    move.Start(there.cell, 30000);
    Check(move.Update(there, 30000 + 119999) && !move.Update(there, 30000 + 120000), "move: never arrives, ends after 120 s");
}

// The engine's INI settings by name (core/EngineSetting.h), on synthetic image sections: a read-only block with the texts and a vtable
// target, a writable block with Setting objects { vtable, value, name }.
// ---- sCacheFolder variables (ModManagerFolders.h) -------------------------------------------------------------------------
void TestModManagerFolders() {
    using namespace mod_folders;
    const auto special = [](std::wstring_view name) -> Found {
        if (name == L"MO2" || name == L"mo2") return {L"D:\\MO2 Fallout", "the instance"};
        return {{}, "Vortex has not deployed this game"};
    };
    const auto env = [](std::wstring_view name) -> std::wstring { return name == L"LOCALAPPDATA" ? L"C:\\Users\\P\\AppData\\Local" : L""; };
    auto e = Expand(L"%MO2%\\Runtime Baker Cache", special, env);
    Check(e.problem.empty() && e.text == L"D:\\MO2 Fallout\\Runtime Baker Cache" && e.how.size() == 1, "%MO2% expands to the instance's base folder");
    e = Expand(L"%mo2%\\x", special, env);
    Check(e.problem.empty() && e.text == L"D:\\MO2 Fallout\\x", "variable names are not case sensitive");
    e = Expand(L"%LOCALAPPDATA%\\RB", special, env);
    Check(e.problem.empty() && e.text == L"C:\\Users\\P\\AppData\\Local\\RB", "an environment variable expands");
    e = Expand(L"%VORTEX%\\RB", special, env);
    Check(!e.problem.empty() && e.problem.rfind("%VORTEX%", 0) == 0, "an unresolved %VORTEX% is a problem, named");
    e = Expand(L"%NOPE%\\RB", special, env);
    Check(e.problem == "%NOPE%: no such environment variable", "an unknown environment variable is a problem");
    e = Expand(L"D:\\100% Cache", special, env);
    Check(e.problem.empty() && e.text == L"D:\\100% Cache", "a lone % stays as it is");
    e = Expand(L"%%\\x", special, env);
    Check(!e.problem.empty(), "an empty name is a problem");
    Check(VortexStagingPath(R"({"instance":"x","stagingPath":"E:\\Vortex Mods\\fallout4","files":[]})") == L"E:\\Vortex Mods\\fallout4",
          "Vortex manifest: stagingPath with escaped backslashes");
    Check(VortexStagingPath(R"({ "stagingPath" : "C:\\Mods\\caf\u00e9" })") == L"C:\\Mods\\caf\u00e9", "Vortex manifest: spaces and a \\u escape");
    Check(VortexStagingPath(R"({"deploymentMethod":"hardlink"})").empty() && VortexStagingPath("").empty(), "Vortex manifest: none");
    const std::string ini = "[General]\r\ngamePath=@ByteArray(C:\\\\Games\\\\Fallout 4)\r\n[Settings]\r\nbase_directory=D:/MO2 Fallout\r\n";
    Check(Mo2IniPath(ini, "General", "gamePath") == L"C:\\Games\\Fallout 4", "ModOrganizer.ini: @ByteArray path with doubled backslashes");
    Check(Mo2IniPath(ini, "Settings", "base_directory") == L"D:/MO2 Fallout", "ModOrganizer.ini: a plain value");
    Check(Mo2IniPath(ini, "Settings", "missing").empty(), "ModOrganizer.ini: a missing key");
}

void TestEngineSetting() {
    alignas(16) static char ro[256] = {};
    std::memcpy(ro + 16, "bUseCombinedObjects:General", 28);
    std::memcpy(ro + 64, "XbUsePreCulledObjects:Display", 30);  // the name as the tail of a longer text: no object points there
    std::memcpy(ro + 112, "bUsePreCulledObjects:Display", 29);
    alignas(16) static std::uintptr_t rw[16] = {};
    const auto at = [](const void* p) { return reinterpret_cast<std::uintptr_t>(p); };
    rw[0] = at(ro + 200);
    rw[1] = 0;
    rw[2] = at(ro + 16);
    rw[4] = at(ro + 200);
    rw[5] = 1;
    rw[6] = at(ro + 112);
    const ImageSection sections[] = {{at(ro), sizeof ro, false, true}, {at(rw), sizeof rw, true, false}};
    Check(FindSettingValue(sections, "bUseCombinedObjects:General") == at(&rw[1]), "engine setting: found by its name text, the value at +8");
    Check(FindSettingValue(sections, "bUsePreCulledObjects:Display") == at(&rw[5]), "engine setting: a second one, beside a longer text that ends the same");
    Check(FindSettingValue(sections, "bMissing:General") == 0 && FindSettingValue(sections, "") == 0, "engine setting: an unknown name is not found");
    rw[8] = at(rw);
    rw[10] = at(ro + 16);
    Check(FindSettingValue(sections, "bUseCombinedObjects:General") == at(&rw[1]), "engine setting: an object whose vtable is not read-only data is no Setting");
    rw[12] = at(ro + 200);
    rw[14] = at(ro + 16);
    Check(FindSettingValue(sections, "bUseCombinedObjects:General") == 0, "engine setting: two objects naming the text: not found, nothing guessed");
    const ImageSection noReadOnly[] = {{at(rw), sizeof rw, true, false}};
    Check(FindSettingValue(noReadOnly, "bUsePreCulledObjects:Display") == 0, "engine setting: without the read-only data nothing is found");
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--write-ini") {
        const auto error = AtomicWriteFile(fs::path(argv[2]), ShippedIni());
        std::printf("%s\n", error ? error.message().c_str() : "written");
        return error ? 1 : 0;
    }
    TestRuntime();
    TestAddresses();
    TestScaledRows();
    TestSettings();
    TestCacheLocationSettings();
    TestMenuSettings();
    TestModManagerFolders();
    TestPaths();
    TestEngineSetting();
    TestCacheLocation();
    TestAtomicWrite();
    TestContentStore();
    TestCacheKeys();
    TestVerifyAndSweep();
    TestLog();
    TestLogUnderLoaderLock();
    TestCounters();
    TestWorkQueue();
    TestEvents();
    TestLoadState();
    TestHooks();
    TestFlags();
    TestExclusions();
    TestOthers();
    TestFaults();
    TestHash();
    TestMailbox();
    std::error_code e;
    fs::remove_all(fs::temp_directory_path() / L"FObjFO4SelfTest Ünïcødé 日本 Ωmega 😀", e);
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
