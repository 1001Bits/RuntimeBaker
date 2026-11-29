// Faster Objects baker self test: JSON, half floats, vertex desc rule, material names, transforms, and a synthetic
// source NIF in a temporary BA2 baked to an _OC.nif and read back (no game data needed).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Ba2.h"
#include "Baker.h"
#include "NifWriter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <set>
#include <utility>
#include <vector>

#include <zlib.h>

using namespace fobj::bake;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        ++g_failures;
        std::cout << "FAIL " << what << "\n";
    }
}

void TestJson() {
    const Json j = Json::Parse(R"({"a": [1, 2.5, -3e2], "s": "x\"y\\z\u00e9", "t": true, "n": null, "o": {"k": "v"}})");
    Check(j.At("a").AsArray().size() == 3, "json array size");
    Check(j.At("a").AsArray()[2].AsNumber() == -300.0, "json exponent");
    Check(j.At("s").AsString() == "x\"y\\z\xC3\xA9", "json escapes");
    Check(j.At("t").AsBool(), "json bool");
    Check(j.At("n").IsNull(), "json null");
    Check(j.At("o").StringOr("k", "") == "v", "json nested");
    bool threw = false;
    try {
        Json::Parse("{\"a\": }");
    } catch (const JsonError&) {
        threw = true;
    }
    Check(threw, "json rejects bad input");
    Check(ParseHex32("0000DB08") == 0xDB08, "hex parse");
}

void TestHalfAndDesc() {
    Check(HalfToFloat(0x3C00) == 1.0f, "half 1.0");
    Check(HalfToFloat(0xC000) == -2.0f, "half -2.0");
    Check(HalfToFloat(0x0001) > 0.0f && HalfToFloat(0x0001) < 1e-7f, "half subnormal");
    Check(FloatToHalf(1.0f) == 0x3C00 && FloatToHalf(-2.0f) == 0xC000 && FloatToHalf(0.0f) == 0, "float to half, exact values");
    Check(FloatToHalf(1e6f) == 0x7BFF && FloatToHalf(-1e6f) == 0xFBFF, "float to half clamps past the half range");
    Check(std::abs(HalfToFloat(FloatToHalf(123.4f)) - 123.4f) < 0.05f && std::abs(HalfToFloat(FloatToHalf(-0.3337f)) + 0.3337f) < 1e-3f, "float to half rounds");
    Check(vdesc::HalfDesc(0x0041B00000650407ull) == 0x0001B00000430205ull && vdesc::HalfDesc(0x0043B00007650408ull) == 0x0003B00005430206ull,
          "half desc of a full-precision layout");
    const std::uint64_t a[] = {0x0003B00005430206ull};
    Check(vdesc::ChunkDesc(a) == 0x0043B00007650408ull, "chunk desc with colours");
    const std::uint64_t b[] = {0x0001B00000430205ull};
    Check(vdesc::ChunkDesc(b) == 0x0041B00000650407ull, "chunk desc without colours");
    Check(vdesc::Canonical(vdesc::Attributes(0x0003B00005430206ull)) == 0x0003B00005430206ull, "canonical half desc");
}

void TestNames() {
    Check(NormalizeMaterial("C:\\Projects\\Fallout4\\Build\\PC\\Data\\materials\\SetDressing\\A.BGSM") ==
              "materials/setdressing/a.bgsm",
          "material with build prefix");
    Check(NormalizeMaterial(" Materials\\X\\Y.bgsm ") == "materials/x/y.bgsm", "material trimmed");
    Check(NormalizeArchivePath("Meshes\\Foo\\Bar.NIF") == "meshes/foo/bar.nif", "archive path");
}

SwapEntry Entry(const std::string& from, const std::string& to) {
    SwapEntry e;
    e.from = from;
    e.swap.to = to;
    e.swap.toRaw = to;
    if (from.find('*') != std::string::npos) {
        std::size_t start = 0;
        for (;;) {
            const std::size_t star = from.find('*', start);
            e.pieces.push_back(from.substr(start, star - start));
            if (star == std::string::npos) {
                break;
            }
            start = star + 1;
        }
    }
    return e;
}

void TestSwaps() {
    // MSWP 1: wildcard rock -> wet; MSWP 2: exact entry on the first result (chained).
    const std::vector<SwapList> chain = {
        {Entry("materials/landscape/rockslab*.bgsm", "materials/coast/rockslab*wet.bgsm"),
         Entry("materials/a.bgsm", "materials/b.bgsm")},
        {Entry("materials/b.bgsm", "materials/c.bgsm")}};
    const auto w = ApplySwapChain(chain, "materials/landscape/rockslab01.bgsm");
    Check(w && w->to == "materials/coast/rockslab01wet.bgsm", "wildcard swap fills the matched text");
    const auto c = ApplySwapChain(chain, "materials/a.bgsm");
    Check(c && c->to == "materials/c.bgsm", "swap chain: later MSWP swaps an earlier result");
    Check(!ApplySwapChain(chain, "materials/x.bgsm"), "no swap");
    // Base MODS (dry) then the reference's XMSP (wet) with the same source. A reference's own model: the XMSP finds the source and
    // wins (vanilla RockCliff01_Coast is wet). A static collection's part: the XMSP sees the dry result, which it has no entry for,
    // so the part stays dry (vanilla RockCoastCluster02 with a wet reference swap).
    const std::vector<SwapList> coast = {
        {Entry("materials/landscape/rockslab*.bgsm", "materials/coast/coastcliff01.bgsm")},
        {Entry("materials/landscape/rockslab*.bgsm", "materials/coast/coastcliff01wet.bgsm"),
         Entry("materials/landscape/rockboulders.bgsm", "materials/coast/coastcliff01wet.bgsm")}};
    const auto own = ApplySwapChain(coast, "materials/landscape/rockslab01.bgsm");
    Check(own && own->to == "materials/coast/coastcliff01wet.bgsm", "swap chain: a reference's swap finds the source over the base's");
    const auto dry = ApplySwapChain(coast, "materials/landscape/rockslab01.bgsm", true);
    Check(dry && dry->to == "materials/coast/coastcliff01.bgsm", "swap chain, SCOL part: a later MSWP does not match the source once swapped");
    const auto wet = ApplySwapChain(coast, "materials/landscape/rockboulders.bgsm", true);
    Check(wet && wet->to == "materials/coast/coastcliff01wet.bgsm", "swap chain, SCOL part: a later MSWP swaps what the earlier left alone");
}

void TestTransforms() {
    Transform p;
    p.r = {0, -1, 0, 1, 0, 0, 0, 0, 1};  // 90 degrees about z
    p.t = {10, 0, 0};
    p.s = 2.0;
    Transform c;
    c.t = {1, 0, 0};
    const Transform w = Compose(p, c);
    Check(std::abs(w.t.x - 10.0) < 1e-12 && std::abs(w.t.y - 2.0) < 1e-12, "compose translation");
    const Vec3 v = Apply(w, {1, 0, 0});
    Check(std::abs(v.x - 10.0) < 1e-12 && std::abs(v.y - 4.0) < 1e-12, "apply");
}

// A source mesh: BSFadeNode -> [BSTriShape (lighting + texture set + alpha), NiNode "EditorMarker" -> BSTriShape].
std::vector<std::uint8_t> SyntheticSource(std::uint32_t shaderType = 0, std::uint32_t flags1 = 0x80400201, std::uint32_t flags2 = 0x81,
                                          const char* material = "Materials\\Test\\Box.BGSM", std::size_t typeBytes = 0,
                                          const char* rootType = "BSFadeNode", bool fullPrecision = false) {
    NifBuilder nb;
    const auto root = nb.AddBlock(rootType);
    const auto shape = nb.AddBlock("BSTriShape");
    const auto shader = nb.AddBlock("BSLightingShaderProperty");
    const auto tex = nb.AddBlock("BSShaderTextureSet");
    const auto alpha = nb.AddBlock("NiAlphaProperty");
    const auto marker = nb.AddBlock("NiNode");
    const auto markerShape = nb.AddBlock("BSTriShape");
    const auto nameRoot = nb.String("synthetic.nif");
    const auto nameShape = nb.String("Box:0");
    const auto nameMarker = nb.String("EditorMarker");
    const auto mat = nb.String(material);
    const auto empty = nb.String("");
    auto node = [&](std::int32_t name, std::vector<std::int32_t> kids, float tx) {
        ByteWriter w;
        w.Put(name);
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint32_t>(0xE);
        w.Put(tx);
        w.Put(0.0f);
        w.Put(0.0f);
        const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        for (float f : id) {
            w.Put(f);
        }
        w.Put(1.0f);
        w.Put<std::int32_t>(-1);
        w.Put(static_cast<std::uint32_t>(kids.size()));
        for (auto k : kids) {
            w.Put(k);
        }
        return std::move(w.Bytes());
    };
    auto tri = [&](std::int32_t name, std::int32_t sh, std::int32_t al) {
        ByteWriter w;
        w.Put(name);
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint32_t>(0xE);
        w.Put(0.0f);
        w.Put(0.0f);
        w.Put(0.0f);
        const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        for (float f : id) {
            w.Put(f);
        }
        w.Put(1.0f);
        w.Put<std::int32_t>(-1);
        w.Put(0.5f);
        w.Put(0.5f);
        w.Put(0.0f);
        w.Put(0.75f);
        w.Put<std::int32_t>(-1);
        w.Put(sh);
        w.Put(al);
        // Half position, UV, normal, tangent: 20 bytes; or the same with a full-precision position: 28 bytes.
        const std::uint64_t desc = fullPrecision ? 0x0041B00000650407ull : 0x0001B00000430205ull;
        const std::uint32_t stride = fullPrecision ? 28u : 20u;
        w.Put(desc);
        w.Put<std::uint32_t>(2);
        w.Put<std::uint16_t>(4);
        w.Put<std::uint32_t>(4 * stride + 2 * 6);
        const std::uint16_t pos[4][3] = {{0, 0, 0}, {0x3C00, 0, 0}, {0x3C00, 0x3C00, 0}, {0, 0x3C00, 0}};
        for (const auto& p : pos) {
            if (fullPrecision) {
                for (int k = 0; k < 3; ++k) {
                    w.Put(p[k] ? 1.0f : 0.0f);
                }
                w.Put(0.0f);
            } else {
                w.Put(p[0]);
                w.Put(p[1]);
                w.Put(p[2]);
                w.Put<std::uint16_t>(0);
            }
            for (int k = 0; k < 12; ++k) {
                w.Put<std::uint8_t>(static_cast<std::uint8_t>(k));
            }
        }
        const std::uint16_t idx[6] = {0, 1, 2, 2, 3, 0};
        for (auto i : idx) {
            w.Put(i);
        }
        return std::move(w.Bytes());
    };
    nb.SetBlock(root, node(nameRoot, {shape, marker}, 0.0f));
    nb.SetBlock(shape, tri(nameShape, shader, alpha));
    {
        ByteWriter w;
        w.Put(shaderType);
        w.Put(mat);
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put(flags1);
        w.Put(flags2);
        for (float f : {0.0f, 0.0f, 1.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put(tex);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put(empty);  // wet material
        w.Put<std::uint32_t>(3);
        for (float f : {1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.3f, 0.0f, 3.402823466e38f, 0.0f, 0.75f, 5.0f, 0.8f, 0.7f,
                        0.3f, 1.0f, 1.2f, 0.1f}) {
            w.Put(f);
        }
        for (std::size_t i = 0; i < typeBytes; ++i) {
            w.Put<std::uint8_t>(0x11);
        }
        nb.SetBlock(shader, std::move(w.Bytes()));
    }
    {
        ByteWriter w;
        w.Put<std::uint32_t>(10);
        w.PutSizedString("test/box_d.dds");
        w.PutSizedString("test/box_n.dds");
        for (int i = 2; i < 10; ++i) {
            w.PutSizedString("");
        }
        nb.SetBlock(tex, std::move(w.Bytes()));
    }
    {
        ByteWriter w;
        w.Put(empty);
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint16_t>(0x12EC);
        w.Put<std::uint8_t>(100);
        nb.SetBlock(alpha, std::move(w.Bytes()));
    }
    nb.SetBlock(marker, node(nameMarker, {markerShape}, 5.0f));
    nb.SetBlock(markerShape, tri(nameShape, shader, -1));
    return nb.Serialize(root);
}

fs::path WriteBa2(const fs::path& dir, const std::string& name, const std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> packed(compressBound(static_cast<uLong>(data.size())));
    uLongf plen = static_cast<uLongf>(packed.size());
    compress(packed.data(), &plen, data.data(), static_cast<uLong>(data.size()));
    packed.resize(plen);
    ByteWriter w;
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("BTDX"), 4));
    w.Put<std::uint32_t>(1);
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("GNRL"), 4));
    w.Put<std::uint32_t>(1);
    const std::uint64_t dataOffset = 24 + 36;
    w.Put<std::uint64_t>(dataOffset + packed.size());
    w.Put<std::uint32_t>(0);
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("nif\0"), 4));
    w.Put<std::uint32_t>(0);
    w.Put<std::uint32_t>(0);
    w.Put<std::uint64_t>(dataOffset);
    w.Put(static_cast<std::uint32_t>(packed.size()));
    w.Put(static_cast<std::uint32_t>(data.size()));
    w.Put<std::uint32_t>(0xBAADF00D);
    w.PutBytes(packed);
    w.Put(static_cast<std::uint16_t>(name.size()));
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>(name.data()), name.size()));
    const fs::path p = dir / "selftest.ba2";
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(w.Bytes().data()), static_cast<std::streamsize>(w.Size()));
    return p;
}

