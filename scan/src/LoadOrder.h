// Faster Objects FO4 scanner: which plugins, in which order, and how their local form ids map to engine ids.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "Records.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace fobj::scan {

struct PluginEntry {
    std::string name;  // file name, UTF-8, as the load order writes it
    std::filesystem::path path;
};

// The seven masters the engine loads first, in engine order, whether or not plugins.txt lists them.
const std::vector<std::string>& ImplicitMasters();
// Fallout 4 VR's two (Fallout4.esm, Fallout4_VR.esm): its DLC, if any, load from plugins.txt like any other plugin.
const std::vector<std::string>& ImplicitMastersVR();
// The implicit masters of the game whose Data folder this is: VR's when Fallout4_VR.esm is there (only the VR game ships it).
const std::vector<std::string>& ImplicitMastersFor(const std::filesystem::path& dataFolder);
bool IsVanillaPlugin(std::string_view lowerName);

// The `Name|absolute path` list the Python census reads (# comments; an optional leading '*' is dropped).
bool ReadExplicitList(const std::filesystem::path& file, std::vector<PluginEntry>& out, std::string* error) noexcept;

// The engine's active set: implicit masters that exist in `data`, then the Creation Club list (Fallout4.ccc, optional),
// then the '*' lines of plugins.txt, then masters (ESM flag or .esm/.esl) moved in front of the rest in a stable
// partition. A listed plugin that is not on disk is dropped with a warning (the engine skips it too).
struct PluginsTxtRequest {
    std::filesystem::path pluginsTxt;  // %LOCALAPPDATA%\Fallout4\plugins.txt, or MO2's profile copy
    std::filesystem::path dataFolder;
    std::filesystem::path cccFile;     // optional Fallout4.ccc
};
bool BuildLoadOrder(const PluginsTxtRequest& request, std::vector<PluginEntry>& out, std::vector<std::string>& warnings,
                    std::string* error) noexcept;

// plugins.txt text -> active names, in file order. UTF-8 (with or without a BOM), else the ANSI code page.
std::vector<std::string> ParsePluginsTxt(std::string_view text);

// Load-order slots. Full plugins take index 00..FD in order; light plugins share FE with a 12 bit slot, so a light form is
// FE sss iii and only the low 12 bits of its local id count.
struct FormSlot {
    u32 top = 0;        // the high byte for a full plugin, 0xFE for a light one
    u32 lightSlot = 0;
    bool light = false;
    u32 Compose(u32 local) const noexcept {
        return light ? (0xFE000000u | (lightSlot << 12) | (local & 0xFFFu)) : ((top << 24) | (local & 0xFFFFFFu));
    }
};

class FormMap {
public:
    // False when the order does not fit the id space (more than 254 full or 4096 light plugins).
    bool Assign(const std::vector<bool>& lightFlags, std::string* error);
    const FormSlot& Slot(std::size_t file) const noexcept { return slots_[file]; }
    // The file an engine id belongs to, or -1.
    int FileOf(u32 id) const noexcept {
        const u32 top = id >> 24;
        if (top == 0xFE) return lightFiles_[(id >> 12) & 0xFFF];
        return fullFiles_[top];
    }
    // The position-based id the Python census prints: (list index << 24) | low bits.
    u32 Positional(u32 id) const noexcept {
        const int f = id ? FileOf(id) : 0;
        if (f < 0) return id;
        return (static_cast<u32>(f) << 24) | (id >> 24 == 0xFE ? id & 0xFFFu : id & 0xFFFFFFu);
    }

private:
    std::vector<FormSlot> slots_;
    int fullFiles_[256];
    std::vector<int> lightFiles_ = std::vector<int>(4096, -1);
};

}  // namespace fobj::scan
