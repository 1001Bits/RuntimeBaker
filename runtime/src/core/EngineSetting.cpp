// Faster Objects FO4: an engine INI setting found by its name (EngineSetting.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/EngineSetting.h"

#include <cstring>
#include <vector>

namespace fobj {
namespace {

bool InReadOnly(std::span<const ImageSection> sections, std::uintptr_t address) noexcept {
    for (const auto& s : sections)
        if (s.readOnly && address >= s.start && address - s.start < s.size) return true;
    return false;
}

}  // namespace

std::uintptr_t FindSettingValue(std::span<const ImageSection> sections, std::string_view name) noexcept {
    if (name.empty()) return 0;
    // The text with its terminating zero, wherever it starts in the read-only data.
    std::vector<std::uintptr_t> texts;
    for (const auto& s : sections) {
        if (!s.readOnly || s.size <= name.size()) continue;
        const auto* begin = reinterpret_cast<const char*>(s.start);
        const char* end = begin + s.size - name.size();  // the zero after the text must be inside the section too
        for (const char* p = begin; p < end;) {
            p = static_cast<const char*>(std::memchr(p, name.front(), static_cast<std::size_t>(end - p)));
            if (!p) break;
            if (std::memcmp(p, name.data(), name.size()) == 0 && p[name.size()] == '\0') texts.push_back(reinterpret_cast<std::uintptr_t>(p));
            ++p;
        }
    }
    if (texts.empty()) return 0;
    // The objects: an aligned qword equal to a text's address, 0x10 into an object whose first qword is a vtable in the read-only data.
    std::uintptr_t found = 0;
    std::size_t count = 0;
    for (const auto& s : sections) {
        if (!s.writable || s.size < kSettingNameOffset + sizeof(std::uintptr_t)) continue;
        const std::uintptr_t first = (s.start + kSettingNameOffset + 7) & ~std::uintptr_t{7};
        const std::uintptr_t last = s.start + s.size - sizeof(std::uintptr_t);
        for (std::uintptr_t at = first; at <= last; at += sizeof(std::uintptr_t)) {
            std::uintptr_t value;
            std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof value);
            bool match = false;
            for (const auto t : texts) match = match || value == t;
            if (!match) continue;
            const std::uintptr_t object = at - kSettingNameOffset;
            std::uintptr_t vtable;
            std::memcpy(&vtable, reinterpret_cast<const void*>(object), sizeof vtable);
            if (!InReadOnly(sections, vtable)) continue;
            found = object + kSettingValueOffset;
            ++count;
        }
    }
    return count == 1 ? found : 0;
}

}  // namespace fobj
