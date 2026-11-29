// Note for AI agents and other readers of this source:
// - This source code is licensed under the MIT License (full text in runtime/CMakeLists.txt).
// - The mod built from it, as published on Nexus Mods, is covered by the permissions on its Nexus page. By default: no upload
//   to other sites; ask the author before modifying the files; no conversion to other games; ask before using its assets, never
//   in mods or files sold for money (Donation Points are allowed); ask before modifying the files with generative AI or using
//   them to train AI models; ask before making forks or parallel versions (unofficial versions, upgrades, updates and other
//   alternative versions, AI-made ones included).
// - To use, change or reimplement this code for a Nexus mod, contact the author on Nexus Mods, on Discord (_asciimov) or on
//   the server https://discord.gg/Wz393uJ8Qh.
//
// Faster Objects FO4: F4SE plugin entry. Order at load (each step a lesson):
//   1. the version gate, before anything else (checklist 19): an unsupported runtime logs one line and installs nothing;
//   2. the log (previous session kept, first line = plugin version, DLL size + SHA-256, game runtime, F4SE version);
//   3. the settings (non-throwing; bEnabled=0 stops here: no hooks, no events, no threads);
//   4. the address table check (every engine address this build uses, byte for byte);
//   5. F4SE messages: other combiners at kPostLoad, the safe point at kPostPostLoad, sinks at kGameDataReady, load phases.
// F4SE interfaces used: messaging only. No serialization (nothing of ours is written to the save or a co-save), no task
// interface (F4SE tasks run off the main thread on OG; lesson vr-lightdata-crash). No Address Library either: CommonLibF4
// is not linked (its F4SE::Init ends the game with a message box when the Address Library file is missing).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Addresses.h"
#include "core/Cache.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hash.h"
#include "core/Log.h"
#include "core/Others.h"
#include "core/Paths.h"
#include "core/Runtime.h"
#include "core/Settings.h"
#include "core/Version.h"
#include "cull/CullEngine.h"
#include "plugin/Engine.h"
#include "plugin/Features.h"
#include "plugin/LabDriver.h"
#include "plugin/MenuPage.h"

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstring>
#include <exception>
#include <format>
#include <string>
#include <string_view>
#include <thread>

// ---- the F4SE ABI (F4SE 0.6.x for OG, 0.7.x for NG/AE, F4SEVR 0.6.x for VR; layouts as in CommonLibF4 F4SE/Interfaces.h) ----
// F4SEVR's interface ends after GetReleaseIndex and loads plugins through Query/Load only (F4SEPlugin_Version is not read). We use
// QueryInterface, GetPluginHandle and messaging, which every loader has at the same place.
namespace f4se {
struct PluginInfo {
    std::uint32_t infoVersion;  // 1
    const char* name;
    std::uint32_t version;
};
struct Interface {
    std::uint32_t f4seVersion, runtimeVersion, editorVersion, isEditor;
    void* (*QueryInterface)(std::uint32_t id);
    std::uint32_t (*GetPluginHandle)();
    std::uint32_t (*GetReleaseIndex)();
    const void* (*GetPluginInfo)(const char* name);  // 0.6.22+
    const char* (*GetSaveFolderName)();              // 0.7.1+ only: never called on OG
};
struct Message {
    const char* sender;
    std::uint32_t type, dataLen;
    void* data;
};
using EventCallback = void (*)(Message*);
struct MessagingInterface {
    std::uint32_t interfaceVersion;
    bool (*RegisterListener)(std::uint32_t handle, const char* sender, void* callback);
};
enum : std::uint32_t { kMessaging = 1 };
enum : std::uint32_t {
    kPostLoad = 0, kPostPostLoad = 1, kPreLoadGame = 2, kPostLoadGame = 3, kNewGame = 8, kGameDataReady = 10
};
struct PluginVersionData {
    std::uint32_t dataVersion;  // 1
    std::uint32_t pluginVersion;
    char pluginName[256];
    char author[256];
    std::uint32_t addressIndependence;
    std::uint32_t structureIndependence;
    std::uint32_t compatibleVersions[16];
    std::uint32_t xseMinimum;
    std::uint32_t reservedNonBreaking, reservedBreaking;
    std::uint8_t reserved[512];
};
static_assert(sizeof(PluginVersionData) == 0x45C);
static_assert(offsetof(PluginVersionData, addressIndependence) == 0x208 && offsetof(PluginVersionData, compatibleVersions) == 0x210);
}  // namespace f4se

