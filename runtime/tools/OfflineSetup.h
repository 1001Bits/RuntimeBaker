// Runtime Baker: the offline tool's setup, shared by its console run and its menu (OfflineBake.cpp, OfflineMenu.cpp): where the game
// is, its settings as the plugin reads them, the cache folder, and the time a bake of what is left is expected to take.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include "core/Settings.h"
#include "pipeline/GameOptions.h"
#include "pipeline/Pipeline.h"

#include <filesystem>
#include <string>
#include <vector>

namespace fobj::offline {

struct Args {
    std::filesystem::path data, ini, pluginsTxt, ccc, cache;
    std::string game;
    int threads{0};
};

struct Setup {
    bool ok{false};
    bool dataMissing{false};  // no Data folder found or given: the menu asks for one
    bool nothingToDo{false};  // bEnabled=0 or bPipeline=0
    std::string error;
    std::vector<std::string> notes;  // settings warnings and the menu file's overrides, for the console
    std::filesystem::path data, ini, menuFile;
    pipeline::GameSetup game;
    Settings settings;
    pipeline::Options options;  // the bake's: every cell in one run, no settlements, all threads
    int tileThreads{1};          // the previs threads the bake uses
};

bool IsData(const std::filesystem::path& folder);
// The Data folder when none was given: under the working folder, the working folder itself, or above this program.
std::filesystem::path FindData();
Setup Prepare(const Args& args);

// What a bake costs on this computer: a cell's objects bake one cell at a time, a tome's tiles on every previs thread. The defaults
// come from the Sim Settlements 2 lab (29 Nov 2026, 16 threads: 117 cells with 29,817 objects in 159 s; 32 exterior blocks and 49
// interiors in 527 s on 15 threads); a finished bake measures them again and keeps them in the cache folder.
struct Rates {
    double secondsPerRef{0.0053};
    double exteriorTomeThreadSeconds{190.0};
    double interiorTomeThreadSeconds{37.0};
    bool measured{false};
};
Rates LoadRates(const std::filesystem::path& cacheRoot);
// After a finished bake whose survey said `before`: this run's rates, averaged with the kept ones.
void SaveRates(const std::filesystem::path& cacheRoot, const Rates& kept, const pipeline::RunReport::Survey& before, const pipeline::RunReport& run, int threads);
double CellSeconds(const pipeline::RunReport::Survey& s, const Rates& r);
double TomeSeconds(const pipeline::RunReport::Survey& s, const Rates& r, int threads);

// The menu (OfflineMenu.cpp). Returns the process exit code.
int RunMenu(const Args& args);

}  // namespace fobj::offline
