// Faster Objects FO4: the worker pipeline outside the game (FasterObjectsFO4Bake.exe). Runs the same scan -> policy -> bake -> previs ->
// cache as the plugin, with the same settings file and cache folder and the same options (pipeline/GameOptions.h), so the next launch of
// the game with this load order finds a finished session and bakes nothing (a curator can also ship the cache folder with a mod list).
// With [Pipeline] iBakeMode=1 the game never bakes and only uses what this tool made. Read only on the game: it reads plugins, archives
// and loose files under Data, plugins.txt and Fallout4.ccc, and writes only under the cache folder.
//
// Started on its own (a double click, or a mod manager's run, which give it a console of its own) or with --menu, it opens its menu
// (OfflineMenu.cpp): how much of the load order still lacks precombines and previs, how long baking the rest takes, and a button to
// bake. Started from a console or a script, or with any other argument, it is the console tool below.
//
// Usage: FasterObjectsFO4Bake [--data <Data folder>] [--game og|ng|ae|vr] [--ini <file>] [--plugins <plugins.txt>] [--ccc <Fallout4.ccc>]
//                             [--cache <folder>] [--threads N] [--survey] [--menu]
//   --data     the game's Data folder (plugins, archives, loose files). Default: Data under the working folder, or the working folder
//              when it is Data, or the Data folder above this program. With a mod manager (MO2: add it as an executable, start in the
//              game's folder) the virtual Data is the game's own path.
//   --game     og (1.10.163), ng (1.10.984), ae (1.11.191/221/240, the executable says which), vr (Fallout 4 VR 1.2.72). Default: the
//              version of Fallout4.exe / Fallout4VR.exe next to Data. It picks plugins.txt's folder (Fallout4 or Fallout4VR), the Creation
//              Club list (none for VR), the cache folder's default name (FasterObjectsFO4 or FasterObjectsFO4VR) and whether the game can
//              use our previs: all part of the session the game looks for.
//   --ini      default <Data>\F4SE\Plugins\FasterObjectsFO4.ini; its [Pipeline] and [Inject] switches choose what is repaired
//   --plugins  default %LOCALAPPDATA%\Fallout4\plugins.txt (Fallout4VR for VR; a mod manager hands its profile's file there)
//   --ccc      default <Data>\..\Fallout4.ccc (none for VR)
//   --cache    default: the plugin's folder, by [Cache] iCacheLocation and sCacheFolder (Data\MCM\Settings\RuntimeBaker.ini's over the
//              INI's): Runtime Baker Cache next to Data (else %LOCALAPPDATA%\RuntimeBaker), %LOCALAPPDATA%\RuntimeBaker, or the folder
//              named there (RuntimeBakerVR under %LOCALAPPDATA% for VR)
//   --threads  tome threads (default: all logical processors but one)
//   --survey   only what a bake would still do (cells and tomes left, the expected time); nothing is baked or written
//   --menu     the menu, also from a console
// The game hands the plugin its own copy of the load order; this tool reads plugins.txt and Fallout4.ccc the way the plugin's fallback
// does. Every cell is baked in one run (the game spreads cells with replaced meshes over launches). Settlement merges need the live
// settlement and stay in the game. Scaled collision shapes need the engine too: this tool keeps a request for each one it lacks, the
// game makes them at its main menu (iScaledCollision=1, also with iBakeMode=1), and this tool's next run bakes them into their cells.
// Exit code 0 when the run finished, 1 when it did not, 2 for a usage error.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "OfflineSetup.h"

#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Runtime.h"
#include "inject/Plan.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using namespace fobj;

