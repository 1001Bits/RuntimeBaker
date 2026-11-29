// Faster Objects FO4: paths.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Paths.h"

#include "core/ModManagerFolders.h"

#include "core/Runtime.h"

#include <Windows.h>
#include <ShlObj.h>

#include <atomic>
#include <format>
#include <mutex>
#include <vector>

namespace fobj {
namespace fs = std::filesystem;

std::string Utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::string Utf8(const fs::path& path) { return Utf8(std::wstring_view(path.native())); }

std::wstring Wide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), size);
    return out;
}

std::string Lower(std::string_view ascii) {
    std::string out(ascii);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::wstring Lower(std::wstring_view text) {
    std::wstring out(text);
    if (!out.empty()) CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

namespace {
fs::path KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &raw)) && raw) out = raw;
    if (raw) CoTaskMemFree(raw);
    return out;
}
}  // namespace

fs::path DocumentsFolder() { return KnownFolder(FOLDERID_Documents); }
fs::path LocalAppDataFolder() { return KnownFolder(FOLDERID_LocalAppData); }

fs::path F4seLogFolder(std::wstring_view saveFolder) {
    const auto documents = DocumentsFolder();
    if (documents.empty()) return {};
    return documents / L"My Games" / (saveFolder.empty() ? std::wstring(L"Fallout4") : std::wstring(saveFolder)) / L"F4SE";
}

std::error_code ProbeWritable(const fs::path& folder) {
    static std::atomic<std::uint32_t> sequence{0};
    const auto probe = folder / std::format(L"probe-{}-{}.tmp", GetCurrentProcessId(), sequence.fetch_add(1));
    const auto renamed = fs::path(probe).replace_extension(L".tmp2");
    HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {static_cast<int>(GetLastError()), std::system_category()};
    DWORD written = 0;
    const bool wrote = WriteFile(file, "probe", 5, &written, nullptr) && written == 5;
    const DWORD writeError = wrote ? 0 : GetLastError();
    CloseHandle(file);
    std::error_code error;
    if (!wrote) error = {static_cast<int>(writeError ? writeError : ERROR_WRITE_FAULT), std::system_category()};
    else if (!MoveFileExW(probe.c_str(), renamed.c_str(), MOVEFILE_REPLACE_EXISTING))
        error = {static_cast<int>(GetLastError()), std::system_category()};
    DeleteFileW(renamed.c_str());
    DeleteFileW(probe.c_str());
    return error;
}

std::wstring_view CacheFolderName(bool vr) noexcept { return vr ? L"RuntimeBakerVR" : L"RuntimeBaker"; }

CacheRootPlan PlanCacheRoot(int location, std::wstring_view customFolder, bool vr, const fs::path& dataFolder, const fs::path& localAppData) {
    CacheRootPlan plan;
    auto data = dataFolder;
    if (!data.empty() && !data.has_filename()) data = data.parent_path();  // "...\Data\" names the same folder as "...\Data"
    if (location == static_cast<int>(CacheLocation::Custom)) {
        if (!customFolder.empty()) {
            const fs::path root(customFolder);
            if (!root.is_absolute()) {
                plan.error = std::make_error_code(std::errc::invalid_argument);
                plan.detail = "sCacheFolder must be an absolute path";
            } else if (!data.empty() && IsUnder(root, data)) {
                // Lesson usvfs-copy-crash: never write under Data (MO2's virtual file system).
                plan.error = std::make_error_code(std::errc::permission_denied);
                plan.detail = "the cache folder may not lie under the game's Data folder";
            } else {
                plan.candidates.push_back(root);
            }
            return plan;
        }
        // A menu's "Custom folder" picked before a folder was typed: not a choice of folder yet, so the default rather than no cache.
        plan.note = "iCacheLocation=2 and sCacheFolder is empty: the cache stays beside the game";
        location = static_cast<int>(CacheLocation::BesideGame);
    }
    const auto local = localAppData.empty() ? fs::path() : localAppData / CacheFolderName(vr);
    if (location == static_cast<int>(CacheLocation::LocalAppData)) {
        if (local.empty()) {
            plan.error = std::make_error_code(std::errc::no_such_file_or_directory);
            plan.detail = "no LocalAppData folder";
        } else {
            plan.candidates.push_back(local);
        }
        return plan;
    }
    // Beside the game (0, and any other number): its own folder next to Data, never inside it, then local app data.
    if (!data.empty() && data.has_parent_path()) plan.candidates.push_back(data.parent_path() / kBesideGameCacheFolder);
    if (!local.empty()) plan.candidates.push_back(local);
    if (plan.candidates.empty()) {
        plan.error = std::make_error_code(std::errc::no_such_file_or_directory);
        plan.detail = "neither the game's folder nor LocalAppData is known";
    }
    return plan;
}