// A GNRL archive with several files.
fs::path WriteBa2Files(const fs::path& dir, const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& files) {
    std::vector<std::vector<std::uint8_t>> packed;
    std::uint64_t offset = 24 + 36 * files.size();
    const std::uint64_t first = offset;
    for (const auto& file : files) {
        std::vector<std::uint8_t> p(compressBound(static_cast<uLong>(file.second.size())));
        uLongf plen = static_cast<uLongf>(p.size());
        compress(p.data(), &plen, file.second.data(), static_cast<uLong>(file.second.size()));
        p.resize(plen);
        offset += p.size();
        packed.push_back(std::move(p));
    }
    ByteWriter w;
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("BTDX"), 4));
    w.Put<std::uint32_t>(1);
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("GNRL"), 4));
    w.Put(static_cast<std::uint32_t>(files.size()));
    w.Put<std::uint64_t>(offset);
    std::uint64_t at = first;
    for (std::size_t i = 0; i < files.size(); ++i) {
        w.Put<std::uint32_t>(0);
        w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("bin\0"), 4));
        w.Put<std::uint32_t>(0);
        w.Put<std::uint32_t>(0);
        w.Put<std::uint64_t>(at);
        w.Put(static_cast<std::uint32_t>(packed[i].size()));
        w.Put(static_cast<std::uint32_t>(files[i].second.size()));
        w.Put<std::uint32_t>(0xBAADF00D);
        at += packed[i].size();
    }
    for (const auto& p : packed) {
        w.PutBytes(p);
    }
    for (const auto& file : files) {
        w.Put(static_cast<std::uint16_t>(file.first.size()));
        w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>(file.first.data()), file.first.size()));
    }
    const fs::path p = dir / "shaders.ba2";
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(w.Bytes().data()), static_cast<std::streamsize>(w.Size()));
    return p;
}

struct BgsmSpec {
    bool env = false, glow = false, face = false, skin = false, hair = false, tree = false, ssr = false, wetSsr = false, specular = true;
    float envScale = 0.5f, wet = -1.0f, palette = 1.0f, smooth = 2.0f;
    const char* root = "";
    const char* glowTexture = "test/glow.dds";
};