namespace fobj::offline {

bool IsData(const fs::path& folder) {
    std::error_code e;
    return fs::exists(folder / L"Fallout4.esm", e);
}

fs::path FindData() {
    std::error_code e;
    const auto cwd = fs::current_path(e);
    if (!e) {
        if (IsData(cwd / L"Data")) return cwd / L"Data";
        if (IsData(cwd)) return cwd;
    }
    std::wstring self(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (n && n < self.size()) {
        self.resize(n);
        for (fs::path up = fs::path(self).parent_path(); !up.empty() && up != up.root_path(); up = up.parent_path()) {
            if (IsData(up)) return up;
            if (IsData(up / L"Data")) return up / L"Data";
        }
    }
    return {};
}

Setup Prepare(const Args& args) {
    Setup out;
    fs::path data = args.data.empty() ? FindData() : args.data;
    if (data.empty()) {
        out.dataMissing = true;
        out.error = "no Data folder found here: pass --data <the game's Data folder>, or start this in the game's folder";
        return out;
    }
    std::error_code e;
    // As the game names it: absolute, no trailing separator (Fallout4.ccc is looked for next to it).
    data = fs::absolute(data, e).lexically_normal();
    if (!data.has_filename()) data = data.parent_path();
    if (!IsData(data)) {
        out.dataMissing = true;
        out.error = std::format("{} holds no Fallout4.esm: not a Fallout 4 Data folder", Utf8(data));
        return out;
    }
    out.data = data;
    pipeline::GameSetup& setup = out.game;
    setup.runtime = pipeline::GameOf(args.game, data);
    if (setup.runtime == Runtime::Unsupported) {
        out.error = "cannot tell the game version from the executable next to Data: pass --game og, ng, ae or vr";
        return out;
    }
    setup.dataRoot = data;
    setup.localAppData = LocalAppDataFolder();
    setup.tomesServable = pipeline::TomesMapped(setup.runtime);
    setup.guardian = fs::exists(data / L"F4SE" / L"Plugins" / L"PrecombineAndPrevisGuardian.dll", e);
    out.ini = args.ini.empty() ? data / L"F4SE" / L"Plugins" / L"RuntimeBaker.ini" : args.ini;

    const auto loaded = LoadSettings(out.ini);
    for (const auto& warning : loaded.warnings) out.notes.push_back(std::format("settings: {}", warning));
    Settings s = loaded.settings;
    if (!loaded.fileFound) out.notes.push_back(std::format("settings: {} not found, the code defaults apply", Utf8(out.ini)));
    // As the plugin reads them: the menus' choices (MCM, the F4SE Menu Framework page) override RuntimeBaker.ini, so the cache folder
    // and the switches are the game's.
    out.menuFile = MenuSettingsPath(data);
    const auto menu = LoadSettings(out.menuFile);
    for (const auto& warning : menu.warnings) out.notes.push_back(std::format("menu settings: {}", warning));
    const auto overlay = ApplyMenuSettings(s, menu);
    for (const auto& value : overlay.applied) out.notes.push_back(std::format("menu settings: {} from {}", value, Utf8(out.menuFile)));
    for (const auto& key : overlay.ignored) out.notes.push_back(std::format("menu settings: {} in {} is not set by a menu (ignored)", key, Utf8(out.menuFile)));
    out.settings = s;
    if (!s.enabled || !s.pipeline) {
        out.nothingToDo = true;
        out.error = std::format("bEnabled=0 or bPipeline=0 in {} or {}: nothing to do", Utf8(out.ini), Utf8(out.menuFile));
        return out;
    }
    auto made = pipeline::OptionsForGame(s, setup);
    if (!made.error.empty()) {
        out.error = std::format("the cache folder cannot be used: {}", made.error);
        return out;
    }
    pipeline::Options& o = made.options;
    if (!args.cache.empty()) {
        const auto root = ResolveCacheRoot(static_cast<int>(CacheLocation::Custom), args.cache.wstring(), IsVR(setup.runtime), data);
        if (root.error) {
            out.error = std::format("the cache folder cannot be used: {}", root.detail);
            return out;
        }
        o.cacheRoot = root.path;
    }
    if (!args.pluginsTxt.empty()) o.pluginsTxt = args.pluginsTxt;
    if (!args.ccc.empty()) o.cccFile = args.ccc;
    // This tool is the bake, whatever iBakeMode says; every cell in one run (a session with cells left for later is no hit in the game);
    // no settlements (they need the live game); all threads, nothing to give way to.
    o.offlineOnly = false;
    o.settlements = false;
    o.replacedMeshesPerLaunch = std::numeric_limits<std::uint32_t>::max();
    o.previsThreads = args.threads > 0 ? args.threads : s.previsMenuThreads;
    o.previsMenuThreads = args.threads > 0 ? args.threads : s.previsMenuThreads;
    o.testKeepWorkerPriority = true;
    out.tileThreads = o.previsMenuThreads > 0 ? o.previsMenuThreads : std::max(1, static_cast<int>(std::thread::hardware_concurrency()) - 1);
    out.options = std::move(o);
    out.ok = true;
    return out;
}

namespace {
fs::path RatesFile(const fs::path& cacheRoot) { return cacheRoot / L"pipeline" / L"offline-rates.txt"; }
}  // namespace

Rates LoadRates(const fs::path& cacheRoot) {
    Rates r;
    std::ifstream in(RatesFile(cacheRoot));
    double perRef = 0, exterior = 0, interior = 0;
    // Kept within sane bounds: a bake cut short or a machine busy with other work must not make the next estimate absurd.
    if (in >> perRef >> exterior >> interior && perRef > 1e-4 && perRef < 0.1 && exterior > 5 && exterior < 5000 && interior > 1 && interior < 2000) {
        r.secondsPerRef = perRef;
        r.exteriorTomeThreadSeconds = exterior;
        r.interiorTomeThreadSeconds = interior;
        r.measured = true;
    }
    return r;
}

void SaveRates(const fs::path& cacheRoot, const Rates& kept, const pipeline::RunReport::Survey& before, const pipeline::RunReport& run, int threads) {
    if (!run.ok || !before.valid) return;
    Rates next = kept;
    // Cells: what the bake phase took for the objects it baked (only when it baked what the survey counted).
    if (run.cellsBaked && run.cellsBaked >= before.cellsToBake && before.refsToBake >= 1000 && run.bakeSeconds > 1)
        next.secondsPerRef = 0.5 * (kept.secondsPerRef + run.bakeSeconds / static_cast<double>(before.refsToBake));
    // Tomes: the previs phase's thread time, shared between exterior and interior tomes in the kept proportion.
    const double weight = before.exteriorTomesToBake * kept.exteriorTomeThreadSeconds + before.interiorTomesToBake * kept.interiorTomeThreadSeconds;
    if (run.tomesBaked >= 4 && weight > 0 && run.previsSeconds > 10) {
        const double scale = run.previsSeconds * std::max(1, threads) / weight;
        next.exteriorTomeThreadSeconds = 0.5 * (kept.exteriorTomeThreadSeconds + kept.exteriorTomeThreadSeconds * scale);
        next.interiorTomeThreadSeconds = 0.5 * (kept.interiorTomeThreadSeconds + kept.interiorTomeThreadSeconds * scale);
    }
    std::error_code e;
    fs::create_directories(RatesFile(cacheRoot).parent_path(), e);
    std::ofstream out(RatesFile(cacheRoot), std::ios::trunc);
    out << std::format("{:.6f} {:.2f} {:.2f}\n", next.secondsPerRef, next.exteriorTomeThreadSeconds, next.interiorTomeThreadSeconds);
}

double CellSeconds(const pipeline::RunReport::Survey& s, const Rates& r) { return static_cast<double>(s.refsToBake) * r.secondsPerRef + s.cellsToBake * 0.05; }

double TomeSeconds(const pipeline::RunReport::Survey& s, const Rates& r, int threads) {
    return (s.exteriorTomesToBake * r.exteriorTomeThreadSeconds + s.interiorTomesToBake * r.interiorTomeThreadSeconds) / std::max(1, threads);
}

}  // namespace fobj::offline

namespace {

// Nothing waits on a main thread here: it is always alive, and it is always the main menu (every thread may bake).
class ConsoleHost final : public pipeline::IHost {
public:
    bool MainThreadAlive() noexcept override { return true; }
    bool AtMainMenu() noexcept override { return true; }
    void Publish(std::shared_ptr<const inject::PlanTable> table) noexcept override {
        if (table) {
            rows_ = table->Plans().size();
            tomes_ = table->VisPlans().size();
        }
    }
    std::size_t rows_{0}, tomes_{0};
};

int Usage() {
    std::fputs("usage: RuntimeBakerOffline [--data <Data folder>] [--game og|ng|ae|vr] [--ini <file>] [--plugins <plugins.txt>] [--ccc <Fallout4.ccc>] "
               "[--cache <folder>] [--threads N] [--survey] [--menu]\n",
               stderr);
    return 2;
}

// A double click or a mod manager's run gives this program a console of its own; a console or a script shares theirs.
bool OwnConsole() {
    DWORD processes[2]{};
    return GetConsoleProcessList(processes, 2) == 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    offline::Args args;
    bool survey = false, menu = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view a = argv[i];
        const bool more = i + 1 < argc;
        if (a == L"--data" && more) args.data = argv[++i];
        else if (a == L"--game" && more) args.game = Utf8(std::wstring_view(argv[++i]));
        else if (a == L"--ini" && more) args.ini = argv[++i];
        else if (a == L"--plugins" && more) args.pluginsTxt = argv[++i];
        else if (a == L"--ccc" && more) args.ccc = argv[++i];
        else if (a == L"--cache" && more) args.cache = argv[++i];
        else if (a == L"--threads" && more) args.threads = static_cast<int>(std::wcstol(argv[++i], nullptr, 10));
        else if (a == L"--survey") survey = true;
        else if (a == L"--menu") menu = true;
        else return Usage();
    }
    if (!args.game.empty() && !pipeline::RuntimeWord(args.game)) {
        std::printf("--game %s: use og, ng, ae or vr\n", args.game.c_str());
        return Usage();
    }
    if (menu || (argc == 1 && OwnConsole())) {
        if (OwnConsole()) {
            ShowWindow(GetConsoleWindow(), SW_HIDE);
            FreeConsole();
        }
        return offline::RunMenu(args);
    }
    auto setup = offline::Prepare(args);
    for (const auto& note : setup.notes) std::printf("%s\n", note.c_str());
    if (!setup.ok) {
        std::printf("%s\n", setup.error.c_str());
        if (setup.nothingToDo) return 0;
        return setup.dataMissing ? Usage() : (setup.data.empty() ? 2 : 1);
    }
    pipeline::Options& o = setup.options;
    const Settings& s = setup.settings;
    o.surveyOnly = survey;