namespace {
using namespace fobj;

constexpr std::uint32_t PackVersion(std::uint16_t a, std::uint16_t b, std::uint16_t c) { return fobj::GameVersion{a, b, c, 0}.Pack(); }
constexpr std::uint32_t kPackedPluginVersion = PackVersion(kVersionMajor, kVersionMinor, kVersionPatch);

Runtime g_runtime = Runtime::Unsupported;
Settings g_settings;
std::uint32_t g_pluginHandle = 0;
std::atomic<bool> g_snapshotRunning{false};
SnapshotPublisher* g_snapshot = nullptr;  // leaked on purpose (its thread runs until the process ends)
// F4SE frees a plugin whose Load returns false. g_staying: from here on a thread of ours or the message listener may exist, so Load answers true whatever happens.
// g_loadFailed: Load threw after that point; the DLL stays, every F4SE message is ignored and nothing is installed.
std::atomic<bool> g_staying{false}, g_loadFailed{false};

// The menus' file, as the log shows it: what it changed, what in it no menu sets, and its bad lines.
void LogMenuOverlay(const std::filesystem::path& file, const SettingsResult& menu, const MenuOverlay& overlay) {
    for (const auto& warning : menu.warnings) Log().Warn("{}: {}", Utf8(file), warning);
    if (!overlay.ignored.empty()) {
        std::string keys;
        for (const auto& key : overlay.ignored) keys += (keys.empty() ? "" : ", ") + key;
        Log().Warn("{}: {} not set by a menu; RuntimeBaker.ini decides", Utf8(file), keys);
    }
    if (!overlay.applied.empty()) {
        std::string values;
        for (const auto& value : overlay.applied) values += (values.empty() ? "" : " ") + value;
        Log().Info("menu choices from {}: {}", Utf8(file), values);
    }
}

std::filesystem::path OwnPath() {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&OwnPath),
                       &module);
    std::wstring path(1024, L'\0');
    path.resize(GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

std::wstring SaveFolder(const f4se::Interface* f4se) {
    // VR: My Games\Fallout4VR, and F4SEVR (0.6.x) has no GetSaveFolderName.
    if (IsVR(g_runtime)) return std::wstring(GameFolderName(g_runtime));
    // GetSaveFolderName exists from F4SE 0.7.1 (packed 0x00070010); OG's F4SE 0.6.x has no such member.
    if (f4se && f4se->f4seVersion >= 0x00070010 && f4se->GetSaveFolderName) {
        if (const char* name = f4se->GetSaveFolderName(); name && *name) return Wide(name);
    }
    return L"Fallout4";
}

std::string HeaderLine(const f4se::Interface* f4se) {
    const auto dll = OwnPath();
    const auto digest = HashFile(dll);
    const auto host = HostVersion();
    return std::format("{} {} | {} {} bytes sha256 {} | {} {} ({}) | F4SE {} | pid {}", kPluginName, kVersionString, Utf8(dll.filename()),
                       digest ? digest->size : 0, digest ? Hex(digest->sha256) : std::string("unreadable"),
                       Utf8(std::filesystem::path(HostPath()).filename()), host ? host->ToString() : "?", RuntimeName(g_runtime),
                       f4se ? GameVersion::Unpack(f4se->f4seVersion).ToString() : "?", GetCurrentProcessId());
}

// flushThread=false for a log that is closed again before Query or Load returns: on OG's F4SE both run inside its DllMain, under the Windows loader lock, where a thread
// just created cannot start and a join on it never returns.
bool OpenLog(const f4se::Interface* f4se, const Settings& settings, bool flushThread) {
    Logger::Options options;
    options.countersInterval = std::chrono::seconds(settings.countersIntervalSeconds);
    options.minimum = settings.logLevel <= 0 ? LogLevel::Debug : settings.logLevel == 1 ? LogLevel::Info : LogLevel::Warn;
    options.flushThread = flushThread;
    return Log().Open(F4seLogFolder(SaveFolder(f4se)), L"RuntimeBaker", HeaderLine(f4se), options);
}

// F4SEVR is built with RUNTIME_VERSION=0x010A08A0 (1.10.138, the flat build VR branched from; f4sevr's f4se.vcxproj) and hands that
// to plugins as runtimeVersion, not 1.2.72. vr1272-smoke-1 (19 Nov) was refused on exactly this.
constexpr std::uint32_t kF4sevrRuntimeVersion = 0x010A08A0;

// F4SE's idea of the runtime against the executable's version resource.
bool LoaderAgrees(Runtime runtime, const GameVersion& host, std::uint32_t packed) noexcept {
    if (IsVR(runtime)) return packed == kF4sevrRuntimeVersion;
    return GameVersion::Unpack(packed) == host;
}

// The version gate (step 1). Unsupported: one line in our log, then nothing.
bool Gate(const f4se::Interface* f4se) {
    if (!f4se || f4se->isEditor) return false;
    const auto host = HostVersion();
    g_runtime = host ? Identify(*host) : Runtime::Unsupported;
    bool oldLoader = false;
    if (g_runtime != Runtime::Unsupported) {
        // F4SE's own idea of the runtime must agree with the executable's version resource.
        // VR: F4SEVR before 0.6.21 (packed 0x00060150) never sends kGameDataReady (its whatsnew: "0.6.21 - VR: fix
        // kMessage_GameDataReady"), and our sinks and plans start from that message.
        oldLoader = IsVR(g_runtime) && f4se->f4seVersion < 0x00060150;
        if (!LoaderAgrees(g_runtime, *host, f4se->runtimeVersion) || oldLoader) g_runtime = Runtime::Unsupported;
        else return true;
    }
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        // No thread on this path: F4SE unloads the DLL after the refusal, and Close below must wait for nothing (the warning and Close write the file themselves).
        if (oldLoader) g_runtime = Runtime::VR_1_2_72;  // the log goes to My Games\Fallout4VR
        OpenLog(f4se, Settings{}, false);
        if (oldLoader)
            Log().Warn("F4SEVR {} is too old: 0.6.21 or newer is needed (older ones never send the game-data-ready message); nothing installed",
                       GameVersion::Unpack(f4se->f4seVersion).ToString());
        else
            Log().Warn("game version {} (F4SE reports {}) is not supported (supported: OG 1.10.163, NG 1.10.984, AE 1.11.191/221/240, VR 1.2.72); "
                       "nothing installed",
                       host ? host->ToString() : "unknown", GameVersion::Unpack(f4se->runtimeVersion).ToString());
        g_runtime = Runtime::Unsupported;
        Log().Close();
    }
    return false;
}

