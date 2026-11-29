// Faster Objects FO4: runtime identification.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Runtime.h"

#include <Windows.h>

#include <format>
#include <vector>

namespace fobj {

std::string GameVersion::ToString() const { return std::format("{}.{}.{}.{}", major, minor, build, sub); }

Runtime Identify(const GameVersion& v) noexcept {
    if (v == GameVersion{1, 10, 163, 0}) return Runtime::OG_1_10_163;
    if (v == GameVersion{1, 10, 984, 0}) return Runtime::NG_1_10_984;
    if (v == GameVersion{1, 11, 191, 0}) return Runtime::AE_1_11_191;
    if (v == GameVersion{1, 11, 221, 0}) return Runtime::AE_1_11_221;
    if (v == GameVersion{1, 11, 240, 0}) return Runtime::AE_1_11_240;
    if (v == GameVersion{1, 2, 72, 0}) return Runtime::VR_1_2_72;  // Fallout4VR.exe; no flat build has this number
    return Runtime::Unsupported;
}

std::string_view RuntimeName(Runtime runtime) noexcept {
    switch (runtime) {
    case Runtime::OG_1_10_163: return "OG 1.10.163";
    case Runtime::NG_1_10_984: return "NG 1.10.984";
    case Runtime::AE_1_11_191: return "AE 1.11.191";
    case Runtime::AE_1_11_221: return "AE 1.11.221";
    case Runtime::AE_1_11_240: return "AE 1.11.240";
    case Runtime::VR_1_2_72: return "VR 1.2.72";
    default: return "unsupported";
    }
}

std::wstring_view GameFolderName(Runtime runtime) noexcept { return IsVR(runtime) ? L"Fallout4VR" : L"Fallout4"; }

std::optional<GameVersion> ReadFileVersion(const std::wstring& path) noexcept {
    try {
        DWORD ignored = 0;
        const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
        if (!size) return std::nullopt;
        std::vector<std::byte> block(size);
        if (!GetFileVersionInfoW(path.c_str(), 0, size, block.data())) return std::nullopt;
        VS_FIXEDFILEINFO* info = nullptr;
        UINT length = 0;
        if (!VerQueryValueW(block.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info || length < sizeof(*info))
            return std::nullopt;
        return GameVersion{HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
                           LOWORD(info->dwFileVersionLS)};
    } catch (...) {
        return std::nullopt;
    }
}

std::wstring HostPath() {
    std::wstring path(512, L'\0');
    for (;;) {
        const DWORD written = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (written == 0) return {};
        if (written < path.size()) {
            path.resize(written);
            return path;
        }
        path.resize(path.size() * 2);  // long paths (\\?\ prefixes, deep MO2 instance folders)
    }
}

std::optional<GameVersion> HostVersion() noexcept {
    try {
        const auto path = HostPath();
        return path.empty() ? std::nullopt : ReadFileVersion(path);
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace fobj
