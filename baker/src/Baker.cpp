// Faster Objects baker: bake plans, the Creation Kit chunk grouping rules and the _OC.nif chunk writer.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Baker.h"

#include "NifWriter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>

namespace fobj::bake {

namespace {

std::string Lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

Transform ReadTransform(const Json& part) {
    Transform xf;
    const auto& r = part.At("r").AsArray();
    const auto& t = part.At("t").AsArray();
    if (r.size() != 9 || t.size() != 3) {
        throw JsonError("part transform needs r[9] and t[3]");
    }
    for (std::size_t i = 0; i < 9; ++i) {
        xf.r[i] = r[i].AsNumber();
    }
    xf.t = {t[0].AsNumber(), t[1].AsNumber(), t[2].AsNumber()};
    xf.s = part.At("s").AsNumber();
    return xf;
}

bool IsEditorMarker(const SceneShape& s) {
    if (Lower(s.name).find("editormarker") != std::string::npos) {
        return true;
    }
    for (const auto& p : s.path) {
        if (Lower(p).find("editormarker") != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Shader name written into the chunk: the source name unless a swap applies (then Materials\ + the MSWP target).
std::string SwappedMaterialName(const std::string& raw) {
    std::string s = raw;
    std::replace(s.begin(), s.end(), '/', '\\');
    if (Lower(s).starts_with("materials\\")) {
        return s;
    }
    return "Materials\\" + s;
}

std::array<std::uint32_t, 3> TriCounts(const SceneShape& s, BakeStats& stats) {
    if (s.shape.meshLod) {
        const auto& l = s.shape.lodSizes;
        if (static_cast<std::uint64_t>(l[0]) + l[1] + l[2] == s.shape.ntris) {
            return l;
        }
        stats.Add("lod_sizes_not_matching_ntris");
    }
    return {s.shape.ntris, 0, 0};
}

std::array<std::uint32_t, 3> TriOffsets(const std::array<std::uint32_t, 3>& t) {
    // Vanilla: all zero when only LOD0 has triangles, else index offsets of each LOD (3 indices per triangle).
    if (t[1] == 0 && t[2] == 0) {
        return {0, 0, 0};
    }
    return {0, t[0] * 3, (t[0] + t[1]) * 3};
}

bool ChunkIsMeshLod(const Chunk& c) {
    return std::any_of(c.objects.begin(), c.objects.end(), [](const ChunkObject& o) { return o.shape->shape.meshLod; });
}

// NiTransform (packed instances): rotation, translation, scale.
void PutTransform(ByteWriter& w, const Transform& xf) {
    for (const double v : xf.r) {
        w.Put(static_cast<float>(v));
    }
    w.Put(static_cast<float>(xf.t.x));
    w.Put(static_cast<float>(xf.t.y));
    w.Put(static_cast<float>(xf.t.z));
    w.Put(static_cast<float>(xf.s));
}

// NiAVObject: translation, rotation, scale.
void PutAVTransform(ByteWriter& w, const Transform& xf) {
    w.Put(static_cast<float>(xf.t.x));
    w.Put(static_cast<float>(xf.t.y));
    w.Put(static_cast<float>(xf.t.z));
    for (const double v : xf.r) {
        w.Put(static_cast<float>(v));
    }
    w.Put(static_cast<float>(xf.s));
}

void PutNode(ByteWriter& w, std::int32_t name, std::uint32_t flags, const std::vector<std::int32_t>& children,
             const Transform& xf = Transform{}, std::int32_t collision = -1, const std::vector<std::int32_t>& extras = {}) {
    w.Put(name);
    w.Put(static_cast<std::uint32_t>(extras.size()));
    for (const std::int32_t e : extras) {
        w.Put(e);
    }
    w.Put<std::int32_t>(-1);   // controller
    w.Put(flags);
    PutAVTransform(w, xf);
    w.Put(collision);
    w.Put(static_cast<std::uint32_t>(children.size()));
    for (const std::int32_t c : children) {
        w.Put(c);
    }
}

struct ShaderFlags {
    std::uint32_t f1 = 0, f2 = 0;
};

// Flag bits the renderer turns into a technique that needs a material class or vertex data a static chunk never has
// (BSLightingShaderProperty::DetermineBaseTechnique 0x1427CD520, BSLightingShader::SetupMaterial 0x14289D410): flags 1 bit 1
// skinned, 14 multi-texture landscape, 17 eye; flags 2 bit 1 and 14 landscape LOD, 24 multi-layer parallax. No vanilla chunk
// has one (1,048,509 lighting shaders).
constexpr std::uint32_t kF1EnvMap = 1u << 7, kF2GlowMap = 1u << 6;
// Shader flags 26 (decal) and 27 (dynamic decal): a material swap does not set them (BSShaderData::SetupShaderFlags, isSwap).
constexpr std::uint32_t kF1SwapKeep = (1u << 26) | (1u << 27);
constexpr std::uint32_t kF1NotStatic = (1u << 1) | (1u << 14) | (1u << 17);
constexpr std::uint32_t kF2NotStatic = (1u << 1) | (1u << 14) | (1u << 24);

// Final shader flags of a chunk member as the CK writes them. With a material file: the source flags through
// BSShaderData::SetupShaderFlags 0x1427BE080, then what BSLightingShaderProperty::MakeValidForRendering 0x1427CCB70 clears
// (specular with a black colour, tree animation without vertex colours, glow map beside an environment map). Otherwise the
// source flags. Bit 7 of flags 2 is set on every chunk and bit 18 (hide on local map) follows the ref / base flag. Every
// lighting shader leaves here without a technique a static chunk cannot have, and with one material class (the type then
// follows from the flags: LightingTypeFromFlags).
ShaderFlags FinalFlags(const ShaderInfo& sh, const Material* m, bool colors, bool hidden, bool materialShaders) {
    ShaderFlags f{sh.flags1, sh.flags2};
    auto set = [](std::uint32_t& v, int bit, bool on) { v = on ? (v | (1u << bit)) : (v & ~(1u << bit)); };
    if (materialShaders) {
        set(f.f2, 7, true);
    }
    if (sh.kind == 'E' && materialShaders && m && m->effect) {
        // An effect shader with a BGEM: the flags are the BGEM's, nothing of the source's (115 cells: all 572 vanilla effect chunks
        // with a BGEM hold exactly these bits). Not seen set there, mapped as the names say: RGB falloff, soft, glow map, blood.
        ShaderFlags e{0, 0};
        set(e.f1, 4, m->grayscaleToPaletteColor);
        set(e.f1, 5, m->grayscaleToPaletteAlpha);
        set(e.f1, 6, m->falloff);
        set(e.f1, 7, m->envMapping);
        set(e.f1, 8, m->falloffColor);
        set(e.f1, 26, m->decal);
        set(e.f1, 27, m->decal);
        set(e.f1, 29, m->effectLighting);
        set(e.f1, 30, m->soft);
        set(e.f1, 31, m->ztest);
        set(e.f2, 0, m->zwrite);
        set(e.f2, 3, m->decalNoFade);
        set(e.f2, 4, m->twoSided);
        set(e.f2, 5, colors);
        set(e.f2, 6, m->glowmap);
        set(e.f2, 7, true);
        set(e.f2, 17, m->blood);
        set(e.f2, 18, hidden);
        set(e.f2, 30, m->effectLighting);
        return e;
    }
    if (materialShaders) {
        set(f.f2, 18, hidden);  // the base's hide-on-local-map flag, effect shaders without a BGEM too (115 cells: 5 chunks)
    }
    if (sh.kind != 'L') {
        return f;
    }
    if (materialShaders && m) {
        const bool specular = m->specularEnabled && m->specularMult != 0.0f &&
                              (m->specularColor[0] != 0.0f || m->specularColor[1] != 0.0f || m->specularColor[2] != 0.0f);
        set(f.f1, 0, specular);
        set(f.f1, 4, m->grayscaleToPaletteColor);
        set(f.f1, 5, false);   // grayscale to palette alpha: effect materials only
        set(f.f1, 6, false);   // falloff: effect materials only
        set(f.f1, 7, m->envMapping);
        set(f.f1, 8, false);   // RGB falloff: effect materials only
        set(f.f1, 9, m->castShadows);
        set(f.f1, 10, m->facegen);
        set(f.f1, 12, m->modelSpaceNormals);
        set(f.f1, 15, m->refraction);
        set(f.f1, 16, m->refractionFalloff);
        set(f.f1, 18, m->hair);
        set(f.f1, 19, m->dissolveFade);
        set(f.f1, 20, m->hideSecret);
        set(f.f1, 21, m->skinTint);
        set(f.f1, 22, true);   // own emit: the property's constructor sets it
        set(f.f1, 25, m->tessellate);
        set(f.f1, 26, m->decal);
        set(f.f1, 27, m->decal);
        set(f.f1, 29, m->externalEmittance);
        set(f.f1, 30, false);  // soft: effect materials only
        set(f.f1, 31, m->ztest);
        set(f.f2, 0, m->zwrite);
        set(f.f2, 3, m->decalNoFade);
        set(f.f2, 4, m->twoSided);
        set(f.f2, 5, colors);
        set(f.f2, 6, m->glowmap);
        set(f.f2, 15, false);  // dismemberment
        set(f.f2, 17, false);  // blood: effect materials only
        set(f.f2, 21, m->anisoLighting);
        set(f.f2, 22, m->skewSpecularAlpha);
        set(f.f2, 29, m->tree && colors);
        set(f.f2, 30, false);  // effect lighting: effect materials only
    }
    f.f1 &= ~kF1NotStatic;
    f.f2 &= ~kF2NotStatic;
    if (f.f1 & kF1EnvMap) {
        f.f2 &= ~kF2GlowMap;
    }
    return f;
}

// Final NiAlphaProperty of a chunk member: with a BGSM the CK writes one when the material blends or alpha tests
// (blend / test enables and threshold from the BGSM, the other bits from the source property, or blend functions and
// the editor threshold flag from the BGSM when the source has none); otherwise the source property as it is.
// The final flags of a swapped shape under the CK's rule: the new material's flags with the decal pair from the original material.
ShaderFlags SwapAdjusted(ShaderFlags fl, const ChunkSpec& spec) noexcept {
    if (spec.swapDecalSet) {
        fl.f1 = (fl.f1 & ~kF1SwapKeep) | (spec.swapDecal & kF1SwapKeep);
    }
    return fl;
}

// The final alpha property of a swapped shape under the CK's rule: no blending from a swapped-in material that is not a decal; with
// neither testing nor blending left, no alpha property.
std::optional<AlphaInfo> SwapAdjusted(std::optional<AlphaInfo> al, const ChunkSpec& spec) noexcept {
    if (spec.swapNoBlend && al) {
        al->flags = static_cast<std::uint16_t>(al->flags & ~0x0001u);
        if ((al->flags & 0x0200u) == 0) {
            al.reset();
        }
    }
    return al;
}

std::optional<AlphaInfo> FinalAlpha(const NifFile& nif, const SceneShape& s, const Material* m, bool materialShaders) {
    const bool srcAlpha = nif.BlockType(s.shape.alpha) == "NiAlphaProperty";
    if (!materialShaders || !m) {
        return srcAlpha ? std::optional<AlphaInfo>(ReadAlpha(nif, s.shape.alpha)) : std::nullopt;
    }
    if (!m->alphaTest && !m->blend) {
        return std::nullopt;
    }
    AlphaInfo a = srcAlpha ? ReadAlpha(nif, s.shape.alpha) : AlphaInfo{};
    // The material's "editor alpha ref" flag is bit 15 whatever the source holds (115 cells: FallenLeaves01Decal / DLC04ValleyDirt01Decal
    // flag 0 -> bit clear though the NIF sets it, DriftwoodStumps flag 1 -> set). An effect material's blend functions are its own
    // (LightFixtureGlass01OFF.BGSM.BGEM: additive, the NIF's source / inverse source alpha notwithstanding).
    std::uint16_t f = srcAlpha ? static_cast<std::uint16_t>(a.flags & ~0x8201u)
                               : static_cast<std::uint16_t>(((m->srcBlend & 0xF) << 1) | ((m->dstBlend & 0xF) << 5));
    if (srcAlpha && m->effect) {
        f = static_cast<std::uint16_t>((f & ~0x01FEu) | ((m->srcBlend & 0xF) << 1) | ((m->dstBlend & 0xF) << 5));
    }
    f = static_cast<std::uint16_t>(f | (m->blend ? 0x0001u : 0u) | (m->alphaTest ? 0x0200u : 0u) | (m->editorAlphaRef ? 0x8000u : 0u));
    a.flags = f;
    // The threshold is the material's (the NIF's when the flag is set: 1,010 chunks of the 115 cells differ, e.g. MapleAtlas02 100 over
    // its NIF's 80; the paintings that hold NIF-like thresholds 185-220 stay open).
    a.threshold = m->alphaTestRef;
    return a;
}

// Source shader identity for shaders without a material file: lighting shaders by their texture paths (the flags are
// keyed separately), effect shaders by the block after the controller ref (it holds the texture paths inline).
std::string ShaderIdentity(const NifFile& nif, const ShaderInfo& sh) {
    std::string id;
    if (sh.kind == 'E') {
        const auto b = nif.Block(sh.block).subspan(sh.tailStart);
        id.assign(reinterpret_cast<const char*>(b.data()), b.size());
    } else if (sh.kind == 'L') {
        if (nif.BlockType(sh.textureSet) == "BSShaderTextureSet") {
            for (const auto& t : ReadTextureSet(nif, sh.textureSet)) {
                id += '|';
                id += t;
            }
        }
    }
    return id;
}

// The bytes after the wetness block for a shader type (BSLightingShaderMaterial*::LoadBinary), from a BGSM: environment map:
// env mask scale, use SSR, wetness use SSR (the material's or its root's: ...Envmap's receive-from-root); skin tint: colour and
// alpha, black and 0 as BSShaderData::SetupDataLightingShader sets them; hair tint: the BGSM colour. Without a BGSM: the
// engine's constructor defaults. 1,003,429 vanilla shaders match.
void PutLightingTypeTail(ByteWriter& w, std::uint32_t type, const Material* m, const Material* root) {
    if (type == 1) {
        w.Put(m ? m->envMaskScale : 1.0f);
        w.Put<std::uint8_t>(m && m->ssr ? 1 : 0);
        w.Put<std::uint8_t>((m && m->wetSsr) || (root && root->wetSsr) ? 1 : 0);
    } else if (type == 5) {
        for (int i = 0; i < 4; ++i) {
            w.Put(0.0f);
        }
    } else if (type == 6) {
        for (std::size_t i = 0; i < 3; ++i) {
            w.Put(m ? m->hairTint[i] : 0.0f);
        }
    }
}

// The lighting shader after the controller ref, from a BGSM, as BSShaderData::SetupDataLightingShader 0x1427BE6F0 fills it and
// BSLightingShaderProperty::SaveBinary writes it. Over every vanilla chunk with a material (1,003,429): UV transform, emissive
// (colour only when enabled), clamp, alpha, refraction, specular, backlight, fresnel, subsurface rolloff (only when enabled) 100%;
// the rim power slot always holds FLT_MAX (the marker for a backlight value); wet material always empty; wetness = the BGSM's value
// unless -1, then its root's (BSLightingShaderMaterialBase::ReceiveValuesFromRootMaterial 0x142826350; no root file: -1) 100%.
void PutMaterialShaderTail(ByteWriter& w, const ShaderFlags& fl, std::uint32_t type, std::int32_t texture, std::int32_t wet,
                           const Material& m, const Material* root, float grayscale) {
    w.Put(fl.f1);
    w.Put(fl.f2);
    for (const float v : m.uv) {
        w.Put(v);
    }
    w.Put(texture);
    for (const float v : m.emitColor) {
        w.Put(m.emit ? v : 0.0f);
    }
    w.Put(m.emitMult);
    w.Put(wet);
    w.Put(static_cast<std::uint32_t>((m.tileU ? 2u : 0u) | (m.tileV ? 1u : 0u)));
    w.Put(m.alpha);
    w.Put(m.refractionPower);
    w.Put(m.smoothness);
    for (const float v : m.specularColor) {
        w.Put(v);
    }
    w.Put(m.specularMult);
    w.Put(m.subsurface ? m.subsurfaceRolloff : 0.0f);
    w.Put(std::numeric_limits<float>::max());
    w.Put(m.backlightPower);
    w.Put(grayscale);
    w.Put(m.fresnelPower);
    for (std::size_t i = 0; i < m.wetness.size(); ++i) {
        const float own = m.wetness[i];
        w.Put(std::abs(own + 1.0f) < 0.001f && root ? root->wetness[i] : own);
    }
    PutLightingTypeTail(w, type, &m, root);
}

// The effect shader bytes after the controller ref with the texture names of the shape's BGEM, as the CK writes them: the file's own
// strings (forward slashes, no "textures\" prefix), every other field as the source block has it. Layout (FO4): flags 1 and 2, UV offset
// and scale, source texture, 44 bytes (clamp, lighting influence, env map min LOD, a byte, falloff angles and opacities, base colour,
// base colour scale, soft falloff depth), greyscale, env map, normal and env mask textures, then the rest. 115 cells: 673 chunks held the
// source NIF's texture paths where vanilla holds the BGEM's (CapGlassTile01.BGEM: "Architecture/Capsules/CapGlassTile01_d.dds").
// The source bytes unchanged when they do not parse.
// Where the five texture strings of an effect tail sit: {offset of the length word, byte length of the text}; nullopt when it does
// not parse.
std::optional<std::array<std::pair<std::size_t, std::size_t>, 5>> EffectStringPlaces(std::span<const std::uint8_t> tail) {
    std::array<std::pair<std::size_t, std::size_t>, 5> at{};
    std::size_t p = 24;
    for (std::size_t i = 0; i < 5; ++i) {
        if (p + 4 > tail.size()) {
            return std::nullopt;
        }
        std::uint32_t n = 0;
        std::memcpy(&n, tail.data() + p, 4);
        if (n > tail.size() - p - 4) {
            return std::nullopt;
        }
        at[i] = {p, n};
        p += 4 + n + (i == 0 ? 44 : 0);
    }
    return at;
}

// The source, greyscale, env map, normal and env mask texture names of an effect tail; empty when it does not parse.
std::vector<std::string> EffectTailStrings(std::span<const std::uint8_t> tail) {
    const auto at = EffectStringPlaces(tail);
    if (!at) {
        return {};
    }
    std::vector<std::string> out;
    for (const auto& [p, n] : *at) {
        out.emplace_back(reinterpret_cast<const char*>(tail.data() + p + 4), n);
    }
    return out;
}

// The effect tail with its five texture names replaced; the source bytes unchanged when they do not parse.
std::vector<std::uint8_t> EffectTailWithStrings(std::span<const std::uint8_t> tail, const std::array<std::string, 5>& names) {
    const auto at = EffectStringPlaces(tail);
    if (!at) {
        return {tail.begin(), tail.end()};
    }
    std::vector<std::uint8_t> out;
    std::size_t p = 0;
    for (std::size_t i = 0; i < 5; ++i) {
        out.insert(out.end(), tail.begin() + static_cast<std::ptrdiff_t>(p), tail.begin() + static_cast<std::ptrdiff_t>((*at)[i].first));
        const auto len = static_cast<std::uint32_t>(names[i].size());
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&len), reinterpret_cast<const std::uint8_t*>(&len) + 4);
        out.insert(out.end(), names[i].begin(), names[i].end());
        p = (*at)[i].first + 4 + (*at)[i].second;
    }
    out.insert(out.end(), tail.begin() + static_cast<std::ptrdiff_t>(p), tail.end());
    return out;
}

// A name as the existing file spells it when the two differ only in letter case (ApplyChunkOrder's textureSpelling).
std::string Spelled(const std::string& own, const std::vector<std::string>& spelling, std::size_t i) {
    return i < spelling.size() && spelling[i] != own && Lower(spelling[i]) == Lower(own) ? spelling[i] : own;
}

// BSShaderTextureSet as the CK writes it from a BGSM: diffuse, normal, glow, greyscale, envmap, wrinkles, inner layer,
// smooth/spec, displacement, - (every slot of 1,003,429 vanilla chunks, BSLightingShaderMaterial*::OnLoadTextureSet).
std::vector<std::uint8_t> MaterialTextureSet(const Material& m) {
    ByteWriter w;
    // The env map slot is written whether or not the material uses env mapping (only when on: 3,879 chunks of the 115 cells differ,
    // against 15, which are ShackMetalFraming01NoAlpha.BGSM's, empty in vanilla: likely a material re-saved after Bethesda's bake).
    const std::string* slots[10] = {&m.diffuse, &m.normal,     &m.glow,       &m.greyscale,   &m.envmap,
                                    &m.wrinkles, &m.innerLayer, &m.smoothSpec, &m.displacement, nullptr};
    w.Put<std::uint32_t>(10);
    for (const std::string* s : slots) {
        w.PutSizedString(s ? std::string_view(*s) : std::string_view{});
    }
    return std::move(w.Bytes());
}

// A BSShaderTextureSet block (u32 count, sized strings) with each name the existing file spells differently only in letter case
// replaced by that spelling. The bytes unchanged when they do not parse.
std::vector<std::uint8_t> RespellTextureSet(const std::vector<std::uint8_t>& bytes, const std::vector<std::string>& spelling, BakeStats& stats) {
    if (bytes.size() < 4) {
        return bytes;
    }
    std::uint32_t count = 0;
    std::memcpy(&count, bytes.data(), 4);
    std::vector<std::string> names;
    std::size_t p = 4;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t n = 0;
        if (p + 4 > bytes.size()) {
            return bytes;
        }
        std::memcpy(&n, bytes.data() + p, 4);
        if (n > bytes.size() - p - 4) {
            return bytes;
        }
        names.emplace_back(reinterpret_cast<const char*>(bytes.data() + p + 4), n);
        p += 4 + n;
    }
    ByteWriter w;
    w.Put(count);
    for (std::size_t i = 0; i < names.size(); ++i) {
        const std::string s = Spelled(names[i], spelling, i);
        if (s != names[i]) {
            stats.Add("vanilla_order_texture_spelling");
        }
        w.PutSizedString(s);
    }
    w.PutBytes(std::span<const std::uint8_t>(bytes.data() + p, bytes.size() - p));
    return std::move(w.Bytes());
}

// A source texture set as a chunk needs it: exactly 10 names. BSShaderTextureSet::LoadBinary 0x1427BD080 stores as many names as
// the file says into its fixed 10 slots, without a check.
std::vector<std::uint8_t> SourceTextureSet(const NifFile& nif, std::int32_t block, BakeStats& stats) {
    const auto names = ReadTextureSet(nif, block);
    if (names.size() == 10) {
        const auto src = nif.Block(block);
        return std::vector<std::uint8_t>(src.begin(), src.end());
    }
    stats.Add("texture_sets_resized_to_10");
    ByteWriter w;
    w.Put<std::uint32_t>(10);
    for (std::size_t i = 0; i < 10; ++i) {
        w.PutSizedString(i < names.size() ? std::string_view(names[i]) : std::string_view{});
    }
    return std::move(w.Bytes());
}

}  // namespace

const Material* MaterialCache::Get(const std::string& material) {
    if (material.empty()) {
        return nullptr;
    }
    auto it = cache_.find(material);
    if (it == cache_.end()) {
        Entry e;
        const std::string name = material.starts_with("materials/") ? material : "materials/" + material;
        std::vector<std::uint8_t> bytes;
        SourceIdentity id;
        std::string why;
        if (archives_.Contains(name)) {
            if (archives_.Read(name, bytes, &why, &id)) {
                e.material = ParseMaterial(bytes, &why);
                e.identity = id;
                if (!e.material) {
                    // The game reads this file; "no material" would bake the NIF's own shader block in its place. Unreadable: the
                    // recorder carries it and the cell is refused, like one with a damaged NIF.
                    e.unreadable = why.empty() ? std::string("the material does not parse") : why;
                }
            } else {
                e.unreadable = why;
                if (archives_.Peek(name, id)) {
                    e.identity = id;
                }
            }
        }
        it = cache_.emplace(material, std::move(e)).first;
    }
    if (recorder_) {
        const std::string name = material.starts_with("materials/") ? material : "materials/" + material;
        recorder_->Note(name, it->second.identity ? &*it->second.identity : nullptr);
        if (!it->second.unreadable.empty()) {
            recorder_->unreadable[name] = it->second.unreadable;
        }
    }
    return it->second.material ? &*it->second.material : nullptr;
}

std::string MaterialCache::RootName(const Material& material) {
    // BSShaderData::LoadBinary 0x1427BF030: an empty root material is BSShaderDataUtils::DefaultRootMaterialName.
    constexpr std::string_view kDefaultRoot = "template\\defaulttemplate_wet.bgsm";
    return NormalizeMaterial(material.rootMaterial.empty() ? kDefaultRoot : std::string_view(material.rootMaterial));
}

const Material* MaterialCache::Root(const Material& material) { return Get(RootName(material)); }

const Material* MaterialCache::Cached(const std::string& material) const {
    const auto it = cache_.find(material);
    return it != cache_.end() && it->second.material ? &*it->second.material : nullptr;
}

const SourceIdentity* MaterialCache::Identity(const std::string& material) const {
    const auto it = cache_.find(material);
    return it != cache_.end() && it->second.identity ? &*it->second.identity : nullptr;
}

// ---- plan ----------------------------------------------------------------------------------------------------------
Plan LoadPlan(const Json& doc) {
    Plan plan;
    for (const auto& a : doc.At("archives").AsArray()) {
        plan.archives.push_back(a.AsString());
    }
    plan.dataRoot = doc.StringOr("data_root", "");
    plan.scaledCache = doc.StringOr("scaled_cache", "");
    for (const auto& c : doc.At("cells").AsArray()) {
        PlanCell pc;
        pc.cell = ParseHex32(c.At("cell").AsString());
        pc.dir = c.StringOr("dir", "");
        for (const auto& k : c.At("keys").AsArray()) {
            PlanKey pk;
            pk.key = ParseHex32(k.At("key").AsString());
            for (const auto& r : k.At("refs").AsArray()) {
                PlanRef pr;
                pr.ref = ParseHex32(r.At("ref").AsString());
                pr.type = r.StringOr("type", "");
                pr.keep3d = r.BoolOr("keep3d", false);
                pr.edid = r.StringOr("edid", "");
                pr.collisionModel = NormalizeArchivePath(r.StringOr("collision_model", ""));
                if (const Json* rs = r.Get("ref_scale"); rs && rs->IsNumber()) {
                    pr.refScale = rs->AsNumber();
                }
                if (const Json* rk = r.Get("ck_rank"); rk && rk->IsNumber()) {
                    pr.ckRank = static_cast<std::int64_t>(rk->AsNumber());
                }
                for (const auto& part : r.At("parts").AsArray()) {
                    PlanPart pp;
                    pp.model = NormalizeArchivePath(part.At("model").AsString());
                    pp.edid = part.StringOr("edid", "");
                    pp.xf = ReadTransform(part);
                    pp.hidden = part.BoolOr("hidden", false);
                    if (const Json* m = part.Get("remap"); m && m->IsNumber()) {
                        pp.colorRemap = static_cast<float>(m->AsNumber());
                    }
                    if (const Json* l = part.Get("leaf"); l && l->IsArray() && l->AsArray().size() == 2) {
                        pp.leaf = std::array<float, 2>{static_cast<float>(l->AsArray()[0].AsNumber()),
                                                       static_cast<float>(l->AsArray()[1].AsNumber())};
                    }
                    auto readSwap = [](const Json& s) {
                        const auto& a = s.AsArray();
                        if (a.size() < 3) {
                            throw JsonError("swap needs [from, to, to_raw, cnam]");
                        }
                        SwapEntry e;
                        e.from = a[0].AsString();
                        e.swap.to = a[1].AsString();
                        e.swap.toRaw = a[2].AsString();
                        if (a.size() > 3 && a[3].IsNumber()) {
                            e.swap.colorRemap = static_cast<float>(a[3].AsNumber());
                        }
                        if (e.from.find('*') != std::string::npos) {
                            std::size_t start = 0;
                            for (;;) {
                                const std::size_t star = e.from.find('*', start);
                                e.pieces.push_back(e.from.substr(start, star - start));
                                if (star == std::string::npos) {
                                    break;
                                }
                                start = star + 1;
                            }
                        }
                        return e;
                    };
                    if (const Json* sw = part.Get("swaps")) {
                        for (const auto& s : sw->AsArray()) {
                            SwapEntry e = readSwap(s);
                            pp.swaps[e.from] = std::move(e.swap);
                        }
                    }
                    if (const Json* ch = part.Get("swap_chain")) {
                        for (const auto& list : ch->AsArray()) {
                            SwapList sl;
                            for (const auto& s : list.AsArray()) {
                                sl.push_back(readSwap(s));
                            }
                            pp.swapChain.push_back(std::move(sl));
                        }
                    }
                    pr.parts.push_back(std::move(pp));
                }
                pk.refs.push_back(std::move(pr));
            }
            pc.keys.push_back(std::move(pk));
        }
        plan.cells.push_back(std::move(pc));
    }
    return plan;
}

namespace {

// Greedy '*' match (as a regex '^p0(.*)p1(.*)...$'); fills the captured texts.
bool WildMatch(const std::vector<std::string>& pieces, std::string_view s, std::size_t k, std::vector<std::string>& caps) {
    const std::string& p = pieces[k];
    if (s.substr(0, p.size()) != p) {
        return false;
    }
    s.remove_prefix(p.size());
    if (k + 1 == pieces.size()) {
        return s.empty();
    }
    for (std::size_t n = s.size() + 1; n-- > 0;) {  // longest capture first
        caps.emplace_back(s.substr(0, n));
        if (WildMatch(pieces, s.substr(n), k + 1, caps)) {
            return true;
        }
        caps.pop_back();
    }
    return false;
}

std::string FillStars(std::string out, const std::vector<std::string>& caps) {
    for (const auto& c : caps) {
        const std::size_t star = out.find('*');
        if (star == std::string::npos) {
            break;
        }
        out.replace(star, 1, c);
    }
    std::erase(out, '*');
    return out;
}

std::optional<PlanSwap> ApplyOne(const SwapList& list, const std::string& m) {
    const PlanSwap* hit = nullptr;
    for (const SwapEntry& e : list) {
        if (e.pieces.empty() && e.from == m) {
            hit = &e.swap;
        }
    }
    if (hit) {
        return *hit;
    }
    for (const SwapEntry& e : list) {
        std::vector<std::string> caps;
        if (!e.pieces.empty() && WildMatch(e.pieces, m, 0, caps)) {
            PlanSwap out = e.swap;
            out.to = FillStars(out.to, caps);
            out.toRaw = FillStars(out.toRaw, caps);
            return out;
        }
    }
    return std::nullopt;
}

}  // namespace

std::optional<PlanSwap> ApplySwapChain(const std::vector<SwapList>& chain, const std::string& material, bool sequential) {
    std::optional<PlanSwap> val;
    for (const SwapList& list : chain) {
        if (sequential) {
            if (auto v = ApplyOne(list, val ? val->to : material)) {
                val = std::move(v);
            }
        } else if (auto v = ApplyOne(list, material)) {
            val = std::move(v);
        } else if (val) {
            if (auto v2 = ApplyOne(list, val->to)) {
                val = std::move(v2);
            }
        }
    }
    return val;
}

std::string NormalizeMaterial(std::string_view in) {
    std::string s(in);
    std::replace(s.begin(), s.end(), '/', '\\');
    s = Lower(s);
    std::size_t a = 0, b = s.size();
    while (a < b && IsSpace(s[a])) {
        ++a;
    }
    while (b > a && IsSpace(s[b - 1])) {
        --b;
    }
    s = s.substr(a, b - a);
    const std::size_t i = s.find("materials\\");
    if (i != std::string::npos && i > 0) {
        s = s.substr(i);
    }
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

// ---- sources ---------------------------------------------------------------------------------------------------------
const SourceMesh& SourceCache::Get(const std::string& model) {
    auto it = cache_.find(model);
    if (it != cache_.end()) {
        if (recorder_) {
            recorder_->Note(model, it->second->status == "missing" ? nullptr : &it->second->identity);
            if (it->second->status.starts_with("error")) {
                recorder_->unreadable[model] = it->second->status;
            }
        }
        return *it->second;
    }
    auto mesh = std::make_unique<SourceMesh>();
    std::vector<std::uint8_t> bytes;
    std::string err;
    if (!archives_.Contains(model)) {
        mesh->status = "missing";
    } else if (!archives_.Read(model, bytes, &err, &mesh->identity)) {
        mesh->status = "error: " + err;
        archives_.Peek(model, mesh->identity);  // where it is, for the refusal's identity
    } else {
        try {
            bytes_ += bytes.size();
            mesh->nif = std::make_shared<NifFile>(NifFile::Parse(std::move(bytes)));
            mesh->shapes = WalkScene(*mesh->nif);
            mesh->status = "ok";
            mesh->leafAnimRoot = !mesh->nif->roots.empty() && mesh->nif->BlockType(mesh->nif->roots[0]) == "BSLeafAnimNode";
            mesh->collision = WalkCollision(*mesh->nif);
            for (const CollisionNode& c : mesh->collision) {
                mesh->collisionSummary.push_back(ReadHavokSummary(c.blob, nullptr));
            }
        } catch (const std::exception& e) {
            mesh->status = std::string("error: ") + e.what();
            mesh->shapes.clear();
        }
    }
    if (recorder_) {
        recorder_->Note(model, mesh->status == "missing" ? nullptr : &mesh->identity);
        if (mesh->status.starts_with("error")) {
            recorder_->unreadable[model] = mesh->status;
        }
    }
    return *cache_.emplace(model, std::move(mesh)).first->second;
}

// ---- grouping --------------------------------------------------------------------------------------------------------
namespace {

constexpr std::uint32_t kF2Bit41 = 1u << 9;  // shader flags bit 41 = flags 2 bit 9: CanCombine ignores it

// MaterialsCompatible's alpha part (OG BSMeshCombiner::MaterialsCompatible 0x14283E650): NiAlphaProperty presence, alpha-test
// enable (bit 9) and, when testing, the threshold and test function (bits 10-12); blend enable (bit 0) and, when blending,
// the blend modes (bits 1-8). Other bits do not split. -1: no alpha property.
std::int64_t CkAlphaKey(const std::optional<AlphaInfo>& a) {
    if (!a) {
        return -1;
    }
    const std::uint32_t f = a->flags;
    const bool test = (f >> 9) & 1u, blend = f & 1u;
    std::int64_t key = (test ? 1 : 0) | (blend ? 2 : 0);
    if (test) {
        key |= static_cast<std::int64_t>((f >> 10) & 7u) << 2;
        key |= static_cast<std::int64_t>(a->threshold) << 5;
    }
    if (blend) {
        key |= static_cast<std::int64_t>((f >> 1) & 0xFFu) << 13;
    }
    return key;
}

// The material's content for the CK compatibility test (MaterialsCompatible: material vfunc 0x18(0, 1), a content hash that is
// not a hash of the file: vanilla chunks combine material files that differ only in the fields of BakeOptions::ckMatIgnore).
// A readable BGSM by its parsed fields without the ignored ones, a BGEM by the CRC-32 of its bytes, else the NIF shader block's
// own content (all bytes after the flags, with the texture set ref, the wet material string index and the ignored fields
// blanked, plus what the refs name).
std::string CkBgsmKey(const Material& m, std::uint32_t ignore) {
    std::string k = "B";
    auto raw = [&k](const auto& v) { k.append(reinterpret_cast<const char*>(&v), sizeof v); };
    auto text = [&k](const std::string& s) {
        k += '|';
        k += Lower(s);
    };
    const auto blank = [ignore](std::uint32_t bit, float v) { return (ignore & bit) != 0 ? 0.0f : v; };
    raw(m.tileU), raw(m.tileV), raw(m.uv), raw(m.alpha), raw(m.blend), raw(m.srcBlend), raw(m.dstBlend), raw(m.alphaTestRef);
    raw(m.editorAlphaRef), raw(m.alphaTest), raw(m.zwrite), raw(m.ztest), raw(m.ssr), raw(m.wetSsr), raw(m.decal), raw(m.twoSided);
    raw(m.decalNoFade), raw(m.nonOccluder), raw(m.refraction), raw(m.refractionFalloff), raw(m.refractionPower), raw(m.envMapping);
    raw(m.envMaskScale), raw(m.grayscaleToPaletteColor), raw(blank(kCkIgnorePalette, m.grayscaleToPaletteScale));
    for (const std::string* t : {&m.diffuse, &m.normal, &m.smoothSpec, &m.greyscale, &m.glow, &m.wrinkles, &m.specular, &m.lighting,
                                 &m.flow, &m.envmap, &m.envmapMask, &m.innerLayer, &m.displacement, &m.distanceFieldAlpha, &m.rootMaterial}) {
        text(*t);
    }
    raw(m.rimLighting), raw(m.rimPower), raw(m.backlightPower), raw(m.subsurface), raw(m.subsurfaceRolloff), raw(m.specularEnabled);
    for (const float v : m.specularColor) {
        raw(blank(kCkIgnoreSpecular, v));
    }
    raw(blank(kCkIgnoreSpecMult, m.specularMult)), raw(blank(kCkIgnoreSmooth, m.smoothness)), raw(m.fresnelPower), raw(m.wetness);
    for (const float v : m.hairTint) {
        raw(blank(kCkIgnoreHair, v));
    }
    raw(m.emit), raw(m.emitColor), raw(m.emitMult), raw(m.modelSpaceNormals), raw(m.externalEmittance), raw(m.receiveShadows);
    raw(m.hideSecret), raw(m.castShadows), raw(m.dissolveFade), raw(m.assumeShadowmask), raw(m.glowmap), raw(m.hair), raw(m.tree);
    raw(m.facegen), raw(m.skinTint), raw(m.tessellate), raw(m.anisoLighting), raw(m.skewSpecularAlpha);
    return k;
}

// A value as the engine's material hash takes it: multiplied by `scale` in single precision, cut to an integer towards zero, plus one
// when the cut-off part is at least one half (CVTTSS2SI, then a compare with 0.5f).
std::int32_t CkRound(float v, float scale) noexcept {
    const float x = v * scale;
    if (!(x > -2.0e9f && x < 2.0e9f)) {
        return x > 0.0f ? INT32_MAX : INT32_MIN;  // NaN and out of range: one bucket each, never equal to a real value by accident
    }
    const auto t = static_cast<std::int32_t>(x);
    return t + ((x - static_cast<float>(t)) >= 0.5f ? 1 : 0);
}

// The 19 rounded values of the engine's material hash, in its order (BSLightingShaderMaterialBase::ComputeCRC32, OG 0x142825E70).
void CkAppendRounded(std::string& k, float alpha, float smoothness, float fresnel, const float wet[6], const float spec[3], float specMult,
                     float refraction, float subsurface, float rim, float backlight) {
    const std::int32_t v[19] = {CkRound(alpha, 100), CkRound(smoothness, 1), CkRound(fresnel, 1), CkRound(wet[0], 100), CkRound(wet[1], 1),
                                CkRound(wet[2], 100), CkRound(wet[3], 1), CkRound(wet[4], 100), CkRound(wet[5], 100), CkRound(spec[0], 100),
                                CkRound(spec[1], 100), CkRound(spec[2], 100), CkRound(specMult, 100), CkRound(refraction, 100),
                                CkRound(subsurface, 100), CkRound(rim, 1), CkRound(backlight, 1), CkRound(1.0f, 100) /* lookup scale */, 0};
    k.append(reinterpret_cast<const char*>(v), sizeof v);
}

// The CK's compatibility test for a BGSM, exactly: what the engine's material hash takes from the loaded material. The type of material
// the file makes (default, envmap, glowmap, hair tint, skin tint, face, ...) stands in as the flags that choose it; envmap materials add
// the envmap texture and scale, hair-tint materials the tint (as in their own hash functions).
// The wetness values are the material's after ReceiveValuesFromRootMaterial (0x142826350): a -1 takes the root material's value, as
// the written shader holds it. Vanilla keeps bricktanlt01 (root BrickTemplate_Wet) and brickgreenlt01 (root defaultTemplate_wet) in
// separate chunks, files whose own values are all equal (0000DBBF 3C7FCAF2, 21987E4E).
std::string CkBgsmKeyExact(const Material& m, const Material* root) {
    std::string k = "X";
    auto raw = [&k](const auto& v) { k.append(reinterpret_cast<const char*>(&v), sizeof v); };
    auto text = [&k](const std::string& s) {
        k += '|';
        std::string t = Lower(s);
        std::replace(t.begin(), t.end(), '/', '\\');
        k += t;
    };
    const bool envmap = m.envMapping || !m.envmap.empty();
    raw(m.glowmap), raw(m.hair), raw(m.skinTint), raw(m.facegen), raw(m.tree), raw(m.tessellate), raw(envmap);
    raw(m.uv);
    for (const std::string* t : {&m.diffuse, &m.normal, &m.glow, &m.smoothSpec, &m.greyscale}) {
        text(*t);
    }
    raw(m.tileU), raw(m.tileV);
    float wet[6];
    for (std::size_t i = 0; i < 6; ++i) {
        wet[i] = std::abs(m.wetness[i] + 1.0f) < 0.001f && root ? root->wetness[i] : m.wetness[i];
    }
    const float spec[3] = {m.specularColor[0], m.specularColor[1], m.specularColor[2]};
    CkAppendRounded(k, m.alpha, m.smoothness, m.fresnelPower, wet, spec, m.specularMult, m.refractionPower, m.subsurfaceRolloff, m.rimPower,
                    m.backlightPower);
    if (envmap) {
        text(m.envmap);
        raw(m.envMaskScale);
    }
    if (m.hair) {
        raw(m.hairTint);
    }
    return k;
}

// The same test for a lighting shader without a material file, from the NIF block (ReadShader's offsets): shader type, UV offset and
// scale, texture set entries 0, 1, 2, 7, 3 (diffuse, normal, glow, smooth/spec, greyscale), clamp mode and the rounded values.
std::string CkShaderKeyExact(const NifFile& nif, const ShaderInfo& sh) {
    std::string k = "Y";
    const auto b = nif.Block(sh.block);
    auto f32 = [&b](std::size_t at) {
        float v = 0.0f;
        if (at + 4 <= b.size()) std::memcpy(&v, b.data() + at, 4);
        return v;
    };
    k.append(reinterpret_cast<const char*>(&sh.shaderType), sizeof sh.shaderType);
    for (std::size_t i = 0; i < 4; ++i) {
        const float v = sh.textureSetOffset >= 16 ? f32(sh.textureSetOffset - 16 + 4 * i) : 0.0f;
        k.append(reinterpret_cast<const char*>(&v), sizeof v);
    }
    if (nif.BlockType(sh.textureSet) == "BSShaderTextureSet") {
        const auto set = ReadTextureSet(nif, sh.textureSet);
        for (const std::size_t i : {0u, 1u, 2u, 7u, 3u}) {
            k += '|';
            std::string t = i < set.size() ? Lower(set[i]) : std::string();
            std::replace(t.begin(), t.end(), '/', '\\');
            k += t;
        }
    }
    const std::size_t w = sh.wetOffset;
    std::uint32_t clamp = 0;
    if (w + 8 <= b.size()) std::memcpy(&clamp, b.data() + w + 4, 4);
    k.append(reinterpret_cast<const char*>(&clamp), sizeof clamp);
    const float spec[3] = {f32(w + 20), f32(w + 24), f32(w + 28)};
    const std::size_t g = sh.grayscaleOffset;
    const float wet[6] = {f32(g + 8), f32(g + 12), f32(g + 16), f32(g + 20), f32(g + 24), f32(g + 28)};
    const float rim = f32(w + 40);
    const float backlight = sh.backlightOffset ? f32(sh.backlightOffset) : 0.0f;
    CkAppendRounded(k, f32(w + 8), f32(w + 16), f32(g + 4), wet, spec, f32(w + 32), f32(w + 12), f32(w + 36),
                    rim == std::numeric_limits<float>::max() ? 0.0f : rim, backlight);
    return k;
}

// The names of a BSShaderTextureSet block (u32 count, sized strings); empty when it does not parse.
std::vector<std::string> TextureSetNames(std::span<const std::uint8_t> bytes) {
    std::vector<std::string> names;
    if (bytes.size() < 4) {
        return names;
    }
    std::uint32_t count = 0;
    std::memcpy(&count, bytes.data(), 4);
    std::size_t p = 4;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t n = 0;
        if (p + 4 > bytes.size()) {
            return {};
        }
        std::memcpy(&n, bytes.data() + p, 4);
        if (n > bytes.size() - p - 4) {
            return {};
        }
        names.emplace_back(reinterpret_cast<const char*>(bytes.data() + p + 4), n);
        p += 4 + n;
    }
    return names;
}

// Offsets in a written lighting shader after the controller ref (BSLightingShaderProperty::SaveBinary, FO4): flags 1 and 2, UV offset
// and scale 8, texture set ref 24, emissive colour 28 and multiple 40, wet material 44, clamp 48, alpha 52, refraction 56, smoothness
// 60, specular colour 64 and multiple 76, subsurface rolloff 80, rim 84, backlight 88, grayscale to palette scale 92, fresnel 96,
// wetness 100 (6 floats), then the material type's own bytes from 124.
constexpr std::size_t kLtUv = 8, kLtEmit = 28, kLtEmitMult = 40, kLtClamp = 48, kLtAlpha = 52, kLtRefraction = 56, kLtSmooth = 60,
                      kLtSpec = 64, kLtSpecMult = 76, kLtSubsurface = 80, kLtRim = 84, kLtBacklight = 88, kLtGrayscale = 92,
                      kLtFresnel = 96, kLtWet = 100, kLtTypeTail = 124;

float TailF32(std::span<const std::uint8_t> t, std::size_t at) noexcept {
    float v = 0.0f;
    std::memcpy(&v, t.data() + at, 4);
    return v;
}

std::string HashTextureName(const std::string& s) {
    std::string t = Lower(s);
    std::replace(t.begin(), t.end(), '/', '\\');
    if (t.starts_with("data\\")) {
        t.erase(0, 5);
    }
    if (t.starts_with("textures\\")) {
        t.erase(0, 9);
    }
    return t;
}

// What the engine's material hash (BSLightingShaderMaterialBase::ComputeCRC32, see kCkMatExact) takes from a WRITTEN lighting shader,
// read back from its bytes after the controller ref and its texture names: the type, UV offset and scale, the diffuse, normal, glow,
// smooth/spec and greyscale names, the clamp mode and the 19 rounded values. Empty when the tail is too short.
std::string WrittenShaderHashKey(std::uint32_t type, std::span<const std::uint8_t> tail, const std::vector<std::string>& textures) {
    std::string k;
    if (tail.size() < kLtTypeTail) {
        return k;
    }
    k.append(reinterpret_cast<const char*>(&type), sizeof type);
    k.append(reinterpret_cast<const char*>(tail.data() + kLtUv), 16);
    for (const std::size_t i : {0u, 1u, 2u, 7u, 3u}) {
        k += '|';
        k += i < textures.size() ? HashTextureName(textures[i]) : std::string();
    }
    k.append(reinterpret_cast<const char*>(tail.data() + kLtClamp), 4);
    const float spec[3] = {TailF32(tail, kLtSpec), TailF32(tail, kLtSpec + 4), TailF32(tail, kLtSpec + 8)};
    float wet[6];
    for (std::size_t i = 0; i < 6; ++i) {
        wet[i] = TailF32(tail, kLtWet + 4 * i);
    }
    const float rim = TailF32(tail, kLtRim);
    CkAppendRounded(k, TailF32(tail, kLtAlpha), TailF32(tail, kLtSmooth), TailF32(tail, kLtFresnel), wet, spec, TailF32(tail, kLtSpecMult),
                    TailF32(tail, kLtRefraction), TailF32(tail, kLtSubsurface), rim == std::numeric_limits<float>::max() ? 0.0f : rim,
                    TailF32(tail, kLtBacklight));
    return k;
}

// The CK's material database keeps ONE material per engine material hash for its whole session: a model whose material makes a hash
// already held is drawn with the held material, whose values are those of whichever model loaded it first, often a model outside the
// cell (0000DDA0: the paper debris chunks, from officepaperdebris02 / 04 with specular 0x3F62E300 / 0x3F62E302, hold
// officepaperdebris05's 0x3F62E30B; PlasticEmergencyLight01Off's grayscale to palette scale 0.50196 is written as ...On's 0.502;
// BldCarpetDeco01NoDecal's 0.502 as ...Alpha's 0.50196). The session's load order cannot be known, but the existing file of the cell
// shows the result: when our chunk and the file's chunk make the same hash, the file's material values are taken. The hashed values
// are equal after the hash's rounding by construction; a value the hash does not look at (emissive colour and multiple, grayscale to
// palette scale, the type's own bytes) is taken only within 0.01 of ours, so that an edited material is not undone (counted
// apart). `ours` is the chunk's lighting tail as written (flags 1 first). Returns whether anything was taken.
bool TakeSharedMaterialValues(std::span<std::uint8_t> ours, std::uint32_t type, const std::vector<std::string>& ourTextures,
                              std::span<const std::uint8_t> file, std::uint32_t fileType, const std::vector<std::string>& fileTextures,
                              BakeStats& stats) {
    if (type != fileType || ours.size() != file.size() || ours.size() < kLtTypeTail) {
        return false;
    }
    const std::string a = WrittenShaderHashKey(type, ours, ourTextures);
    if (a.empty() || a != WrittenShaderHashKey(fileType, file, fileTextures)) {
        stats.Add("vanilla_order_material_hash_differs");
        return false;
    }
    bool changed = false;
    auto take = [&](std::size_t at, std::size_t n) {
        if (std::memcmp(ours.data() + at, file.data() + at, n) != 0) {
            std::memcpy(ours.data() + at, file.data() + at, n);
            changed = true;
        }
    };
    auto within = [&](std::size_t at, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const float x = TailF32(ours, at + 4 * i), y = TailF32(file, at + 4 * i);
            if (!(std::abs(x - y) <= 0.01f)) {
                return false;
            }
        }
        return true;
    };
    // Hashed (equal after rounding): alpha, refraction, smoothness, specular colour and multiple, subsurface, backlight, fresnel,
    // wetness. The rim slot and the UV (hashed exactly) stay ours.
    take(kLtAlpha, kLtRim - kLtAlpha);
    take(kLtBacklight, 4);
    take(kLtFresnel, kLtTypeTail - kLtFresnel);
    const struct {
        std::size_t at, count;
        const char* name;
    } loose[] = {{kLtEmit, 3, "emit_colour"}, {kLtEmitMult, 1, "emit_mult"}, {kLtGrayscale, 1, "grayscale"}};
    for (const auto& f : loose) {
        if (within(f.at, f.count)) {
            take(f.at, 4 * f.count);
        } else {
            stats.Add(std::string("vanilla_order_material_far_") + f.name);
        }
    }
    const std::size_t typeTail = ours.size() - kLtTypeTail;
    if (typeTail > 0) {
        // Environment map: scale (float) and two SSR bytes; hair tint: a colour. Floats only when near, bytes as they are.
        if (type == 1 && typeTail >= 4 && within(kLtTypeTail, 1)) {
            take(kLtTypeTail, 4);
        } else if (type == 6 && typeTail >= 12 && within(kLtTypeTail, 3)) {
            take(kLtTypeTail, 12);
        } else if (std::memcmp(ours.data() + kLtTypeTail, file.data() + kLtTypeTail, typeTail) != 0) {
            stats.Add("vanilla_order_material_type_tail_differs");
        }
    }
    stats.Add(changed ? "vanilla_order_material_values_taken" : "vanilla_order_material_values_same");
    return changed;
}

std::string CkMaterialKey(const NifFile& nif, const ShaderInfo& sh, const std::string& material, MaterialCache& materials,
                          std::uint32_t ignore) {
    if (!material.empty()) {
        if (const Material* m = materials.Get(material)) {
            if (!m->effect) {
                return (ignore & kCkMatExact) ? CkBgsmKeyExact(*m, materials.Root(*m)) : CkBgsmKey(*m, ignore);
            }
            if (const SourceIdentity* id = materials.Identity(material)) {
                char text[16];
                std::snprintf(text, sizeof text, "H%08X", id->crc32);
                return text;
            }
        }
    }
    if ((ignore & kCkMatExact) && sh.kind == 'L') {
        return CkShaderKeyExact(nif, sh);
    }
    std::string key = "N";
    key += sh.kind;
    const auto b = nif.Block(sh.block);
    const std::size_t base = std::min(b.size(), sh.tailStart + 8);
    std::vector<std::uint8_t> tail(b.begin() + static_cast<std::ptrdiff_t>(base), b.end());
    auto zero = [&](std::size_t at, std::size_t n) {
        if (at >= base && at + n <= b.size()) {
            std::memset(tail.data() + (at - base), 0, n);
        }
    };
    if (sh.kind == 'L') {
        zero(sh.textureSetOffset, 4);
        zero(sh.wetOffset, 4);
        // After the wet material index: clamp, alpha, refraction power, smoothness, specular colour, specular multiplier.
        if (ignore & kCkIgnoreSmooth) {
            zero(sh.wetOffset + 16, 4);
        }
        if (ignore & kCkIgnoreSpecular) {
            zero(sh.wetOffset + 20, 12);
        }
        if (ignore & kCkIgnoreSpecMult) {
            zero(sh.wetOffset + 32, 4);
        }
        if (ignore & kCkIgnorePalette) {
            zero(sh.grayscaleOffset, 4);
        }
        if (nif.BlockType(sh.textureSet) == "BSShaderTextureSet") {
            for (const auto& t : ReadTextureSet(nif, sh.textureSet)) {
                key += '|';
                key += Lower(t);
            }
        }
        key += '|';
        key += Lower(sh.wetMaterial);
    }
    key += '|';
    key.append(reinterpret_cast<const char*>(tail.data()), tail.size());
    return key;
}

bool CkMarkerName(const SceneShape& s) { return Lower(s.name).find("editormarker") != std::string::npos; }

// The CK's entry test without the room check: compatible with the chunk's first shape (CkCompatible for specs made with
// ckCompat, else the whole render-state spec) and the same leaf state, leaf amplitude and frequency within 1e-4.
bool CkAccepts(const Chunk& c, const ChunkSpec& spec, const std::optional<std::array<float, 2>>& leaf) {
    if (!spec.materialKey.empty() ? !CkCompatible(c.spec, spec) : !(c.spec == spec)) {
        return false;
    }
    if (c.ckLeaf != leaf.has_value()) {
        return false;
    }
    return !leaf || (std::abs(c.leaf[0] - (*leaf)[0]) <= 1e-4f && std::abs(c.leaf[1] - (*leaf)[1]) <= 1e-4f);
}

}  // namespace