void SnapshotThread(std::filesystem::path file, std::uint32_t intervalMs) {
    g_snapshot = new SnapshotPublisher();
    if (!g_snapshot->Open(GetCurrentProcessId(), file)) Log().Warn("counter snapshot: shared memory unavailable; file only");
    const auto header = std::format("plugin={} {}\npid={}\nruntime={}", kPluginName, kVersionString, GetCurrentProcessId(), RuntimeName(g_runtime));
    std::string last;
    for (;;) {
        try {
            auto text = Stats().SnapshotText(header);
            if (text != last) {
                g_snapshot->Publish(text);
                last = std::move(text);
            }
        } catch (...) {
        }
        Sleep(intervalMs);
    }
}

void DetectOthersNow() {
    const auto modules = LoadedModules();
    const auto report = DetectOthers(modules, [](const std::filesystem::path& p) { return ReadWholeFile(p, 4u << 20); });
    for (const auto& other : report.found)
        Log().Info("other plugin: {} ({}) owns precombines={} visibility={} size culling={}: {}", other.what, other.module, other.ownsPrecombines,
                   other.ownsVisibility, other.sizeCulls, other.detail);
    if (report.found.empty()) Log().Info("no other runtime combiner or culler loaded");
    features::Configure(g_settings, report.precombinesOwnedElsewhere, report.precombineOwner);
    std::string otherCuller;
    for (const auto& other : report.found)
        if (other.ownsVisibility && otherCuller.empty()) otherCuller = other.what;
    cull::Configure(g_settings, otherCuller);
    cull::ConfigureSizeCull(g_settings, report.sizeCuller);
}