// A version 2 BGSM (the layout ParseBgsm reads).
std::vector<std::uint8_t> SyntheticBgsm(const BgsmSpec& s) {
    ByteWriter w;
    auto b = [&](bool v) { w.Put<std::uint8_t>(v ? 1 : 0); };
    auto str = [&](std::string_view t) {
        if (t.empty()) {
            w.Put<std::uint32_t>(0);
            return;
        }
        w.Put(static_cast<std::uint32_t>(t.size() + 1));
        w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>(t.data()), t.size()));
        w.Put<std::uint8_t>(0);
    };
    auto floats = [&](std::initializer_list<float> list) {
        for (const float v : list) {
            w.Put(v);
        }
    };
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>("BGSM"), 4));
    w.Put<std::uint32_t>(2);
    w.Put<std::uint32_t>(3);
    floats({0.0f, 0.0f, 1.0f, 1.0f, 1.0f});
    w.Put<std::uint8_t>(0);
    w.Put<std::uint32_t>(6);
    w.Put<std::uint32_t>(7);
    w.Put<std::uint8_t>(0);
    b(false);        // alpha test
    b(true);         // z write
    b(true);         // z test
    b(s.ssr);
    b(s.wetSsr);
    b(false);        // decal
    b(false);        // two sided
    b(false);        // decal no fade
    b(false);        // non occluder
    b(false);        // refraction
    b(false);        // refraction falloff
    w.Put(0.0f);
    b(s.env);
    w.Put(s.envScale);
    b(false);        // grayscale to palette colour
    str("test/box_d.dds");
    str("test/box_n.dds");
    str("test/box_s.dds");
    str("");
    str(s.env ? "shared/cubemaps/x.dds" : "");
    str(s.glowTexture);
    str("test/inner.dds");
    str("test/wrinkles.dds");
    str("test/displacement.dds");
    b(false);        // editor alpha ref
    b(false);        // rim lighting
    floats({2.0f, 0.25f});
    b(false);        // subsurface
    w.Put(0.3f);
    b(s.specular);
    floats({1.0f, 1.0f, 1.0f, 1.0f, s.smooth, 5.0f});
    floats({s.wet, s.wet, s.wet, s.wet, s.wet, s.wet});
    str(s.root);
    b(false);        // aniso
    b(false);        // emit
    w.Put(1.0f);
    b(false);        // model space normals
    b(false);        // external emittance
    b(false);        // back lighting
    b(true);         // receive shadows
    b(false);        // hide secret
    b(true);         // cast shadows
    b(false);        // dissolve fade
    b(false);        // assume shadow mask
    b(s.glow);
    b(false);        // env window
    b(false);        // env eye
    b(s.hair);
    floats({0.25f, 0.5f, 0.75f});
    b(s.tree);
    b(s.face);
    b(s.skin);
    b(false);        // tessellate
    floats({0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
    w.Put(s.palette);
    b(false);        // skew specular alpha
    return std::move(w.Bytes());
}

// The m3-ultrafixbaked crash and its siblings: the shader type, its bytes and the flags come from the final material.
void ShaderRule(const fs::path& dir) {
    constexpr std::uint32_t env = 1u << 7, face = 1u << 10, hair = 1u << 18, skin = 1u << 21, glow = 1u << 6;
    Check(LightingTypeFromFlags(0x80400201, 0x81) == 0, "plain flags: type 0");
    Check(LightingTypeFromFlags(env, 0) == 1 && LightingTypeFromFlags(0, glow) == 2 && LightingTypeFromFlags(face, 0) == 4 &&
              LightingTypeFromFlags(skin, 0) == 5 && LightingTypeFromFlags(hair, 0) == 6,
          "flags to material class");
    Check(LightingTypeFromFlags(env | face | hair, glow) == 1 && LightingTypeFromFlags(face, glow) == 2, "the engine's class priority");
    Check(LightingShaderRuleError(1, env, 0).empty() && LightingShaderRuleError(0, 0x80400201, 0x81).empty(), "agreeing type and flags pass");
    Check(!LightingShaderRuleError(0, env, 0).empty(), "environment map flag with type 0 is refused");
    Check(!LightingShaderRuleError(1, 0, 0).empty(), "type 1 without the flag is refused");
    Check(!LightingShaderRuleError(0, 0, glow).empty() && !LightingShaderRuleError(2, 0, 0).empty(), "glow map flag and type must agree");
    Check(!LightingShaderRuleError(6, 0, 0).empty() && !LightingShaderRuleError(0, hair, 0).empty(), "hair flag and type must agree");
    Check(!LightingShaderRuleError(3, 0, 0).empty(), "a type vanilla chunks never have is refused");
    Check(!LightingShaderRuleError(16, 1u << 17, 0).empty(), "an eye shader is refused even when type and flags agree");
    Check(!LightingShaderRuleError(0, 1u << 1, 0).empty() && !LightingShaderRuleError(0, 1u << 14, 0).empty() &&
              !LightingShaderRuleError(0, 0, 1u << 1).empty() && !LightingShaderRuleError(0, 0, 1u << 14).empty() &&
              !LightingShaderRuleError(11, 0, 1u << 24).empty(),
          "skinned, landscape and multi-layer techniques are refused");

    struct Case {
        const char* name;
        std::uint32_t srcType, srcF1, srcF2;
        std::size_t srcBytes;
        BgsmSpec bgsm;
        std::uint32_t wantType;
        std::size_t wantSize;
        bool wantEnv, wantGlow;
    };
    constexpr std::uint32_t plain = 0x80400201;
    BgsmSpec bEnv;
    bEnv.env = true;
    BgsmSpec bGlow;
    bGlow.glow = true;
    BgsmSpec bBoth = bEnv;
    bBoth.glow = true;
    BgsmSpec bFace;
    bFace.face = true;
    BgsmSpec bSkin;
    bSkin.skin = true;
    BgsmSpec bHair;
    bHair.hair = true;
    const std::vector<Case> cases = {
        {"type0-to-env", 0, plain, 0x81, 0, bEnv, 1, 146, true, false},          // the crash
        {"env-to-plain", 1, plain | env, 0x81, 6, BgsmSpec{}, 0, 140, false, false},
        {"hair-to-plain", 6, plain | hair, 0x81, 12, BgsmSpec{}, 0, 140, false, false},
        {"glow-to-plain", 2, plain, 0xC1, 0, BgsmSpec{}, 0, 140, false, false},
        {"plain-to-glow", 0, plain, 0x81, 0, bGlow, 2, 140, false, true},
        {"env-beats-glow", 2, plain, 0xC1, 0, bBoth, 1, 146, true, false},
        {"face", 0, plain, 0x81, 0, bFace, 4, 140, false, false},
        {"skin", 0, plain, 0x81, 0, bSkin, 5, 156, false, false},
        {"hair", 0, plain, 0x81, 0, bHair, 6, 152, false, false},
    };
    BgsmSpec rootSpec;
    rootSpec.wet = 0.5f;
    rootSpec.wetSsr = true;
    BgsmSpec defaultRoot;
    defaultRoot.wet = 0.8f;
    BgsmSpec bRooted = bEnv;
    bRooted.root = "Template\\Named_Wet.BGSM";
    BgsmSpec bLost = bEnv;
    bLost.root = "Template\\Missing_Wet.BGSM";
    BgsmSpec bOwn = bEnv;
    bOwn.wet = 3.0f;
    BgsmSpec bSsr = bEnv;
    bSsr.ssr = true;
    bSsr.envScale = 2.0f;
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    files.emplace_back("Materials\\Template\\defaultTemplate_wet.bgsm", SyntheticBgsm(defaultRoot));
    files.emplace_back("Materials\\Template\\Named_Wet.bgsm", SyntheticBgsm(rootSpec));
    files.emplace_back("Materials\\Test\\Rooted.bgsm", SyntheticBgsm(bRooted));
    files.emplace_back("Materials\\Test\\Lost.bgsm", SyntheticBgsm(bLost));
    files.emplace_back("Materials\\Test\\Own.bgsm", SyntheticBgsm(bOwn));
    files.emplace_back("Materials\\Test\\Ssr.bgsm", SyntheticBgsm(bSsr));
    files.emplace_back("Meshes\\Test\\Rooted.nif", SyntheticSource(0, plain, 0x81, "Materials\\Test\\Rooted.BGSM"));
    files.emplace_back("Meshes\\Test\\Lost.nif", SyntheticSource(0, plain, 0x81, "Materials\\Test\\Lost.BGSM"));
    files.emplace_back("Meshes\\Test\\Own.nif", SyntheticSource(0, plain, 0x81, "Materials\\Test\\Own.BGSM"));
    files.emplace_back("Meshes\\Test\\Ssr.nif", SyntheticSource(0, plain, 0x81, "Materials\\Test\\Ssr.BGSM"));
    // No material file: the flags stay, the type follows them.
    files.emplace_back("Meshes\\Test\\NoMatEnv.nif", SyntheticSource(0, plain | env, 0x81, "Materials\\Test\\Absent.BGSM"));
    files.emplace_back("Meshes\\Test\\NoMatType1.nif", SyntheticSource(1, plain, 0x81, "Materials\\Test\\Absent.BGSM", 6));
    files.emplace_back("Meshes\\Test\\NoMatGood.nif", SyntheticSource(1, plain | env, 0x81, "Materials\\Test\\Absent.BGSM", 6));
    files.emplace_back("Meshes\\Test\\NoMatEye.nif", SyntheticSource(0, plain | (1u << 17), 0x81, "Materials\\Test\\Absent.BGSM"));
    for (const Case& c : cases) {
        const std::string mat = std::string("Materials\\Test\\") + c.name + ".BGSM";
        files.emplace_back(std::string("Materials\\Test\\") + c.name + ".bgsm", SyntheticBgsm(c.bgsm));
        files.emplace_back(std::string("Meshes\\Test\\") + c.name + ".nif", SyntheticSource(c.srcType, c.srcF1, c.srcF2, mat.c_str(), c.srcBytes));
    }
    const fs::path ba2 = WriteBa2Files(dir, files);
    ArchiveSet archives;
    std::string err;
    Check(archives.Add(ba2.string(), &err), "open the shader test BA2");
    SourceCache sources(archives);
    MaterialCache materials(archives);
    // The first chunk's shader block of a one-ref bake.
    struct Baked {
        std::vector<std::uint8_t> bytes;
        ShaderInfo shader;
        std::vector<std::uint8_t> block;
        std::vector<std::string> textures;
        std::string strict;
    };
    auto bake = [&](const std::string& model) {
        PlanKey key;
        key.key = 0x1234;
        PlanRef ref;
        ref.ref = 0x100;
        PlanPart part;
        part.model = model;
        ref.parts.push_back(part);
        key.refs.push_back(ref);
        BakeStats stats;
        BakeOptions opt;
        const auto chunks = GroupKey(key, sources, materials, opt, stats);
        Baked out;
        if (chunks.empty()) {
            return out;
        }
        const CollisionSet none;
        out.bytes = WriteOcNif(0xDB08, key.key, chunks, none, materials, opt, stats);
        const NifFile f = NifFile::Parse(out.bytes);
        out.strict = StrictCheckOcNif(f);
        const auto shapes = WalkScene(f);
        if (!shapes.empty() && shapes[0].shader) {
            out.shader = *shapes[0].shader;
            const auto span = f.Block(out.shader.block);
            out.block.assign(span.begin(), span.end());
            if (out.shader.textureSet >= 0) {
                out.textures = ReadTextureSet(f, out.shader.textureSet);
            }
        }
        return out;
    };
    auto f32 = [](const std::vector<std::uint8_t>& b, std::size_t at) {
        float v = 0.0f;
        std::memcpy(&v, b.data() + at, 4);
        return v;
    };
    for (const Case& c : cases) {
        const Baked out = bake(std::string("meshes/test/") + c.name + ".nif");
        const bool ok = out.strict.empty() && out.shader.shaderType == c.wantType && out.block.size() == c.wantSize &&
                        ((out.shader.flags1 & env) != 0) == c.wantEnv && ((out.shader.flags2 & glow) != 0) == c.wantGlow;
        Check(ok, (std::string("shader from the final material: ") + c.name).c_str());
        if (!ok) {
            std::cout << "  type " << out.shader.shaderType << " size " << out.block.size() << " flags " << out.shader.flags1 << " "
                      << out.shader.flags2 << " strict '" << out.strict << "'\n";
        }
    }
    {
        const Baked crash = bake("meshes/test/type0-to-env.nif");
        Check(crash.block.size() == 146 && f32(crash.block, 140) == 0.5f && crash.block[144] == 0 && crash.block[145] == 0,
              "type 1 bytes: env mask scale and the two SSR bytes from the BGSM");
        Check(crash.textures.size() == 10 && crash.textures[4] == "shared/cubemaps/x.dds" && crash.textures[5] == "test/wrinkles.dds" &&
                  crash.textures[6] == "test/inner.dds" && crash.textures[7] == "test/box_s.dds" &&
                  crash.textures[8] == "test/displacement.dds" && crash.textures[9].empty(),
              "texture set slots from the BGSM");
        // Default root: the BGSM's -1 wetness values resolve to its values.
        Check(crash.block.size() == 146 && f32(crash.block, 116) == 0.8f && f32(crash.block, 136) == 0.8f, "wetness from the default root");
        Check(f32(crash.block, 100) == std::numeric_limits<float>::max() || crash.block.size() != 146, "rim slot holds the backlight marker");
        const Baked skinned = bake("meshes/test/skin.nif");
        Check(skinned.block.size() == 156 && f32(skinned.block, 140) == 0.0f && f32(skinned.block, 152) == 0.0f, "skin tint bytes are zero");
        const Baked haired = bake("meshes/test/hair.nif");
        Check(haired.block.size() == 152 && f32(haired.block, 140) == 0.25f && f32(haired.block, 148) == 0.75f, "hair tint from the BGSM");
        const Baked rooted = bake("meshes/test/rooted.nif");
        Check(rooted.block.size() == 146 && f32(rooted.block, 116) == 0.5f && rooted.block[144] == 0 && rooted.block[145] == 1,
              "wetness and wet SSR from the named root");
        const Baked lost = bake("meshes/test/lost.nif");
        Check(lost.block.size() == 146 && f32(lost.block, 116) == -1.0f && lost.block[145] == 0, "a missing root leaves -1");
        const Baked own = bake("meshes/test/own.nif");
        Check(own.block.size() == 146 && f32(own.block, 116) == 3.0f, "the BGSM's own wetness wins");
        const Baked ssr = bake("meshes/test/ssr.nif");
        Check(ssr.block.size() == 146 && f32(ssr.block, 140) == 2.0f && ssr.block[144] == 1, "SSR byte and env scale from the BGSM");
    }
    {
        const Baked a = bake("meshes/test/nomatenv.nif");
        Check(a.strict.empty() && a.shader.shaderType == 1 && a.block.size() == 146 && f32(a.block, 140) == 1.0f,
              "no BGSM: environment map flag on type 0 gets type 1 with the default bytes");
        const Baked b = bake("meshes/test/nomattype1.nif");
        Check(b.strict.empty() && b.shader.shaderType == 0 && b.block.size() == 140, "no BGSM: type 1 without the flag becomes type 0");
        const Baked good = bake("meshes/test/nomatgood.nif");
        Check(good.strict.empty() && good.shader.shaderType == 1 && good.block.size() == 146 && good.block[140] == 0x11,
              "no BGSM: an agreeing source keeps its type and bytes");
        const Baked eye = bake("meshes/test/nomateye.nif");
        Check(eye.strict.empty() && eye.shader.shaderType == 0 && (eye.shader.flags1 & (1u << 17)) == 0, "no BGSM: an eye technique is dropped");
    }
    // The strict check refuses a file whose shader was edited to disagree, and an oversized texture set.
    {
        const Baked good = bake("meshes/test/plain-to-glow.nif");
        auto edited = [&](std::uint32_t type, std::uint32_t f1Xor, std::uint32_t f2Xor) {
            auto bytes = good.bytes;
            const NifFile f = NifFile::Parse(bytes);
            const auto at = static_cast<std::size_t>(f.Block(good.shader.block).data() - f.data.data());
            std::memcpy(bytes.data() + at, &type, 4);
            std::uint32_t v = 0;
            std::memcpy(&v, bytes.data() + at + 16, 4);
            v ^= f1Xor;
            std::memcpy(bytes.data() + at + 16, &v, 4);
            std::memcpy(&v, bytes.data() + at + 20, 4);
            v ^= f2Xor;
            std::memcpy(bytes.data() + at + 20, &v, 4);
            return StrictCheckOcNif(NifFile::Parse(bytes));
        };
        Check(good.strict.empty() && edited(2, 0, 0).empty(), "the unedited shader passes");
        Check(edited(0, 0, 0).find("disagrees") != std::string::npos, "type 0 with the glow flag is refused");
        Check(edited(2, 0, glow).find("disagrees") != std::string::npos, "type 2 without the glow flag is refused");
        Check(edited(0, env, 0).find("disagrees") != std::string::npos, "the crash shape is refused (type 0, environment map flag)");
        Check(!edited(2, 1u << 17, 0).empty(), "an eye flag is refused");
        auto bytes = good.bytes;
        const NifFile f = NifFile::Parse(bytes);
        const auto at = static_cast<std::size_t>(f.Block(good.shader.textureSet).data() - f.data.data());
        std::uint32_t n = 11;
        std::memcpy(bytes.data() + at, &n, 4);
        const std::string tooMany = [&] {
            try {
                return StrictCheckOcNif(NifFile::Parse(bytes));
            } catch (const std::exception& e) {
                return std::string(e.what());
            }
        }();
        Check(!tooMany.empty(), "a texture set of more than 10 names is refused");
    }
}

void BakeRoundTrip(const fs::path& dir) {
    const auto src = SyntheticSource();
    {
        const NifFile f = NifFile::Parse(src);
        const auto shapes = WalkScene(f);
        Check(shapes.size() == 2, "synthetic source has two shapes");
        Check(shapes.size() == 2 && shapes[1].path.size() == 2 && shapes[1].world.t.x == 5.0, "scene walk transform");
        Check(!shapes.empty() && shapes[0].shader && shapes[0].shader->grayscaleToPaletteScale == 0.75f,
              "lighting shader palette scale");
    }
    const fs::path ba2 = WriteBa2(dir, "Meshes\\Test\\Box.nif", src);
    ArchiveSet archives;
    std::string err;
    Check(archives.Add(ba2.string(), &err), "open synthetic BA2");
    SourceCache cache(archives);
    MaterialCache materials(archives);

    PlanKey key;
    key.key = 0x12345678;
    for (int i = 0; i < 3; ++i) {
        PlanRef r;
        r.ref = 0x100 + static_cast<std::uint32_t>(i);
        PlanPart p;
        p.model = "meshes/test/box.nif";
        p.xf.t = {100.0 * i, 0.0, 0.0};
        p.xf.s = 1.0 + i;
        if (i == 2) {
            PlanSwap sw;
            sw.to = "materials/test/other.bgsm";
            sw.toRaw = "Test\\Other.BGSM";
            p.swaps["materials/test/box.bgsm"] = sw;
        }
        r.parts.push_back(p);
        key.refs.push_back(r);
    }
    BakeStats stats;
    BakeOptions opt;
    const auto chunks = GroupKey(key, cache, materials, opt, stats);
    Check(chunks.size() == 2, "two chunks (one swapped material)");
    Check(stats.counters["excluded_editor_marker"] == 3, "editor markers excluded");
    if (chunks.size() != 2) {
        return;
    }
    Check(chunks[0].objects.size() == 1 && chunks[0].objects[0].instances.size() == 2, "object with two instances");
    Check(chunks[1].materialName == "Materials\\Test\\Other.BGSM", "swapped material name");
    const CollisionSet noCollision;
    const auto bytes = WriteOcNif(0xDB08, key.key, chunks, noCollision, materials, opt, stats);
    Check(VerifyOcNif(bytes, chunks, noCollision).empty(), "round trip verify");
    Check(CheckOcNif(bytes, stats).empty(), "structural check");
    const NifFile f = NifFile::Parse(bytes);
    Check(f.strings.size() >= 3 && f.strings[0] == "0000DB08_12345678_OC" && f.strings[2] == "PCD", "string table");
    const auto shapes = WalkScene(f);
    Check(shapes.size() == 2 && shapes[0].shape.nverts == 8 && shapes[0].shape.ntris == 4, "chunk totals");
    Check(shapes.size() == 2 && shapes[0].shape.vdesc == 0x0041B00000650407ull, "chunk vertex desc");
    if (!shapes.empty()) {
        // Instances at x = 0 (scale 1) and x = 100 (scale 2): box x 0..102, y 0..2; centre (51, 1, 0).
        const auto& t = shapes[0].shape.av.xf.t;
        Check(std::abs(t.x - 51.0) < 1e-4 && std::abs(t.y - 1.0) < 1e-4, "chunk bound centre");
        if (std::abs(t.x - 51.0) >= 1e-4 || std::abs(t.y - 1.0) >= 1e-4) {
            std::cout << "  centre " << t.x << " " << t.y << " " << t.z << " radius " << shapes[0].shape.radius << "\n";
        }
        Check(std::abs(shapes[0].shape.radius - std::sqrt(51.0 * 51.0 + 1.0)) < 1e-3, "chunk bound radius");
        Check(shapes[0].shape.alpha >= 0 && f.BlockType(shapes[0].shape.alpha) == "NiAlphaProperty", "alpha copied");
        Check(shapes[0].shader && shapes[0].shader->grayscaleToPaletteScale == 0.75f, "shader tail copied");
        const PackedExtra e = ReadPackedExtra(f, shapes[0].shape.av.net.extras[0]);
        Check(!e.shared && e.objects.size() == 1 && e.objects[0].instances[1].paletteScale == 0.75f, "palette scale");
        Check(std::abs(e.objects[0].instances[1].bound[3] - 1.5f) < 1e-6, "instance bound radius scaled");
    }

    // Manifest: every planned ref with its keep3d flag and its (chunk, object, instance) indices, plus source identity.
    key.refs[1].keep3d = true;
    PlanCell cell;
    cell.cell = 0xDB08;
    const Json m = Json::Parse(ManifestJson(cell, key, "0000db08_12345678_oc.nif", chunks, noCollision, cache, materials));
    const auto& refs = m.At("refs").AsArray();
    Check(refs.size() == 3 && refs[1].At("keep3d").AsBool() && refs[1].At("instances").AsArray().size() == 1,
          "manifest refs");
    Check(refs.size() == 3 && refs[2].At("instances").AsArray()[0].AsArray()[0].AsNumber() == 1.0,
          "manifest instance indices");
    const auto& srcs = m.At("sources").AsArray();
    Check(!srcs.empty() && srcs[0].At("path").AsString() == "meshes/test/box.nif" && !srcs[0].At("loose").AsBool() &&
              srcs[0].At("size").AsNumber() == static_cast<double>(src.size()),
          "manifest source identity");

    // Loose files under the Data root win over archives.
    fs::create_directories(dir / "Data" / "Meshes" / "Test");
    {
        std::ofstream lf(dir / "Data" / "Meshes" / "Test" / "Box.nif", std::ios::binary);
        lf << "loose";
    }
    archives.SetLooseRoot(dir / "Data");
    std::vector<std::uint8_t> got;
    SourceIdentity id;
    Check(archives.Read("meshes/test/box.nif", got, nullptr, &id) && got.size() == 5 && id.loose, "loose file wins");
}

// Minimal Havok 2014 packfile: one hknpPhysicsSystemData with one body (motion id, collision filter layer).
std::vector<std::uint8_t> SyntheticPackfile(std::uint32_t layer, bool staticMotion, bool motionArray = false) {
    ByteWriter w;
    w.Put<std::uint32_t>(0x57E0E057);
    w.Put<std::uint32_t>(0x10C0C010);
    w.Put<std::int32_t>(0);
    w.Put<std::int32_t>(11);
    for (const std::uint8_t b : std::initializer_list<std::uint8_t>{8, 1, 0, 1}) {
        w.Put(b);
    }
    for (std::int32_t v : {3, 2, 0, 0, 5}) {  // sections, contents section / offset, class name section / offset
        w.Put(v);
    }
    const char ver[16] = "hk_2014.1.0-r1";
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>(ver), 16));
    w.Put<std::int32_t>(0);
    w.Put<std::int16_t>(-1);
    w.Put<std::int16_t>(0);
    const std::size_t headers = w.Size();
    for (int i = 0; i < 3 * 64; ++i) {
        w.Put<std::uint8_t>(0);
    }
    // __classnames__
    const std::size_t clsStart = w.Size();
    w.Put<std::uint32_t>(0x12345678);
    w.Put<std::uint8_t>(9);
    const std::string cls = "hknpPhysicsSystemData";
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>(cls.c_str()), cls.size() + 1));
    const std::uint32_t clsLen = static_cast<std::uint32_t>(w.Size() - clsStart);
    // __types__ (empty), __data__
    const std::size_t dataStart = w.Size();
    const std::int32_t bodyOff = motionArray ? 0xD0 : 0x60;  // optional hknpMotionCinfo (0x70 bytes) at 0x60
    const std::uint32_t dataSize = static_cast<std::uint32_t>(bodyOff) + 0x60;
    for (std::uint32_t i = 0; i < dataSize; ++i) {
        w.Put<std::uint8_t>(0);
    }
    w.PatchAt(dataStart + 0x3C, 0x80000000u);                                         // motion cinfo capacity flag
    if (motionArray) {
        w.PatchAt(dataStart + 0x38, std::int32_t{1});                                 // motion cinfo count
        w.PatchAt(dataStart + 0x3C, 0x80000001u);
    }
    w.PatchAt(dataStart + 0x48, std::int32_t{1});                                    // body count
    w.PatchAt(dataStart + bodyOff + 12, staticMotion ? 0x7FFFFFFFu : 0u);             // motion id
    w.PatchAt(dataStart + bodyOff + 20, layer);                                       // collision filter info
    if (motionArray) {
        w.Put<std::int32_t>(0x30);  // local fixup: motion cinfo array pointer -> 0x60
        w.Put<std::int32_t>(0x60);
    }
    w.Put<std::int32_t>(0x40);  // local fixup: body array pointer
    w.Put<std::int32_t>(bodyOff);
    while ((w.Size() - dataStart) % 16) {
        w.Put<std::uint8_t>(0xFF);
    }
    const std::uint32_t globalOff = static_cast<std::uint32_t>(w.Size() - dataStart);
    w.Put<std::int32_t>(0);  // virtual fixup: object 0 is an hknpPhysicsSystemData
    w.Put<std::int32_t>(0);
    w.Put<std::int32_t>(5);
    while ((w.Size() - dataStart) % 16) {
        w.Put<std::uint8_t>(0xFF);
    }
    const std::uint32_t endOff = static_cast<std::uint32_t>(w.Size() - dataStart);
    auto header = [&](int i, const char* tag, std::size_t start, std::uint32_t local, std::uint32_t global,
                      std::uint32_t virt, std::uint32_t exports, std::uint32_t end) {
        const std::size_t h = headers + 64 * static_cast<std::size_t>(i);
        for (std::size_t k = 0; tag[k]; ++k) {
            w.PatchAt(h + k, static_cast<std::uint8_t>(tag[k]));
        }
        const std::uint32_t fields[7] = {static_cast<std::uint32_t>(start), local, global, virt, exports, exports, end};
        for (std::size_t k = 0; k < 7; ++k) {
            w.PatchAt(h + 20 + 4 * k, fields[k]);
        }
    };
    header(0, "__classnames__", clsStart, clsLen, clsLen, clsLen, clsLen, clsLen);
    header(1, "__types__", dataStart, 0, 0, 0, 0, 0);
    header(2, "__data__", dataStart, dataSize, globalOff, globalOff, endOff, endOff);
    return std::move(w.Bytes());
}

