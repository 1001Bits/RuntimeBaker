// Faster Objects FO4: the Runtime Baker page in F4SE Menu Framework's menu (see MenuPage.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/MenuPage.h"

#include "core/Counters.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Version.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// F4SE Menu Framework (DCCStudios/F4SEMenuFramework, a port of SKSE Menu Framework 3) draws its menu with Dear ImGui 1.90.8 and
// exports the cimgui functions (igCheckbox, ...) beside its own AddSectionItem; its header resources/F4SEMenuFramework.h wraps each
// export in a GetProcAddress call, and its Usage.md says to add pages at kPostLoad. The few used here are looked up by name once,
// as Faster Textures' SKSE Menu Framework page does: nothing is linked, a missing DLL or function only leaves the page out, and no
// pointer that was not found is ever called. igGetVersion must name an ImGui that has every function used here with the signature
// used here (1.89.7 or later, 1.x); otherwise the page stays out. Every flags argument is 0: flag values differ between ImGui versions.
//
// The framework calls the page once per frame while its menu is open, inside its ImGui frame on the game's render thread. So the page
// touches no engine object and does no file work: it reads its own copies and relaxed counters, and a change goes to a thread of ours
// that writes the menus' file (SaveMenuSettings).
namespace fobj::menu_page {
namespace {
using RenderFunction = void(__stdcall*)();
using TextV = void (*)(const char*, va_list);

struct Api {
    void (*AddSectionItem)(const char* path, RenderFunction render) = nullptr;
    const char* (*GetVersion)() = nullptr;
    bool (*Checkbox)(const char* label, bool* value) = nullptr;
    bool (*RadioButton)(const char* label, int* value, int button) = nullptr;
    bool (*InputText)(const char* label, char* buffer, std::size_t size, int flags, void* callback, void* user) = nullptr;
    bool (*IsItemDeactivatedAfterEdit)() = nullptr;
    void (*BeginDisabled)(bool disabled) = nullptr;
    void (*EndDisabled)() = nullptr;
    TextV SetItemTooltipV = nullptr;
    TextV TextWrappedV = nullptr;
    TextV TextDisabledV = nullptr;
    void (*SeparatorText)(const char* label) = nullptr;
    void (*Spacing)() = nullptr;
};
Api api;  // complete before the page is added, then only read by it

template <class F>
bool Resolve(HMODULE module, const char* name, F& out) {
    out = reinterpret_cast<F>(GetProcAddress(module, name));
    if (!out) Log().Info("menu page: F4SE Menu Framework has no {}; no Runtime Baker page in its menu", name);
    return out != nullptr;
}

// "1.90.8" or "1.91.0 WIP": 1.89.7 or later within 1.x (igSetItemTooltipV came in 1.89.7, igSeparatorText in 1.89.4).
bool ImGuiVersionFits(const char* version) {
    if (!version) return false;
    char* end = nullptr;
    const long major = std::strtol(version, &end, 10);
    if (end == version || *end != '.') return false;
    const char* at = end + 1;
    const long minor = std::strtol(at, &end, 10);
    if (end == at) return false;
    long patch = 0;
    if (*end == '.') patch = std::strtol(end + 1, nullptr, 10);
    return major == 1 && (minor > 89 || (minor == 89 && patch >= 7));
}

// ImGui's text functions take a printf format: text always goes in as its argument, so a '%' in it is shown as is.
void CallV(TextV function, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    function(format, arguments);
    va_end(arguments);
}

void Tooltip(const char* help) { CallV(api.SetItemTooltipV, "%s", help); }

// The help texts are the MCM menu's (package-data/MCM/Config/RuntimeBaker/config.json).
constexpr const char* kHelpPipeline =
    "Finds precombines that your mods broke and rebuilds them in the background, so those places run smoothly and show the right objects. Off: nothing is repaired, and runtime previs and settlement merging stay off too. Applies after you restart the game.";
constexpr const char* kHelpPrevis =
    "Bakes new previs for the places whose precombines are rebuilt, so the game keeps hiding what you cannot see there. Off: previs is switched off around those places instead, which shows everything but runs slower. Settlement merging needs it. Applies after you restart the game.";
constexpr const char* kHelpSettlements =
    "Draws what you build in settlements as merged pieces, baked in the background, so large settlements run faster (needs Enable Runtime Precombines and Enable Runtime Previs). Applies after you restart the game.";
constexpr const char* kHelpReenable =
    "When an INI turns precombines or previs off (bUseCombinedObjects=0 or bUsePreCulledObjects=0, for example a scrap mod's INI option), turns them back on, so the game uses them and Runtime Baker can repair them. Applies after you restart the game.";

// What the page shows: this session's settings when the page was added, then the player's changes on it. Render thread only after that.
struct Shown {
    int location{0};
    bool pipeline{true}, previs{true}, settlements{true}, reenable{true};
};
Shown g_shown;
char g_folder[512]{};  // sCacheFolder as typed, UTF-8
Settings g_inEffect;   // this session's, for the status
std::string g_intro, g_status;
std::uint32_t g_statusAge = 0;
bool g_changed = false;  // the player changed something on the page this session

// Changes wait here for the writer; the render thread holds the lock only to add one.
std::filesystem::path g_file;  // Data\MCM\Settings\RuntimeBaker.ini, set before the page is added
std::mutex g_pendingLock;
std::vector<MenuValue> g_pending;
std::mutex g_writeLock;  // one writer of the file at a time
std::atomic<bool> g_writeFailed{false};

// A thread of ours: everything waiting goes into the file at once. A write that fails keeps its values for the next change's writer.
void WritePending() noexcept {
    try {
        std::scoped_lock write(g_writeLock);
        std::vector<MenuValue> batch;
        {
            std::scoped_lock lock(g_pendingLock);
            batch.swap(g_pending);
        }
        if (batch.empty()) return;
        if (const auto error = SaveMenuSettings(g_file, batch)) {
            g_writeFailed.store(true, std::memory_order_relaxed);
            Log().Warn("menu page: {} could not be written (error {}); the change is tried again with the next one", Utf8(g_file), error.value());
            std::scoped_lock lock(g_pendingLock);
            for (auto& value : batch)  // a newer change of the same key wins over the one put back
                if (std::none_of(g_pending.begin(), g_pending.end(), [&](const MenuValue& v) { return v.key == value.key; })) g_pending.push_back(std::move(value));
            return;
        }
        g_writeFailed.store(false, std::memory_order_relaxed);
        std::string values;
        for (const auto& value : batch) values += std::format("{}{}={}", values.empty() ? "" : " ", value.key, value.value);
        Log().Info("menu page: saved {} to {}; applies at the next launch", values, Utf8(g_file));
    } catch (...) {
    }
}

// Render thread: the value waits for the writer, which a new thread of ours runs (the render thread never touches the file).
void Save(std::string_view key, std::string value) {
    {
        std::scoped_lock lock(g_pendingLock);
        const auto it = std::find_if(g_pending.begin(), g_pending.end(), [&](const MenuValue& v) { return v.key == key; });
        if (it != g_pending.end()) it->value = std::move(value);
        else g_pending.push_back({key, std::move(value)});
    }
    g_changed = true;
    std::thread(WritePending).detach();  // throws only when no thread can start: the value stays queued for the next change
}

void Toggle(const char* label, std::string_view key, bool& value, const char* help) {
    bool on = value;
    if (api.Checkbox(label, &on) && on != value) {
        value = on;
        Save(key, on ? "1" : "0");
    }
    Tooltip(help);
}

void CacheLocation() {
    int location = g_shown.location;
    api.RadioButton("Beside the game##rbcache", &location, 0);
    Tooltip("A folder called Runtime Baker Cache next to the game's executable, outside the Data folder. If it cannot be written there, local app data.");
    api.RadioButton("Local app data##rbcache", &location, 1);
    Tooltip("RuntimeBaker in your local app data folder, usually on drive C.");
    api.RadioButton("Custom folder##rbcache", &location, 2);
    Tooltip("The folder typed below. Pick a disk with room to spare.");
    api.BeginDisabled(location != 2);
    api.InputText("Folder##rbcachefolder", g_folder, sizeof(g_folder), 0, nullptr, nullptr);
    const bool typed = api.IsItemDeactivatedAfterEdit();
    api.EndDisabled();
    Tooltip("A full path, for example D:\\Runtime Baker Cache or %MO2%\\Runtime Baker Cache, not inside the game's Data folder. %MO2%, "
            "%VORTEX% and environment variables are allowed. Saved when you leave the field.");
    if (location != g_shown.location) {
        g_shown.location = location;
        Save("iCacheLocation", std::to_string(location));
    }
    if (typed) Save("sCacheFolder", std::string(g_folder, strnlen(g_folder, sizeof(g_folder))));
    CallV(api.TextDisabledV, "%s", "A new location starts empty and fills again in the background; the old folder stays until you delete it.");
}

// Relaxed counters only (Counters::Get): nothing here waits on another thread.
std::string Status() {
    const auto& stats = Stats();
    if (stats.Get(Counter::PrecombinesOffByIni))
        return "The game's INI turns precombines off this session (bUseCombinedObjects=0, often a scrap mod's INI option), so Runtime Baker does nothing. "
               "Remove that line to get precombines back: Runtime Baker keeps the objects a scrap mod makes scrappable out of the cells it rebuilds.";
    std::string status = g_inEffect.pipeline ? std::string() : std::string("Runtime precombines are off this session. ");
    status += std::format("This session: {} cells baked in the background and {} taken from the cache; {} cells repaired and {} rebuilt as they loaded.",
                          stats.Get(Counter::PipelineCellsBaked), stats.Get(Counter::PipelineCellsReused), stats.Get(Counter::CellsRepaired),
                          stats.Get(Counter::CellsRebuilt));
    if (const auto blocks = stats.Get(Counter::PrevisSuspendedBlocks))
        status += std::format(" Previs is off in {} blocks around cells that could not be repaired, so their objects show.", blocks);
    return status;
}

void Failed(const char* what) {
    static bool logged = false;  // the render thread only
    if (logged) return;
    logged = true;
    Log().Warn("menu page: {}; the rest of the page is left out while this happens", what);
}

void __stdcall Render() {
    try {
        CallV(api.TextDisabledV, "%s", g_intro.c_str());
        api.SeparatorText("Repairs");
        Toggle("Enable Runtime Precombines##rbpipeline", "bPipeline", g_shown.pipeline, kHelpPipeline);
        Toggle("Enable Runtime Previs##rbprevis", "bBakePrevis", g_shown.previs, kHelpPrevis);
        Toggle("Merge settlement builds##rbsettlements", "bSettlements", g_shown.settlements, kHelpSettlements);
        Toggle("Turn precombines and previs back on##rbreenable", "bReenableGamePrecombines", g_shown.reenable, kHelpReenable);
        api.SeparatorText("Cache location");
        CacheLocation();
        api.SeparatorText("Status");
        if (g_statusAge++ % 120 == 0) g_status = Status();
        CallV(api.TextWrappedV, "%s", g_status.c_str());
        if (g_changed)
            CallV(api.TextDisabledV, "%s",
                  g_writeFailed.load(std::memory_order_relaxed) ? "Your change could not be saved yet; RuntimeBaker.log says why."
                                                                : "Saved. Changes apply after you restart the game.");
        api.Spacing();
    } catch (const std::exception& error) {
        Failed(error.what());
    } catch (...) {
        Failed("unknown error");
    }
}
}  // namespace

void Register(const Settings& inEffect) noexcept {
    try {
        static bool registered = false;  // main thread
        if (registered) return;
        registered = true;
        const auto module = GetModuleHandleW(L"F4SEMenuFramework.dll");
        if (!module) {
            Log().Info("menu page: F4SE Menu Framework is not loaded; no Runtime Baker page in its menu");
            return;
        }
        Api found;
        const bool complete =
            Resolve(module, "AddSectionItem", found.AddSectionItem) && Resolve(module, "igGetVersion", found.GetVersion) &&
            Resolve(module, "igCheckbox", found.Checkbox) && Resolve(module, "igRadioButton_IntPtr", found.RadioButton) &&
            Resolve(module, "igInputText", found.InputText) && Resolve(module, "igIsItemDeactivatedAfterEdit", found.IsItemDeactivatedAfterEdit) &&
            Resolve(module, "igBeginDisabled", found.BeginDisabled) && Resolve(module, "igEndDisabled", found.EndDisabled) &&
            Resolve(module, "igSetItemTooltipV", found.SetItemTooltipV) && Resolve(module, "igTextWrappedV", found.TextWrappedV) &&
            Resolve(module, "igTextDisabledV", found.TextDisabledV) && Resolve(module, "igSeparatorText", found.SeparatorText) &&
            Resolve(module, "igSpacing", found.Spacing);
        if (!complete) return;
        // ImGui's own version string: a static text, callable before the framework's first frame.
        const char* version = found.GetVersion();
        if (!ImGuiVersionFits(version)) {
            Log().Info("menu page: F4SE Menu Framework uses ImGui {}; the page needs 1.89.7 or a later 1.x, so it stays out", version ? version : "(unknown)");
            return;
        }
        const auto data = GameDataFolder();
        if (data.empty()) {
            Log().Warn("menu page: the game's Data folder is unknown; no Runtime Baker page in its menu");
            return;
        }
        g_file = MenuSettingsPath(data);
        g_inEffect = inEffect;
        g_shown = {inEffect.cacheLocation, inEffect.pipeline, inEffect.bakePrevis, inEffect.settlements, inEffect.reenableGamePrecombines};
        // The folder as far as the field holds it, never cut inside a UTF-8 sequence.
        std::size_t size = std::min(inEffect.cacheFolder.size(), sizeof(g_folder) - 1);
        while (size > 0 && size < inEffect.cacheFolder.size() && (static_cast<unsigned char>(inEffect.cacheFolder[size]) & 0xC0) == 0x80) --size;
        std::memcpy(g_folder, inEffect.cacheFolder.data(), size);
        g_folder[size] = '\0';
        g_intro = "Changes are saved to Data\\MCM\\Settings\\RuntimeBaker.ini and apply after you restart the game.";
        api = found;
        // Once, at kPostLoad: nothing renders yet. The framework splits the path at '/' into section and page.
        api.AddSectionItem("Runtime Baker/Settings", Render);
        Log().Info("menu page: Runtime Baker page added to F4SE Menu Framework's menu (ImGui {})", version);
    } catch (const std::exception& error) {
        Log().Warn("menu page: not added: {}", error.what());
    } catch (...) {
        Log().Warn("menu page: not added: unknown error");
    }
}

}  // namespace fobj::menu_page