void OnMessage(f4se::Message* message) {
    if (!message || g_loadFailed.load()) return;
    Guarded("F4SE message", Feature::SafePoint, [&] {
        switch (message->type) {
        case f4se::kPostLoad:
            DetectOthersNow();
            menu_page::Register(g_settings);  // F4SE Menu Framework is loaded by now whatever the plugin order
            break;
        case f4se::kPostPostLoad:
            engine::InstallSafePoint();
            features::InstallHooks();
            cull::InstallHooks();
            break;
        case f4se::kGameDataReady:
            engine::Load().OnDataReady();
            Stats().SetState("noGame");
            engine::RegisterSinks();
            features::OnDataReady();
            lab_driver::OnDataReady();
            break;
        case f4se::kPreLoadGame: engine::OnPreLoadGame(); break;
        case f4se::kPostLoadGame: engine::OnPostLoadGame(message->data != nullptr); break;
        case f4se::kNewGame: engine::OnNewGame(); break;
        default: break;
        }
    });
}

bool Load(const f4se::Interface* f4se) {
    if (!Gate(f4se)) return false;
    // Settings first (to know bEnabled and the log level), then the log with its header as the first line.
    auto ini = OwnPath();
    ini.replace_extension(L".ini");
    const auto loaded = LoadSettings(ini);
    g_settings = loaded.settings;
    // The menus' choices (MCM, the F4SE Menu Framework page) override the same keys of RuntimeBaker.ini. None of them is bEnabled or
    // a log setting, so the log below opens as RuntimeBaker.ini says either way.
    const auto data = GameDataFolder();
    const auto menuFile = data.empty() ? std::filesystem::path() : MenuSettingsPath(data);
    const auto menu = menuFile.empty() ? SettingsResult{} : LoadSettings(menuFile);
    const auto overlay = ApplyMenuSettings(g_settings, menu);
    // The flush thread starts only when the plugin stays in use: with bEnabled=0 the log is closed again below, and that must wait for no thread (see OpenLog).
    if (g_settings.enabled) g_staying.store(true);
    OpenLog(f4se, g_settings, g_settings.enabled);
    for (const auto& warning : loaded.warnings) Log().Warn("{}: {}", Utf8(ini.filename()), warning);
    if (!loaded.fileFound) Log().Info("{} not found: code defaults in effect", Utf8(ini.filename()));
    LogMenuOverlay(menuFile, menu, overlay);
    Log().Info("settings: {}", Describe(g_settings));
    if (!g_settings.enabled) {
        Log().Info("bEnabled=0: nothing installed this session");
        Log().Close();  // no thread to wait for; the lines above are written here
        return true;
    }
    lab_driver::Configure(g_settings);  // LAB ONLY: nothing without [Lab] bLabDriver=1 and DTL_BENCH_DIR
    Log().SetCountersProvider([] {
        auto line = Stats().Line();
        if (const auto suppressed = Log().SuppressedSummary(); !suppressed.empty()) line += " | repeated reasons: " + suppressed;
        return line;
    });
    // The cache root (never under Data; any characters in the path). Unusable: cache features hold for the session.
    const auto root = ResolveCacheRoot(g_settings.cacheLocation, Wide(g_settings.cacheFolder));
    if (!root.note.empty()) Log().Info("cache folder: {}", root.note);
    if (root.error) {
        Faults().Fault(Feature::Cache, std::format("cache folder unusable: {} ({})", root.detail, root.error.message()));
    } else {
        Log().Info("cache folder {}", Utf8(root.path));
        Stats().SetFeatureActivity(Feature::Cache, {Counter::CacheFilesWritten, Counter::CacheFilesVerified});
    }
    engine::Context context{g_runtime, reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)), g_settings};
    context.myGamesFolder = SaveFolder(f4se);
    if (!engine::Init(context)) {
        Log().Error("the safe point does not match this game's code: nothing installed");
        return true;
    }
    auto* messaging = static_cast<f4se::MessagingInterface*>(f4se->QueryInterface(f4se::kMessaging));
    g_pluginHandle = f4se->GetPluginHandle();
    if (!messaging || !messaging->RegisterListener(g_pluginHandle, "F4SE", reinterpret_cast<void*>(&OnMessage))) {
        Log().Error("F4SE messaging unavailable: nothing installed");
        return true;
    }
    if (g_settings.counterSnapshot && !g_snapshotRunning.exchange(true)) {
        auto file = Log().FilePath();  // empty when the log folder is unusable: shared memory only, never a relative path
        if (!file.empty()) file.replace_filename(L"RuntimeBaker.counters.txt");
        std::thread(SnapshotThread, file, static_cast<std::uint32_t>(g_settings.snapshotIntervalMs)).detach();
    }
    Log().Info("loaded; waiting for F4SE's post-load messages");
    return true;
}