// A source with odd content that must never leak into an _OC.nif: root string extra data and collision (layer 31),
// a normal shape whose shader has a controller, a shape under an NiBillboardNode, a shape under an animated node
// (NiTransformController), a skinned shape and a particle system. `physicsBlob`: another blob for the root's physics system.
std::vector<std::uint8_t> OddSource(const std::vector<std::uint8_t>* physicsBlob = nullptr) {
    NifBuilder nb;
    const auto root = nb.AddBlock("BSFadeNode");
    const auto strExtra = nb.AddBlock("NiStringExtraData");
    const auto coll = nb.AddBlock("bhkNPCollisionObject");
    const auto phys = nb.AddBlock("bhkPhysicsSystem");
    const auto shapeA = nb.AddBlock("BSTriShape");
    const auto shader = nb.AddBlock("BSLightingShaderProperty");
    const auto shaderCtl = nb.AddBlock("BSLightingShaderPropertyFloatController");
    const auto bbNode = nb.AddBlock("NiBillboardNode");
    const auto shapeB = nb.AddBlock("BSTriShape");
    const auto animNode = nb.AddBlock("NiNode");
    const auto animCtl = nb.AddBlock("NiTransformController");
    const auto shapeC = nb.AddBlock("BSTriShape");
    const auto shapeD = nb.AddBlock("BSTriShape");
    const auto skin = nb.AddBlock("BSSkin::Instance");
    const auto particles = nb.AddBlock("NiParticleSystem");
    const auto empty = nb.String("");
    auto av = [&](ByteWriter& w, std::int32_t name, std::vector<std::int32_t> extras, std::int32_t ctl,
                  std::int32_t collision) {
        w.Put(name);
        w.Put(static_cast<std::uint32_t>(extras.size()));
        for (auto e : extras) {
            w.Put(e);
        }
        w.Put(ctl);
        w.Put<std::uint32_t>(0xE);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put(collision);
    };
    auto node = [&](std::int32_t blk, const char* name, std::vector<std::int32_t> extras, std::int32_t ctl,
                    std::int32_t collision, std::vector<std::int32_t> kids, bool billboard) {
        ByteWriter w;
        av(w, nb.String(name), extras, ctl, collision);
        w.Put(static_cast<std::uint32_t>(kids.size()));
        for (auto k : kids) {
            w.Put(k);
        }
        if (billboard) {
            w.Put<std::uint16_t>(0);  // billboard mode
        }
        nb.SetBlock(blk, std::move(w.Bytes()));
    };
    auto tri = [&](std::int32_t blk, const char* name, std::int32_t skinRef) {
        ByteWriter w;
        av(w, nb.String(name), {}, -1, -1);
        for (float f : {0.5f, 0.5f, 0.0f, 0.75f}) {
            w.Put(f);
        }
        w.Put(skinRef);
        w.Put(shader);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint64_t>(0x0001B00000430205ull);
        w.Put<std::uint32_t>(1);
        w.Put<std::uint16_t>(3);
        w.Put<std::uint32_t>(3 * 20 + 6);
        for (int v = 0; v < 3; ++v) {
            const std::uint16_t pos[3] = {static_cast<std::uint16_t>(v == 1 ? 0x3C00 : 0),
                                          static_cast<std::uint16_t>(v == 2 ? 0x3C00 : 0), 0};
            for (auto p : pos) {
                w.Put(p);
            }
            w.Put<std::uint16_t>(0);
            for (int k = 0; k < 12; ++k) {
                w.Put<std::uint8_t>(0);
            }
        }
        for (const std::uint16_t i : std::initializer_list<std::uint16_t>{0, 1, 2}) {
            w.Put(i);
        }
        nb.SetBlock(blk, std::move(w.Bytes()));
    };
    node(root, "odd.nif", {strExtra}, -1, coll, {shapeA, bbNode, animNode, shapeD, particles}, false);
    {
        ByteWriter w;
        w.Put(nb.String("Prn"));
        w.Put(nb.String("SomeNode"));
        nb.SetBlock(strExtra, std::move(w.Bytes()));
    }
    {
        ByteWriter w;
        w.Put(root);
        w.Put<std::uint16_t>(0x80);
        w.Put(phys);
        w.Put<std::uint32_t>(0);
        nb.SetBlock(coll, std::move(w.Bytes()));
    }
    {
        const auto pk = physicsBlob ? *physicsBlob : SyntheticPackfile(31, true);
        ByteWriter w;
        w.Put(static_cast<std::uint32_t>(pk.size()));
        w.PutBytes(pk);
        nb.SetBlock(phys, std::move(w.Bytes()));
    }
    tri(shapeA, "Plain:0", -1);
    {
        ByteWriter w;
        w.Put<std::uint32_t>(0);
        w.Put(nb.String("Materials\\Test\\Odd.BGSM"));
        w.Put<std::uint32_t>(0);
        w.Put(shaderCtl);  // animated shader: the controller must not be copied
        w.Put<std::uint32_t>(0x80400201);
        w.Put<std::uint32_t>(0x00000081);
        for (float f : {0.0f, 0.0f, 1.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put<std::int32_t>(-1);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put(empty);
        w.Put<std::uint32_t>(3);
        for (float f : {1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.3f, 0.0f, 3.402823466e38f, 0.0f, 0.5f, 5.0f, 0.8f, 0.7f,
                        0.3f, 1.0f, 1.2f, 0.1f}) {
            w.Put(f);
        }
        nb.SetBlock(shader, std::move(w.Bytes()));
    }
    for (auto dummy : {shaderCtl, animCtl, skin, particles}) {
        ByteWriter w;
        for (int i = 0; i < 16; ++i) {
            w.Put<std::uint8_t>(0xAB);
        }
        nb.SetBlock(dummy, std::move(w.Bytes()));
    }
    node(bbNode, "Billboard", {}, -1, -1, {shapeB}, true);
    tri(shapeB, "Billboarded:0", -1);
    node(animNode, "Spinner", {}, animCtl, -1, {shapeC}, false);
    tri(shapeC, "Spinning:0", -1);
    tri(shapeD, "Skinned:0", skin);
    return nb.Serialize(root);
}

void OddAndCollision(const fs::path& dir) {
    fs::create_directories(dir);
    const auto src = OddSource();
    const fs::path ba2 = WriteBa2(dir, "Meshes\\Test\\Odd.nif", src);
    ArchiveSet archives;
    std::string err;
    Check(archives.Add(ba2.string(), &err), "open odd BA2");
    SourceCache cache(archives);
    MaterialCache materials(archives);
    const SourceMesh& mesh = cache.Get("meshes/test/odd.nif");
    Check(mesh.status == "ok" && mesh.collision.size() == 1 && mesh.collisionSummary[0] &&
              mesh.collisionSummary[0]->bodies.size() == 1 && mesh.collisionSummary[0]->bodies[0].Layer() == 31,
          "source collision and Havok body layer read");

    PlanKey key;
    key.key = 0x0BADF00D;
    PlanRef r;
    r.ref = 0x500;
    r.type = "STAT";
    r.edid = "OddThing";
    PlanPart p;
    p.model = "meshes/test/odd.nif";
    p.edid = "OddThing";
    p.xf.t = {10.0, 20.0, 30.0};
    p.xf.s = 2.0;
    r.parts.push_back(p);
    key.refs.push_back(r);

    for (const bool excludeOdd : {true, false}) {
        BakeStats stats;
        BakeOptions opt;
        opt.excludeOdd = excludeOdd;
        const auto chunks = GroupKey(key, cache, materials, opt, stats);
        const auto collision = CollectCollision(key, cache, opt, stats);
        Check(stats.counters["excluded_skinned"] == 1, "skinned shape excluded");
        if (excludeOdd) {
            Check(chunks.size() == 1 && chunks[0].objects.size() == 1, "billboard and animated shapes left out");
        } else {
            Check(chunks.size() == 1 && chunks[0].objects.size() == 3, "billboard and animated shapes kept on request");
        }
        Check(collision.entries.size() == 1 && collision.entries[0].name == "CLONE OddThing" &&
                  collision.entries[0].flags == 0x88 && std::abs(collision.entries[0].xf.s - 2.0) < 1e-12,
              "collision entry (layer 31 STAT kept, CLONE name, flags 0x88)");
        const auto bytes = WriteOcNif(0x1234, key.key, chunks, collision, materials, opt, stats);
        const std::string verify = VerifyOcNif(bytes, chunks, collision);
        Check(verify.empty(), "odd source round trip verify (strict whitelist)");
        if (!verify.empty()) {
            std::cout << "  " << verify << "\n";
        }
        const NifFile f = NifFile::Parse(bytes);
        bool onlyWhitelisted = true;
        for (std::size_t i = 0; i < f.BlockCount(); ++i) {
            bool ok = false;
            for (const char* const* wl = kOcBlockWhitelist; *wl; ++wl) {
                ok = ok || f.BlockType(static_cast<std::int32_t>(i)) == *wl;
            }
            onlyWhitelisted = onlyWhitelisted && ok;
        }
        Check(onlyWhitelisted, "no odd block type leaks into the output");
        Check(f.BlockType(1) == "BSXFlags" && f.strings.size() > 1 && f.strings[1] == "BSX", "BSXFlags after the root");
    }
    // Scaled cache: the part scale is 2, so the engine-scaled copy keyed by (source CRC, physics block, scale bits) is
    // used when present; without one the unscaled source is copied and counted.
    {
        Check(ScaledCollisionKey(0x0011AABB, 5, 0.54f) == "0011AABB_5_3F0A3D71", "scaled collision key format");
        const SourceMesh& m = cache.Get("meshes/test/odd.nif");
        const auto keyName = ScaledCollisionKey(m.identity.crc32, m.collision[0].physics, 2.0f);
        const fs::path cacheDir = dir / "scaled";
        fs::create_directories(cacheDir);
        const auto engineCopy = SyntheticPackfile(9, true);  // stands in for the engine output
        {
            std::ofstream f(cacheDir / (keyName + ".bin"), std::ios::binary);
            f.write(reinterpret_cast<const char*>(engineCopy.data()), static_cast<std::streamsize>(engineCopy.size()));
        }
        BakeStats stats;
        BakeOptions opt;
        opt.scaledCache = cacheDir.string();
        const auto hit = CollectCollision(key, cache, opt, stats);
        Check(hit.physics.size() == 1 && hit.physics[0] == engineCopy && stats.counters["collision_scaled_from_cache"] == 1,
              "scaled collision taken from the cache");
        BakeStats stats2;
        BakeOptions opt2;
        const auto miss = CollectCollision(key, cache, opt2, stats2);
        Check(miss.physics.size() == 1 && miss.physics[0] != engineCopy &&
                  stats2.counters["collision_scaled_cache_missing_unscaled_copy"] == 1,
              "missing scaled entry falls back to the unscaled copy");
    }
    // A SCOL part of a scaled ref: part scale first, then the ref scale, under its own key; the single clone key stays unused.
    {
        Check(ScaledCollisionKey(0x0011AABB, 5, 0.5f, 2.0f) == "0011AABB_5_3F000000-40000000", "chained scaled collision key format");
        const SourceMesh& m = cache.Get("meshes/test/odd.nif");
        const fs::path cacheDir = dir / "scaled-chain";
        fs::create_directories(cacheDir);
        const auto chainCopy = SyntheticPackfile(7, true);
        {
            std::ofstream f(cacheDir / (ScaledCollisionKey(m.identity.crc32, m.collision[0].physics, 0.5f, 2.0f) + ".bin"), std::ios::binary);
            f.write(reinterpret_cast<const char*>(chainCopy.data()), static_cast<std::streamsize>(chainCopy.size()));
        }
        PlanKey chained = key;
        chained.refs[0].type = "SCOL";
        chained.refs[0].refScale = 2.0;
        chained.refs[0].parts[0].xf.s = 1.0;  // part 0.5 x ref 2: still two clones
        BakeStats stats;
        BakeOptions opt;
        opt.scaledCache = cacheDir.string();
        std::vector<ScaledUse> uses;
        opt.scaledUses = &uses;
        const auto hit = CollectCollision(chained, cache, opt, stats);
        Check(hit.physics.size() == 1 && hit.physics[0] == chainCopy && stats.counters["collision_scaled_from_cache"] == 1 &&
                  uses.size() == 1 && uses[0].scale == 0.5f && uses[0].thenScale == 2.0f,
              "SCOL part of a scaled ref uses the chained entry");
        PlanKey one = key;
        one.refs[0].type = "SCOL";
        one.refs[0].refScale = 1.0;
        one.refs[0].parts[0].xf.s = 0.5;
        BakeStats stats1;
        std::vector<ScaledUse> uses1;
        opt.scaledUses = &uses1;
        const auto missOne = CollectCollision(one, cache, opt, stats1);
        Check(stats1.counters["collision_scaled_cache_missing_unscaled_copy"] == 1 && uses1.size() == 1 && uses1[0].thenScale == 1.0f &&
                  uses1[0].key == ScaledCollisionKey(m.identity.crc32, m.collision[0].physics, 0.5f),
              "SCOL part of an unscaled ref keeps the single clone key");
    }
    // Layer 1 only: merged into the cell physics, no HavokRoot.
    {
        BakeStats stats;
        BakeOptions opt;
        PlanKey k2 = key;
        k2.refs[0].type = "STAT";
        SourceMesh& m = const_cast<SourceMesh&>(cache.Get("meshes/test/odd.nif"));
        const auto saved = m.collisionSummary[0]->bodies[0].filterInfo;
        m.collisionSummary[0]->bodies[0].filterInfo = 1;
        Check(CollectCollision(k2, cache, opt, stats).Empty(), "layer-1 STAT collision goes to the cell physics");
        m.collisionSummary[0]->bodies[0].filterInfo = saved;
    }
    // Motion stripping: a body with a motion becomes static and the motion cinfo data goes, as the CK does; the result
    // is the static packfile byte for byte.
    {
        const auto withMotion = SyntheticPackfile(4, false, true);
        const auto stripped = HavokStripMotion(withMotion, nullptr);
        const auto plain = SyntheticPackfile(4, true, false);
        Check(stripped && *stripped == plain, "motion stripping gives the static packfile");
        const auto sum = stripped ? ReadHavokSummary(*stripped, nullptr) : std::nullopt;
        Check(sum && sum->bodies.size() == 1 && sum->AllStatic() && sum->bodies[0].Layer() == 4, "stripped body static");
        const auto same = HavokStripMotion(plain, nullptr);
        Check(same && *same == plain, "static packfile unchanged by stripping");
    }
    // The strict check rejects stray, unreachable and non-whitelisted blocks.
    {
        NifBuilder nb;
        const auto rootB = nb.AddBlock("NiNode");
        const auto stray = nb.AddBlock("NiNode");
        ByteWriter w;
        w.Put(nb.String("R"));
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint32_t>(0xE);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put<std::int32_t>(-1);
        w.Put<std::uint32_t>(0);
        auto bytes = w.Bytes();
        nb.SetBlock(rootB, bytes);
        nb.SetBlock(stray, bytes);
        Check(!StrictCheckOcNif(NifFile::Parse(nb.Serialize(rootB))).empty(), "strict check rejects an unreachable block");
        NifBuilder nb2;
        const auto r2 = nb2.AddBlock("NiNode");
        const auto bad = nb2.AddBlock("NiStringExtraData");
        ByteWriter w2;
        w2.Put(nb2.String("R"));
        w2.Put<std::uint32_t>(1);
        w2.Put(bad);
        w2.Put<std::int32_t>(-1);
        w2.Put<std::uint32_t>(0xE);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}) {
            w2.Put(f);
        }
        w2.Put<std::int32_t>(-1);
        w2.Put<std::uint32_t>(0);
        nb2.SetBlock(r2, std::move(w2.Bytes()));
        ByteWriter w3;
        w3.Put(nb2.String("x"));
        w3.Put(nb2.String("y"));
        nb2.SetBlock(bad, std::move(w3.Bytes()));
        Check(!StrictCheckOcNif(NifFile::Parse(nb2.Serialize(r2))).empty(), "strict check rejects a non-whitelisted block");
    }
}

