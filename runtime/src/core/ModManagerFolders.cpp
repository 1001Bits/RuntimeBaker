// Runtime Baker: the variables of sCacheFolder (ModManagerFolders.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/ModManagerFolders.h"

#include "core/Paths.h"

#include <Windows.h>
#include <TlHelp32.h>

#include <cwctype>
#include <fstream>
#include <iterator>
#include <optional>

namespace fobj::mod_folders {
namespace fs = std::filesystem;
namespace {

bool EqualsI(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    return true;
}

std::optional<fs::path> ProcessImage(DWORD pid) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return std::nullopt;
    std::wstring buffer(32768, L'\0');
    DWORD size = static_cast<DWORD>(buffer.size());
    const BOOL ok = QueryFullProcessImageNameW(process, 0, buffer.data(), &size);
    CloseHandle(process);
    if (!ok) return std::nullopt;
    buffer.resize(size);
    return fs::path(buffer);
}

// The ModOrganizer.exe that started this process (directly, or through f4se_loader, which may have exited) first, then every other one
// running.
std::vector<fs::path> ModOrganizers(bool& parentFound) {
    std::vector<fs::path> out;
    parentFound = false;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    std::vector<PROCESSENTRY32W> all;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Process32FirstW(snap, &entry); ok; ok = Process32NextW(snap, &entry)) all.push_back(entry);
    CloseHandle(snap);
    const auto find = [&](DWORD pid) -> const PROCESSENTRY32W* {
        for (const auto& p : all)
            if (p.th32ProcessID == pid) return &p;
        return nullptr;
    };
    DWORD pid = GetCurrentProcessId();
    for (int depth = 0; depth < 6; ++depth) {
        const auto* self = find(pid);
        const auto* parent = self ? find(self->th32ParentProcessID) : nullptr;
        if (!parent) break;
        if (EqualsI(parent->szExeFile, L"ModOrganizer.exe")) {
            if (auto image = ProcessImage(parent->th32ProcessID)) {
                out.push_back(*image);
                parentFound = true;
            }
            break;
        }
        pid = parent->th32ProcessID;
    }
    for (const auto& p : all)
        if (EqualsI(p.szExeFile, L"ModOrganizer.exe"))
            if (auto image = ProcessImage(p.th32ProcessID); image && (out.empty() || *image != out.front())) out.push_back(*image);
    return out;
}

std::wstring CurrentInstanceName() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Mod Organizer Team\\Mod Organizer", 0, KEY_READ, &key) != ERROR_SUCCESS) return {};
    wchar_t buffer[512]{};
    DWORD size = sizeof(buffer) - sizeof(wchar_t), type = 0;
    std::wstring name;
    if (RegQueryValueExW(key, L"CurrentInstance", nullptr, &type, reinterpret_cast<LPBYTE>(buffer), &size) == ERROR_SUCCESS && type == REG_SZ) name = buffer;
    RegCloseKey(key);
    return name;
}

std::wstring Environment(std::wstring_view name) {
    if (name.empty()) return {};
    const std::wstring key(name);
    const DWORD need = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (!need) return {};
    std::wstring value(need, L'\0');
    const DWORD got = GetEnvironmentVariableW(key.c_str(), value.data(), need);
    if (!got || got >= need) return {};
    value.resize(got);
    return value;
}