std::vector<const PlanRef*> RefsInOrder(const PlanKey& key, const BakeOptions& opt) {
    std::vector<const PlanRef*> refs;
    refs.reserve(key.refs.size());
    for (const PlanRef& r : key.refs) {
        refs.push_back(&r);
    }
    if (opt.ckRefOrder) {
        std::stable_sort(refs.begin(), refs.end(), [](const PlanRef* a, const PlanRef* b) {
            if (a->ckRank.has_value() != b->ckRank.has_value()) {
                return a->ckRank.has_value();  // refs without a rank after the ranked ones, in plan order
            }
            return a->ckRank.value_or(0) < b->ckRank.value_or(0);
        });
    }
    return refs;
}

std::vector<const PlanPart*> PartsInOrder(const PlanRef& ref, const BakeOptions& opt) {
    std::vector<const PlanPart*> out;
    out.reserve(ref.parts.size());
    for (const PlanPart& p : ref.parts) {
        out.push_back(&p);
    }
    if (opt.ckScolOrder == 0 || ref.type != "SCOL" || out.size() < 2) {
        return out;
    }
    if (opt.ckScolOrder == 1) {
        std::reverse(out.begin(), out.end());
        return out;
    }
    // Groups of consecutive placements of one part base (one SCOL ONAM entry).
    std::vector<std::vector<const PlanPart*>> groups;
    for (const PlanPart* p : out) {
        if (groups.empty() || groups.back().front()->model != p->model || groups.back().front()->edid != p->edid) {
            groups.emplace_back();
        }
        groups.back().push_back(p);
    }
    if (opt.ckScolOrder == 2) {
        std::reverse(groups.begin(), groups.end());
    } else {
        for (auto& g : groups) {
            std::reverse(g.begin(), g.end());
        }
    }
    out.clear();
    for (const auto& g : groups) {
        out.insert(out.end(), g.begin(), g.end());
    }
    return out;
}

