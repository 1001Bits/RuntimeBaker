// Faster Objects baker: BGSM / BGEM material reader (Fallout 4 and later versions).
// Layout as in ousnius Material-Editor (MaterialLib BaseMaterialFile.cs, BGSM.cs, BGEM.cs): strings are u32 length
// (including the NUL) + bytes, colours 3 x f32, bools 1 byte. A parse is accepted only when every byte is consumed.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace fobj::bake {

struct Material {
    bool effect = false;  // BGEM
    std::uint32_t version = 0;
    bool tileU = false, tileV = false;
    std::array<float, 4> uv{0.0f, 0.0f, 1.0f, 1.0f};  // offset u, v, scale u, v
    float alpha = 1.0f;
    bool blend = false;
    std::uint32_t srcBlend = 6, dstBlend = 7;  // NiAlphaProperty blend function enumeration
    std::uint8_t alphaTestRef = 0;
    bool editorAlphaRef = false;
    bool alphaTest = false, zwrite = false, ztest = false, ssr = false, wetSsr = false, decal = false, twoSided = false,
         decalNoFade = false, nonOccluder = false, refraction = false, refractionFalloff = false;
    float refractionPower = 0.0f;
    bool envMapping = false;  // version < 10
    float envMaskScale = 1.0f;
    bool grayscaleToPaletteColor = false;

    // BGSM textures; BGEM uses diffuse = base, greyscale, envmap, normal, envmapMask, specular, lighting, glow.
    std::string diffuse, normal, smoothSpec, greyscale, glow, wrinkles, specular, lighting, flow, envmap, envmapMask,
        innerLayer, displacement, distanceFieldAlpha;

    // BGSM
    bool rimLighting = false;
    float rimPower = 0.0f, backlightPower = 0.0f;
    bool subsurface = false;
    float subsurfaceRolloff = 0.0f;
    bool specularEnabled = false;
    std::array<float, 3> specularColor{};
    float specularMult = 0.0f, smoothness = 0.0f, fresnelPower = 0.0f;
    // Wet specular scale, specular power scale, specular min var, env map scale, fresnel power, metalness (-1: from the root).
    std::array<float, 6> wetness{-1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f};
    std::string rootMaterial;  // as written in the file; empty: the engine's default root material
    std::array<float, 3> hairTint{};
    bool emit = false;
    std::array<float, 3> emitColor{};
    float emitMult = 1.0f;
    bool modelSpaceNormals = false, externalEmittance = false, receiveShadows = false, hideSecret = false,
         castShadows = false, dissolveFade = false, assumeShadowmask = false, glowmap = false, hair = false, tree = false,
         facegen = false, skinTint = false, tessellate = false, anisoLighting = false;
    float grayscaleToPaletteScale = 0.0f;
    bool skewSpecularAlpha = false;

    // BGEM
    bool blood = false, effectLighting = false, falloff = false, falloffColor = false, grayscaleToPaletteAlpha = false, soft = false,
         effectPbrSpecular = false;
    std::array<float, 3> baseColor{1.0f, 1.0f, 1.0f};
    float baseColorScale = 1.0f;
    std::array<float, 4> falloffValues{};  // start angle, stop angle, start opacity, stop opacity
    float lightingInfluence = 1.0f;
    std::uint8_t envMapMinLod = 0;
    float softDepth = 0.0f;
    std::array<float, 3> emittanceColor{};
};

// Parses a .bgsm / .bgem file; nullopt (with a message) when the signature, version or size does not fit.
std::optional<Material> ParseMaterial(std::span<const std::uint8_t> bytes, std::string* error);

}  // namespace fobj::bake
