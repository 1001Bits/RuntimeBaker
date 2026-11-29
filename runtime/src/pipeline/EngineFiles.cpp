// Faster Objects FO4: the engine's load order, as plain data.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/EngineFiles.h"

#include "core/Hooks.h"
#include "core/Paths.h"

#include <cstring>
#include <format>
#include <unordered_map>

namespace fobj::pipeline {
namespace {
constexpr std::size_t kMaxListNodes = 64 * 1024;  // inactive plugins are in the list too
}

bool CheckFileOrder(std::span<const EngineFile> walk, std::span<const std::string> full, std::span<const std::string> light, std::string* why) {
    const auto fail = [&](std::string text) {
        if (why) *why = std::move(text);
        return false;
    };
    if (full.empty() || Lower(full.front()) != "fallout4.esm") return fail("the first compiled file is not Fallout4.esm");
    std::size_t nextFull = 0, nextLight = 0;
    for (const auto& file : walk) {
        if (file.light) {
            if (nextLight >= light.size() || file.name != light[nextLight] || file.lightIndex != nextLight)
                return fail(std::format("light file {} is not the engine's light file {}", file.name, nextLight));
            ++nextLight;
        } else {
            if (nextFull >= full.size() || file.name != full[nextFull] || file.compileIndex != nextFull)
                return fail(std::format("file {} is not the engine's file {}", file.name, nextFull));
            ++nextFull;
        }
    }
    if (nextFull != full.size() || nextLight != light.size())
        return fail(std::format("the file list holds {} of {} compiled files and {} of {} light files", nextFull, full.size(), nextLight, light.size()));
    return true;
}

std::vector<EngineFile> ReadEngineFiles(std::uintptr_t handler, std::string* why) noexcept {
    std::vector<EngineFile> out;
    const auto fail = [&](std::string_view text) {
        try {
            if (why) *why = text;
        } catch (...) {
        }
        out.clear();
        return out;
    };
    try {
        if (!handler || !IsReadable(handler, kHandlerSize)) return fail("the data handler cannot be read");
        const auto readPointer = [](std::uintptr_t at) {
            std::uintptr_t v = 0;
            std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
            return v;
        };
        const auto readU32 = [](std::uintptr_t at) {
            std::uint32_t v = 0;
            std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
            return v;
        };
        const auto fullCount = readU32(handler + kHandlerFullCount), lightCount = readU32(handler + kHandlerLightCount);
        if (fullCount == 0 || fullCount > 0xFF || lightCount > 4096) return fail("implausible file counts");
        const auto fullData = readPointer(handler + kHandlerFull), lightData = lightCount ? readPointer(handler + kHandlerLight) : 0;
        if (!IsReadable(fullData, std::size_t(fullCount) * 8) || (lightCount && !IsReadable(lightData, std::size_t(lightCount) * 8))) return fail("the file arrays cannot be read");

        const auto readFile = [&](std::uintptr_t file, EngineFile& row) {
            if (!file || !IsReadable(file, kFileSize)) return false;
            const auto* name = reinterpret_cast<const char*>(file + kFileName);
            const auto length = strnlen(name, 260);
            if (length == 0 || length >= 260) return false;
            for (std::size_t i = 0; i < length; ++i)
                if (static_cast<unsigned char>(name[i]) < 0x20) return false;
            row.name.assign(name, length);
            std::memcpy(&row.compileIndex, reinterpret_cast<const void*>(file + kFileCompileIndex), sizeof row.compileIndex);
            std::memcpy(&row.lightIndex, reinterpret_cast<const void*>(file + kFileLightIndex), sizeof row.lightIndex);
            return true;
        };
        std::unordered_map<std::uintptr_t, bool> compiled;  // file -> light
        std::vector<std::string> fullNames, lightNames;
        for (std::uint32_t i = 0; i < fullCount; ++i) {
            const auto file = readPointer(fullData + std::size_t(i) * 8);
            EngineFile row;
            if (!readFile(file, row)) return fail("a compiled file cannot be read");
            compiled.emplace(file, false);
            fullNames.push_back(std::move(row.name));
        }
        for (std::uint32_t i = 0; i < lightCount; ++i) {
            const auto file = readPointer(lightData + std::size_t(i) * 8);
            EngineFile row;
            if (!readFile(file, row)) return fail("a light file cannot be read");
            compiled.emplace(file, true);
            lightNames.push_back(std::move(row.name));
        }
        // The engine's walk: an empty head with no next ends it.
        auto node = handler + kHandlerFiles;
        for (std::size_t steps = 0; node; ++steps) {
            if (steps > kMaxListNodes || !IsReadable(node, 16)) return fail("the file list cannot be walked");
            const auto value = readPointer(node);
            const auto next = readPointer(node + 8);
            if (!value && !next) break;
            if (const auto it = compiled.find(value); it != compiled.end()) {
                EngineFile row;
                if (!readFile(value, row)) return fail("a listed file cannot be read");
                row.light = it->second;
                out.push_back(std::move(row));
            }
            node = next;
        }
        std::string detail;
        if (!CheckFileOrder(out, fullNames, lightNames, &detail)) return fail(detail);
    } catch (const std::exception& error) {
        return fail(error.what());
    } catch (...) {
        return fail("unknown error");
    }
    return out;
}

}  // namespace fobj::pipeline