void OrderInstances(std::vector<Chunk>& chunks) {
    const auto rank = [](std::uint32_t ref) {
        std::uint64_t x = ((static_cast<std::uint64_t>(ref) << 32) | ref) ^ 0x1AF5FCFFE3839EA9ull;
        x ^= x >> 33;
        x *= 0xFF51AFD7ED558CCDull;
        x ^= x >> 33;
        x *= 0xC4CEB9FE1A85EC53ull;
        x ^= x >> 33;
        return x;
    };
    for (Chunk& ch : chunks) {
        for (ChunkObject& o : ch.objects) {
            std::stable_sort(o.instances.begin(), o.instances.end(),
                             [&](const ChunkInstance& a, const ChunkInstance& b) { return rank(a.ref) < rank(b.ref); });
        }
    }
}

bool CkCompatible(const ChunkSpec& a, const ChunkSpec& b) noexcept {
    return a.kind == b.kind && a.vdesc == b.vdesc && a.materialKey == b.materialKey && a.alphaState == b.alphaState &&
           a.flags1 == b.flags1 && (a.flags2 & ~kF2Bit41) == (b.flags2 & ~kF2Bit41);
}

std::size_t CkFitChunk(const std::vector<Chunk>& chunks, const ChunkSpec& spec, const std::optional<std::array<float, 2>>& leaf,
                       std::uint32_t nverts, bool countVerts) {
    for (std::size_t i = chunks.size(); i-- > 0;) {
        if (CkAccepts(chunks[i], spec, leaf) && (!countVerts || chunks[i].nverts + nverts < 0xFFFFu)) {
            return i;
        }
    }
    return chunks.size();
}

