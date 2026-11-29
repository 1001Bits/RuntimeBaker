// Faster Objects baker: BGSM / BGEM material reader.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Material.h"

#include <cstring>
#include <stdexcept>

namespace fobj::bake {

namespace {

class MatReader {
public:
    explicit MatReader(std::span<const std::uint8_t> b) : b_(b) {}
    void Need(std::size_t n) const {
        if (p_ + n > b_.size()) {
            throw std::runtime_error("material truncated");
        }
    }
    std::uint8_t U8() {
        Need(1);
        return b_[p_++];
    }
    bool Bool() {
        const std::uint8_t v = U8();
        if (v > 1) {
            throw std::runtime_error("bad bool byte in material");
        }
        return v != 0;
    }
    std::uint32_t U32() {
        Need(4);
        std::uint32_t v;
        std::memcpy(&v, b_.data() + p_, 4);
        p_ += 4;
        return v;
    }
    float F32() {
        Need(4);
        float v;
        std::memcpy(&v, b_.data() + p_, 4);
        p_ += 4;
        return v;
    }
    std::array<float, 3> Color() { return {F32(), F32(), F32()}; }
    std::string Str() {
        const std::uint32_t n = U32();
        if (n > 4096) {
            throw std::runtime_error("bad string length in material");
        }
        Need(n);
        std::string s(reinterpret_cast<const char*>(b_.data() + p_), n);
        p_ += n;
        const auto z = s.find('\0');
        if (z != std::string::npos) {
            s.resize(z);
        }
        return s;
    }
    std::size_t Pos() const noexcept { return p_; }
    std::size_t Size() const noexcept { return b_.size(); }

private:
    std::span<const std::uint8_t> b_;
    std::size_t p_ = 4;  // after the signature
};

void ParseBase(MatReader& r, Material& m) {
    m.version = r.U32();
    const std::uint32_t tile = r.U32();
    m.tileU = (tile & 2) != 0;
    m.tileV = (tile & 1) != 0;
    for (float& v : m.uv) {
        v = r.F32();
    }
    m.alpha = r.F32();
    m.blend = r.U8() != 0;
    m.srcBlend = r.U32();
    m.dstBlend = r.U32();
    m.alphaTestRef = r.U8();
    m.alphaTest = r.Bool();
    m.zwrite = r.Bool();
    m.ztest = r.Bool();
    m.ssr = r.Bool();
    m.wetSsr = r.Bool();
    m.decal = r.Bool();
    m.twoSided = r.Bool();
    m.decalNoFade = r.Bool();
    m.nonOccluder = r.Bool();
    m.refraction = r.Bool();
    m.refractionFalloff = r.Bool();
    m.refractionPower = r.F32();
    if (m.version < 10) {
        m.envMapping = r.Bool();
        m.envMaskScale = r.F32();
    } else {
        r.Bool();  // depth bias
    }
    m.grayscaleToPaletteColor = r.Bool();
    if (m.version >= 6) {
        r.U8();  // mask writes
    }
}

void ParseBgsm(MatReader& r, Material& m) {
    ParseBase(r, m);
    const std::uint32_t v = m.version;
    m.diffuse = r.Str();
    m.normal = r.Str();
    m.smoothSpec = r.Str();
    m.greyscale = r.Str();
    if (v > 2) {
        m.glow = r.Str();
        m.wrinkles = r.Str();
        m.specular = r.Str();
        m.lighting = r.Str();
        m.flow = r.Str();
        if (v >= 17) {
            m.distanceFieldAlpha = r.Str();
        }
    } else {
        m.envmap = r.Str();
        m.glow = r.Str();
        m.innerLayer = r.Str();
        m.wrinkles = r.Str();
        m.displacement = r.Str();
    }
    m.editorAlphaRef = r.Bool();
    if (v >= 8) {
        r.Bool();  // translucency
        r.Bool();  // thick object
        r.Bool();  // mix albedo
        r.Color();
        r.F32();  // scale
        r.F32();  // turbulence
    } else {
        m.rimLighting = r.Bool();
        m.rimPower = r.F32();
        m.backlightPower = r.F32();
        m.subsurface = r.Bool();
        m.subsurfaceRolloff = r.F32();
    }
    m.specularEnabled = r.Bool();
    m.specularColor = r.Color();
    m.specularMult = r.F32();
    m.smoothness = r.F32();
    m.fresnelPower = r.F32();
    m.wetness[0] = r.F32();  // wet specular scale
    m.wetness[1] = r.F32();  // wet specular power scale
    m.wetness[2] = r.F32();  // wet specular min var
    if (v < 10) {
        m.wetness[3] = r.F32();  // wet env map scale
    }
    m.wetness[4] = r.F32();  // wet fresnel power
    m.wetness[5] = r.F32();  // wet metalness
    if (v > 2) {
        r.Bool();  // PBR
        if (v >= 9) {
            r.Bool();  // custom porosity
            r.F32();   // porosity
        }
    }
    m.rootMaterial = r.Str();
    m.anisoLighting = r.Bool();
    m.emit = r.Bool();
    if (m.emit) {
        m.emitColor = r.Color();
    }
    m.emitMult = r.F32();
    m.modelSpaceNormals = r.Bool();
    m.externalEmittance = r.Bool();
    if (v >= 12) {
        r.F32();  // luminance emittance
    }
    if (v >= 13) {
        r.Bool();  // adaptive emissive
        r.F32();
        r.F32();
        r.F32();
    }
    if (v < 8) {
        r.Bool();  // back lighting
    }
    m.receiveShadows = r.Bool();
    m.hideSecret = r.Bool();
    m.castShadows = r.Bool();
    m.dissolveFade = r.Bool();
    m.assumeShadowmask = r.Bool();
    m.glowmap = r.Bool();
    if (v < 7) {
        r.Bool();  // environment map window
        r.Bool();  // environment map eye
    }
    m.hair = r.Bool();
    m.hairTint = r.Color();
    m.tree = r.Bool();
    m.facegen = r.Bool();
    m.skinTint = r.Bool();
    m.tessellate = r.Bool();
    if (v < 3) {
        for (int i = 0; i < 5; ++i) {
            r.F32();  // displacement bias / scale, tessellation PN scale / base factor / fade distance
        }
    }
    m.grayscaleToPaletteScale = r.F32();
    if (v >= 1) {
        m.skewSpecularAlpha = r.Bool();
    }
    if (v >= 3) {
        const bool terrain = r.Bool();
        if (terrain) {
            if (v == 3) {
                r.U32();
            }
            r.F32();
            r.F32();
            r.F32();
        }
    }
}

void ParseBgem(MatReader& r, Material& m) {
    ParseBase(r, m);
    const std::uint32_t v = m.version;
    m.effect = true;
    m.diffuse = r.Str();  // base texture
    m.greyscale = r.Str();
    m.envmap = r.Str();
    m.normal = r.Str();
    m.envmapMask = r.Str();
    if (v >= 11) {
        m.specular = r.Str();
        m.lighting = r.Str();
        m.glow = r.Str();
    }
    if (v >= 21) {
        r.Str();  // glass roughness scratch
        r.Str();  // glass dirt overlay
        if (r.Bool()) {
            r.Color();
            r.F32();
            if (v >= 22) {
                r.F32();
            }
            r.F32();
        }
    }
    if (v >= 10) {
        m.envMapping = r.Bool();
        m.envMaskScale = r.F32();
    }
    m.blood = r.Bool();
    m.effectLighting = r.Bool();
    m.falloff = r.Bool();
    m.falloffColor = r.Bool();
    m.grayscaleToPaletteAlpha = r.Bool();
    m.soft = r.Bool();
    m.baseColor = r.Color();
    m.baseColorScale = r.F32();
    for (float& f : m.falloffValues) {
        f = r.F32();  // start angle, stop angle, start opacity, stop opacity
    }
    m.lightingInfluence = r.F32();
    m.envMapMinLod = r.U8();
    m.softDepth = r.F32();
    if (v >= 11) {
        m.emittanceColor = r.Color();
    }
    if (v >= 15) {
        r.F32();
        r.F32();
        r.F32();
    }
    if (v >= 16) {
        m.glowmap = r.Bool();
    }
    if (v >= 20) {
        m.effectPbrSpecular = r.Bool();
    }
}

}  // namespace

std::optional<Material> ParseMaterial(std::span<const std::uint8_t> bytes, std::string* error) {
    if (bytes.size() < 8) {
        if (error) {
            *error = "material too short";
        }
        return std::nullopt;
    }
    Material m;
    try {
        MatReader r(bytes);
        if (std::memcmp(bytes.data(), "BGSM", 4) == 0) {
            ParseBgsm(r, m);
        } else if (std::memcmp(bytes.data(), "BGEM", 4) == 0) {
            ParseBgem(r, m);
        } else {
            if (error) {
                *error = "not a BGSM/BGEM file";
            }
            return std::nullopt;
        }
        if (r.Pos() != r.Size()) {
            if (error) {
                *error = "material not consumed exactly (version " + std::to_string(m.version) + ")";
            }
            return std::nullopt;
        }
    } catch (const std::exception& e) {
        if (error) {
            *error = e.what();
        }
        return std::nullopt;
    }
    return m;
}

}  // namespace fobj::bake