    Logger::Options logOptions;
    logOptions.countersInterval = std::chrono::seconds(0);
    Log().Open(o.cacheRoot, L"RuntimeBakerOffline", "Runtime Baker offline bake", logOptions);
    std::printf("game %s, Data %s\ncache %s\nload order from %s%s\nprevis %s\n", std::string(RuntimeName(setup.game.runtime)).c_str(), Utf8(setup.data).c_str(),
                Utf8(o.cacheRoot).c_str(), Utf8(o.pluginsTxt).c_str(), o.cccFile.empty() ? "" : (" and " + Utf8(o.cccFile)).c_str(),
                o.previs ? "baked" : (s.bakePrevis ? "not baked (this game version cannot use it)" : "off (bBakePrevis=0)"));
    Log().Info("offline {}: game {}, Data {}, plugins {}, previs {}", survey ? "survey" : "bake", RuntimeName(setup.game.runtime), Utf8(setup.data), Utf8(o.pluginsTxt),
               o.previs);

    const auto rates = offline::LoadRates(o.cacheRoot);
    ConsoleHost host;
    pipeline::Pipeline pipeline(host, o);
    pipeline.Start(pipeline::Request{});
    std::string last;
    while (!pipeline.Finished()) {
        const auto text = pipeline::ProgressText(pipeline.CurrentProgress());
        if (text != last) {
            std::fputs(text.c_str(), stdout);
            std::fflush(stdout);
            last = text;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
    const auto& r = pipeline.Report();
    if (survey) {
        const auto& v = r.survey;
        if (!r.ok || !v.valid) {
            std::printf("survey NOT finished%s%s\n", r.error.empty() ? "" : ": ", r.error.c_str());
            Log().Close();
            return 1;
        }
        const double cells = offline::CellSeconds(v, rates), tomes = offline::TomeSeconds(v, rates, setup.tileThreads);
        std::printf("survey: %u plugins; %u of %u cells need their precombines rebuilt, %u of them not baked yet (%llu objects); previs for %u cells in %u "
                    "blocks, %u cells in %u exterior and %u interior tomes not baked yet; expected %.0f s for cells and %.0f s for previs on %d threads (%s rates)\n",
                    v.plugins, v.cellsBroken, v.cellsTotal, v.cellsToBake, static_cast<unsigned long long>(v.refsToBake), v.previsCells, v.tomesWanted, v.previsCellsToBake,
                    v.exteriorTomesToBake, v.interiorTomesToBake, cells, tomes, setup.tileThreads, rates.measured ? "measured" : "default");
        Log().Close();
        return 0;
    }
    std::printf("%s: %u cells baked, %u from the cache, %u kept, %u refused; %u tomes baked, %u from the cache, %u refused; %.1f s\n",
                r.ok ? "finished" : "NOT finished", r.cellsBaked, r.cellsReused, r.cellsKept, r.cellsRefused, r.tomesBaked, r.tomesReused, r.tomesRefused,
                r.totalSeconds);
    if (!r.ok && !r.error.empty()) std::printf("reason: %s\n", r.error.c_str());
    // The scaled cache is the game's (the same cache folder): shapes the game made at its main menu are used here, and the shapes this
    // load order still lacks are left on record for the game to make (iScaledCollision=1).
    if (o.scaled == pipeline::ScaledMode::Produce)
        std::printf("scaled collision: %u shapes from the scaled cache, %u unscaled copies baked; %u shapes still wanted by this load order's cells "
                    "(the game makes them at its main menu, the next run here uses them)\n",
                    r.scaledHits, r.scaledUnscaled, r.scaledWanted);
    else if (r.scaledHits || r.scaledUnscaled)
        std::printf("scaled collision: off (iScaledCollision=0): %u shapes from the scaled cache, %u unscaled copies baked\n", r.scaledHits, r.scaledUnscaled);
    if (r.sessionHit) std::printf("nothing new: the cache already holds this load order\n");
    std::printf("session %s\n", r.sessionKey.c_str());
    Log().Close();
    return r.ok ? 0 : 1;
}