std::vector<Chunk> GroupKey(const PlanKey& key, SourceCache& sources, MaterialCache& materials, const BakeOptions& opt,
                            BakeStats& stats) {
    std::vector<Chunk> chunks;
    std::map<ChunkSpec, std::vector<std::size_t>> bySpec;

    // One shape of one part instance into its chunk. `leafShape`: a shape of a deferred BSLeafAnimNode subtree (ckLeafDefer).
    // Leaf amplitude and frequency of a part's leaf-animated shapes. With ckCompat a static collection's parts take 10 and 4, not their
    // own base's DNAM: all 146 leaf chunks of the 97 vanilla keys (of 115 cells) whose leafy shapes come only from SCOL parts hold 10 / 4,
    // while standalone STATs hold their DNAM values.
    // A base without leaf values in its DNAM keeps the engine's own: TESObjectSTAT's constructor (OG 0x140346350) sets amplitude and
    // frequency to 1.0 and Load streams DNAM over them only as far as the record goes. Zeros in a chunk's header make the game's
    // leaf-animated precombine shader throw the chunk's vertices across the screen (SS2 Sanctuary, lab ss13: one maple tree).
    const auto leafOf = [&](const PlanRef& ref, const PlanPart& part) {
        if (opt.ckCompat && ref.type == "SCOL") {
            return std::array<float, 2>{10.0f, 4.0f};
        }
        return part.leaf.value_or(std::array<float, 2>{1.0f, 1.0f});
    };
    // A leaf-animated shader (flags 2 bit 29) reads the chunk's leaf values whatever the mesh's root is.
    const auto treeAnim = [](const SceneShape& s) { return s.shader && (s.shader->flags2 & (1u << 29)) != 0; };
    auto add = [&](const PlanRef& ref, const PlanPart& part, const SourceMesh& src, const SceneShape& s, bool leafShape) {
        stats.Add("shapes_seen");
        if (opt.ckMarkerName ? CkMarkerName(s) : IsEditorMarker(s)) {
            stats.Add("excluded_editor_marker");
            return;
        }
        if (opt.ckMarkerName && IsEditorMarker(s)) {
            stats.Add("ck_marker_by_path_only_kept");
        }
        // App-culled: the engine does not draw the shape and the CK leaves it out. By default the flag of every node above it
        // below the model root counts too (never the root's own: SceneShape::hidden); ckCulled alone is the CK's own test, the
        // shape's flag.
        if ((opt.excludeHidden && s.hidden) || (opt.ckCulled && (s.shape.av.flags & 1u) != 0)) {
            stats.Add("excluded_app_culled");
            return;
        }
        if (s.shape.nverts == 0) {
            stats.Add("excluded_empty_shape");
            return;
        }
        if (s.shape.vertices.empty()) {
            stats.Add("excluded_shape_without_data");
            return;
        }
        if (s.skinned) {
            stats.Add("excluded_skinned");
            return;
        }
        if (s.billboard || s.controlled) {
            stats.Add(s.billboard ? "odd_billboard_shapes" : "odd_controlled_shapes");
            if (opt.excludeOdd) {
                return;
            }
        }
        if (!s.shader) {
            // No shader, or one that is neither lighting nor effect (water, sky and the like). A chunk cannot hold the shape, a
            // file written without a shader fails its own verification, and leaving the shape out would take it from the picture
            // together with the ref's own 3D. The cell is refused, before any file is made.
            stats.Add("refused_shape_without_shader");
            throw BakeRefusal(part.model + ": shape '" + s.name + "' has no lighting or effect shader");
        }
        if (vdesc::FullPrecision(s.shape.vdesc) && s.shape.vdesc != vdesc::Canonical(vdesc::Attributes(s.shape.vdesc))) {
            // A packed object is written with half-precision positions (below); a full-precision layout that is not the canonical one
            // cannot be rewritten safely. The cell is refused, before any file is made.
            stats.Add("refused_full_precision_layout");
            throw BakeRefusal(part.model + ": shape '" + s.name + "' has an unusual full-precision vertex layout");
        }
        const std::string mat0 = s.shader ? NormalizeMaterial(s.shader->name) : std::string();
        std::optional<PlanSwap> chainSwap;
        const PlanSwap* swap = nullptr;
        if (!part.swapChain.empty()) {
            chainSwap = ApplySwapChain(part.swapChain, mat0, opt.ckCompat && ref.type == "SCOL");
            swap = chainSwap ? &*chainSwap : nullptr;
        } else if (const auto sw = part.swaps.find(mat0); sw != part.swaps.end()) {
            swap = &sw->second;
        }
        // A swap to the material the shape already has changes nothing, and the CK does not rename the shader for it, with or without a
        // colour remap index (vanilla E4CC 2776F5AC: IndustrialGreeb10's machinekit -> machinekit swaps leave "Materials\SetDressing\
        // MachineKit\..." names; 115 cells: 54 such shapes without a remap, 2,191 with one). Only its remap index is kept.
        std::optional<float> sameMaterialRemap;
        if (opt.ckCompat && swap && swap->to == mat0) {
            stats.Add(swap->colorRemap ? "ck_swap_to_same_material_with_remap" : "ck_swap_to_same_material");
            sameMaterialRemap = swap->colorRemap;
            swap = nullptr;
        }
        if (opt.ckCompat && swap && !materials.Get(swap->to)) {
            // The CK keeps the source material when the swap's target file does not exist (vanilla chunks named after the
            // source, e.g. concretesw01 swapped to the absent grassdried01).
            stats.Add("ck_swap_target_missing");
            swap = nullptr;
        }
        ChunkSpec spec;
        spec.kind = s.shader ? s.shader->kind : 0;
        spec.material = swap ? swap->to : mat0;
        spec.colors = vdesc::HasColors(s.shape.vdesc);
        spec.vertexAlpha = s.shader && ((s.shader->flags1 >> 3) & 1) != 0;
        spec.alphaProperty = s.shape.alpha >= 0;
        spec.hidden = part.hidden;
        const Material* lmat = nullptr;
        if (opt.materialShaders && spec.kind == 'L') {
            lmat = materials.Get(spec.material);
            if (lmat && lmat->effect) {
                lmat = nullptr;
            }
        }
        // The material the alpha property comes from: the BGSM of a lighting shape, the BGEM of an effect shape.
        const Material* amat = lmat;
        if (opt.materialShaders && spec.kind == 'E') {
            if (const Material* e = materials.Get(spec.material); e && e->effect) {
                amat = e;
            }
        }
        if (opt.ckCompat && swap && spec.kind == 'L' && s.shader) {
            // The CK's swap step (BGSModelMaterialSwap::Apply -> BSShaderData::ApplyMaterialData(data, geometry, true)): every flag from
            // the new material but the decal pair, which stays as the original material set it; blending only from a decal material.
            // (The model's own NIF flags instead: 832 chunks of the 115 cells differ, against 13; the 13 include 0600805B's
            // BillboardSmSign01 under a swap from BillboardsNukaCherry.BGSM, where vanilla holds no decal pair.)
            const Material* lmat0 = opt.materialShaders ? materials.Get(mat0) : nullptr;
            if (lmat0 && lmat0->effect) {
                lmat0 = nullptr;
            }
            spec.swapDecal = FinalFlags(*s.shader, lmat0, spec.colors, spec.hidden, opt.materialShaders).f1 & kF1SwapKeep;
            spec.swapDecalSet = true;
            spec.swapNoBlend = lmat && lmat->blend && !lmat->decal;
            stats.Add("ck_swapped_lighting_shapes");
        }
        if (opt.keyMode == KeyMode::RenderState && s.shader) {
            const ShaderFlags fl = SwapAdjusted(FinalFlags(*s.shader, lmat, spec.colors, spec.hidden, opt.materialShaders), spec);
            if (spec.kind == 'L') {  // effect shaders: material (or identity) only
                spec.flags1 = fl.f1;
                spec.flags2 = fl.f2;
            }
            // Final alpha property: presence, flags and threshold.
            const auto al = SwapAdjusted(FinalAlpha(*src.nif, s, amat, opt.materialShaders), spec);
            spec.alphaProperty = al.has_value();
            spec.alphaState = al ? (static_cast<std::int64_t>(al->flags) | (std::int64_t{al->threshold} << 16)) : -1;
            if (spec.material.empty()) {
                spec.identity = ShaderIdentity(*src.nif, *s.shader);
            }
        }
        // One packed vertex desc per chunk, as CanCombine asks: the game builds a chunk whose header counts pass 63 and 95 and that has
        // an object with more than one instance as a merge-instanced shape (BSPackedCombinedGeomDataExtra::ShouldUseMergeInstancing),
        // whose build copies every object's vertices as they are into one buffer of the chunk's half-precision desc. Every object is
        // written half precision (WriteOcNif), so objects of one attribute set share a chunk whatever precision their mesh has, and
        // objects of different attribute sets never do (vanilla: none in 35,852 chunks).
        spec.vdesc = vdesc::FullPrecision(s.shape.vdesc) ? vdesc::HalfDesc(s.shape.vdesc) : s.shape.vdesc;
        if (opt.ckCompat) {
            // CanCombine: the loaded shapes' vertex desc (above), material content, alpha state and every shader flag but bit 41.
            if (s.shader) {
                const ShaderFlags fl = SwapAdjusted(FinalFlags(*s.shader, lmat, spec.colors, spec.hidden, opt.materialShaders), spec);
                spec.alphaState = CkAlphaKey(SwapAdjusted(FinalAlpha(*src.nif, s, amat, opt.materialShaders), spec));
                spec.materialKey = CkMaterialKey(*src.nif, *s.shader, spec.material, materials, opt.ckMatIgnore);
                // An effect shader with a BGEM takes its flags from the material at load, which this model does not
                // rebuild: its material content stands for them. Every other shader compares its final flags.
                const bool effectFromFile = spec.kind == 'E' && spec.materialKey.starts_with("H");
                spec.flags1 = effectFromFile ? 0u : fl.f1;
                spec.flags2 = effectFromFile ? 0u : fl.f2;
            } else {
                spec.materialKey = "X" + spec.material;
            }
        }

        const std::uint32_t nv = s.shape.nverts;
        const std::optional<std::array<float, 2>> leaf =
            leafShape ? std::optional<std::array<float, 2>>(leafOf(ref, part)) : std::nullopt;
        std::size_t target = chunks.size();
        if (opt.ckFit || opt.ckCompat || opt.ckLeafDefer) {
            if (opt.ckFit) {
                target = CkFitChunk(chunks, spec, leaf, nv, true);  // newest compatible chunk with room
            } else {
                for (std::size_t i = chunks.size(); i-- > 0;) {  // the last-chunk rule: only the newest compatible chunk
                    if (CkAccepts(chunks[i], spec, leaf)) {
                        if (chunks[i].nverts + nv <= opt.vertexCap) {
                            target = i;
                        }
                        break;
                    }
                }
            }
            if (target == chunks.size() &&
                std::any_of(chunks.begin(), chunks.end(), [&](const Chunk& c) { return CkAccepts(c, spec, leaf); })) {
                stats.Add("vertex_cap_splits");
            }
        } else {
            auto& list = bySpec[spec];
            // Vertex cap (u16 vertex count per chunk): the instance goes to the last chunk of its spec (or the first
            // with room, --first-fit) when it fits, else to a new chunk.
            if (opt.firstFit) {
                for (const std::size_t ci : list) {
                    if (chunks[ci].nverts + nv <= opt.vertexCap) {
                        target = ci;
                        break;
                    }
                }
            } else if (!list.empty() && chunks[list.back()].nverts + nv <= opt.vertexCap) {
                target = list.back();
            }
            if (target == chunks.size()) {
                if (!list.empty()) {
                    stats.Add("vertex_cap_splits");
                }
                list.push_back(chunks.size());
            }
        }
        // The CK renames a swapped shader to "data\materials\" + the swap's own string (bRenamePropertiesOnMaterialSwap; vanilla
        // E078 0971F8CA: "data\materials\Architecture\Buildings\brickred01.bgsm").
        std::string shaderName = swap ? (opt.ckCompat ? "data\\materials\\" + swap->toRaw : SwappedMaterialName(swap->toRaw))
                                      : (s.shader ? s.shader->name : std::string());
        const bool newChunk = target == chunks.size();
        if (newChunk) {
            Chunk c;
            c.spec = spec;
            c.materialName = shaderName;
            c.firstMesh = &src;
            c.firstShape = &s;
            if (leaf) {
                c.leaf = *leaf;
                c.leafSet = true;
                c.ckLeaf = true;
            }
            chunks.push_back(std::move(c));
        }
        Chunk& ch = chunks[target];
        const auto okey = std::make_tuple(part.model, s.block, opt.ckObjects ? std::string() : spec.material);
        auto oi = ch.objectIndex.find(okey);
        if (oi == ch.objectIndex.end()) {
            ChunkObject o;
            o.mesh = &src;
            o.shape = &s;
            o.model = part.model;
            o.material = spec.material;
            oi = ch.objectIndex.emplace(okey, ch.objects.size()).first;
            ch.objects.push_back(std::move(o));
        }
        ChunkInstance in;
        while (in.variant < ch.variants.size() &&
               !(ch.variants[in.variant].spec == spec && ch.variants[in.variant].name == shaderName)) {
            ++in.variant;
        }
        const bool newVariant = in.variant == ch.variants.size();
        if (newVariant) {
            ch.variants.push_back({spec, std::move(shaderName), &src, &s});
        }
        switch (opt.shapeTransform) {
        case ShapeTransform::SkipRoot: {
            // Level by level in float as the engine updates world transforms (parent world x local), the reference placement in place of
            // the model root's own transform: bit for bit what the CK writes (a double product of the chain differs in the last bits).
            in.xf = part.xf;
            for (const Transform& local : s.chain) {
                in.xf = ComposeAsEngine(in.xf, local);
            }
            break;
        }
        case ShapeTransform::Full: in.xf = Compose(part.xf, s.world); break;
        case ShapeTransform::None: in.xf = part.xf; break;
        }
        in.ref = ref.ref;
        // Palette scale (verified on 49,398 vanilla instances): the material's grayscale to palette scale (the
        // source shader's value when there is no readable BGSM; 0 for effect shaders), replaced by the base's
        // MODC, else the swap's colour remap index, when the material uses grayscale to palette colour.
        in.paletteScale = 0.0f;
        bool paletteMaterial = true;
        if (spec.kind == 'L') {
            in.paletteScale = lmat ? lmat->grayscaleToPaletteScale : (s.shader ? s.shader->grayscaleToPaletteScale : 0.0f);
            paletteMaterial = !lmat || lmat->grayscaleToPaletteColor;
        }
        if (paletteMaterial && part.colorRemap) {
            in.paletteScale = *part.colorRemap;
        } else if (paletteMaterial && swap && swap->colorRemap) {
            in.paletteScale = *swap->colorRemap;
        } else if (paletteMaterial && sameMaterialRemap) {
            in.paletteScale = *sameMaterialRemap;
        }
        if (newChunk) {
            ch.firstPalette = in.paletteScale;
        }
        if (newVariant) {
            ch.variants[in.variant].palette = in.paletteScale;
        }
        if (!opt.ckLeafDefer && !ch.leafSet && (src.leafAnimRoot || treeAnim(s))) {
            ch.leaf = leafOf(ref, part);
            ch.leafSet = true;
        }
        ch.objects[oi->second].instances.push_back(in);
        ch.nverts += nv;
        ch.ntris += s.shape.ntris;
        stats.Add("instances");
    };

    // The shape stream: refs in plan order, or the CK's (ck_rank); each part's shapes depth first; with ckLeafDefer the
    // BSLeafAnimNode subtrees go after every other shape of the key, in the order they were met.
    const std::vector<const PlanRef*> refs = RefsInOrder(key, opt);
    struct Deferred {
        const PlanRef* ref;
        const PlanPart* part;
        const SourceMesh* src;
        const SceneShape* shape;
    };
    std::vector<Deferred> deferred;
    for (const PlanRef* ref : refs) {
        stats.Add("refs");
        for (const PlanPart* partp : PartsInOrder(*ref, opt)) {
            const PlanPart& part = *partp;
            stats.Add("parts");
            const SourceMesh& src = sources.Get(part.model);
            if (src.status != "ok") {
                stats.Add(src.status == "missing" ? "src_missing" : "src_error");
                continue;
            }
            for (const SceneShape& s : src.shapes) {
                if (opt.ckLeafDefer && s.leafNode >= 0) {
                    deferred.push_back({ref, &part, &src, &s});
                    continue;
                }
                add(*ref, part, src, s, false);
            }
        }
    }
    if (!deferred.empty()) {
        stats.Add("ck_leaf_shapes_deferred", deferred.size());
    }
    for (const Deferred& d : deferred) {
        add(*d.ref, *d.part, *d.src, *d.shape, true);
    }
    return chunks;
}

