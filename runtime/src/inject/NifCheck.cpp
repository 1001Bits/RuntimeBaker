// Faster Objects FO4: load-time check of a baked _OC.nif.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "inject/NifCheck.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <vector>

namespace fobj::inject {
namespace {
constexpr std::array<std::string_view, 13> kWhitelist{"NiNode", "BSFadeNode", "BSTriShape", "BSMeshLODTriShape",
                                                      "BSPackedCombinedGeomDataExtra", "BSPackedCombinedSharedGeomDataExtra",
                                                      "BSLightingShaderProperty", "BSEffectShaderProperty", "BSShaderTextureSet",
                                                      "NiAlphaProperty", "BSXFlags", "bhkNPCollisionObject", "bhkPhysicsSystem"};
constexpr std::string_view kPrefix = "Gamebryo File Format";

class Reader {
public:
    explicit Reader(std::span<const std::byte> bytes) : b_(bytes) {}
    bool Seek(std::size_t p) noexcept {
        if (p > b_.size()) return Fail();
        p_ = p;
        return true;
    }
    template <class T>
    bool Get(T& out) noexcept {
        if (failed_ || b_.size() - p_ < sizeof(T)) return Fail();
        std::memcpy(&out, b_.data() + p_, sizeof(T));
        p_ += sizeof(T);
        return true;
    }
    bool Skip(std::size_t n) noexcept {
        if (failed_ || b_.size() - p_ < n) return Fail();
        p_ += n;
        return true;
    }
    bool Text(std::size_t n, std::string_view& out) noexcept {
        if (failed_ || b_.size() - p_ < n) return Fail();
        out = {reinterpret_cast<const char*>(b_.data()) + p_, n};
        p_ += n;
        return true;
    }
    std::size_t Pos() const noexcept { return p_; }
    bool Failed() const noexcept { return failed_; }

private:
    bool Fail() noexcept {
        failed_ = true;
        return false;
    }
    std::span<const std::byte> b_;
    std::size_t p_{0};
    bool failed_{false};
};

NifCheckResult Bad(std::string why) {
    NifCheckResult r;
    r.detail = std::move(why);
    return r;
}

// The material class the engine builds for a flag set (BSShaderData::SetupDataLightingShader, OG 0x1427BE6F0). The renderer picks
// its technique from the flags and reads the material as that class without looking at its type: BSLightingShaderProperty::
// MakeValidForRendering (OG 0x1427CCB70) takes the environment map flag and reads a texture at +0xC0, past the end of a type 0
// material. The same rule as baker/src/Baker.cpp LightingTypeFromFlags; 176,569 vanilla files have no exception.
std::uint32_t LightingTypeFromFlags(std::uint32_t f1, std::uint32_t f2) noexcept {
    if (f1 & (1u << 17)) return 16;  // eye
    if (f1 & (1u << 7)) return 1;    // environment map
    if (f2 & (1u << 6)) return 2;    // glow map
    if (f1 & (1u << 10)) return 4;   // face
    if (f1 & (1u << 21)) return 5;   // skin tint
    if (f1 & (1u << 18)) return 6;   // hair tint
    if (f2 & (1u << 24)) return 11;  // multi-layer parallax
    return 0;
}

// Techniques that read a material class or vertex data a static chunk never has (BSLightingShaderProperty::DetermineBaseTechnique,
// OG 0x1427CD520): skinned, multi-texture landscape, eye; landscape LOD, multi-layer parallax. No vanilla chunk has one.
constexpr std::uint32_t kF1NotStatic = (1u << 1) | (1u << 14) | (1u << 17);
constexpr std::uint32_t kF2NotStatic = (1u << 1) | (1u << 14) | (1u << 24);

// Bytes after the wetness block by type (BS stream 130; each material class's LoadBinary).
std::optional<std::uint32_t> LightingTypeBytes(std::uint32_t type) noexcept {
    switch (type) {
    case 0: case 2: case 4: return 0;
    case 1: return 6;    // env map scale, use SSR, wetness use SSR
    case 5: return 16;   // skin tint colour and alpha
    case 6: return 12;   // hair tint colour
    default: return std::nullopt;
    }
}

// One BSLightingShaderProperty block. Empty when it is fine.
std::string CheckLightingBlock(std::span<const std::byte> block) {
    Reader r(block);
    std::uint32_t type = 0, extras = 0, f1 = 0, f2 = 0;
    std::int32_t name = 0, controller = 0;
    r.Get(type);
    r.Get(name);
    r.Get(extras);
    if (r.Failed() || extras > block.size() / 4) return "truncated header";
    r.Skip(std::size_t(extras) * 4);
    r.Get(controller);
    r.Get(f1);
    r.Get(f2);
    if (r.Failed()) return "truncated flags";
    if ((f1 & kF1NotStatic) != 0 || (f2 & kF2NotStatic) != 0) return std::format("flags {:08X} {:08X} select a technique a static chunk cannot have", f1, f2);
    if (const auto want = LightingTypeFromFlags(f1, f2); type != want) return std::format("type {} disagrees with flags {:08X} {:08X} (they need type {})", type, f1, f2, want);
    const auto typeBytes = LightingTypeBytes(type);
    if (!typeBytes) return std::format("type {} has no known layout", type);
    // UV 16, texture set 4, emissive 16, wet material 4, clamp 4, alpha 4, refraction 4, smoothness 4, specular 12 + 4, subsurface 4.
    r.Skip(16 + 4 + 16 + 4 + 4 + 4 + 4 + 4 + 12 + 4 + 4);
    float rim = 0.0f;
    r.Get(rim);
    if (rim == std::numeric_limits<float>::max()) r.Skip(4);  // backlight power
    r.Skip(4 + 4 + 24 + *typeBytes);                          // grayscale, fresnel, wetness, the type's bytes
    if (r.Failed() || r.Pos() != block.size()) return std::format("{} bytes are not the size of type {}", block.size(), type);
    return {};
}

NifCheckResult Check(std::span<const std::byte> bytes) {
    if (bytes.size() < kPrefix.size() || std::memcmp(bytes.data(), kPrefix.data(), kPrefix.size()) != 0) return Bad("not a NIF");
    const auto* first = bytes.data();
    const auto* newline = std::find(first, first + bytes.size(), static_cast<std::byte>('\n'));
    if (newline == first + bytes.size()) return Bad("no header line");
    Reader r(bytes);
    r.Seek(static_cast<std::size_t>(newline - first) + 1);
    std::uint32_t version = 0, user = 0, blocks = 0, bs = 0;
    std::uint8_t endian = 0;
    r.Get(version);
    r.Get(endian);
    r.Get(user);
    r.Get(blocks);
    r.Get(bs);
    if (r.Failed()) return Bad("truncated header");
    if (version != 0x14020007 || endian != 1 || bs != 130) return Bad(std::format("version {:08X}/{} is not the Fallout 4 format", version, bs));
    if (blocks == 0 || blocks > 1000000) return Bad(std::format("implausible block count {}", blocks));
    for (int i = 0; i < 4; ++i) {  // author, process script, export script, max filepath: u8 length + text
        std::uint8_t n = 0;
        if (!r.Get(n) || !r.Skip(n)) return Bad("truncated export info");
    }
    std::uint16_t typeCount = 0;
    if (!r.Get(typeCount) || typeCount == 0) return Bad("no block types");
    std::vector<bool> allowed(typeCount, false);
    std::vector<bool> rootable(typeCount, false);
    std::vector<std::string> names(typeCount);
    for (std::uint16_t i = 0; i < typeCount; ++i) {
        std::uint32_t n = 0;
        std::string_view name;
        if (!r.Get(n) || n > 256 || !r.Text(n, name)) return Bad("truncated type table");
        allowed[i] = std::find(kWhitelist.begin(), kWhitelist.end(), name) != kWhitelist.end();
        rootable[i] = name == "NiNode" || name == "BSFadeNode";
        names[i] = name;
    }
    std::vector<std::uint16_t> typeIndex(blocks);
    for (auto& t : typeIndex) {
        if (!r.Get(t)) return Bad("truncated block types");
        const auto index = static_cast<std::uint16_t>(t & 0x7FFF);
        if (index >= typeCount) return Bad("block type index out of range");
        if (!allowed[index]) return Bad(std::format("block type {} is not in the whitelist", names[index]));
        t = index;
    }
    std::uint64_t blockBytes = 0;
    std::vector<std::uint32_t> sizes(blocks);
    for (std::uint32_t i = 0; i < blocks; ++i) {
        std::uint32_t size = 0;
        if (!r.Get(size)) return Bad("truncated block sizes");
        blockBytes += size;
        sizes[i] = size;
    }
    std::uint32_t strings = 0, maxString = 0;
    if (!r.Get(strings) || !r.Get(maxString) || strings > 10000000) return Bad("truncated string table");
    for (std::uint32_t i = 0; i < strings; ++i) {
        std::uint32_t n = 0;
        if (!r.Get(n) || !r.Skip(n)) return Bad("truncated string table");
    }
    std::uint32_t groups = 0;
    if (!r.Get(groups) || groups > 1000000 || !r.Skip(std::size_t(groups) * 4)) return Bad("truncated groups");
    const std::size_t blocksStart = r.Pos();
    if (blockBytes > bytes.size() || !r.Skip(static_cast<std::size_t>(blockBytes))) return Bad("block sizes run past the file");
    std::size_t at = blocksStart;
    for (std::uint32_t i = 0; i < blocks; ++i) {
        const std::string& type = names[typeIndex[i]];
        const auto block = bytes.subspan(at, sizes[i]);
        at += sizes[i];
        if (type == "BSLightingShaderProperty") {
            if (const auto why = CheckLightingBlock(block); !why.empty()) return Bad(std::format("lighting shader block {}: {}", i, why));
        } else if (type == "BSShaderTextureSet") {
            std::uint32_t count = 0;
            if (block.size() < 4) return Bad(std::format("texture set block {}: truncated", i));
            std::memcpy(&count, block.data(), 4);
            if (count != 10) return Bad(std::format("texture set block {}: {} names instead of 10", i, count));
        }
    }
    std::uint32_t roots = 0;
    if (!r.Get(roots)) return Bad("no footer");
    if (roots != 1) return Bad(std::format("{} roots instead of 1", roots));
    std::int32_t root = -1;
    if (!r.Get(root) || root < 0 || static_cast<std::uint32_t>(root) >= blocks) return Bad("root out of range");
    if (!rootable[typeIndex[static_cast<std::size_t>(root)]]) return Bad("the root is not a node");
    if (r.Pos() != bytes.size()) return Bad(std::format("{} stray bytes after the footer", bytes.size() - r.Pos()));
    NifCheckResult ok;
    ok.ok = true;
    ok.blocks = blocks;
    return ok;
}
}  // namespace

NifCheckResult CheckOcNif(std::span<const std::byte> bytes) noexcept {
    try {
        return Check(bytes);
    } catch (...) {
        return NifCheckResult{};
    }
}

std::span<const std::string_view> OcBlockWhitelist() noexcept { return kWhitelist; }

}  // namespace fobj::inject
