// Faster Objects FO4: one of the engine's own INI settings, found by its name. A Setting object is { vtable, value at +8, name at
// +0x10 } (OG _dynamic_initializer_for__bUseCombinedObjects__ 0x1429CC570; the readers, TESObjectCELL::IsCombinedObjectRef and the
// rest, load +8, Ghidra og-inioff2/inioff3, 28 Nov 2026), and its name pointer is the address of its "name:Section" text in the
// read-only data. So the setting is the one object in the writable sections whose qword at +0x10 points at that text and whose
// vtable points into the read-only data: no address table row, the same on every game version. Pure: memory ranges in, an address out.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace fobj {

struct ImageSection {
    std::uintptr_t start{0};
    std::size_t size{0};
    bool writable{false};  // .data (and its zero-filled tail): where the Setting objects live
    bool readOnly{false};  // read-only, not executable (.rdata): where the texts and vtables are
};

inline constexpr std::size_t kSettingValueOffset = 8;
inline constexpr std::size_t kSettingNameOffset = 0x10;

// The address of the setting's value (the object + 8), or 0 when the text, or an object naming it, is not found exactly once.
// `name` is the engine's full key, "bUseCombinedObjects:General". Reads only inside the given sections.
std::uintptr_t FindSettingValue(std::span<const ImageSection> sections, std::string_view name) noexcept;

}  // namespace fobj