std::vector<OrderChunk> ReadChunkOrder(const std::vector<std::uint8_t>& ocNif) {
    std::vector<OrderChunk> out;
    try {
        const NifFile f = NifFile::Parse(ocNif);
        for (const SceneShape& s : WalkScene(f)) {
            OrderChunk chunk;
            chunk.shader = s.shader ? s.shader->name : std::string();
            if (s.shader && s.shader->kind == 'L') {
                const auto b = f.Block(s.shader->block);
                if (s.shader->tailStart < b.size()) {
                    chunk.lightingType = s.shader->shaderType;
                    chunk.lightingTail.assign(b.begin() + static_cast<std::ptrdiff_t>(s.shader->tailStart), b.end());
                }
            }
            if (s.shader && s.shader->kind == 'L' && f.Valid(s.shader->textureSet) && f.BlockType(s.shader->textureSet) == "BSShaderTextureSet") {
                chunk.textures = ReadTextureSet(f, s.shader->textureSet);
            } else if (s.shader && s.shader->kind == 'E') {
                chunk.textures = EffectTailStrings(f.Block(s.shader->block).subspan(s.shader->tailStart));
            }
            bool packed = false;
            for (const std::int32_t x : s.shape.av.net.extras) {
                if (!packed && f.BlockType(x).starts_with("BSPackedCombined")) {
                    packed = true;
                    for (const PackedObject& o : ReadPackedExtra(f, x).objects) {
                        auto& list = chunk.objects.emplace_back();
                        for (const PackedInstance& in : o.instances) {
                            list.push_back({o.nverts, o.triCount, in.t, in.r, {in.bound[0], in.bound[1], in.bound[2]}});
                        }
                    }
                }
            }
            if (!packed) {
                return {};
            }
            out.push_back(std::move(chunk));
        }
    } catch (const std::exception&) {
        return {};
    }
    return out;
}

void ApplyChunkOrder(std::vector<Chunk>& chunks, const std::vector<OrderChunk>& order, BakeStats& stats) {
    if (order.empty() || chunks.empty()) {
        return;
    }
    using Rank = std::array<std::uint32_t, 3>;  // chunk, object, instance in the file
    constexpr Rank kNotFound{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    struct Spot {
        Rank rank;
        std::array<float, 3> t;
        std::array<float, 9> r;
        std::array<std::uint32_t, 3> tris{};
        std::array<float, 3> centre{};
        bool used = false;
    };
    // The file's instances on a 1-unit grid per vertex count; a lookup searches the 27 cells around a position.
    std::vector<Spot> spots;
    std::map<std::tuple<std::uint32_t, std::int64_t, std::int64_t, std::int64_t>, std::vector<std::size_t>> grid;
    const auto cellOf = [](double v) { return static_cast<std::int64_t>(std::floor(v)); };
    for (std::uint32_t c = 0; c < order.size(); ++c) {
        for (std::uint32_t o = 0; o < order[c].objects.size(); ++o) {
            for (std::uint32_t i = 0; i < order[c].objects[o].size(); ++i) {
                const OrderInstance& in = order[c].objects[o][i];
                grid[{in.nverts, cellOf(in.t[0]), cellOf(in.t[1]), cellOf(in.t[2])}].push_back(spots.size());
                spots.push_back({Rank{c, o, i}, in.t, in.r, in.tris, in.boundCentre});
            }
        }
    }
    std::vector<std::string> fileShader;
    for (const OrderChunk& c : order) {
        fileShader.push_back(NormalizeMaterial(c.shader));
    }
    // An unused instance with the same vertex count within 0.5 units. Preferred in turn: the same triangle counts per LOD (two objects of
    // one vertex count: 0000DF04 1CC4E7D3, 0000E05A 3BB2127F), the nearest bound centre (two shapes of one model under one transform:
    // 0000E039 00000000), a file chunk with the shape's own shader name (two shapes of one model with equal vertex
    // counts at one place: 0000DE7B 29BEBC81, plywood and wood tile), the nearest rotation (two placements at one point:
    // 0000DEE2 2776F5AC), the nearest position, the earlier place in the file (instances at one spot keep the file's order).
    const auto find = [&](std::uint32_t nverts, const std::array<std::uint32_t, 3>& ntris, const Transform& xf, const Vec3& centre,
                          const std::string& shader) {
        constexpr double kMaxDist2 = 0.25;  // 0.5 units
        std::size_t best = spots.size();
        double bestD = 0.0, bestRot = 0.0, bestCentre = 0.0;
        bool bestTris = false, bestNamed = false;
        const std::int64_t x = cellOf(xf.t.x), y = cellOf(xf.t.y), z = cellOf(xf.t.z);
        for (std::int64_t dx = -1; dx <= 1; ++dx) {
            for (std::int64_t dy = -1; dy <= 1; ++dy) {
                for (std::int64_t dz = -1; dz <= 1; ++dz) {
                    const auto it = grid.find({nverts, x + dx, y + dy, z + dz});
                    if (it == grid.end()) {
                        continue;
                    }
                    for (const std::size_t k : it->second) {
                        const Spot& sp = spots[k];
                        if (sp.used) {
                            continue;
                        }
                        const double ex = sp.t[0] - xf.t.x, ey = sp.t[1] - xf.t.y, ez = sp.t[2] - xf.t.z;
                        const double d = ex * ex + ey * ey + ez * ez;
                        if (d > kMaxDist2) {
                            continue;
                        }
                        double rot = 0.0;
                        for (std::size_t j = 0; j < 9; ++j) {
                            const double e = sp.r[j] - xf.r[j];
                            rot += e * e;
                        }
                        const bool tris = sp.tris == ntris;
                        const double cx = sp.centre[0] - centre.x, cy = sp.centre[1] - centre.y, cz = sp.centre[2] - centre.z;
                        const double cd = cx * cx + cy * cy + cz * cz;
                        const bool named = fileShader[sp.rank[0]] == shader;
                        bool better = best == spots.size();
                        if (!better) {
                            if (tris != bestTris) {
                                better = tris;
                            } else if (std::abs(cd - bestCentre) > 1e-4) {
                                better = cd < bestCentre;
                            } else if (named != bestNamed) {
                                better = named;
                            } else if (std::abs(rot - bestRot) > 1e-6) {
                                better = rot < bestRot;
                            } else if (d != bestD) {
                                better = d < bestD;
                            } else {
                                better = sp.rank < spots[best].rank;
                            }
                        }
                        if (better) {
                            best = k;
                            bestD = d;
                            bestRot = rot;
                            bestCentre = cd;
                            bestTris = tris;
                            bestNamed = named;
                        }
                    }
                }
            }
        }
        if (best == spots.size()) {
            return kNotFound;
        }
        spots[best].used = true;
        return spots[best].rank;
    };

    std::uint64_t found = 0, missing = 0;
    struct RankedChunk {
        Rank rank;
        std::size_t index;
    };
    std::vector<RankedChunk> chunkRanks;
    for (std::size_t ci = 0; ci < chunks.size(); ++ci) {
        Chunk& ch = chunks[ci];
        std::vector<std::pair<Rank, std::size_t>> objectRanks;
        for (std::size_t oi = 0; oi < ch.objects.size(); ++oi) {
            ChunkObject& obj = ch.objects[oi];
            const std::uint32_t nverts = obj.shape ? obj.shape->shape.nverts : 0;
            std::array<std::uint32_t, 3> ntris{};
            if (obj.shape) {
                const auto& sh = obj.shape->shape;
                const bool lods = sh.meshLod && static_cast<std::uint64_t>(sh.lodSizes[0]) + sh.lodSizes[1] + sh.lodSizes[2] == sh.ntris;
                ntris = lods ? sh.lodSizes : std::array<std::uint32_t, 3>{static_cast<std::uint32_t>(sh.ntris), 0, 0};  // as TriCounts
            }
            std::vector<std::pair<Rank, ChunkInstance>> ranked;
            for (ChunkInstance& in : obj.instances) {
                const std::string shader = in.variant < ch.variants.size() ? NormalizeMaterial(ch.variants[in.variant].name)
                                                                           : NormalizeMaterial(ch.materialName);
                const Vec3 centre = obj.shape ? Apply(in.xf, {obj.shape->shape.centre[0], obj.shape->shape.centre[1], obj.shape->shape.centre[2]})
                                              : in.xf.t;
                const Rank r = find(nverts, ntris, in.xf, centre, shader);
                (r == kNotFound ? missing : found) += 1;
                ranked.emplace_back(r, std::move(in));
            }
            std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (std::size_t k = 0; k < ranked.size(); ++k) {
                obj.instances[k] = std::move(ranked[k].second);
            }
            objectRanks.emplace_back(ranked.empty() ? kNotFound : ranked.front().first, oi);
        }
        std::stable_sort(objectRanks.begin(), objectRanks.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<ChunkObject> objects;
        objects.reserve(ch.objects.size());
        for (const auto& [r, oi] : objectRanks) {
            objects.push_back(std::move(ch.objects[oi]));
        }
        ch.objects = std::move(objects);
        ch.objectIndex.clear();  // built for GroupKey's own lookups only; its indices no longer hold
        const Rank first = objectRanks.empty() ? kNotFound : objectRanks.front().first;
        if (first != kNotFound) {
            ch.textureSpelling = order[first[0]].textures;
            ch.orderLightingType = order[first[0]].lightingType;
            ch.orderLightingTail = order[first[0]].lightingTail;
        }
        // The shader of the file's chunk, when one of this chunk's shapes has it (else the chunk keeps its own first shape's), written
        // as the file spells it: the CK writes a material's name as its material cache holds it, the spelling of whichever model
        // loaded that material first in its session (115 cells: 6,917 chunks differ from the source spelling in letter case only,
        // 83 in a "C:\Projects\Fallout4\Build\PC\Data\" prefix).
        if (first != kNotFound && !order[first[0]].shader.empty()) {
            const std::string want = NormalizeMaterial(order[first[0]].shader);
            if (NormalizeMaterial(ch.materialName) == want) {
                if (ch.materialName != order[first[0]].shader) {
                    ch.materialName = order[first[0]].shader;
                    stats.Add("vanilla_order_shader_spelling");
                }
            } else {
                const auto v = std::find_if(ch.variants.begin(), ch.variants.end(),
                                            [&](const Chunk::Variant& x) { return NormalizeMaterial(x.name) == want; });
                if (v != ch.variants.end()) {
                    ch.spec = v->spec;
                    ch.materialName = order[first[0]].shader;
                    ch.firstMesh = v->mesh;
                    ch.firstShape = v->shape;
                    ch.firstPalette = v->palette;
                    stats.Add("vanilla_order_shader_from_file");
                } else {
                    stats.Add("vanilla_order_shader_not_found");
                }
            }
        }
        chunkRanks.push_back({first, ci});
    }
    std::stable_sort(chunkRanks.begin(), chunkRanks.end(), [](const auto& a, const auto& b) { return a.rank < b.rank; });
    std::vector<Chunk> sorted;
    sorted.reserve(chunks.size());
    std::uint64_t moved = 0;
    for (std::size_t k = 0; k < chunkRanks.size(); ++k) {
        moved += chunkRanks[k].index != k;
        sorted.push_back(std::move(chunks[chunkRanks[k].index]));
    }
    chunks = std::move(sorted);
    stats.Add("vanilla_order_keys");
    stats.Add("vanilla_order_instances_found", found);
    stats.Add("vanilla_order_instances_not_found", missing);
    stats.Add("vanilla_order_chunks_moved", moved);
}

std::vector<OrderEntry> ReadCollisionOrder(const std::vector<std::uint8_t>& ocNif) {
    std::vector<OrderEntry> out;
    try {
        const NifFile f = NifFile::Parse(ocNif);
        if (f.roots.empty()) {
            return {};
        }
        for (const std::int32_t k : ReadNode(f, f.roots[0]).children) {
            if (!f.Valid(k) || f.BlockType(k) != "NiNode") {
                continue;
            }
            const NodeInfo n = ReadNode(f, k);
            if (f.String(n.av.net.name) != "HavokRoot") {
                continue;
            }
            for (const std::int32_t e : n.children) {
                if (!f.Valid(e) || f.BlockType(e) != "NiNode") {
                    return {};
                }
                const NodeInfo en = ReadNode(f, e);
                out.push_back({f.String(en.av.net.name),
                               {static_cast<float>(en.av.xf.t.x), static_cast<float>(en.av.xf.t.y), static_cast<float>(en.av.xf.t.z)}});
            }
        }
    } catch (const std::exception&) {
        return {};
    }
    return out;
}

void ApplyCollisionOrder(CollisionSet& collision, const std::vector<OrderEntry>& order, BakeStats& stats) {
    if (order.empty() || collision.entries.empty()) {
        return;
    }
    constexpr std::size_t kNotFound = std::numeric_limits<std::size_t>::max();
    std::vector<bool> used(order.size(), false);
    std::vector<std::pair<std::size_t, std::size_t>> ranked;  // file place, our place
    std::uint64_t found = 0;
    for (std::size_t i = 0; i < collision.entries.size(); ++i) {
        const CollisionEntry& e = collision.entries[i];
        std::size_t best = kNotFound;
        double bestD = 0.25;  // 0.5 units
        for (std::size_t k = 0; k < order.size(); ++k) {
            if (used[k] || Lower(order[k].name) != Lower(e.name)) {
                continue;
            }
            const double dx = order[k].t[0] - e.xf.t.x, dy = order[k].t[1] - e.xf.t.y, dz = order[k].t[2] - e.xf.t.z;
            const double d = dx * dx + dy * dy + dz * dz;
            if (d < bestD || (d == bestD && best == kNotFound)) {
                bestD = d;
                best = k;
            }
        }
        if (best != kNotFound) {
            used[best] = true;
            ++found;
            // The file's spelling: the engine's string pool is case-insensitive and keeps the first spelling it met, so the CK writes
            // "point" and "c_StairHelper" for nodes the models name "Point" and "C_StairHelper" (115 cells: 46 keys).
            if (collision.entries[i].name != order[best].name) {
                collision.entries[i].name = order[best].name;
                stats.Add("vanilla_order_collision_spelling");
            }
        }
        ranked.emplace_back(best, i);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<CollisionEntry> sorted;
    sorted.reserve(ranked.size());
    std::uint64_t moved = 0;
    for (std::size_t k = 0; k < ranked.size(); ++k) {
        moved += ranked[k].second != k;
        sorted.push_back(collision.entries[ranked[k].second]);
    }
    collision.entries = std::move(sorted);
    stats.Add("vanilla_order_collision_found", found);
    stats.Add("vanilla_order_collision_not_found", collision.entries.size() - found);
    stats.Add("vanilla_order_collision_moved", moved);
}

// ---- collision -------------------------------------------------------------------------------------------------------
// CK rule (verified on 50 vanilla cells, 2,557 HavokRoot entries, and GeneralAtomicsFactoryExt 0000E12E): a ref's
// collision stays in the _OC HavokRoot, instead of being merged into the cell's <cell>_physics.nif, when
//   - non-SCOL ref: any body of its NIF collision is on a layer other than 1 (L_STATIC), e.g. stair helpers (31),
//     transparent (3), clutter (4), trees (9), terrain (13), non-collidable (15), small transparent (26), glass (27);
//   - SCOL ref: the SCOL's own combined model (cm*.nif) holds anything but one '<SCOL>_PhysicsMerged_L01' object.
// A kept ref gets every collision node of every part: root-node collision named 'CLONE <base EDID>' (SCOL parts: the
// part base's EDID), child nodes by their node name; node transform = ref (x SCOL part) x node chain below the model
// root; collision object flags 0x88 when every source body is static, else 0x80; body id as in the source; the physics
// system is the source blob (one copy per part instance) with non-static motion bodies made static as the CK does
// (HavokStripMotion). For a clone scale != 1 the CK bakes the scale into the Havok data through the engine's
// bhkUtilFunctions::ScaleShape (hknpScaledConvexShape / hknpStaticCompoundShape): that copy comes from the scaled cache
// (census "havokscale", the same engine path), else the unscaled source is used and counted.
std::string ScaledCollisionKey(std::uint32_t sourceCrc, std::int32_t physicsBlock, float scale) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &scale, 4);
    char text[48];
    std::snprintf(text, sizeof text, "%08X_%d_%08X", sourceCrc, physicsBlock, bits);
    return text;
}

std::string ScaledCollisionKey(std::uint32_t sourceCrc, std::int32_t physicsBlock, float partScale, float refScale) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &refScale, 4);
    char text[16];
    std::snprintf(text, sizeof text, "-%08X", bits);
    return ScaledCollisionKey(sourceCrc, physicsBlock, partScale) + text;
}

