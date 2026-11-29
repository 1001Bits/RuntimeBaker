// Faster Objects FO4: plugin identity and the versions that enter cache keys.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <string_view>

namespace fobj {

inline constexpr std::string_view kPluginName = "RuntimeBaker";
// What players read (logs, the INI header, the menus); renamed from Faster Objects FO4 on 28 Nov 2026.
inline constexpr std::string_view kProductName = "Runtime Baker";
// The offline bake tool (tools/OfflineBake.cpp), shipped in Data\F4SE\Plugins\RuntimeBaker.
inline constexpr std::string_view kOfflineToolName = "RuntimeBakerOffline";
inline constexpr std::string_view kPluginAuthor = "Asciimov";
inline constexpr std::uint16_t kVersionMajor = 1, kVersionMinor = 0, kVersionPatch = 0;
inline constexpr std::string_view kVersionString = "1.0.0";

// Part of every cache key (lesson: code review "cache key lacked the baker version"): any change to what the baker
// writes, or to how a key is formed, bumps this, so old cache entries are never read as current ones.
inline constexpr std::uint32_t kBakerVersion = 2;
// The cache key format itself (Cache.cpp CacheKeyBuilder): bumped when the key text layout changes.
inline constexpr std::uint32_t kCacheKeyFormat = 1;

}  // namespace fobj
