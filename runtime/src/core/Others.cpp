// Faster Objects FO4: other combiners and cullers.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Others.h"

#include "core/Paths.h"

#include <Windows.h>
#include <Psapi.h>

#include <format>

namespace fobj {
namespace {
std::string_view Trim(std::string_view t) {
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t' || t.front() == '\r')) t.remove_prefix(1);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r')) t.remove_suffix(1);
    return t;
}
}  // namespace

namespace {
// The raw value of `key` in [section] (the last one wins), without a trailing comment; nothing when absent.
std::optional<std::string> FindSetting(std::string_view text, std::string_view section, std::string_view key) {
    std::string current;
    std::optional<std::string> out;
    const auto wantSection = Lower(section), wantKey = Lower(key);
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = Trim(text.substr(0, end));
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line.front() == '[') {
            const auto close = line.find(']');
            current = close == std::string_view::npos ? std::string() : Lower(Trim(line.substr(1, close - 1)));
            continue;
        }
        if (current != wantSection) continue;
        const auto eq = line.find('=');
        if (eq == std::string_view::npos || Lower(Trim(line.substr(0, eq))) != wantKey) continue;
        auto value = Trim(line.substr(eq + 1));
        if (const auto comment = value.find_first_of("#;"); comment != std::string_view::npos) value = Trim(value.substr(0, comment));
        out = std::string(value);
    }
    return out;
}

// On: true or 1. A value that is present but neither true/false nor 1/0 also counts as on (fail closed); absent: off.
bool SwitchOn(std::string_view text, std::string_view section, std::string_view key, bool absent) {
    const auto raw = FindSetting(text, section, key);
    if (!raw) return absent;
    const auto v = Lower(*raw);
    return !(v == "false" || v == "0");
}
}  // namespace

std::optional<bool> ReadBoolSetting(std::string_view text, std::string_view section, std::string_view key) {
    const auto raw = FindSetting(text, section, key);
    if (!raw) return std::nullopt;
    const auto v = Lower(*raw);
    if (v == "true" || v == "1") return true;
    if (v == "false" || v == "0") return false;
    return std::nullopt;
}

OthersReport DetectOthers(std::span<const std::filesystem::path> modules, const ReadText& read) {
    OthersReport report;
    const auto add = [&](OtherPlugin plugin) {
        if (plugin.ownsPrecombines && !report.precombinesOwnedElsewhere) {
            report.precombinesOwnedElsewhere = true;
            report.precombineOwner = plugin.what;
        }
        if (plugin.sizeCulls && report.sizeCuller.empty()) report.sizeCuller = plugin.what;
        report.found.push_back(std::move(plugin));
    };
    for (const auto& path : modules) {
        const auto name = Lower(Utf8(path.filename()));
        const auto folder = path.parent_path();
        if (name == "f4fs.dll") {
            OtherPlugin p{Utf8(path.filename()), "F4FS", false, false, {}};
            const auto text = read(folder / L"F4FS.toml");
            if (!text) {
                p.ownsPrecombines = true;
                p.sizeCulls = true;
                p.detail = "F4FS.toml unreadable: treated as owning precombines and culling by size";
            } else {
                // F4FS's own defaults are off for all four (its shipped F4FS.toml).
                const bool pre = SwitchOn(*text, "Precombines", "bEnabled", false);
                const bool opt = SwitchOn(*text, "OptimizedRendering", "bEnabled", false);
                p.ownsPrecombines = pre || opt;
                p.ownsVisibility = opt || SwitchOn(*text, "OcclusionCulling", "bEnabled", false);
                p.sizeCulls = SwitchOn(*text, "SizeCulling", "bEnabled", false);
                p.detail = std::format("[Precombines] bEnabled={} [OptimizedRendering] bEnabled={} [SizeCulling] bEnabled={}", pre, opt, p.sizeCulls);
            }
            add(std::move(p));
        } else if (name == "drawcallsreducer.dll") {
            // Draw Calls Reducer: its grass cull clears the same per-group bytes ours does. Its shipped INI has the switch on; an unreadable file counts as on.
            OtherPlugin p{Utf8(path.filename()), "Draw Calls Reducer", false, false, {}};
            const auto text = read(folder / L"DrawCallsReducer.ini");
            const auto mcm = read(folder.parent_path().parent_path() / L"MCM" / L"Settings" / L"DrawCallsReducer.ini");
            const bool fromIni = !text || (SwitchOn(*text, "Features", "bGrassCull", true) && SwitchOn(*text, "Features", "bOcclusionCull", true));
            const bool fromMcm = mcm && ReadBoolSetting(*mcm, "Features", "bGrassCull").value_or(false);
            p.sizeCulls = fromIni || fromMcm;
            p.detail = text ? std::format("grass cull {}", p.sizeCulls ? "on" : "off") : "DrawCallsReducer.ini unreadable: grass cull treated as on";
            add(std::move(p));
        } else if (name == "runtimecombiner.dll") {
            OtherPlugin p{Utf8(path.filename()), "Runtime Combiner (BROC)", true, false, {}};
            const auto text = read(folder / L"RuntimeCombiner.ini");
            p.ownsPrecombines = !text || SwitchOn(*text, "General", "bEnabled", true);  // its default is on
            p.detail = text ? std::format("[General] bEnabled={}", p.ownsPrecombines) : "RuntimeCombiner.ini unreadable: treated as on";
            add(std::move(p));
        } else if (name == "precombinesbegone.dll") {
            add({Utf8(path.filename()), "Precombines Be Gone", true, true, "replaces precombines and previs while loaded"});
        } else if (name == "cbro.dll") {
            OtherPlugin p{Utf8(path.filename()), "CBRO", false, true, {}};
            const auto text = read(folder / L"CBRO.ini");
            p.ownsVisibility = !text || SwitchOn(*text, "Occlusion", "bEnabled", true);
            p.detail = std::format("occlusion culling {}", p.ownsVisibility ? "on" : "off");
            add(std::move(p));
        }
    }
    return report;
}

std::vector<std::filesystem::path> LoadedModules() {
    std::vector<std::filesystem::path> out;
    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed)) return out;
    if (needed > modules.size() * sizeof(HMODULE)) {
        modules.resize(needed / sizeof(HMODULE));
        if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed)) return out;
    }
    const auto count = std::min<std::size_t>(needed / sizeof(HMODULE), modules.size());
    for (std::size_t i = 0; i < count; ++i) {
        std::wstring path(1024, L'\0');
        const DWORD n = GetModuleFileNameW(modules[i], path.data(), static_cast<DWORD>(path.size()));
        if (!n) continue;
        path.resize(n);
        out.emplace_back(path);
    }
    return out;
}

}  // namespace fobj