CollisionSet CollectCollision(const PlanKey& key, SourceCache& sources, const BakeOptions& opt, BakeStats& stats) {
    CollisionSet out;
    if (!opt.collision) {
        return out;
    }
    for (const PlanRef* refp : RefsInOrder(key, opt)) {  // the CK appends each ref's collision as it walks the refs
        const PlanRef& ref = *refp;
        if (ref.noCollision) {
            continue;
        }
        bool any = false, nonStatic = false, bigHull = false;
        for (const PlanPart& part : ref.parts) {
            const SourceMesh& src = sources.Get(part.model);
            if (src.status != "ok") {
                continue;
            }
            for (std::size_t i = 0; i < src.collision.size(); ++i) {
                any = true;
                const auto& sum = src.collisionSummary[i];
                if (!sum) {
                    stats.Add("collision_unreadable_packfile");
                    nonStatic = true;
                } else if (!sum->AllLayer(1)) {
                    nonStatic = true;
                } else if (std::any_of(sum->hullVertices.begin(), sum->hullVertices.end(), [](std::uint16_t n) { return n >= 128; })) {
                    bigHull = true;
                }
            }
        }
        if (!any) {
            continue;
        }
        stats.Add("collision_refs");
        const bool scol = ref.type == "SCOL" || !ref.collisionModel.empty();
        // A convex hull of 128 or more vertices does not go into the cell's merged physics either: on the 115 cells vanilla keeps every
        // plain ref whose model has one in the _OC (238 refs: rockboulder01 128, rockboulder02 132, macdetailgreeble28 128,
        // rivertranstraight01 132) and merges every ref whose largest hull has 120-127 (95, rockboulder03 124).
        if (bigHull && !nonStatic && !scol) {
            stats.Add("collision_refs_kept_big_hull");
        }
        bool keep = nonStatic || (bigHull && !scol) || opt.keepAllCollision;
        if (scol && !ref.collisionModel.empty()) {
            const SourceMesh& cm = sources.Get(ref.collisionModel);
            if (cm.status == "ok") {
                keep = opt.keepAllCollision || !(cm.collision.size() <= 1 &&
                         std::all_of(cm.collision.begin(), cm.collision.end(), [](const CollisionNode& c) {
                             return c.name.ends_with("_PhysicsMerged_L01");
                         }));
            } else {
                stats.Add("collision_scol_model_missing");
            }
        }
        if (!keep) {
            stats.Add("collision_refs_merged");
            continue;
        }
        stats.Add("collision_refs_kept");
        for (const PlanPart& part : ref.parts) {
            const SourceMesh& src = sources.Get(part.model);
            if (src.status != "ok") {
                continue;
            }
            std::map<std::int32_t, std::size_t> physicsIndex;  // source physics block -> copy (this part instance)
            for (std::size_t i = 0; i < src.collision.size(); ++i) {
                const CollisionNode& c = src.collision[i];
                const auto& sum = src.collisionSummary[i];
                CollisionEntry e;
                const std::string& edid = !part.edid.empty() ? part.edid : ref.edid;
                e.name = c.root ? (edid.empty() ? c.name : (scol ? edid : "CLONE " + edid)) : c.name;
                e.xf = part.xf;
                for (const Transform& local : c.chain) {
                    e.xf = ComposeAsEngine(e.xf, local);  // as the shapes: level by level in float
                }
                e.flags = sum ? static_cast<std::uint16_t>(sum->AllStatic() ? 0x88 : 0x80) : c.flags;
                e.body = c.body;
                e.ref = ref.ref;
                auto [it, fresh] = physicsIndex.emplace(c.physics, out.physics.size());
                if (fresh) {
                    // The CK clones the system with the scale (engine ScaleShape) when it is not 1: a SCOL part of a scaled
                    // ref with the part scale and then the ref scale, else once with the part's whole scale. Use the
                    // engine-produced copy from the scaled cache when there is one, else the unscaled source.
                    std::vector<std::uint8_t> base(c.blob.begin(), c.blob.end());
                    const bool chain = scol && std::abs(ref.refScale - 1.0) > 1e-6;
                    const bool scaled = chain || std::abs(part.xf.s - 1.0) > 1e-4;
                    if (scaled) {
                        bool hit = false;
                        const float firstScale = static_cast<float>(chain ? part.xf.s / ref.refScale : part.xf.s);
                        const float thenScale = chain ? static_cast<float>(ref.refScale) : 1.0f;
                        const auto cacheKey = chain ? ScaledCollisionKey(src.identity.crc32, c.physics, firstScale, thenScale)
                                                    : ScaledCollisionKey(src.identity.crc32, c.physics, firstScale);
                        if (!opt.scaledCache.empty()) {
                            std::ifstream in(PathFromUtf8(opt.scaledCache) / (cacheKey + ".bin"), std::ios::binary);
                            if (in) {
                                std::vector<std::uint8_t> cached((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                                if (ReadHavokSummary(cached, nullptr)) {
                                    base = std::move(cached);
                                    hit = true;
                                } else {
                                    stats.Add("collision_scaled_cache_unreadable");
                                }
                            }
                        }
                        stats.Add(hit ? "collision_scaled_from_cache" : "collision_scaled_cache_missing_unscaled_copy");
                        if (opt.scaledUses) {
                            ScaledUse use;
                            use.key = cacheKey;
                            use.hit = hit;
                            use.scale = firstScale;
                            use.thenScale = thenScale;
                            if (!hit) {
                                use.source.assign(c.blob.begin(), c.blob.end());
                            }
                            opt.scaledUses->push_back(std::move(use));
                        }
                    }
                    std::optional<std::vector<std::uint8_t>> stripped;
                    std::string why;
                    const auto baseSum = ReadHavokSummary(base, &why);
                    if (!baseSum) {
                        // A physics system the reader cannot parse cannot be made static or checked, and the written file's own
                        // check refuses it. It never reaches a file: the cell is refused and stays as the game has it.
                        stats.Add("refused_collision_unreadable_packfile");
                        throw BakeRefusal(part.model + ": the collision of '" + c.name + "' cannot be parsed: " + why);
                    }
                    if (opt.stripMotion && baseSum && !baseSum->AllStatic()) {
                        std::string herr;
                        stripped = HavokStripMotion(base, &herr);
                        stats.Add(stripped ? "collision_physics_motion_stripped" : "collision_physics_strip_failed");
                    }
                    out.physics.push_back(stripped ? std::move(*stripped) : std::move(base));
                }
                e.physics = it->second;
                if (sum && !sum->AllStatic() && !opt.stripMotion) {
                    stats.Add("collision_entries_motion_blob_not_converted");
                }
                stats.Add("collision_entries");
                out.entries.push_back(std::move(e));
            }
        }
    }
    return out;
}

// ---- writer ----------------------------------------------------------------------------------------------------------
std::vector<std::uint8_t> WriteOcNif(std::uint32_t cell, std::uint32_t key, const std::vector<Chunk>& chunks,
                                     const CollisionSet& collision, MaterialCache& materials, const BakeOptions& opt,
                                     BakeStats& stats) {
    NifBuilder nb;
    char rootName[32];
    std::snprintf(rootName, sizeof rootName, "%08X_%08X_OC", cell & 0x00FFFFFF, key);
    const std::int32_t rootBlock = nb.AddBlock(opt.fadeNodeRoot ? "BSFadeNode" : "NiNode");
    const std::int32_t rootNameIdx = nb.String(rootName);
    // Vanilla order with collision: root, BSXFlags (Havok), chunk node, chunks..., HavokRoot, entries.
    std::int32_t bsxBlock = -1;
    if (!collision.Empty()) {
        bsxBlock = nb.AddBlock("BSXFlags");
        ByteWriter w;
        w.Put(nb.String("BSX"));
        w.Put<std::uint32_t>(2);  // Havok
        nb.SetBlock(bsxBlock, std::move(w.Bytes()));
    }
    const std::int32_t nodeBlock = nb.AddBlock("NiNode");
    const std::int32_t emptyIdx = nb.String("");
    const std::int32_t pcdIdx = nb.String("PCD");

    bool anyLod = false;
    std::vector<std::int32_t> shapeBlocks;
    for (const Chunk& ch : chunks) {
        // The chunk's shader comes from the first shape walked into it (after ApplyChunkOrder not always objects.front()'s).
        const ChunkObject& first = ch.objects.front();
        const NifFile& srcNif = ch.firstMesh ? *ch.firstMesh->nif : *first.mesh->nif;
        const SceneShape& fs = ch.firstShape ? *ch.firstShape : *first.shape;
        const bool lod = ChunkIsMeshLod(ch);
        anyLod = anyLod || lod;

        // Lighting chunks with a readable BGSM get the CK's material-derived shader fields, flags, texture set and alpha
        // property; without one the CK keeps the source shader blocks as they are.
        const Material* mat = nullptr;
        const Material* rootMat = nullptr;
        if (opt.materialShaders && fs.shader && fs.shader->kind == 'L') {
            mat = materials.Get(ch.spec.material);
            if (mat && mat->effect) {
                mat = nullptr;
            }
            if (mat) {
                rootMat = materials.Root(*mat);
            }
            stats.Add(mat ? "shaders_from_material" : "shaders_copied_no_material");
        }
        const bool srcTexSet = fs.shader && srcNif.BlockType(fs.shader->textureSet) == "BSShaderTextureSet";
        const Material* amat = mat;
        if (!amat && opt.materialShaders && fs.shader && fs.shader->kind == 'E') {
            if (const Material* e = materials.Get(ch.spec.material); e && e->effect) {
                amat = e;
            }
        }
        std::optional<AlphaInfo> alpha = SwapAdjusted(FinalAlpha(srcNif, fs, amat, opt.materialShaders), ch.spec);
        if (opt.keyMode == KeyMode::Source && !mat && !ch.spec.alphaProperty) {
            alpha.reset();
        }

        const std::int32_t shapeIdx = nb.AddBlock(lod ? "BSMeshLODTriShape" : "BSTriShape");
        const std::int32_t extraIdx = nb.AddBlock("BSPackedCombinedGeomDataExtra");
        std::int32_t shaderIdx = -1, texIdx = -1, alphaIdx = -1;
        if (fs.shader) {
            shaderIdx = nb.AddBlock(fs.shader->kind == 'L' ? "BSLightingShaderProperty" : "BSEffectShaderProperty");
            if (fs.shader->kind == 'L' && (mat || srcTexSet)) {
                texIdx = nb.AddBlock("BSShaderTextureSet");
            }
        }
        if (alpha) {
            alphaIdx = nb.AddBlock("NiAlphaProperty");
        }
        shapeBlocks.push_back(shapeIdx);

        // Geometry totals, LOD sizes, object descs and the chunk bound (box centre, largest vertex distance), all in float as the CK
        // computes it: each vertex placed by its instance's written (float) transform, ((r0 x + r1 y) + r2 z) * s + t per axis; the box
        // centre (min + max) * 0.5; the radius the square root of the largest ((dx dx + dy dy) + dz dz). In double the centre can land one
        // float step away and the radius differ by thousandths (115 cells: 93 chunks; in float all 4 checked match to the bit).
        std::array<std::uint64_t, 3> lodTotals{};
        std::vector<std::uint64_t> descs;
        std::array<float, 3> lo{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
        std::array<float, 3> hi{-std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max()};
        std::vector<std::array<float, 3>> worldPts;
        std::uint64_t nverts = 0, ntris = 0;
        std::vector<std::array<std::uint32_t, 3>> triCounts;
        for (const ChunkObject& o : ch.objects) {
            const auto tc = TriCounts(*o.shape, stats);
            triCounts.push_back(tc);
            descs.push_back(o.shape->shape.vdesc);
            const auto local = DecodePositions(o.shape->shape.vdesc, o.shape->shape.vertices, o.shape->shape.nverts);
            for (const ChunkInstance& in : o.instances) {
                for (int k = 0; k < 3; ++k) {
                    lodTotals[static_cast<std::size_t>(k)] += tc[static_cast<std::size_t>(k)];
                }
                nverts += o.shape->shape.nverts;
                ntris += o.shape->shape.ntris;
                std::array<float, 9> r{};
                for (std::size_t k = 0; k < 9; ++k) {
                    r[k] = static_cast<float>(in.xf.r[k]);
                }
                const float t[3] = {static_cast<float>(in.xf.t.x), static_cast<float>(in.xf.t.y), static_cast<float>(in.xf.t.z)};
                const float s = static_cast<float>(in.xf.s);
                for (const Vec3& v : local) {
                    const float vx = static_cast<float>(v.x), vy = static_cast<float>(v.y), vz = static_cast<float>(v.z);
                    std::array<float, 3> p{};
                    for (std::size_t a = 0; a < 3; ++a) {
                        const float rx = r[a * 3] * vx;
                        const float ry = r[a * 3 + 1] * vy;
                        const float rz = r[a * 3 + 2] * vz;
                        const float rv = (rx + ry) + rz;
                        const float scaled = rv * s;
                        p[a] = scaled + t[a];
                        lo[a] = std::min(lo[a], p[a]);
                        hi[a] = std::max(hi[a], p[a]);
                    }
                    worldPts.push_back(p);
                }
            }
        }
        const std::array<float, 3> cf = {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f};
        float r2 = 0.0f;
        for (const auto& p : worldPts) {
            const float dx = p[0] - cf[0], dy = p[1] - cf[1], dz = p[2] - cf[2];
            const float xx = dx * dx, yy = dy * dy, zz = dz * dz;
            r2 = std::max(r2, (xx + yy) + zz);
        }
        const Vec3 centre{cf[0], cf[1], cf[2]};
        const double radius = std::sqrt(r2);
        const std::uint64_t chunkDesc = vdesc::ChunkDesc(descs);

        // Shape.
        {
            ByteWriter w;
            w.Put(emptyIdx);
            w.Put<std::uint32_t>(1);
            w.Put(extraIdx);
            w.Put<std::int32_t>(-1);
            w.Put<std::uint32_t>(lod ? 0x120E : 0x020E);
            Transform xf;
            xf.t = centre;
            PutAVTransform(w, xf);
            w.Put<std::int32_t>(-1);
            w.Put(0.0f);
            w.Put(0.0f);
            w.Put(0.0f);
            w.Put(static_cast<float>(radius));
            w.Put<std::int32_t>(-1);
            w.Put(shaderIdx);
            w.Put(alphaIdx);
            w.Put(chunkDesc);
            w.Put(static_cast<std::uint32_t>(ntris));
            w.Put(static_cast<std::uint16_t>(nverts));
            w.Put<std::uint32_t>(0);
            if (lod) {
                for (const std::uint64_t t : lodTotals) {
                    w.Put(static_cast<std::uint32_t>(t));
                }
            }
            nb.SetBlock(shapeIdx, std::move(w.Bytes()));
        }
        // Packed extra (non-shared: vertex and triangle data inline).
        {
            ByteWriter w;
            w.Put(pcdIdx);
            w.Put(chunkDesc);
            w.Put(static_cast<std::uint32_t>(nverts));
            w.Put(static_cast<std::uint32_t>(ntris));
            w.Put(ch.leaf[0]);
            w.Put(ch.leaf[1]);
            w.Put(static_cast<std::uint32_t>(ch.objects.size()));
            for (std::size_t oi = 0; oi < ch.objects.size(); ++oi) {
                const ChunkObject& o = ch.objects[oi];
                const auto& tc = triCounts[oi];
                const auto to = TriOffsets(tc);
                const TriShapeInfo& sh = o.shape->shape;
                w.Put(static_cast<std::uint32_t>(sh.nverts));
                w.Put<std::uint32_t>(3);
                for (int k = 0; k < 3; ++k) {
                    w.Put(tc[static_cast<std::size_t>(k)]);
                    w.Put(to[static_cast<std::size_t>(k)]);
                }
                w.Put(static_cast<std::uint32_t>(o.instances.size()));
                for (const ChunkInstance& in : o.instances) {
                    w.Put(in.paletteScale);
                    PutTransform(w, in.xf);
                    const Vec3 bc = Apply(in.xf, {sh.centre[0], sh.centre[1], sh.centre[2]});
                    w.Put(static_cast<float>(bc.x));
                    w.Put(static_cast<float>(bc.y));
                    w.Put(static_cast<float>(bc.z));
                    w.Put(static_cast<float>(sh.radius * in.xf.s));
                }
                // Half-precision positions, as the CK packs every object (vanilla: 55,935 of 55,935). The game's build of an in-file
                // combined shape reads an object's positions as half floats: a full-precision object comes out as stretched planes
                // across the screen (SS2 Sanctuary, labs ss10-ss26: a concrete roof block, fountain statues, building trim).
                std::uint64_t objectDesc = sh.vdesc;
                std::vector<std::uint8_t> halfVertices;
                if (vdesc::FullPrecision(sh.vdesc)) {
                    if (!ToHalfPrecision(sh.vdesc, sh.vertices, sh.nverts, objectDesc, halfVertices)) {
                        throw BakeRefusal(std::string("a full-precision object could not be made half precision"));  // GroupKey refuses these first
                    }
                    stats.Add("objects_made_half_precision");
                }
                w.Put(objectDesc);
                if (halfVertices.empty()) w.PutBytes(sh.vertices);
                else w.PutBytes(halfVertices);
                w.PutBytes(sh.triangles);
            }
            nb.SetBlock(extraIdx, std::move(w.Bytes()));
        }
        // Shader, texture set and alpha. An effect shader has one material class and no type: a copy of the first source
        // shape's block. A lighting shader with a BGSM is built from it; without one it is a copy of the source block, and
        // its type follows the final flags either way (a source whose type and flags disagree gets the flags' type and
        // that type's default bytes, counted).
        std::vector<std::uint8_t> texBytes;
        if (texIdx >= 0) {
            texBytes = mat ? MaterialTextureSet(*mat) : SourceTextureSet(srcNif, fs.shader->textureSet, stats);
            if (ch.textureSpelling.size() == 10) {
                // The existing file's spelling of each name that differs only in letter case (the CK writes the spelling of its
                // texture cache: 115 cells, 1,266 chunks, e.g. "Textures\Landscape\Ground\FlattenedGrass01_D.DDS").
                texBytes = RespellTextureSet(texBytes, ch.textureSpelling, stats);
            }
        }
        if (shaderIdx >= 0) {
            const ShaderInfo& sh = *fs.shader;
            const auto src = srcNif.Block(sh.block);
            const Material* emat = opt.materialShaders && sh.kind == 'E' ? materials.Get(ch.spec.material) : nullptr;
            if (emat && !emat->effect) {
                emat = nullptr;
            }
            const ShaderFlags fl =
                SwapAdjusted(FinalFlags(sh, sh.kind == 'E' ? emat : mat, ch.spec.colors, ch.spec.hidden, opt.materialShaders), ch.spec);
            ByteWriter w;
            const std::uint32_t type = sh.kind == 'L' ? LightingTypeFromFlags(fl.f1, fl.f2) : 0;
            if (sh.kind == 'L') {
                w.Put(type);
                stats.Add("shaders_lighting_type_" + std::to_string(type));
            }
            w.Put(nb.String(ch.materialName));
            w.Put<std::uint32_t>(0);
            w.Put<std::int32_t>(-1);
            const std::size_t lightingTail = w.Size();
            if (sh.kind == 'L' && mat) {
                // The grayscale slot holds the first member's palette scale: the BGSM's, or its MODC / MSWP colour remap. The first
                // member is the first shape walked into the chunk, which after ApplyChunkOrder need not be the first object's.
                PutMaterialShaderTail(w, fl, type, texIdx, nb.String(""), *mat, rootMat,
                                      ch.firstShape ? ch.firstPalette : first.instances.front().paletteScale);
                if (type != sh.shaderType) {
                    stats.Add("shaders_type_from_material_differs_from_source");
                }
            } else if (sh.kind == 'L') {
                const std::size_t tailBase = w.Size();
                const bool sameType = type == sh.shaderType;
                w.PutBytes(src.subspan(sh.tailStart, (sameType ? src.size() : sh.typeTailOffset) - sh.tailStart));
                w.PatchAt(tailBase + 0, fl.f1);
                w.PatchAt(tailBase + 4, fl.f2);
                w.PatchAt(tailBase + (sh.textureSetOffset - sh.tailStart), texIdx);
                w.PatchAt(tailBase + (sh.wetOffset - sh.tailStart), nb.String(sh.wetMaterial));
                if (!sameType) {
                    PutLightingTypeTail(w, type, nullptr, nullptr);
                    stats.Add("shaders_no_material_type_corrected");
                }
                if ((sh.flags1 & kF1NotStatic) != 0 || (sh.flags2 & kF2NotStatic) != 0) {
                    stats.Add("shaders_no_material_not_static_flags_cleared");
                }
            } else {
                const std::size_t tailBase = w.Size();
                const auto tail = src.subspan(sh.tailStart);
                std::vector<std::string> names = EffectTailStrings(tail);
                if (emat && names.size() == 5) {
                    names = {emat->diffuse, emat->greyscale, emat->envmap, emat->normal, emat->envmapMask};
                }
                std::array<std::string, 5> spelled;
                for (std::size_t i = 0; i < names.size() && i < 5; ++i) {
                    spelled[i] = Spelled(names[i], ch.textureSpelling, i);
                }
                if (emat && names.size() == 5) {
                    // With a BGEM the CK fills every field from it (115 cells: all 572 vanilla effect chunks with a BGEM): UV, its texture
                    // names as the file holds them (forward slashes, no "textures\" prefix: CapGlassTile01.BGEM "Architecture/Capsules/
                    // CapGlassTile01_d.dds"), clamp = the tile bits, lighting influence = (u8)(value x 255) truncated, env map min LOD,
                    // a zero byte, falloff angles and opacities, base colour with the material's alpha, base colour scale, soft depth,
                    // env map scale = the env mask scale.
                    w.Put(fl.f1);
                    w.Put(fl.f2);
                    for (const float v : emat->uv) {
                        w.Put(v);
                    }
                    w.PutSizedString(spelled[0]);
                    w.Put<std::uint8_t>(static_cast<std::uint8_t>((emat->tileU ? 2u : 0u) | (emat->tileV ? 1u : 0u)));
                    w.Put<std::uint8_t>(static_cast<std::uint8_t>(std::clamp(emat->lightingInfluence * 255.0f, 0.0f, 255.0f)));
                    w.Put<std::uint8_t>(emat->envMapMinLod);
                    w.Put<std::uint8_t>(0);
                    for (const float v : emat->falloffValues) {
                        w.Put(v);
                    }
                    for (const float v : emat->baseColor) {
                        w.Put(v);
                    }
                    w.Put(emat->alpha);
                    w.Put(emat->baseColorScale);
                    w.Put(emat->softDepth);
                    for (std::size_t i = 1; i < 5; ++i) {
                        w.PutSizedString(spelled[i]);
                    }
                    w.Put(emat->envMaskScale);
                    stats.Add("shaders_effect_from_material");
                } else {
                    w.PutBytes(names.size() == 5 ? EffectTailWithStrings(tail, spelled) : std::vector<std::uint8_t>(tail.begin(), tail.end()));
                    w.PatchAt(tailBase + 0, fl.f1);
                    w.PatchAt(tailBase + 4, fl.f2);
                }
            }
            if (sh.kind == 'L' && opt.sharedMaterialValues && !ch.orderLightingTail.empty() && ch.textureSpelling.size() == 10) {
                auto& bytes = w.Bytes();
                TakeSharedMaterialValues(std::span<std::uint8_t>(bytes.data() + lightingTail, bytes.size() - lightingTail), type,
                                         TextureSetNames(texBytes), ch.orderLightingTail, ch.orderLightingType, ch.textureSpelling,
                                         stats);
            }
            nb.SetBlock(shaderIdx, std::move(w.Bytes()));
        }
        if (texIdx >= 0) {
            nb.SetBlock(texIdx, std::move(texBytes));
        }
        if (alphaIdx >= 0) {
            const AlphaInfo a = *alpha;
            ByteWriter w;
            w.Put(emptyIdx);
            w.Put<std::uint32_t>(0);
            w.Put<std::int32_t>(-1);
            w.Put(a.flags);
            w.Put(a.threshold);
            nb.SetBlock(alphaIdx, std::move(w.Bytes()));
        }
        stats.Add(lod ? "chunks_meshlod" : "chunks_trishape");
    }
    std::vector<std::int32_t> rootKids{nodeBlock};
    if (!collision.Empty()) {
        // HavokRoot: one NiNode per entry at the instance transform, its bhkNPCollisionObject, and the physics system
        // block after the first entry that uses it.
        const std::int32_t havokRoot = nb.AddBlock("NiNode");
        const std::int32_t havokName = nb.String("HavokRoot");
        rootKids.push_back(havokRoot);
        std::vector<std::int32_t> entryNodes;
        std::vector<std::int32_t> physicsBlocks(collision.physics.size(), -1);
        for (const CollisionEntry& e : collision.entries) {
            const std::int32_t node = nb.AddBlock("NiNode");
            const std::int32_t coll = nb.AddBlock("bhkNPCollisionObject");
            std::int32_t& phys = physicsBlocks[e.physics];
            if (phys < 0) {
                phys = nb.AddBlock("bhkPhysicsSystem");
                ByteWriter pw;
                const auto& blob = collision.physics[e.physics];
                pw.Put(static_cast<std::uint32_t>(blob.size()));
                pw.PutBytes(blob);
                nb.SetBlock(phys, std::move(pw.Bytes()));
                stats.Add("collision_physics_blocks");
            }
            {
                ByteWriter w;
                PutNode(w, nb.String(e.name), 0x000E, {}, e.xf, coll);
                nb.SetBlock(node, std::move(w.Bytes()));
            }
            {
                ByteWriter w;
                w.Put(node);
                w.Put(e.flags);
                w.Put(phys);
                w.Put(e.body);
                nb.SetBlock(coll, std::move(w.Bytes()));
            }
            entryNodes.push_back(node);
            stats.Add("collision_entries_written");
        }
        ByteWriter w;
        PutNode(w, havokName, 0x000E, entryNodes);
        nb.SetBlock(havokRoot, std::move(w.Bytes()));
    }
    {
        ByteWriter w;
        PutNode(w, rootNameIdx, anyLod ? 0x500E : 0x400E, rootKids, Transform{}, -1,
                bsxBlock >= 0 ? std::vector<std::int32_t>{bsxBlock} : std::vector<std::int32_t>{});
        nb.SetBlock(rootBlock, std::move(w.Bytes()));
    }
    {
        ByteWriter w;
        PutNode(w, emptyIdx, anyLod ? 0x100E : 0x000E, shapeBlocks);
        nb.SetBlock(nodeBlock, std::move(w.Bytes()));
    }
    return nb.Serialize(rootBlock);
}

std::vector<std::uint8_t> WriteEmptyPhysicsNif(std::uint32_t cell) {
    NifBuilder nb;
    char rootName[32];
    std::snprintf(rootName, sizeof rootName, "%08X_Physics", cell & 0x00FFFFFF);
    const std::int32_t root = nb.AddBlock("NiNode");
    ByteWriter w;
    PutNode(w, nb.String(rootName), 0x000E, {});
    nb.SetBlock(root, std::move(w.Bytes()));
    return nb.Serialize(root);
}

// ---- manifest ------------------------------------------------------------------------------------------------------
std::string ManifestJson(const PlanCell& cell, const PlanKey& key, const std::string& file,
                         const std::vector<Chunk>& chunks, const CollisionSet& collision, SourceCache& sources,
                         const MaterialCache& materials) {
    std::map<std::uint32_t, std::vector<std::array<std::size_t, 3>>> byRef;
    for (std::size_t c = 0; c < chunks.size(); ++c) {
        for (std::size_t o = 0; o < chunks[c].objects.size(); ++o) {
            const auto& inst = chunks[c].objects[o].instances;
            for (std::size_t i = 0; i < inst.size(); ++i) {
                byRef[inst[i].ref].push_back({c, o, i});
            }
        }
    }
    char buf[64];
    auto hex = [&](std::uint32_t v) {
        std::snprintf(buf, sizeof buf, "%08X", v);
        return JsonQuote(buf);
    };
    std::string out = "{\"format\": \"fobj-oc-manifest\", \"version\": 1, \"cell\": " + hex(cell.cell) +
                      ", \"key\": " + hex(key.key) + ", \"file\": " + JsonQuote(file) +
                      ", \"chunks\": " + std::to_string(chunks.size()) + ",\n \"refs\": [";
    for (std::size_t r = 0; r < key.refs.size(); ++r) {
        const PlanRef& ref = key.refs[r];
        out += (r ? ",\n  {" : "\n  {");
        out += "\"ref\": " + hex(ref.ref) + ", \"type\": " + JsonQuote(ref.type) +
               ", \"keep3d\": " + (ref.keep3d ? "true" : "false") + ", \"instances\": [";
        const auto it = byRef.find(ref.ref);
        if (it != byRef.end()) {
            for (std::size_t k = 0; k < it->second.size(); ++k) {
                const auto& t = it->second[k];
                out += (k ? ", [" : "[") + std::to_string(t[0]) + ", " + std::to_string(t[1]) + ", " +
                       std::to_string(t[2]) + "]";
            }
        }
        out += "], \"collision\": [";  // HavokRoot entry indices of this ref
        bool firstC = true;
        for (std::size_t c = 0; c < collision.entries.size(); ++c) {
            if (collision.entries[c].ref == ref.ref) {
                out += (firstC ? "" : ", ") + std::to_string(c);
                firstC = false;
            }
        }
        out += "]}";
    }
    out += "\n ],\n \"sources\": [";
    std::vector<std::string> seen;
    bool first = true;
    auto put = [&](const std::string& path, const SourceIdentity* id) {
        if (std::find(seen.begin(), seen.end(), path) != seen.end()) {
            return;
        }
        seen.push_back(path);
        out += first ? "\n  {" : ",\n  {";
        first = false;
        out += "\"path\": " + JsonQuote(path);
        if (!id || id->origin.empty()) {
            out += ", \"missing\": true}";
            return;
        }
        std::snprintf(buf, sizeof buf, "%08X", id->crc32);
        out += ", \"origin\": " + JsonQuote(id->origin) + ", \"loose\": " + (id->loose ? "true" : "false") +
               ", \"size\": " + std::to_string(id->size) + ", \"mtime\": " + std::to_string(id->mtime) +
               ", \"crc32\": " + JsonQuote(buf) + "}";
    };
    for (const PlanRef& ref : key.refs) {
        for (const PlanPart& part : ref.parts) {
            const SourceMesh& m = sources.Get(part.model);
            put(part.model, m.status == "missing" ? nullptr : &m.identity);
        }
    }
    for (const Chunk& ch : chunks) {
        if (ch.spec.kind == 'L' && !ch.spec.material.empty()) {
            const std::string name =
                ch.spec.material.starts_with("materials/") ? ch.spec.material : "materials/" + ch.spec.material;
            put(name, materials.Identity(ch.spec.material));
            if (const Material* m = materials.Cached(ch.spec.material); m && !m->effect) {
                const std::string root = MaterialCache::RootName(*m);
                put(root.starts_with("materials/") ? root : "materials/" + root, materials.Identity(root));
            }
        }
    }
    out += "\n ]\n}\n";
    return out;
}

// ---- strict structure check ------------------------------------------------------------------------------------------
const char* const kOcBlockWhitelist[] = {"NiNode", "BSFadeNode", "BSTriShape", "BSMeshLODTriShape",
                                         "BSPackedCombinedGeomDataExtra", "BSPackedCombinedSharedGeomDataExtra",
                                         "BSLightingShaderProperty", "BSEffectShaderProperty", "BSShaderTextureSet",
                                         "NiAlphaProperty", "BSXFlags", "bhkNPCollisionObject", "bhkPhysicsSystem",
                                         nullptr};

namespace {

bool Whitelisted(std::string_view t) {
    for (const char* const* w = kOcBlockWhitelist; *w; ++w) {
        if (t == *w) {
            return true;
        }
    }
    return false;
}

// Size of the BSLightingShaderProperty fields after the fresnel power / wetness block, by shader type (BS stream 130;
// BSLightingShaderMaterialBase::CreateOnScrapHeap 0x142826CB0 and each class's LoadBinary).
std::optional<std::size_t> LightingTypeExtra(std::uint32_t type) {
    switch (type) {
    case 0: case 2: case 3: case 4: case 8: case 9: case 10: case 12: case 13: case 15: case 17: case 18: case 19:
        return 0;
    case 1: return 6;    // env map scale, use SSR, wetness use SSR
    case 5: return 16;   // skin tint colour + alpha
    case 6: return 12;   // hair tint colour
    case 7: return 8;    // parallax occlusion max passes, scale
    case 11: return 20;  // multi-layer parallax
    case 14: return 16;  // sparkle snow
    case 16: return 28;  // eye environment
    default: return std::nullopt;
    }
}

// A number read back from a written file against the model's double. The file holds floats, so the comparison is with the model
// value as a float, and what it allows grows with the magnitude: above 262,144 units floats are 0.031 apart, and an absolute
// 0.01 would fail a correct file. A model value that is not finite (a source transform can hold one) is not compared.
bool Differs(double fromFile, double model, double tolerance) {
    const double want = static_cast<double>(static_cast<float>(model));
    return std::abs(fromFile - want) > std::max(tolerance, std::abs(want) * 1e-6);
}

}  // namespace

std::uint32_t LightingTypeFromFlags(std::uint32_t flags1, std::uint32_t flags2) noexcept {
    if (flags1 & (1u << 17)) {
        return 16;
    }
    if (flags1 & kF1EnvMap) {
        return 1;
    }
    if (flags2 & kF2GlowMap) {
        return 2;
    }
    if (flags1 & (1u << 10)) {
        return 4;
    }
    if (flags1 & (1u << 21)) {
        return 5;
    }
    if (flags1 & (1u << 18)) {
        return 6;
    }
    if (flags2 & (1u << 24)) {
        return 11;
    }
    return 0;
}

std::string LightingShaderRuleError(std::uint32_t type, std::uint32_t flags1, std::uint32_t flags2) {
    char text[120];
    if ((flags1 & kF1NotStatic) != 0 || (flags2 & kF2NotStatic) != 0) {
        std::snprintf(text, sizeof text, "flags %08X %08X select a technique a static chunk cannot have", flags1, flags2);
        return text;
    }
    if (const std::uint32_t want = LightingTypeFromFlags(flags1, flags2); type != want) {
        std::snprintf(text, sizeof text, "type %u disagrees with flags %08X %08X (they need type %u)", type, flags1, flags2, want);
        return text;
    }
    return {};
}

std::string StrictCheckOcNif(const NifFile& f) {
    try {
        const auto n = static_cast<std::int32_t>(f.BlockCount());
        for (std::int32_t i = 0; i < n; ++i) {
            if (!Whitelisted(f.BlockType(i))) {
                return "block " + std::to_string(i) + " type '" + f.BlockType(i) + "' not in the whitelist";
            }
        }
        if (f.roots.size() != 1 || !f.Valid(f.roots[0]) ||
            (f.BlockType(f.roots[0]) != "NiNode" && f.BlockType(f.roots[0]) != "BSFadeNode")) {
            return "root is not a single NiNode / BSFadeNode";
        }
        std::vector<std::vector<std::pair<std::int32_t, const char*>>> edges(static_cast<std::size_t>(n));
        std::string err;
        auto str = [&](std::int32_t idx) {
            if (idx != -1 && (idx < 0 || static_cast<std::size_t>(idx) >= f.strings.size())) {
                err = "string index " + std::to_string(idx) + " out of range";
            }
        };
        auto ref = [&](std::int32_t from, std::int32_t to, const char* kind) {
            if (to == -1) {
                return;
            }
            if (!f.Valid(to)) {
                err = "block " + std::to_string(from) + " " + kind + " ref " + std::to_string(to) + " out of range";
                return;
            }
            edges[static_cast<std::size_t>(from)].push_back({to, kind});
        };
        auto net = [&](std::int32_t i, ByteReader& r, bool extrasAllowed) {
            const ObjectNet o = ReadObjectNet(r);
            str(o.name);
            if (!extrasAllowed && !o.extras.empty()) {
                err = "block " + std::to_string(i) + " has extra data";
            }
            for (const std::int32_t e : o.extras) {
                ref(i, e, "extra");
            }
            if (o.controller != -1) {
                err = "block " + std::to_string(i) + " has a controller";
            }
        };
        for (std::int32_t i = 0; i < n && err.empty(); ++i) {
            const std::string& t = f.BlockType(i);
            ByteReader r = f.BlockReader(i);
            if (t == "NiNode" || t == "BSFadeNode") {
                ByteReader q = f.BlockReader(i);
                const AVObject av = ReadAVObject(q);
                r = q;
                str(av.net.name);
                if (av.net.controller != -1) {
                    err = "node " + std::to_string(i) + " has a controller";
                }
                for (const std::int32_t e : av.net.extras) {
                    ref(i, e, "extra");
                }
                ref(i, av.collision, "collision");
                const auto nk = r.Get<std::uint32_t>();
                for (std::uint32_t k = 0; k < nk; ++k) {
                    ref(i, r.Get<std::int32_t>(), "child");
                }
            } else if (t == "BSTriShape" || t == "BSMeshLODTriShape") {
                const AVObject av = ReadAVObject(r);
                str(av.net.name);
                if (av.net.controller != -1) {
                    err = "shape " + std::to_string(i) + " has a controller";
                }
                for (const std::int32_t e : av.net.extras) {
                    ref(i, e, "extra");
                }
                if (av.collision != -1) {
                    err = "shape " + std::to_string(i) + " has collision";
                }
                r.Skip(16);  // bound
                if (r.Get<std::int32_t>() != -1) {
                    err = "shape " + std::to_string(i) + " has a skin instance";
                }
                ref(i, r.Get<std::int32_t>(), "shader");
                ref(i, r.Get<std::int32_t>(), "alpha");
                const auto desc = r.Get<std::uint64_t>();
                const auto ntris = r.Get<std::uint32_t>();
                const auto nverts = r.Get<std::uint16_t>();
                const auto dsize = r.Get<std::uint32_t>();
                if (vdesc::Attributes(desc) & vdesc::kSkinned) {
                    err = "shape " + std::to_string(i) + " has a skinned vertex desc";
                }
                if (dsize) {
                    if (dsize != static_cast<std::uint64_t>(vdesc::VertexSize(desc)) * nverts + 6ull * ntris) {
                        err = "shape " + std::to_string(i) + " data size mismatch";
                    } else {
                        r.Skip(dsize);
                    }
                }
                if (t == "BSMeshLODTriShape") {
                    r.Skip(12);
                }
            } else if (t == "BSPackedCombinedGeomDataExtra" || t == "BSPackedCombinedSharedGeomDataExtra") {
                str(r.Get<std::int32_t>());
                ReadPackedExtra(f, i);  // consumes the block exactly or throws
                r.Seek(r.Size());
            } else if (t == "BSLightingShaderProperty") {
                const auto type = r.Get<std::uint32_t>();
                net(i, r, false);
                const auto flags1 = r.Get<std::uint32_t>();
                const auto flags2 = r.Get<std::uint32_t>();
                if (std::string rule = LightingShaderRuleError(type, flags1, flags2); !rule.empty()) {
                    err = "lighting shader " + std::to_string(i) + ": " + rule;
                    break;
                }
                r.Skip(16);  // UV
                ref(i, r.Get<std::int32_t>(), "texture set");
                r.Skip(16);
                str(r.Get<std::int32_t>());  // wet material
                r.Skip(4 + 4 + 4 + 4 + 12 + 4 + 4);
                const float rim = r.Get<float>();
                if (rim == std::numeric_limits<float>::max()) {
                    r.Skip(4);
                }
                r.Skip(4 + 4 + 24);  // grayscale, fresnel, wetness
                const auto extra = LightingTypeExtra(type);
                if (!extra) {
                    err = "lighting shader type " + std::to_string(type) + " not supported";
                } else {
                    r.Skip(*extra);
                }
            } else if (t == "BSEffectShaderProperty") {
                net(i, r, false);
                r.Skip(8 + 16);
                r.SizedString();     // source texture
                r.Skip(4 + 16 + 16 + 4 + 4);  // clamp/influence/LOD/unused, falloff, base colour, scale, soft depth
                r.SizedString();     // greyscale texture
                r.SizedString();     // env map texture
                r.SizedString();     // normal texture
                r.SizedString();     // env mask texture
                r.Skip(4);           // env map scale
            } else if (t == "BSShaderTextureSet") {
                // The engine stores as many names as the block says in its fixed 10 slots (LoadBinary 0x1427BD080).
                const auto nt = r.Get<std::uint32_t>();
                if (nt != 10) {
                    err = "texture set " + std::to_string(i) + " has " + std::to_string(nt) + " names, not 10";
                }
                for (std::uint32_t k = 0; k < nt && err.empty(); ++k) {
                    r.SizedString();
                }
            } else if (t == "NiAlphaProperty") {
                net(i, r, false);
                r.Skip(3);
            } else if (t == "BSXFlags") {
                str(r.Get<std::int32_t>());
                r.Skip(4);
            } else if (t == "bhkNPCollisionObject") {
                const auto target = r.Get<std::int32_t>();
                if (!f.Valid(target) || f.BlockType(target) != "NiNode") {
                    err = "collision object " + std::to_string(i) + " target is not a node";
                }
                r.Skip(2);
                const auto data = r.Get<std::int32_t>();
                if (f.BlockType(data) != "bhkPhysicsSystem") {
                    err = "collision object " + std::to_string(i) + " data is not a bhkPhysicsSystem";
                }
                ref(i, data, "physics");
                r.Skip(4);
            } else if (t == "bhkPhysicsSystem") {
                const auto len = r.Get<std::uint32_t>();
                const auto blob = r.Bytes(len);
                std::string herr;
                if (!ReadHavokSummary(blob, &herr)) {
                    err = "physics system " + std::to_string(i) + ": " + herr;
                }
            }
            if (err.empty() && r.Pos() != r.Size()) {
                err = "block " + std::to_string(i) + " (" + t + ") not consumed exactly: " + std::to_string(r.Pos()) +
                      " of " + std::to_string(r.Size());
            }
        }
        if (!err.empty()) {
            return err;
        }
        // Edge types and reachability from the root.
        static const std::map<std::string_view, std::vector<std::string_view>> allowed = {
            {"child", {"NiNode", "BSTriShape", "BSMeshLODTriShape"}},
            {"extra", {"BSXFlags", "BSPackedCombinedGeomDataExtra", "BSPackedCombinedSharedGeomDataExtra"}},
            {"collision", {"bhkNPCollisionObject"}},
            {"shader", {"BSLightingShaderProperty", "BSEffectShaderProperty"}},
            {"alpha", {"NiAlphaProperty"}},
            {"texture set", {"BSShaderTextureSet"}},
            {"physics", {"bhkPhysicsSystem"}},
        };
        std::vector<bool> seen(static_cast<std::size_t>(n), false);
        std::vector<std::int32_t> stack{f.roots[0]};
        seen[static_cast<std::size_t>(f.roots[0])] = true;
        while (!stack.empty()) {
            const std::int32_t i = stack.back();
            stack.pop_back();
            for (const auto& [to, kind] : edges[static_cast<std::size_t>(i)]) {
                const auto& ok = allowed.at(kind);
                if (std::find(ok.begin(), ok.end(), f.BlockType(to)) == ok.end()) {
                    return "block " + std::to_string(i) + " " + kind + " ref to a " + f.BlockType(to);
                }
                if (!seen[static_cast<std::size_t>(to)]) {
                    seen[static_cast<std::size_t>(to)] = true;
                    stack.push_back(to);
                }
            }
        }
        for (std::int32_t i = 0; i < n; ++i) {
            if (!seen[static_cast<std::size_t>(i)]) {
                return "block " + std::to_string(i) + " (" + f.BlockType(i) + ") unreachable from the root";
            }
        }
    } catch (const std::exception& e) {
        return std::string("strict reader: ") + e.what();
    }
    return {};
}

// ---- verification ----------------------------------------------------------------------------------------------------
std::string VerifyOcNif(const std::vector<std::uint8_t>& bytes, const std::vector<Chunk>& chunks,
                        const CollisionSet& collision) {
    try {
        const NifFile f = NifFile::Parse(bytes);
        if (f.end != bytes.size()) {
            return "footer does not end the file";
        }
        if (std::string strict = StrictCheckOcNif(f); !strict.empty()) {
            return "strict: " + strict;
        }
        // HavokRoot entries: names, collision objects, physics bytes, transforms.
        {
            const NodeInfo root = ReadNode(f, f.roots[0]);
            std::vector<std::int32_t> entries;
            for (const std::int32_t k : root.children) {
                if (f.BlockType(k) == "NiNode") {
                    const NodeInfo n = ReadNode(f, k);
                    if (f.String(n.av.net.name) == "HavokRoot") {
                        entries = n.children;
                    }
                }
            }
            if (entries.size() != collision.entries.size()) {
                return "HavokRoot entry count differs";
            }
            for (std::size_t i = 0; i < entries.size(); ++i) {
                const NodeInfo n = ReadNode(f, entries[i]);
                const CollisionEntry& e = collision.entries[i];
                if (f.String(n.av.net.name) != e.name || Differs(n.av.xf.t.x, e.xf.t.x, 0.01) || Differs(n.av.xf.s, e.xf.s, 1e-5)) {
                    return "HavokRoot entry node differs";
                }
                ByteReader cr = f.BlockReader(n.av.collision);
                const auto target = cr.Get<std::int32_t>();
                const auto flags = cr.Get<std::uint16_t>();
                const auto data = cr.Get<std::int32_t>();
                const auto body = cr.Get<std::uint32_t>();
                ByteReader pr = f.BlockReader(data);
                const auto blob = pr.Bytes(pr.Get<std::uint32_t>());
                const auto& want = collision.physics[e.physics];
                if (target != entries[i] || flags != e.flags || body != e.body ||
                    !std::equal(blob.begin(), blob.end(), want.begin(), want.end())) {
                    return "HavokRoot collision object differs";
                }
            }
        }
        const auto shapes = WalkScene(f);
        if (shapes.size() != chunks.size()) {
            return "shape count " + std::to_string(shapes.size()) + " != chunks " + std::to_string(chunks.size());
        }
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            const Chunk& ch = chunks[i];
            const SceneShape& s = shapes[i];
            if (s.shape.av.net.extras.size() != 1) {
                return "chunk without exactly one extra";
            }
            const PackedExtra e = ReadPackedExtra(f, s.shape.av.net.extras[0]);
            if (e.shared || e.objects.size() != ch.objects.size()) {
                return "packed object count differs";
            }
            if (e.nverts != s.shape.nverts || e.ntris != s.shape.ntris || e.vdesc != s.shape.vdesc) {
                return "packed header differs from shape";
            }
            if (s.shape.nverts != ch.nverts || s.shape.ntris != ch.ntris) {
                return "chunk totals differ";
            }
            if (!s.shader || NormalizeMaterial(s.shader->name) != NormalizeMaterial(ch.materialName)) {
                return "chunk material differs";
            }
            for (std::size_t k = 0; k < ch.objects.size(); ++k) {
                const ChunkObject& o = ch.objects[k];
                const PackedObject& po = e.objects[k];
                const TriShapeInfo& src = o.shape->shape;
                // A full-precision source is written half precision (WriteOcNif): the file must hold exactly that rewrite.
                std::uint64_t expectDesc = src.vdesc;
                std::vector<std::uint8_t> halfVertices;
                if (vdesc::FullPrecision(src.vdesc) && !ToHalfPrecision(src.vdesc, src.vertices, src.nverts, expectDesc, halfVertices)) {
                    return "a full-precision object could not be made half precision";
                }
                const std::span<const std::uint8_t> expectVertices = halfVertices.empty() ? src.vertices : std::span<const std::uint8_t>(halfVertices);
                if (po.nverts != src.nverts || po.instances.size() != o.instances.size() || po.vdesc != expectDesc) {
                    return "packed object header differs";
                }
                if (!std::equal(po.vertices.begin(), po.vertices.end(), expectVertices.begin(), expectVertices.end()) ||
                    !std::equal(po.triangles.begin(), po.triangles.end(), src.triangles.begin(), src.triangles.end())) {
                    return "packed object geometry bytes differ from the source";
                }
                for (std::size_t j = 0; j < o.instances.size(); ++j) {
                    const auto& pi = po.instances[j];
                    const auto& in = o.instances[j];
                    if (Differs(pi.t[0], in.xf.t.x, 0.01) || Differs(pi.t[1], in.xf.t.y, 0.01) || Differs(pi.t[2], in.xf.t.z, 0.01) ||
                        Differs(pi.s, in.xf.s, 1e-5)) {
                        return "instance transform differs";
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        return std::string("reader: ") + e.what();
    }
    return {};
}

std::string CheckOcNif(const std::vector<std::uint8_t>& bytes, BakeStats& stats) {
    try {
        const NifFile f = NifFile::Parse(bytes);
        if (f.end != bytes.size()) {
            return "footer does not end the file";
        }
        if (std::string strict = StrictCheckOcNif(f); !strict.empty()) {
            return "strict: " + strict;
        }
        for (std::size_t i = 0; i < f.BlockCount(); ++i) {
            const std::string& t = f.BlockType(static_cast<std::int32_t>(i));
            if (t == "bhkNPCollisionObject") {
                stats.Add("check_collision_objects");
            } else if (t == "bhkPhysicsSystem") {
                stats.Add("check_physics_systems");
            } else if (t == "BSLightingShaderProperty") {
                ByteReader r = f.BlockReader(static_cast<std::int32_t>(i));
                stats.Add("check_lighting_type_" + std::to_string(r.Get<std::uint32_t>()));
            } else if (t == "BSEffectShaderProperty") {
                stats.Add("check_effect_shaders");
            }
        }
        const auto shapes = WalkScene(f);
        for (const SceneShape& s : shapes) {
            stats.Add("check_chunks");
            const PackedExtra* pe = nullptr;
            PackedExtra e;
            for (const std::int32_t x : s.shape.av.net.extras) {
                if (f.BlockType(x).starts_with("BSPackedCombined")) {
                    e = ReadPackedExtra(f, x);
                    pe = &e;
                }
            }
            if (!pe) {
                return "chunk without packed extra";
            }
            std::uint64_t nv = 0, nt = 0;
            std::array<std::uint64_t, 3> lods{};
            for (const PackedObject& o : e.objects) {
                nv += static_cast<std::uint64_t>(o.nverts) * o.instances.size();
                nt += static_cast<std::uint64_t>(o.triCount[0] + o.triCount[1] + o.triCount[2]) * o.instances.size();
                for (int k = 0; k < 3; ++k) {
                    lods[static_cast<std::size_t>(k)] +=
                        static_cast<std::uint64_t>(o.triCount[static_cast<std::size_t>(k)]) * o.instances.size();
                }
                stats.Add("check_objects");
                stats.Add("check_instances", o.instances.size());
            }
            if (nv != s.shape.nverts || nv != e.nverts || nt != s.shape.ntris || nt != e.ntris) {
                return "chunk totals inconsistent";
            }
            if (e.vdesc != s.shape.vdesc) {
                return "chunk vertex desc differs from its extra";
            }
            if (s.shape.meshLod && (lods[0] != s.shape.lodSizes[0] || lods[1] != s.shape.lodSizes[1] ||
                                    lods[2] != s.shape.lodSizes[2])) {
                return "LOD sizes inconsistent";
            }
            stats.Add(e.shared ? "check_shared" : "check_inline");
        }
    } catch (const std::exception& e) {
        return std::string("reader: ") + e.what();
    }
    return {};
}

}  // namespace fobj::bake