// The CK's fit (BSMeshCombiner::AddTriShape): newest compatible chunk with room first, room = verts < 65,535, compatibility
// ignores flags bit 41 but not the vertex desc, and leaf state and parameters must agree.
void CkFitRule() {
    ChunkSpec a;
    a.kind = 'L';
    a.material = "materials/test/a.bgsm";
    a.materialKey = "H00000001";
    a.vdesc = 0x0001B00000430205ull;
    a.flags1 = 0x80400201;
    a.flags2 = 0x81;
    ChunkSpec b = a;
    b.materialKey = "H00000002";
    auto chunk = [](const ChunkSpec& s, std::uint32_t verts) {
        Chunk c;
        c.spec = s;
        c.nverts = verts;
        return c;
    };
    std::vector<Chunk> chunks{chunk(a, 100), chunk(a, 60000), chunk(b, 10)};
    const std::optional<std::array<float, 2>> none;
    Check(CkFitChunk(chunks, a, none, 1000) == 1, "ck fit: the newest compatible chunk with room");
    Check(CkFitChunk(chunks, a, none, 5534) == 1 && CkFitChunk(chunks, a, none, 5535) == 0,
          "ck fit: room is verts < 65,535, a full newest chunk passes to an older one");
    Check(CkFitChunk(chunks, a, none, 65435) == 3, "ck fit: no chunk with room starts a new one at the end");
    Check(CkFitChunk(chunks, b, none, 10) == 2, "ck fit: material content splits");
    ChunkSpec bit41 = a;
    bit41.flags2 |= 1u << 9;
    Check(CkFitChunk(chunks, bit41, none, 10) == 1 && CkCompatible(a, bit41), "ck fit: shader flags bit 41 does not split");
    ChunkSpec otherDesc = a;
    otherDesc.vdesc = 0x0001B00000430206ull;
    Check(CkFitChunk(chunks, otherDesc, none, 10) == 3, "ck fit: another vertex desc splits");
    ChunkSpec other = a;
    other.flags1 |= 1u << 4;
    Check(!CkCompatible(a, other), "ck fit: any other shader flag splits");
    Chunk leafy = chunk(a, 10);
    leafy.ckLeaf = leafy.leafSet = true;
    leafy.leaf = {1.0f, 2.0f};
    chunks.push_back(leafy);
    Check(CkFitChunk(chunks, a, std::array<float, 2>{1.00005f, 2.0f}, 10) == 3, "ck fit: leaf parameters within 1e-4 share");
    Check(CkFitChunk(chunks, a, std::array<float, 2>{1.1f, 2.0f}, 10) == 4, "ck fit: other leaf parameters split");
    Check(CkFitChunk(chunks, a, none, 10) == 1, "ck fit: a shape outside a leaf node skips the leaf chunk");
    Check(CkFitChunk(chunks, a, none, 65000, false) == 1, "ck fit: LOD 1/2 adds take no room test");
    // Without a material key the whole render-state spec decides, with the CK's fit.
    ChunkSpec r = a;
    r.materialKey.clear();
    std::vector<Chunk> plain{chunk(r, 100), chunk(r, 65000)};
    Check(CkFitChunk(plain, r, none, 1000) == 0, "ck fit on render-state specs");
}

