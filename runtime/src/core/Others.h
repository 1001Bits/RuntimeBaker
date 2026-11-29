// Faster Objects FO4: other runtime combiners and cullers (checklist 15; report 3 compatibility: "Bryant's F4FS precombiner
// (detect, never two owners per cell); CBRO/BROC (detect)"). Found by their loaded DLLs and their own settings files:
// - F4FS.dll: F4SE\Plugins\F4FS.toml [Precombines] bEnabled = true, or [OptimizedRendering] bEnabled = true (that switch
//   turns on its runtime precombines and replaces previs with its occlusion culling);
// - RuntimeCombiner.dll ("Batched Runtime Object Combiner", BROC): RuntimeCombiner.ini [General] bEnabled (default 1);
// - PrecombinesBeGone.dll: replaces precombines and previs entirely whenever it is loaded;
// - CBRO.dll (Confidence-Based Runtime Occlusion): a culler, owns visibility, not precombines.
// Size culling ([SizeCull]) yields to a plugin that acts on the same grass groups or LOD shapes:
// - F4FS.dll: F4FS.toml [SizeCulling] bEnabled = true (its default is off);
// - DrawCallsReducer.dll: hides grass and ground-rubble groups behind walls, DrawCallsReducer.ini [Features] bGrassCull with bOcclusionCull (its shipped
//   file has both on), or its MCM settings file (Data\MCM\Settings\DrawCallsReducer.ini) switching bGrassCull on.
// A combiner that owns precombines holds every cell feature of ours (one owner per cell); a settings file that cannot
// be read counts as "owns" (fail closed).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fobj {

struct OtherPlugin {
    std::string module;  // DLL file name
    std::string what;    // "F4FS", "Runtime Combiner (BROC)", ...
    bool ownsPrecombines{false};
    bool ownsVisibility{false};
    std::string detail;  // which switch decided it
    bool sizeCulls{false};  // leaves out grass groups or distant LOD by size or behind walls: our [SizeCull] yields to it
};

struct OthersReport {
    std::vector<OtherPlugin> found;
    bool precombinesOwnedElsewhere{false};
    std::string precombineOwner;  // the first owner's name
    std::string sizeCuller;       // the first plugin that culls by size or culls grass, empty for none
};

using ReadText = std::function<std::optional<std::string>(const std::filesystem::path&)>;
// Pure: decides from the loaded modules' paths and a settings-file reader.
OthersReport DetectOthers(std::span<const std::filesystem::path> modules, const ReadText& read);
std::vector<std::filesystem::path> LoadedModules();

// A boolean in [section] of TOML or INI text ("key = true", "key=1"), case-insensitive; nothing when absent or invalid.
std::optional<bool> ReadBoolSetting(std::string_view text, std::string_view section, std::string_view key);

}  // namespace fobj
