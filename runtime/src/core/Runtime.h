// Faster Objects FO4: which game runtime this is. The version gate runs before anything else (lesson: Skyrim old DLLs
// crashed AE 1.7.104 until the version check ran first; checklist 19 "refuse unsupported versions first").
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace fobj {

struct GameVersion {
    std::uint16_t major{}, minor{}, build{}, sub{};
    friend constexpr bool operator==(const GameVersion&, const GameVersion&) = default;
    std::string ToString() const;
    // F4SE's packed form (major << 24 | minor << 16 | (build & 0xFFF) << 4 | (sub & 0xF)), as F4SE reports runtimeVersion.
    constexpr std::uint32_t Pack() const noexcept {
        return (std::uint32_t(major) & 0xFF) << 24 | (std::uint32_t(minor) & 0xFF) << 16 | (std::uint32_t(build) & 0xFFF) << 4 |
               (std::uint32_t(sub) & 0xF);
    }
    static constexpr GameVersion Unpack(std::uint32_t packed) noexcept {
        return {std::uint16_t(packed >> 24 & 0xFF), std::uint16_t(packed >> 16 & 0xFF), std::uint16_t(packed >> 4 & 0xFFF),
                std::uint16_t(packed & 0xF)};
    }
};

// Supported runtimes. Every one has an address table (Addresses.cpp); anything else is Unsupported and installs nothing.
// VR 1.2.72 (Fallout4VR.exe) is its own game: other save folder, plugins.txt folder and implicit masters, and F4SEVR as the loader.
enum class Runtime : std::uint8_t { Unsupported, OG_1_10_163, NG_1_10_984, AE_1_11_191, AE_1_11_221, AE_1_11_240, VR_1_2_72, Count };

Runtime Identify(const GameVersion& version) noexcept;
std::string_view RuntimeName(Runtime runtime) noexcept;  // "OG 1.10.163", ...
constexpr bool IsVR(Runtime runtime) noexcept { return runtime == Runtime::VR_1_2_72; }
// The game's folder name under My Games and %LOCALAPPDATA% (saves, F4SE logs, plugins.txt).
std::wstring_view GameFolderName(Runtime runtime) noexcept;
inline constexpr std::array<GameVersion, 6> kSupportedVersions{
    {{1, 10, 163, 0}, {1, 10, 984, 0}, {1, 11, 191, 0}, {1, 11, 221, 0}, {1, 11, 240, 0}, {1, 2, 72, 0}}};

// The version resource of a file (wide path), or nothing.
std::optional<GameVersion> ReadFileVersion(const std::wstring& path) noexcept;
// The host executable's path and version (the game, or the self test).
std::wstring HostPath();
std::optional<GameVersion> HostVersion() noexcept;

}  // namespace fobj