namespace {
// The folder each choice found first in this process (see Paths.h). Never freed: the plugin may resolve until the process ends.
struct ChosenRoot {
    int location;
    std::wstring folder;
    bool vr;
    fs::path data, root;
};
std::mutex g_chosenLock;
std::vector<ChosenRoot>* g_chosen = new std::vector<ChosenRoot>();

// Creates the folder and proves it takes a new file. Empty detail on success.
std::error_code PrepareRoot(const fs::path& root, std::string& detail) {
    std::error_code error;
    fs::create_directories(root, error);
    if (error) {
        detail = "cannot create " + Utf8(root);
        return error;
    }
    if (const auto probe = ProbeWritable(root)) {
        detail = "cannot write in " + Utf8(root);
        return probe;
    }
    return {};
}
}  // namespace

CacheRootResult ResolveCacheRoot(int location, std::wstring_view customFolder) {
    const auto host = HostVersion();
    return ResolveCacheRoot(location, customFolder, host && IsVR(Identify(*host)), GameDataFolder());
}

CacheRootResult ResolveCacheRoot(int location, std::wstring_view customFolder, bool vr, const fs::path& data) {
    CacheRootResult result;
    // %MO2%, %VORTEX% and environment variables in a custom folder (ModManagerFolders.h). One that cannot be resolved: local app data,
    // never a folder made from the text as it stands (it could land anywhere, Data included).
    std::wstring expanded;
    std::string variables;
    if (location == static_cast<int>(CacheLocation::Custom) && customFolder.find(L'%') != std::wstring_view::npos) {
        auto dataDir = data;
        if (!dataDir.empty() && !dataDir.has_filename()) dataDir = dataDir.parent_path();
        const auto e = mod_folders::ExpandHere(customFolder, dataDir.empty() ? fs::path() : dataDir.parent_path(), dataDir);
        if (!e.problem.empty()) {
            variables = std::format("sCacheFolder {}: {}; local app data instead", Utf8(customFolder), e.problem);
            location = static_cast<int>(CacheLocation::LocalAppData);
        } else {
            expanded = e.text;
            customFolder = expanded;
            for (const auto& how : e.how) variables += (variables.empty() ? "" : "; ") + how;
        }
    }
    const auto plan = PlanCacheRoot(location, customFolder, vr, data, LocalAppDataFolder());
    result.note = plan.note;
    if (!variables.empty()) result.note = variables + (result.note.empty() ? std::string() : "; " + result.note);
    if (plan.error) {
        result.error = plan.error;
        result.detail = plan.detail;
        return result;
    }
    std::scoped_lock lock(g_chosenLock);
    for (const auto& chosen : *g_chosen) {
        if (chosen.location != location || chosen.folder != customFolder || chosen.vr != vr || chosen.data != data) continue;
        result.error = PrepareRoot(chosen.root, result.detail);
        if (!result.error) result.path = chosen.root;
        return result;
    }
    std::string failures;
    for (const auto& candidate : plan.candidates) {
        std::string detail;
        const auto error = PrepareRoot(candidate, detail);
        if (!error) {
            if (!failures.empty()) result.note += std::format("{}{}; using {}", result.note.empty() ? "" : "; ", failures, Utf8(candidate));
            result.error.clear();  // an earlier folder's failure is only the note's now
            result.path = candidate;
            g_chosen->push_back({location, std::wstring(customFolder), vr, data, candidate});
            return result;
        }
        failures += std::format("{}{} (error {})", failures.empty() ? "" : "; ", detail, error.value());
        result.error = error;
    }
    result.detail = failures;
    return result;
}

bool IsUnder(const fs::path& path, const fs::path& folder) {
    std::error_code error;
    auto a = fs::absolute(path, error).lexically_normal();
    if (error) return false;
    auto b = fs::absolute(folder, error).lexically_normal();
    if (error) return false;
    auto ia = a.begin();
    for (auto ib = b.begin(); ib != b.end(); ++ib, ++ia) {
        if (ib->empty()) continue;  // trailing separator
        if (ia == a.end()) return false;
        if (Lower(ia->native()) != Lower(ib->native())) return false;
    }
    return true;
}

fs::path GameDataFolder() {
    const auto host = HostPath();
    if (host.empty()) return {};
    return fs::path(host).parent_path() / L"Data";
}

}  // namespace fobj