std::string ReadAll(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// An instance's folder (portable: beside ModOrganizer.exe; else the global one last selected), its base folder (base_directory, or the
// instance folder) and the game folder it manages.
struct Instance {
    fs::path instanceDir, baseDir, gameDir;
};
std::optional<Instance> InstanceOf(const fs::path& exe) {
    std::error_code e;
    const auto exeDir = exe.parent_path();
    const auto name = CurrentInstanceName();
    Instance i;
    if (fs::exists(exeDir / L"portable.txt", e) || (name.empty() && fs::exists(exeDir / L"ModOrganizer.ini", e))) {
        i.instanceDir = exeDir;
    } else {
        const auto local = Environment(L"LOCALAPPDATA");
        if (local.empty() || name.empty()) return std::nullopt;
        i.instanceDir = fs::path(local) / L"ModOrganizer" / name;
    }
    const auto text = ReadAll(i.instanceDir / L"ModOrganizer.ini");
    if (text.empty()) return std::nullopt;
    const auto resolve = [&](const fs::path& p) { return (p.empty() || p.is_absolute() ? p : i.instanceDir / p).lexically_normal().make_preferred(); };
    const auto base = Mo2IniPath(text, "Settings", "base_directory");
    i.baseDir = base.empty() ? i.instanceDir.lexically_normal().make_preferred() : resolve(base);
    i.gameDir = resolve(Mo2IniPath(text, "General", "gamePath"));
    return i;
}

// %MO2%: the base folder of the instance that runs this game. Only under MO2's virtual file system (usvfs in the process); the instance
// that manages this game folder wins, else the one that started the process.
Found Mo2(const fs::path& gameDir) {
    if (!GetModuleHandleW(L"usvfs_x64.dll")) return {{}, "not started from Mod Organizer 2"};
    bool parentFound = false;
    const auto exes = ModOrganizers(parentFound);
    if (exes.empty()) return {{}, "no running Mod Organizer 2 was found"};
    std::optional<Instance> parent;
    std::error_code e;
    for (std::size_t n = 0; n < exes.size(); ++n) {
        const auto instance = InstanceOf(exes[n]);
        if (!instance) continue;
        if (n == 0 && parentFound) parent = instance;
        if (!gameDir.empty() && fs::equivalent(instance->gameDir, gameDir, e))
            return {instance->baseDir, "the Mod Organizer 2 instance in " + Utf8(instance->instanceDir) + ", which manages this game"};
    }
    if (parent) return {parent->baseDir, "the Mod Organizer 2 instance in " + Utf8(parent->instanceDir) + ", which started the game"};
    return {{}, "no Mod Organizer 2 instance manages " + Utf8(gameDir)};
}

// %VORTEX%: the staging folder Vortex names in the deployment manifests it writes into Data.
Found Vortex(const fs::path& dataDir) {
    std::error_code e;
    std::vector<fs::path> manifests{dataDir / L"vortex.deployment.json"};
    for (const auto& item : fs::directory_iterator(dataDir, e)) {
        const auto name = item.path().filename().wstring();
        if (name.size() > 22 && EqualsI(name.substr(0, 18), L"vortex.deployment.") && EqualsI(name.substr(name.size() - 5), L".json") &&
            !EqualsI(name, L"vortex.deployment.json"))
            manifests.push_back(item.path());
    }
    for (const auto& manifest : manifests) {
        const auto staging = VortexStagingPath(ReadAll(manifest));
        if (!staging.empty()) return {fs::path(staging).lexically_normal().make_preferred(), "Vortex's staging folder, from " + Utf8(manifest.filename())};
    }
    return {{}, "Vortex has not deployed this game (no vortex.deployment.json in Data)"};
}

void AppendUtf8(std::string& out, std::uint32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

int Hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace

std::wstring VortexStagingPath(std::string_view json) {
    for (std::size_t at = json.find("\"stagingPath\""); at != std::string_view::npos; at = json.find("\"stagingPath\"", at + 1)) {
        std::size_t i = at + 13;
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
        if (i >= json.size() || json[i] != ':') continue;
        ++i;
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
        if (i >= json.size() || json[i] != '"') continue;
        std::string value;
        bool closed = false;
        for (++i; i < json.size(); ++i) {
            const char c = json[i];
            if (c == '"') {
                closed = true;
                break;
            }
            if (c != '\\') {
                value += c;
                continue;
            }
            if (++i >= json.size()) break;
            switch (json[i]) {
            case 'n': value += '\n'; break;
            case 't': value += '\t'; break;
            case 'r': value += '\r'; break;
            case 'b': value += '\b'; break;
            case 'f': value += '\f'; break;
            case 'u': {
                std::uint32_t code = 0;
                bool ok = i + 4 < json.size();
                for (int k = 1; ok && k <= 4; ++k) {
                    const int h = Hex(json[i + k]);
                    ok = h >= 0;
                    code = code * 16 + static_cast<std::uint32_t>(h < 0 ? 0 : h);
                }
                if (!ok) return {};
                i += 4;
                AppendUtf8(value, code);
                break;
            }
            default: value += json[i]; break;  // \" \\ \/
            }
        }
        if (closed && !value.empty()) return Wide(value);
    }
    return {};
}

std::wstring Mo2IniPath(std::string_view iniText, std::string_view section, std::string_view key) {
    std::string current;
    const std::string prefix = std::string(key) + "=";
    while (!iniText.empty()) {
        const auto end = iniText.find('\n');
        std::string line(iniText.substr(0, end));
        iniText.remove_prefix(end == std::string_view::npos ? iniText.size() : end + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 1 && line.front() == '[' && line.back() == ']') {
            current = line.substr(1, line.size() - 2);
        } else if (current == section && line.rfind(prefix, 0) == 0) {
            std::string value = line.substr(prefix.size());
            if (value.rfind("@ByteArray(", 0) == 0 && !value.empty() && value.back() == ')') value = value.substr(11, value.size() - 12);
            std::string plain;
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (value[i] == '\\' && i + 1 < value.size() && value[i + 1] == '\\') ++i;
                plain += value[i];
            }
            return Wide(plain);
        }
    }
    return {};
}

Expanded Expand(std::wstring_view text, const std::function<Found(std::wstring_view)>& special,
                const std::function<std::wstring(std::wstring_view)>& environment) {
    Expanded out;
    for (std::size_t at = 0; at < text.size();) {
        const auto open = text.find(L'%', at);
        const auto close = open == std::wstring_view::npos ? open : text.find(L'%', open + 1);
        if (close == std::wstring_view::npos) {
            out.text.append(text.substr(at));
            break;
        }
        out.text.append(text.substr(at, open - at));
        const auto name = text.substr(open + 1, close - open - 1);
        const auto label = "%" + Utf8(name) + "%";
        if (EqualsI(name, L"MO2") || EqualsI(name, L"VORTEX")) {
            const auto found = special(name);
            if (found.folder.empty()) {
                if (out.problem.empty()) out.problem = label + ": " + found.how;
            } else {
                out.text.append(found.folder.wstring());
                out.how.push_back(label + " is " + Utf8(found.folder) + " (" + found.how + ")");
            }
        } else {
            const auto value = name.empty() ? std::wstring() : environment(name);
            if (value.empty()) {
                if (out.problem.empty()) out.problem = label + ": no such environment variable";
            } else {
                out.text.append(value);
            }
        }
        at = close + 1;
    }
    return out;
}

Expanded ExpandHere(std::wstring_view text, const fs::path& gameDir, const fs::path& dataDir) {
    return Expand(
        text, [&](std::wstring_view name) { return EqualsI(name, L"MO2") ? Mo2(gameDir) : Vortex(dataDir); }, [](std::wstring_view name) { return Environment(name); });
}

}  // namespace fobj::mod_folders