// The CK's shape stream: refs by ck_rank, BSLeafAnimNode subtrees after every other shape, material content (not the path)
// deciding compatibility, objects by source geometry in first-appearance order.
void CkOrder(const fs::path& dir) {
    fs::create_directories(dir);
    BgsmSpec plainSpec;
    BgsmSpec otherContent;
    otherContent.envScale = 0.75f;  // content only: no flag follows it
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    files.emplace_back("Materials\\Template\\defaultTemplate_wet.bgsm", SyntheticBgsm(plainSpec));
    files.emplace_back("Materials\\Test\\A.bgsm", SyntheticBgsm(plainSpec));
    files.emplace_back("Materials\\Test\\C.bgsm", SyntheticBgsm(plainSpec));  // the same bytes as A
    files.emplace_back("Materials\\Test\\B.bgsm", SyntheticBgsm(otherContent));
    files.emplace_back("Meshes\\Test\\A.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\A.BGSM"));
    files.emplace_back("Meshes\\Test\\B.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\B.BGSM"));
    files.emplace_back("Meshes\\Test\\C.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\C.BGSM"));
    files.emplace_back("Meshes\\Test\\Leaf.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\A.BGSM", 0, "BSLeafAnimNode"));
    BgsmSpec otherPalette;
    otherPalette.palette = 0.35f;
    BgsmSpec otherSmooth;
    otherSmooth.smooth = 1.5f;
    files.emplace_back("Materials\\Test\\P.bgsm", SyntheticBgsm(otherPalette));
    files.emplace_back("Materials\\Test\\S.bgsm", SyntheticBgsm(otherSmooth));
    files.emplace_back("Meshes\\Test\\P.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\P.BGSM"));
    files.emplace_back("Meshes\\Test\\S.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\S.BGSM"));
    const fs::path ba2 = WriteBa2Files(dir, files);
    {
        ArchiveSet archives;
        std::string err;
        Check(archives.Add(ba2.string(), &err), "open the ck order BA2");
        SourceCache sources(archives);
        MaterialCache materials(archives);
        const SourceMesh& leafSrc = sources.Get("meshes/test/leaf.nif");
        Check(leafSrc.status == "ok" && !leafSrc.shapes.empty() &&
                  std::all_of(leafSrc.shapes.begin(), leafSrc.shapes.end(), [](const SceneShape& s) { return s.leafNode == 0; }),
              "shapes under a BSLeafAnimNode root carry it as their leaf node");
        // Plan order b, a, leaf, c; CK ranks: leaf 0, a 1, b 2, c 3.
        PlanKey key;
        key.key = 0x77;
        auto ref = [&](std::uint32_t id, const char* model, std::int64_t rank, double x) {
            PlanRef r;
            r.ref = id;
            r.type = "STAT";
            r.ckRank = rank;
            PlanPart p;
            p.model = model;
            p.xf.t = {x, 0.0, 0.0};
            p.leaf = std::array<float, 2>{0.5f, 3.0f};
            r.parts.push_back(p);
            return r;
        };
        key.refs.push_back(ref(0xB0, "meshes/test/b.nif", 2, 1.0));
        key.refs.push_back(ref(0xA0, "meshes/test/a.nif", 1, 2.0));
        key.refs.push_back(ref(0x1F, "meshes/test/leaf.nif", 0, 3.0));
        key.refs.push_back(ref(0xC0, "meshes/test/c.nif", 3, 4.0));
        {
            BakeStats stats;
            const auto chunks = GroupKey(key, sources, materials, BakeOptions{}, stats);
            Check(chunks.size() == 3 && chunks[0].spec.material == "materials/test/b.bgsm" &&
                      chunks[1].spec.material == "materials/test/a.bgsm" && chunks[1].objects.size() == 2 &&
                      chunks[2].spec.material == "materials/test/c.bgsm",
                  "default: plan order, chunks by material path, the leaf mesh joins the A chunk");
        }
        BakeOptions ck;
        ck.ckRefOrder = ck.ckLeafDefer = ck.ckFit = ck.ckCompat = ck.ckObjects = true;
        BakeStats stats;
        const auto chunks = GroupKey(key, sources, materials, ck, stats);
        const bool ok = chunks.size() == 3 && chunks[0].spec.material == "materials/test/a.bgsm" && chunks[0].objects.size() == 2 &&
                        chunks[0].objects[0].model == "meshes/test/a.nif" && chunks[0].objects[1].model == "meshes/test/c.nif" &&
                        chunks[1].spec.material == "materials/test/b.bgsm" && chunks[2].ckLeaf && chunks[2].leaf[0] == 0.5f &&
                        chunks[2].leaf[1] == 3.0f && chunks[2].objects.size() == 1 &&
                        chunks[2].objects[0].model == "meshes/test/leaf.nif" && !chunks[0].ckLeaf;
        Check(ok, "ck order: refs by rank, C joins A by content, the leaf subtree last in its own chunk");
        if (!ok) {
            for (const Chunk& c : chunks) {
                std::cout << "  chunk " << c.spec.material << " objects " << c.objects.size() << " leaf " << c.ckLeaf << "\n";
            }
        }
        Check(stats.counters["ck_leaf_shapes_deferred"] == 2, "both shapes of the leaf mesh were deferred (one is a marker)");
        // Material fields outside the CK's hash: a palette scale or smoothness difference splits only while the field is compared.
        {
            PlanKey fields;
            fields.key = 0x78;
            fields.refs.push_back(ref(0xD0, "meshes/test/a.nif", 0, 1.0));
            fields.refs.push_back(ref(0xD1, "meshes/test/p.nif", 1, 2.0));
            fields.refs.push_back(ref(0xD2, "meshes/test/s.nif", 2, 3.0));
            BakeOptions strict = ck;
            strict.ckMatIgnore = 0;
            BakeOptions loose = ck;
            loose.ckMatIgnore = kCkIgnorePalette | kCkIgnoreSmooth;
            BakeStats st;
            const auto split = GroupKey(fields, sources, materials, strict, st);
            const auto joined = GroupKey(fields, sources, materials, loose, st);
            Check(split.size() == 3, "ck material key: palette scale and smoothness split while compared");
            Check(joined.size() == 1 && joined[0].objects.size() == 3 && joined[0].objects[1].material == "materials/test/p.bgsm" &&
                      joined[0].spec.material == "materials/test/a.bgsm",
                  "ck material key: ignored fields combine, the chunk keeps the first material");
            Check(joined.size() == 1 && joined[0].objects.size() == 3 && joined[0].objects[1].instances[0].paletteScale == 0.35f &&
                      joined[0].objects[0].instances[0].paletteScale == 1.0f,
                  "ck material key: each instance keeps its own palette scale");
            // Vanilla order: the order read back from a written file, objects reversed. The chunk keeps the shader the file names (its
            // first walked shape's), whatever object comes first; when the file names another shape's, the chunk takes that one.
            const CollisionSet noColl;
            const auto written = WriteOcNif(0xDB08, fields.key, joined, noColl, materials, loose, st);
            auto order = ReadChunkOrder(written);
            Check(order.size() == 1 && order[0].objects.size() == 3 && order[0].objects[2].size() == 1 &&
                      std::abs(order[0].objects[2][0].t[0] - 3.0f) < 1e-4f && NormalizeMaterial(order[0].shader) == "materials/test/a.bgsm",
                  "vanilla order: a written file reads back chunk by chunk, object by object, with its shader name");
            if (order.size() == 1 && joined.size() == 1) {
                std::reverse(order[0].objects.begin(), order[0].objects.end());
                auto re = joined;
                BakeStats so;
                ApplyChunkOrder(re, order, so);
                Check(re[0].objects.size() == 3 && re[0].objects[0].model == "meshes/test/s.nif" &&
                          re[0].objects[2].model == "meshes/test/a.nif" && re[0].spec.material == joined[0].spec.material &&
                          re[0].materialName == joined[0].materialName && so.counters["vanilla_order_instances_found"] == 3,
                      "vanilla order: objects follow the file, the chunk keeps the shader the file names");
                Check(VerifyOcNif(WriteOcNif(0xDB08, fields.key, re, noColl, materials, loose, so), re, noColl).empty(),
                      "vanilla order: the reordered key writes and reads back");
                order[0].shader = "Materials\\Test\\P.bgsm";
                auto named = joined;
                ApplyChunkOrder(named, order, so);
                Check(named[0].spec.material == "materials/test/p.bgsm" && named[0].firstShape == joined[0].objects[1].shape &&
                          so.counters["vanilla_order_shader_from_file"] == 1,
                      "vanilla order: the file's shader name picks the chunk's shader among its shapes");
            }
        }
        // The written file keeps the leaf parameters on the leaf chunk.
        const CollisionSet none;
        const auto bytes = WriteOcNif(0xDB08, key.key, chunks, none, materials, ck, stats);
        Check(VerifyOcNif(bytes, chunks, none).empty(), "ck order bake reads back");
        // Vanilla order across chunks: the file's chunk list reversed reverses the chunks.
        auto order = ReadChunkOrder(bytes);
        Check(order.size() == chunks.size(), "vanilla order: one entry per written chunk");
        std::reverse(order.begin(), order.end());
        auto re = chunks;
        BakeStats so;
        ApplyChunkOrder(re, order, so);
        Check(re.size() == 3 && re[0].ckLeaf && re[2].spec.material == "materials/test/a.bgsm" && re[2].firstShape == chunks[0].firstShape &&
                  so.counters["vanilla_order_chunks_moved"] == 2 && so.counters["vanilla_order_instances_not_found"] == 0,
              "vanilla order: chunks follow the file's chunk order");
    }
}

