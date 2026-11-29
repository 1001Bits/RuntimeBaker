// Faster Objects FO4: the game's own INI settings (GameSettings.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/GameSettings.h"

#include "core/EngineSetting.h"
#include "core/Log.h"

#include <Windows.h>

#include <vector>

namespace fobj::game_settings {
namespace {

// The executable's sections from its PE header: the mapped image, so every section is readable at its virtual size.
std::vector<ImageSection> ExecutableSections() {
    std::vector<ImageSection> out;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return out;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return out;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) return out;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        const DWORD c = section->Characteristics;
        if (!(c & IMAGE_SCN_MEM_READ) || !section->Misc.VirtualSize) continue;
        ImageSection s;
        s.start = base + section->VirtualAddress;
        s.size = section->Misc.VirtualSize;
        s.writable = (c & IMAGE_SCN_MEM_WRITE) != 0 && !(c & IMAGE_SCN_MEM_EXECUTE);
        s.readOnly = !(c & IMAGE_SCN_MEM_WRITE) && !(c & IMAGE_SCN_MEM_EXECUTE);
        if (s.writable || s.readOnly) out.push_back(s);
    }
    return out;
}

}  // namespace

std::optional<bool> Bool(std::string_view name) noexcept {
    try {
        const auto sections = ExecutableSections();
        const std::uintptr_t value = FindSettingValue(sections, name);
        if (!value) {
            Log().Info("game setting {}: not found in the executable, taken as the engine's default", name);
            return std::nullopt;
        }
        const bool on = *reinterpret_cast<const volatile std::uint8_t*>(value) != 0;
        Log().Info("game setting {} = {}", name, on ? 1 : 0);
        return on;
    } catch (...) {
        return std::nullopt;
    }
}

bool SetBool(std::string_view name, bool value) noexcept {
    try {
        const std::uintptr_t address = FindSettingValue(ExecutableSections(), name);
        if (!address) {
            Log().Warn("game setting {}: not found in the executable, left as it is", name);
            return false;
        }
        auto* byte = reinterpret_cast<volatile std::uint8_t*>(address);
        *byte = value ? 1 : 0;
        const bool ok = (*byte != 0) == value;
        Log().Info("game setting {} set to {}{}", name, value ? 1 : 0, ok ? "" : " (did not hold)");
        return ok;
    } catch (...) {
        return false;
    }
}

}  // namespace fobj::game_settings