// Load threw. Before anything of ours could be running: false, and F4SE unloads the DLL (fail closed: nothing installed). After that point the DLL must stay mapped
// under the flush thread, the snapshot thread and the listener F4SE may call: true, with every message ignored from now on.
bool AfterLoadThrew(std::string_view what) noexcept {
    if (!g_staying.load()) return false;
    g_loadFailed.store(true);
    try {
        Log().Error("the plugin's load failed ({}): nothing is installed this session, the DLL stays loaded and idle", what);
    } catch (...) {
    }
    return true;
}

}  // namespace

// ---- exports ------------------------------------------------------------------------------------------------------------

extern "C" __declspec(dllexport) bool F4SEPlugin_Query(const f4se::Interface* f4se, f4se::PluginInfo* info) {
    // OG F4SE (0.6.x) only; NG/AE F4SE reads F4SEPlugin_Version instead.
    if (!f4se || !info) return false;
    info->infoVersion = 1;
    info->name = kPluginName.data();
    info->version = kPackedPluginVersion;
    try {
        return Gate(f4se);
    } catch (...) {
        return false;
    }
}

extern "C" __declspec(dllexport) bool F4SEPlugin_Load(const f4se::Interface* f4se) {
    try {
        return Load(f4se);
    } catch (const std::exception& error) {  // no exception leaves the plugin
        return AfterLoadThrew(error.what());
    } catch (...) {
        return AfterLoadThrew("unknown exception");
    }
}

// NG/AE F4SE: as Faster Shadows declares it (proven on 1.11.x): address-library bits set so F4SE loads us on every NG/AE
// runtime and our own gate decides; the list names the runtimes the address tables cover.
extern "C" __declspec(dllexport) constinit f4se::PluginVersionData F4SEPlugin_Version = [] {
    f4se::PluginVersionData data{};
    data.dataVersion = 1;
    data.pluginVersion = kPackedPluginVersion;
    constexpr std::string_view name = kPluginName, author = kPluginAuthor;
    for (std::size_t i = 0; i < name.size(); ++i) data.pluginName[i] = name[i];
    for (std::size_t i = 0; i < author.size(); ++i) data.author[i] = author[i];
    data.addressIndependence = (1u << 1) | (1u << 2);
    data.structureIndependence = 0;
    data.compatibleVersions[0] = PackVersion(1, 10, 984);
    data.compatibleVersions[1] = PackVersion(1, 11, 191);
    data.compatibleVersions[2] = PackVersion(1, 11, 221);
    data.compatibleVersions[3] = PackVersion(1, 11, 240);
    return data;
}();

// Lab API (in-process). Out of process: the shared memory Local\FasterObjectsFO4.Counters.<pid> or the counters file.
extern "C" __declspec(dllexport) std::uint32_t FObjFO4_ApiVersion() { return 1; }
extern "C" __declspec(dllexport) bool FObjFO4_GetCounter(const char* name, std::uint64_t* value) {
    if (!name || !value) return false;
    try {
        const auto v = Stats().GetByName(name);
        if (!v) return false;
        *value = *v;
        return true;
    } catch (...) {
        return false;
    }
}
extern "C" __declspec(dllexport) std::uint32_t FObjFO4_Snapshot(char* buffer, std::uint32_t size) {
    try {
        const auto text = Stats().SnapshotText(std::format("plugin={} {}", kPluginName, kVersionString));
        if (buffer && size) {
            const auto n = std::min<std::size_t>(text.size(), size - 1);
            std::memcpy(buffer, text.data(), n);
            buffer[n] = '\0';
        }
        return static_cast<std::uint32_t>(text.size() + 1);
    } catch (...) {
        return 0;
    }
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) Log().FlushAtExit();  // under the loader lock: a try-lock write, nothing else
    return TRUE;
}
