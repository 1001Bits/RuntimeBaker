// Faster Objects FO4 scanner: load order.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "LoadOrder.h"

#include "PluginReader.h"
#include "core/Cache.h"
#include "core/Paths.h"

#include <Windows.h>

#include <algorithm>
#include <format>
#include <system_error>

namespace fobj::scan {
namespace fs = std::filesystem;
namespace {

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// UTF-8 when the bytes are valid UTF-8, else the ANSI code page (the launcher writes one, MO2 the other).
std::string ToUtf8(std::string_view line) {
    if (line.empty()) return {};
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line.data(), static_cast<int>(line.size()), nullptr, 0) > 0) return std::string(line);
    const int n = MultiByteToWideChar(CP_ACP, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_ACP, 0, line.data(), static_cast<int>(line.size()), wide.data(), n);
    return Utf8(std::wstring_view(wide));
}

template <class F>
void ForEachLine(std::string_view text, F&& f) {
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    while (!text.empty()) {
        const auto nl = text.find('\n');
        f(Trim(text.substr(0, nl)));
        if (nl == std::string_view::npos) break;
        text.remove_prefix(nl + 1);
    }
}

}  // namespace

const std::vector<std::string>& ImplicitMasters() {
    static const std::vector<std::string> names{"Fallout4.esm",      "DLCRobot.esm",      "DLCworkshop01.esm", "DLCCoast.esm",
                                                "DLCworkshop02.esm", "DLCworkshop03.esm", "DLCNukaWorld.esm"};
    return names;
}

const std::vector<std::string>& ImplicitMastersVR() {
    static const std::vector<std::string> names{"Fallout4.esm", "Fallout4_VR.esm"};
    return names;
}

const std::vector<std::string>& ImplicitMastersFor(const fs::path& dataFolder) {
    std::error_code e;
    return !dataFolder.empty() && fs::exists(dataFolder / L"Fallout4_VR.esm", e) ? ImplicitMastersVR() : ImplicitMasters();
}

bool IsVanillaPlugin(std::string_view lowerName) {
    for (const auto& n : ImplicitMasters()) {
        if (Lower(n) == lowerName) return true;
    }
    return false;
}

bool ReadExplicitList(const fs::path& file, std::vector<PluginEntry>& out, std::string* error) noexcept {
    try {
        const auto text = ReadWholeFile(file, 16u << 20);
        if (!text) {
            if (error) *error = std::format("cannot read load order list {}", Utf8(file));
            return false;
        }
        out.clear();
        bool bad = false;
        ForEachLine(*text, [&](std::string_view line) {
            if (line.empty() || line.front() == '#') return;
            const auto bar = line.find('|');
            if (bar == std::string_view::npos) {
                bad = true;
                return;
            }
            std::string_view name = Trim(line.substr(0, bar));
            while (!name.empty() && name.front() == '*') name.remove_prefix(1);
            out.push_back({std::string(name), fs::path(Wide(Trim(line.substr(bar + 1))))});
        });
        if (bad) {
            if (error) *error = std::format("{}: a line has no '|' between name and path", Utf8(file));
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return false;
}

std::vector<std::string> ParsePluginsTxt(std::string_view text) {
    std::vector<std::string> names;
    ForEachLine(text, [&](std::string_view line) {
        if (line.empty() || line.front() != '*') return;
        line.remove_prefix(1);
        line = Trim(line);
        if (!line.empty()) names.push_back(ToUtf8(line));
    });
    return names;
}

bool BuildLoadOrder(const PluginsTxtRequest& request, std::vector<PluginEntry>& out, std::vector<std::string>& warnings,
                    std::string* error) noexcept {
    try {
        out.clear();
        std::vector<std::string> names;
        const auto add = [&](const std::string& name) {
            const auto lower = Lower(name);
            for (const auto& have : names) {
                if (Lower(have) == lower) return;
            }
            names.push_back(name);
        };
        for (const auto& n : ImplicitMastersFor(request.dataFolder)) add(n);
        if (!request.cccFile.empty()) {
            std::error_code e;
            if (fs::exists(request.cccFile, e)) {
                const auto ccc = ReadWholeFile(request.cccFile, 1u << 20);
                if (ccc) {
                    ForEachLine(*ccc, [&](std::string_view line) {
                        if (!line.empty()) add(ToUtf8(line));
                    });
                }
            }
        }
        const auto text = ReadWholeFile(request.pluginsTxt, 16u << 20);
        if (!text) {
            if (error) *error = std::format("cannot read {}", Utf8(request.pluginsTxt));
            return false;
        }
        for (const auto& n : ParsePluginsTxt(*text)) add(n);
        std::vector<PluginEntry> masters, others;
        for (const auto& name : names) {
            const fs::path path = request.dataFolder / Wide(name);
            PluginHeader h;
            std::string why;
            if (!ReadPluginHeader(path, h, &why)) {
                // A CC list or an implicit master may name files that are not installed: not an error for the engine.
                warnings.push_back(std::format("plugin {} skipped: {}", name, why));
                continue;
            }
            (h.master ? masters : others).push_back({name, path});
        }
        out = std::move(masters);
        out.insert(out.end(), others.begin(), others.end());
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return false;
}

bool FormMap::Assign(const std::vector<bool>& lightFlags, std::string* error) {
    slots_.assign(lightFlags.size(), FormSlot{});
    std::fill(std::begin(fullFiles_), std::end(fullFiles_), -1);
    std::fill(lightFiles_.begin(), lightFiles_.end(), -1);
    u32 full = 0, light = 0;
    for (std::size_t i = 0; i < lightFlags.size(); ++i) {
        FormSlot& s = slots_[i];
        if (lightFlags[i]) {
            if (light >= 4096) {
                if (error) *error = "more than 4096 light plugins";
                return false;
            }
            s.light = true;
            s.top = 0xFE;
            s.lightSlot = light;
            lightFiles_[light++] = static_cast<int>(i);
        } else {
            if (full >= 0xFE) {
                if (error) *error = "more than 254 full plugins";
                return false;
            }
            s.top = full;
            fullFiles_[full++] = static_cast<int>(i);
        }
    }
    return true;
}

}  // namespace fobj::scan