// A source for the hidden and shader rules: BSFadeNode -> [BSTriShape "Plain:0", NiNode "Branch" -> BSTriShape "Branch:0"]. The
// branch node, the branch shape and the root take the given NiAVObject flags (bit 0: app-culled); the branch shape can be left
// without a shader.
std::vector<std::uint8_t> FlaggedSource(std::uint32_t branchFlags, std::uint32_t shapeFlags, bool branchShader = true,
                                        std::uint32_t rootFlags = 0xE) {
    NifBuilder nb;
    const auto root = nb.AddBlock("BSFadeNode");
    const auto plain = nb.AddBlock("BSTriShape");
    const auto shader = nb.AddBlock("BSLightingShaderProperty");
    const auto branch = nb.AddBlock("NiNode");
    const auto branchShape = nb.AddBlock("BSTriShape");
    const auto empty = nb.String("");
    auto av = [&](ByteWriter& w, const char* name, std::uint32_t flags) {
        w.Put(nb.String(name));
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put(flags);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put<std::int32_t>(-1);
    };
    auto node = [&](std::int32_t blk, const char* name, std::uint32_t flags, std::vector<std::int32_t> kids) {
        ByteWriter w;
        av(w, name, flags);
        w.Put(static_cast<std::uint32_t>(kids.size()));
        for (auto k : kids) {
            w.Put(k);
        }
        nb.SetBlock(blk, std::move(w.Bytes()));
    };
    auto tri = [&](std::int32_t blk, const char* name, std::uint32_t flags, std::int32_t shaderRef) {
        ByteWriter w;
        av(w, name, flags);
        for (float f : {0.5f, 0.5f, 0.0f, 0.75f}) {
            w.Put(f);
        }
        w.Put<std::int32_t>(-1);
        w.Put(shaderRef);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint64_t>(0x0001B00000430205ull);
        w.Put<std::uint32_t>(1);
        w.Put<std::uint16_t>(3);
        w.Put<std::uint32_t>(3 * 20 + 6);
        for (int v = 0; v < 3; ++v) {
            const std::uint16_t pos[3] = {static_cast<std::uint16_t>(v == 1 ? 0x3C00 : 0),
                                          static_cast<std::uint16_t>(v == 2 ? 0x3C00 : 0), 0};
            for (auto p : pos) {
                w.Put(p);
            }
            w.Put<std::uint16_t>(0);
            for (int k = 0; k < 12; ++k) {
                w.Put<std::uint8_t>(0);
            }
        }
        for (const std::uint16_t i : std::initializer_list<std::uint16_t>{0, 1, 2}) {
            w.Put(i);
        }
        nb.SetBlock(blk, std::move(w.Bytes()));
    };
    node(root, "flagged.nif", rootFlags, {plain, branch});
    tri(plain, "Plain:0", 0xE, shader);
    {
        ByteWriter w;
        w.Put<std::uint32_t>(0);
        w.Put(nb.String("Materials\\Test\\Flagged.BGSM"));
        w.Put<std::uint32_t>(0);
        w.Put<std::int32_t>(-1);
        w.Put<std::uint32_t>(0x80400201);
        w.Put<std::uint32_t>(0x00000081);
        for (float f : {0.0f, 0.0f, 1.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put<std::int32_t>(-1);
        for (float f : {0.0f, 0.0f, 0.0f, 1.0f}) {
            w.Put(f);
        }
        w.Put(empty);
        w.Put<std::uint32_t>(3);
        for (float f : {1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.3f, 0.0f, 3.402823466e38f, 0.0f, 0.5f, 5.0f, 0.8f, 0.7f,
                        0.3f, 1.0f, 1.2f, 0.1f}) {
            w.Put(f);
        }
        nb.SetBlock(shader, std::move(w.Bytes()));
    }
    node(branch, "Branch", branchFlags, {branchShape});
    tri(branchShape, "Branch:0", shapeFlags, branchShader ? shader : -1);
    return nb.Serialize(root);
}

// Audit G3, G1, G5: app-culled shapes are left out by default (the shape's own flag or a node's above it, below the model root;
// the root's own flag is the engine's to switch and leaves nothing out); a drawn shape without a shader and a kept collision blob
// the reader cannot parse refuse the key before a file is made; a material that exists and does not parse is unreadable, not "no
// material"; verification holds far from the origin.
void HiddenAndRefusals(const fs::path& dir) {
    fs::create_directories(dir);
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    files.emplace_back("Meshes\\Test\\Visible.nif", FlaggedSource(0xE, 0xE));
    files.emplace_back("Meshes\\Test\\HiddenShape.nif", FlaggedSource(0xE, 0xF));
    files.emplace_back("Meshes\\Test\\HiddenNode.nif", FlaggedSource(0xF, 0xE));
    files.emplace_back("Meshes\\Test\\HiddenRoot.nif", FlaggedSource(0xE, 0xE, true, 0xF));
    files.emplace_back("Meshes\\Test\\HiddenRootAndNode.nif", FlaggedSource(0xF, 0xE, true, 0xF));
    files.emplace_back("Meshes\\Test\\NoShader.nif", FlaggedSource(0xE, 0xE, false));
    files.emplace_back("Meshes\\Test\\HiddenNoShader.nif", FlaggedSource(0xF, 0xE, false));
    auto broken = SyntheticBgsm(BgsmSpec{});
    broken.push_back(0);  // one trailing byte: the reader wants a material consumed exactly
    files.emplace_back("Materials\\Test\\Broken.bgsm", broken);
    files.emplace_back("Meshes\\Test\\Broken.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\Broken.BGSM"));
    files.emplace_back("Meshes\\Test\\Odd.nif", OddSource());
    // The audit's blob: a moving body, and a contents section end of 0xFFFFFFFF. Added in 32 bits to the section start it wrapped
    // and passed, and the motion strip then copied from far past the blob.
    auto wrapped = SyntheticPackfile(31, false, true);
    {
        const std::uint32_t end = 0xFFFFFFFFu;
        std::memcpy(wrapped.data() + 64 + 2 * 64 + 44, &end, 4);
    }
    files.emplace_back("Meshes\\Test\\BadCollision.nif", OddSource(&wrapped));
    const fs::path ba2 = WriteBa2Files(dir, files);
    ArchiveSet archives;
    std::string err;
    Check(archives.Add(ba2.string(), &err), "open the hidden and refusal BA2");
    SourceCache sources(archives);
    MaterialCache materials(archives);
    auto keyOf = [](const std::string& model) {
        PlanKey key;
        key.key = 0x4444;
        PlanRef ref;
        ref.ref = 0x700;
        ref.type = "STAT";
        PlanPart part;
        part.model = model;
        ref.parts.push_back(part);
        key.refs.push_back(ref);
        return key;
    };
    auto objects = [&](const std::string& model, const BakeOptions& opt, BakeStats& stats) {
        const auto chunks = GroupKey(keyOf(model), sources, materials, opt, stats);
        std::size_t n = 0;
        for (const Chunk& c : chunks) {
            n += c.objects.size();
        }
        return n;
    };
    const BakeOptions byDefault{};
    BakeOptions keep;
    keep.excludeHidden = false;
    BakeOptions ckOnly = keep;
    ckOnly.ckCulled = true;

    // Hidden shapes.
    {
        const NifFile f = NifFile::Parse(FlaggedSource(0xF, 0xE));
        const auto shapes = WalkScene(f);
        Check(shapes.size() == 2 && !shapes[0].hidden && shapes[1].hidden, "a shape under an app-culled node is hidden");
        // The root's own flag: the engine sets and clears it with the reference, so the file's value hides nothing.
        const NifFile rootFlagged = NifFile::Parse(FlaggedSource(0xE, 0xE, true, 0xF));
        const auto rootShapes = WalkScene(rootFlagged);
        Check(rootShapes.size() == 2 && !rootShapes[0].hidden && !rootShapes[1].hidden, "an app-culled model root hides no shape");
        BakeStats stats;
        Check(objects("meshes/test/visible.nif", byDefault, stats) == 2 && stats.counters["excluded_app_culled"] == 0,
              "visible shapes are baked");
        Check(objects("meshes/test/hiddenshape.nif", byDefault, stats) == 1 && stats.counters["excluded_app_culled"] == 1,
              "default: a shape with the app-culled flag is left out");
        Check(objects("meshes/test/hiddennode.nif", byDefault, stats) == 1 && stats.counters["excluded_app_culled"] == 2,
              "default: so is a shape under an app-culled node");
        Check(objects("meshes/test/hiddenroot.nif", byDefault, stats) == 2 && stats.counters["excluded_app_culled"] == 2,
              "default: an app-culled model root leaves the model in the bake, whole");
        Check(objects("meshes/test/hiddenrootandnode.nif", byDefault, stats) == 1 && stats.counters["excluded_app_culled"] == 3,
              "default: below such a root an app-culled inner node still leaves its shapes out");
        BakeStats kept;
        Check(objects("meshes/test/hiddenshape.nif", keep, kept) == 2 && objects("meshes/test/hiddennode.nif", keep, kept) == 2 &&
                  kept.counters["excluded_app_culled"] == 0,
              "the opt-out bakes them, for comparisons");
        BakeStats ck;
        Check(objects("meshes/test/hiddenshape.nif", ckOnly, ck) == 1 && objects("meshes/test/hiddennode.nif", ckOnly, ck) == 2,
              "ckCulled alone is the CK's test: the shape's own flag");
    }
    // A drawn shape without a lighting or effect shader: the key is refused, by name, and nothing is written.
    {
        auto refusal = [&](const std::string& model, const BakeOptions& opt) {
            BakeStats stats;
            try {
                GroupKey(keyOf(model), sources, materials, opt, stats);
            } catch (const BakeRefusal& e) {
                return std::string(e.what());
            }
            return std::string();
        };
        Check(refusal("meshes/test/noshader.nif", byDefault).find("no lighting or effect shader") != std::string::npos,
              "a drawn shape without a shader refuses the key, with the reason");
        Check(refusal("meshes/test/hiddennoshader.nif", byDefault).empty(), "a hidden one is left out and refuses nothing");
        Check(!refusal("meshes/test/hiddennoshader.nif", keep).empty(), "kept on request, it refuses");
        Check(refusal("meshes/test/visible.nif", byDefault).empty(), "a mesh whose shapes all have shaders is not refused");
    }
    // A kept collision blob the Havok reader cannot parse: refused before a file is made, never written and then failed.
    {
        const SourceMesh& bad = sources.Get("meshes/test/badcollision.nif");
        Check(bad.status == "ok" && bad.collision.size() == 1 && !bad.collisionSummary[0],
              "a packfile whose section end wraps is not parsed");
        BakeStats stats;
        std::string why;
        try {
            CollectCollision(keyOf("meshes/test/badcollision.nif"), sources, byDefault, stats);
        } catch (const BakeRefusal& e) {
            why = e.what();
        }
        Check(why.find("cannot be parsed") != std::string::npos, "a kept collision blob the reader cannot parse refuses the key");
        BakeOptions noCollision;
        noCollision.collision = false;
        Check(CollectCollision(keyOf("meshes/test/badcollision.nif"), sources, noCollision, stats).Empty(),
              "with collision off the blob is not looked at");
    }
    // A material file that exists and does not parse.
    {
        SourceRecorder recorder;
        materials.SetRecorder(&recorder);
        sources.SetRecorder(&recorder);
        Check(materials.Get("materials/test/broken.bgsm") == nullptr && recorder.unreadable.contains("materials/test/broken.bgsm"),
              "a material that exists and does not parse is unreadable, not absent");
        Check(materials.Get("materials/test/absent.bgsm") == nullptr && !recorder.unreadable.contains("materials/test/absent.bgsm") &&
                  recorder.seen.contains("materials/test/absent.bgsm"),
              "a material that does not exist is only absent");
        recorder = {};
        BakeStats stats;
        const auto chunks = GroupKey(keyOf("meshes/test/broken.nif"), sources, materials, byDefault, stats);
        Check(!chunks.empty() && recorder.unreadable.size() == 1 && recorder.unreadable.contains("materials/test/broken.bgsm"),
              "a bake that met it carries it in the recorder: the caller refuses the cell");
        materials.SetRecorder(nullptr);
        sources.SetRecorder(nullptr);
    }
    // Far from the origin floats are 0.031 apart: the file's value is up to 0.016 from the model's double, and it verifies.
    {
        PlanKey farKey = keyOf("meshes/test/odd.nif");
        farKey.refs[0].edid = "FarThing";
        farKey.refs[0].parts[0].xf.t = {300000.013, -524288.02, 262144.017};
        farKey.refs[0].parts[0].xf.s = 300.7;
        BakeStats stats;
        const auto chunks = GroupKey(farKey, sources, materials, byDefault, stats);
        const auto collision = CollectCollision(farKey, sources, byDefault, stats);
        Check(!chunks.empty() && collision.entries.size() == 1, "the far key has a chunk and a HavokRoot entry");
        const auto bytes = WriteOcNif(0x1234, farKey.key, chunks, collision, materials, byDefault, stats);
        const std::string verify = VerifyOcNif(bytes, chunks, collision);
        Check(verify.empty(), "a key far from the origin verifies: the allowed difference follows the magnitude");
        if (!verify.empty()) {
            std::cout << "  " << verify << "\n";
        }
    }
}

// Audit U1, U2, U3: counts and offsets read from a file are bounded by the bytes that are there, and the node walks by a depth.
void DamagedInput(const fs::path& dir) {
    fs::create_directories(dir);
    auto throwsNif = [](const auto& fn) {
        try {
            fn();
        } catch (const NifError&) {
            return true;
        }
        return false;
    };
    // NIF header: a block count the file cannot hold is refused before anything is sized by it.
    {
        auto bytes = SyntheticSource();
        const auto nl = static_cast<std::size_t>(std::find(bytes.begin(), bytes.end(), static_cast<std::uint8_t>('\n')) - bytes.begin());
        const std::uint32_t huge = 0xFFFFFFFFu;
        std::memcpy(bytes.data() + nl + 1 + 9, &huge, 4);  // after the version, the endian byte and the user version
        Check(throwsNif([&] { NifFile::Parse(bytes); }), "a NIF block count larger than the file is refused");
    }
    // A chain of NiNodes, one below the other; the last one's child count as given.
    auto nodes = [](int levels, std::uint32_t lastChildCount = 0) {
        NifBuilder nb;
        std::vector<std::int32_t> blocks;
        for (int i = 0; i < levels; ++i) {
            blocks.push_back(nb.AddBlock("NiNode"));
        }
        const auto name = nb.String("n");
        for (int i = 0; i < levels; ++i) {
            ByteWriter w;
            w.Put(name);
            w.Put<std::uint32_t>(0);
            w.Put<std::int32_t>(-1);
            w.Put<std::uint32_t>(0xE);
            for (float f : {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}) {
                w.Put(f);
            }
            w.Put<std::int32_t>(-1);
            if (i + 1 < levels) {
                w.Put<std::uint32_t>(1);
                w.Put(blocks[static_cast<std::size_t>(i) + 1]);
            } else {
                w.Put(lastChildCount);
            }
            nb.SetBlock(blocks[static_cast<std::size_t>(i)], std::move(w.Bytes()));
        }
        return nb.Serialize(blocks.front());
    };
    {
        const NifFile shallow = NifFile::Parse(nodes(20));
        Check(!throwsNif([&] {
            WalkScene(shallow);
            WalkCollision(shallow);
        }),
              "a node chain of 20 levels is walked");
        const NifFile deep = NifFile::Parse(nodes(2000));
        Check(throwsNif([&] { WalkScene(deep); }), "the scene walk stops at its depth limit");
        Check(throwsNif([&] { WalkCollision(deep); }), "the collision walk stops at its depth limit");
        const NifFile manyKids = NifFile::Parse(nodes(1, 0xFFFFFFFFu));
        Check(throwsNif([&] { WalkCollision(manyKids); }), "a child count larger than its block is refused");
    }
    // BA2: a file count the archive cannot hold; an entry record that names more bytes than the archive has.
    {
        const fs::path good = WriteBa2(dir, "Meshes\\Test\\Box.nif", SyntheticSource());
        std::vector<std::uint8_t> bytes;
        {
            std::ifstream in(good, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        auto patched = [&](const char* name, std::size_t at, std::uint32_t value) {
            auto copy = bytes;
            if (at + 4 <= copy.size()) {
                std::memcpy(copy.data() + at, &value, 4);
            }
            const fs::path p = dir / name;
            std::ofstream out(p, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(copy.data()), static_cast<std::streamsize>(copy.size()));
            return p;
        };
        // The archive opens; reading its one entry fails, and nothing was allocated for it.
        auto readFails = [](const fs::path& p) {
            ArchiveSet set;
            std::string why;
            if (!set.Add(p.string(), &why)) {
                return false;
            }
            std::vector<std::uint8_t> out;
            return !set.Read("meshes/test/box.nif", out, &why) && out.empty();
        };
        Check(bytes.size() > 60 && !readFails(good), "the undamaged archive reads");
        {
            Ba2Archive archive;
            std::string err;
            Check(!archive.Open(patched("count.ba2", 12, 0xFFFFFFFFu).string(), &err) && err.find("file count") != std::string::npos,
                  "a BA2 file count larger than the archive is refused");
        }
        // The record at 24: name hash, extension, folder hash, flags, then offset (u64 at 40), packed size (48), unpacked size (52).
        Check(readFails(patched("unpacked.ba2", 52, 0xFFFFFFFFu)), "a BA2 entry that says 4 GB unpacked is refused");
        Check(readFails(patched("packed.ba2", 48, 0xFFFFFFFFu)), "a BA2 entry packed past the end of the archive is refused");
        Check(readFails(patched("offset.ba2", 44, 0x7FFFFFFFu)), "a BA2 entry at an offset past the end of the archive is refused");
    }
    // Havok packfile: one damaged field per case. Each is "cannot parse", for the summary reader and for the motion strip.
    {
        const auto good = SyntheticPackfile(4, false, true);
        auto rd = [&](std::size_t at) {
            std::uint32_t v = 0;
            std::memcpy(&v, good.data() + at, 4);
            return v;
        };
        const std::size_t dataHeader = 64 + 2 * 64;          // the contents section's header: start +20, local +24, virtual +32, end +44
        const std::size_t dataStart = rd(dataHeader + 20);
        const std::size_t localFixups = dataStart + rd(dataHeader + 24);  // (0x30 -> motion array), (0x40 -> body array)
        const std::size_t virtFixups = dataStart + rd(dataHeader + 32);   // (object 0, section, class name)
        auto refused = [&](std::size_t at, std::uint32_t value, std::size_t bytes = 4) {
            auto blob = good;
            std::memcpy(blob.data() + at, &value, bytes);
            return !ReadHavokSummary(blob, nullptr) && !HavokStripMotion(blob, nullptr);
        };
        Check(ReadHavokSummary(good, nullptr) && HavokStripMotion(good, nullptr), "the undamaged packfile parses and strips");
        Check(refused(62, 0xFFF8u, 2), "a negative section table offset is refused");
        Check(refused(dataHeader + 44, 0xFFFFFFFFu), "a section end that wraps in 32 bits is refused");
        Check(refused(dataHeader + 20, 0xFFFFFF00u), "a section start past the blob is refused");
        Check(refused(localFixups + 12, static_cast<std::uint32_t>(-16)), "a negative body array target is refused");
        Check(refused(virtFixups, static_cast<std::uint32_t>(-0x48)), "a negative object offset is refused");
        Check(!ReadHavokSummary(std::span<const std::uint8_t>(good.data(), 40), nullptr), "a packfile cut inside its header is refused");
        auto inside = good;
        const std::uint32_t tableOffset = 100;
        std::memcpy(inside.data() + dataHeader + 20, &tableOffset, 4);
        Check(!HavokStripMotion(inside, nullptr), "data that starts inside the section table is not stripped");
    }
}

// Vanilla order for HavokRoot entries: matched by name and place, the file's order wins, unknown entries go last in their own order.
void TestOrderInstances() {
    // Every instance stays, the parts of one ref keep their order, chunks and objects are untouched, and a second pass changes nothing.
    std::vector<Chunk> chunks(2);
    chunks[0].nverts = 123;
    chunks[0].objects.resize(2);
    const std::uint32_t refs[] = {0x0001F3A3, 0x00012345, 0x0001F3A3, 0x0A000801, 0x00000014, 0xFE001802, 0x00012345};
    for (std::size_t i = 0; i < std::size(refs); ++i) {
        ChunkInstance in;
        in.ref = refs[i];
        in.paletteScale = static_cast<float>(i);  // marks the original place
        chunks[0].objects[0].instances.push_back(in);
    }
    chunks[0].objects[1].instances.resize(1);
    OrderInstances(chunks);
    const auto& out = chunks[0].objects[0].instances;
    Check(out.size() == std::size(refs) && chunks[0].objects[1].instances.size() == 1 && chunks[1].objects.empty() &&
              chunks[0].nverts == 123 && chunks[0].objects.size() == 2,
          "order instances: counts kept");
    std::vector<std::uint32_t> before(std::begin(refs), std::end(refs)), after;
    for (const auto& in : out) after.push_back(in.ref);
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    Check(before == after, "order instances: every instance kept");
    bool partsInOrder = true;
    for (std::size_t i = 0; i < out.size(); ++i) {
        for (std::size_t j = i + 1; j < out.size(); ++j) {
            if (out[i].ref == out[j].ref && out[i].paletteScale > out[j].paletteScale) partsInOrder = false;
        }
    }
    Check(partsInOrder, "order instances: the parts of one ref keep their order");
    auto again = chunks;
    OrderInstances(again);
    bool same = true;
    for (std::size_t i = 0; i < out.size(); ++i) same = same && again[0].objects[0].instances[i].paletteScale == out[i].paletteScale;
    Check(same, "order instances: a second pass changes nothing");
}

void TestCollisionOrder() {
    CollisionSet set;
    auto entry = [](const char* name, double x, std::size_t physics) {
        CollisionEntry e;
        e.name = name;
        e.xf.t = {x, 0.0, 0.0};
        e.physics = physics;
        return e;
    };
    set.entries = {entry("CLONE A", 1.0, 0), entry("CLONE B", 2.0, 1), entry("CLONE A", 3.0, 0), entry("New", 9.0, 1)};
    set.physics = {{1, 2}, {3, 4}};
    const std::vector<OrderEntry> order = {{"CLONE A", {3.2f, 0.0f, 0.0f}}, {"CLONE B", {2.0f, 0.0f, 0.0f}}, {"CLONE A", {1.0f, 0.0f, 0.0f}}};
    BakeStats st;
    ApplyCollisionOrder(set, order, st);
    Check(set.entries.size() == 4 && set.entries[0].xf.t.x == 3.0 && set.entries[1].name == "CLONE B" && set.entries[2].xf.t.x == 1.0 &&
              set.entries[3].name == "New" && st.counters["vanilla_order_collision_found"] == 3 &&
              st.counters["vanilla_order_collision_not_found"] == 1,
          "vanilla order: collision entries follow the file by name and place");
}

// Two objects of one material, one with half-precision vertices and one with full-precision ones, each with two instances: the game
// builds such a chunk merge-instanced, copying every object's vertices into one buffer of one desc, so they must never share a chunk.
void MixedDescs(const fs::path& dir) {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    files.emplace_back("Meshes\\Test\\Half.nif", SyntheticSource());
    files.emplace_back("Meshes\\Test\\Full.nif", SyntheticSource(0, 0x80400201, 0x81, "Materials\\Test\\Box.BGSM", 0, "BSFadeNode", true));
    const fs::path ba2 = WriteBa2Files(dir, files);
    {
        ArchiveSet archives;
        std::string err;
        Check(archives.Add(ba2.string(), &err), "open the mixed desc BA2");
        SourceCache cache(archives);
        MaterialCache materials(archives);
        PlanKey key;
        key.key = 0x0A0B0C0D;
        for (int i = 0; i < 4; ++i) {
            PlanRef r;
            r.ref = 0x200 + static_cast<std::uint32_t>(i);
            PlanPart p;
            p.model = i < 2 ? "meshes/test/half.nif" : "meshes/test/full.nif";
            p.xf.t = {50.0 * i, 0.0, 0.0};
            r.parts.push_back(p);
            key.refs.push_back(r);
        }
        BakeStats stats;
        BakeOptions opt;
        const auto chunks = GroupKey(key, cache, materials, opt, stats);
        // Every object is written half precision, so the two meshes (one attribute set) share one chunk.
        Check(chunks.size() == 1 && chunks[0].objects.size() == 2, "a half- and a full-precision mesh of one material share a chunk");
        if (chunks.size() != 1) return;
        const CollisionSet noCollision;
        const auto bytes = WriteOcNif(0xDB09, key.key, chunks, noCollision, materials, opt, stats);
        Check(VerifyOcNif(bytes, chunks, noCollision).empty(), "the half-precision rewrite verifies");
        Check(CheckOcNif(bytes, stats).empty(), "the half-precision rewrite passes the structural check");
        const NifFile f = NifFile::Parse(bytes);
        const auto shapes = WalkScene(f);
        Check(shapes.size() == 1 && shapes[0].shape.vdesc == 0x0041B00000650407ull, "the chunk itself is full precision");
        if (shapes.size() != 1 || shapes[0].shape.av.net.extras.empty()) return;
        const PackedExtra e = ReadPackedExtra(f, shapes[0].shape.av.net.extras[0]);
        bool allHalf = e.objects.size() == 2, positions = true;
        for (const auto& o : e.objects) {
            allHalf = allHalf && o.vdesc == 0x0001B00000430205ull;
            const auto p = DecodePositions(o.vdesc, o.vertices, o.nverts);
            const float want[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            positions = positions && p.size() == 4;
            for (std::size_t v = 0; v < p.size() && v < 4; ++v)
                positions = positions && std::abs(p[v].x - want[v][0]) < 1e-3 && std::abs(p[v].y - want[v][1]) < 1e-3 && std::abs(p[v].z) < 1e-3;
        }
        Check(allHalf, "every packed object is written half precision");
        Check(positions, "the full-precision mesh keeps its positions in half precision");
        Check(stats.counters["objects_made_half_precision"] == 1, "one object was made half precision");
    }
}

// A leaf-animated shader (flags 2 bit 29) on a mesh whose root is no BSLeafAnimNode, from a base with no leaf values: the chunk
// carries the engine's defaults (TESObjectSTAT: 1.0 / 1.0). Zeros make the game's leaf shader throw the chunk's vertices away.
void LeafDefaults(const fs::path& dir) {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    files.emplace_back("Meshes\\Test\\Tree.nif", SyntheticSource(0, 0x80400201, 0x81u | (1u << 29)));
    const fs::path ba2 = WriteBa2Files(dir, files);
    ArchiveSet archives;
    std::string err;
    Check(archives.Add(ba2.string(), &err), "open the leaf BA2");
    SourceCache cache(archives);
    MaterialCache materials(archives);
    PlanKey key;
    key.key = 0x0B0C0D0E;
    PlanRef r;
    r.ref = 0x300;
    PlanPart p;
    p.model = "meshes/test/tree.nif";
    r.parts.push_back(p);
    key.refs.push_back(r);
    BakeStats stats;
    BakeOptions opt;
    const auto chunks = GroupKey(key, cache, materials, opt, stats);
    Check(chunks.size() == 1 && chunks[0].leaf[0] == 1.0f && chunks[0].leaf[1] == 1.0f, "a leaf-animated shape without leaf values takes the engine's 1.0 / 1.0");
    PlanKey withLeaf = key;
    withLeaf.refs[0].parts[0].leaf = std::array<float, 2>{10.0f, 4.0f};
    const auto own = GroupKey(withLeaf, cache, materials, opt, stats);
    Check(own.size() == 1 && own[0].leaf[0] == 10.0f && own[0].leaf[1] == 4.0f, "a base's own leaf values are kept");
}

void TestBakeRoundTrip() {
    const fs::path dir = fs::temp_directory_path() / "fobj_baker_selftest";
    fs::create_directories(dir);
    BakeRoundTrip(dir);  // closes the archive before the folder is removed
    fs::create_directories(dir / "mixed");
    MixedDescs(dir / "mixed");
    fs::create_directories(dir / "leaf");
    LeafDefaults(dir / "leaf");
    OddAndCollision(dir / "odd");
    fs::create_directories(dir / "shaders");
    ShaderRule(dir / "shaders");
    CkFitRule();
    CkOrder(dir / "ckorder");
    HiddenAndRefusals(dir / "hidden");
    DamagedInput(dir / "damaged");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    TestJson();
    TestHalfAndDesc();
    TestNames();
    TestSwaps();
    TestTransforms();
    TestOrderInstances();
    TestCollisionOrder();
    try {
        TestBakeRoundTrip();
    } catch (const std::exception& e) {
        ++g_failures;
        std::cout << "FAIL exception: " << e.what() << "\n";
    }
    std::cout << (g_failures ? "BakerSelfTest: FAILED " : "BakerSelfTest: all passed") << (g_failures ? std::to_string(g_failures) : "") << "\n";
    return g_failures ? 1 : 0;
}
