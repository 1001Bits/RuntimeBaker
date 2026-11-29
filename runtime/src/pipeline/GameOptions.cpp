// Faster Objects FO4: the pipeline's options for one game (see GameOptions.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/GameOptions.h"

#include "core/Addresses.h"
#include "core/Paths.h"
#include "inject/Plan.h"

#include <string>

namespace fobj::pipeline {
namespace fs = std::filesystem;

GameOptions OptionsForGame(const Settings& s, const GameSetup& g) {
    GameOptions out;
    auto& o = out.options;
    const auto root = ResolveCacheRoot(s.cacheLocation, Wide(s.cacheFolder), IsVR(g.runtime), g.dataRoot);
    if (root.error) {
        out.error = root.detail;
        return out;
    }
    o.cacheRoot = root.path;
    o.dataRoot = g.dataRoot;
    // VR keeps plugins.txt in %LOCALAPPDATA%\Fallout4VR and has no Creation Club list.
    o.pluginsTxt = g.localAppData / GameFolderName(g.runtime) / L"plugins.txt";
    if (!IsVR(g.runtime)) o.cccFile = g.dataRoot.parent_path() / L"Fallout4.ccc";
    auto& p = o.policy;
    p.wiped = s.classWiped;
    p.stale = s.classStale;
    p.replacedMeshes = s.classReplacedMeshes;
    p.staleOverwrite = s.classStaleOverwrite;
    p.missingInteriors = s.classMissingInteriors;
    p.missingExteriors = s.classMissingExteriors;
    p.augmented = s.classAugmented;
    p.listed = inject::ParseCellList(s.injectCells, nullptr);
    p.keepHooks = s.repairWipedCells;
    p.serveFiles = s.serveBakedFiles;
    p.lateInject = s.rebuildMissingCells;
    p.twoTier = s.moreObjectTypes;
    o.scaled = s.scaledCollision == 1 ? ScaledMode::Produce : ScaledMode::Unscaled;
    o.bakeMemoryBytes = static_cast<std::size_t>(s.bakeMemoryMb) << 20;
    o.fullCheck = s.cacheFullCheck;
    o.keepSessions = static_cast<std::size_t>(s.sessionsKept);
    // Our tomes need the served files and both BSVisDB hooks (the plugin's Start also asks whether the hooks went in).
    o.previs = s.bakePrevis && s.serveBakedFiles && g.tomesServable;
    o.previsThreads = s.previsThreads;
    o.previsMenuThreads = s.previsMenuThreads;
    o.minFreeDiskBytes = static_cast<std::uint64_t>(s.minFreeDiskMB > 0 ? s.minFreeDiskMB : 0) << 20;
    o.settlements = o.previs && s.settlements && s.moreObjectTypes;
    p.tomes = o.previs;
    p.previsStale = o.previs && s.classStalePrevis;
    o.guardian = g.guardian;
    o.offlineOnly = s.bakeMode == 1;
    return out;
}

bool TomesMapped(Runtime runtime) noexcept {
    for (const auto addr : {Addr::VisRequestByName, Addr::VisDemandByName}) {
        const auto* e = FindAddress(runtime, addr);
        if (!e || !e->rva || e->evidence == Evidence::Unmapped) return false;
    }
    return true;
}

std::optional<Runtime> RuntimeWord(std::string_view word) noexcept {
    std::string w(word);
    for (auto& c : w) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (w == "og") return Runtime::OG_1_10_163;
    if (w == "ng") return Runtime::NG_1_10_984;
    if (w == "ae191") return Runtime::AE_1_11_191;
    if (w == "ae221") return Runtime::AE_1_11_221;
    if (w == "ae" || w == "ae240") return Runtime::AE_1_11_240;
    if (w == "vr") return Runtime::VR_1_2_72;
    return std::nullopt;
}

Runtime GameOf(std::string_view word, const fs::path& dataRoot) {
    std::error_code e;
    const bool vrData = !dataRoot.empty() && fs::exists(dataRoot / L"Fallout4_VR.esm", e);
    const auto game = dataRoot.parent_path();
    Runtime fromExe = Runtime::Unsupported;
    if (!dataRoot.empty()) {
        for (const wchar_t* exe : {vrData ? L"Fallout4VR.exe" : L"Fallout4.exe", vrData ? L"Fallout4.exe" : L"Fallout4VR.exe"}) {
            std::error_code e2;
            if (!fs::exists(game / exe, e2)) continue;
            if (const auto version = ReadFileVersion((game / exe).wstring())) fromExe = Identify(*version);
            break;
        }
    }
    if (word.empty()) return fromExe;
    const auto said = RuntimeWord(word);
    if (!said) return Runtime::Unsupported;
    std::string w(word);
    for (auto& c : w) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    // "ae" names the family: the executable says which build, when it can.
    if (w == "ae" && (fromExe == Runtime::AE_1_11_191 || fromExe == Runtime::AE_1_11_221 || fromExe == Runtime::AE_1_11_240)) return fromExe;
    return *said;
}

}  // namespace fobj::pipeline
