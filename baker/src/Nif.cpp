// Faster Objects baker: Fallout 4 NIF reader (subset for precombine baking).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "Nif.h"

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace fobj::bake {

namespace {

constexpr std::string_view kHeaderPrefix = "Gamebryo File Format";

constexpr std::string_view kNodeTypes[] = {
    "NiNode", "BSFadeNode", "BSLeafAnimNode", "BSMultiBoundNode", "BSOrderedNode", "BSValueNode", "NiSwitchNode",
    "NiLODNode", "BSRangeNode", "BSBlastNode", "BSDamageStage", "BSDebrisNode", "BSTreeNode", "NiBillboardNode",
    "BSMasterParticleSystem", "BSWeakReferenceNode", "BSDistantObjectInstancedNode"};

std::string ShortString(ByteReader& r) {
    const auto n = r.Get<std::uint8_t>();
    auto s = r.Bytes(n);
    std::string out(reinterpret_cast<const char*>(s.data()), s.size());
    if (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

const std::string kEmpty;

}  // namespace

NifFile NifFile::Parse(std::vector<std::uint8_t> bytes) {
    NifFile f;
    f.data = std::move(bytes);
    const std::span<const std::uint8_t> b(f.data);
    const auto nl = std::find(b.begin(), b.end(), static_cast<std::uint8_t>('\n'));
    if (nl == b.end() || b.size() < kHeaderPrefix.size() ||
        std::memcmp(b.data(), kHeaderPrefix.data(), kHeaderPrefix.size()) != 0) {
        throw NifError("bad header string");
    }
    ByteReader r(b, static_cast<std::size_t>(nl - b.begin()) + 1);
    f.version = r.Get<std::uint32_t>();
    const auto endian = r.Get<std::uint8_t>();
    f.userVersion = r.Get<std::uint32_t>();
    const auto nblocks = r.Get<std::uint32_t>();
    f.bsVersion = r.Get<std::uint32_t>();
    if (f.version != 0x14020007 || endian != 1 || f.bsVersion != 130) {
        throw NifError("unexpected version " + std::to_string(f.version) + "/" + std::to_string(f.bsVersion));
    }
    for (auto& s : f.exportInfo) {
        s = ShortString(r);
    }
    const auto ntypes = r.Get<std::uint16_t>();
    f.types.reserve(ntypes);
    for (std::uint16_t i = 0; i < ntypes; ++i) {
        f.types.push_back(r.SizedString());
    }
    // A count from the file is never trusted further than the bytes that are left: a block needs a type index and a size.
    if (nblocks > (b.size() - r.Pos()) / 6) {
        throw NifError("block count larger than the file");
    }
    f.typeIndex.resize(nblocks);
    for (auto& t : f.typeIndex) {
        t = r.Get<std::uint16_t>();
        if ((t & 0x7FFF) >= ntypes) {
            throw NifError("block type index out of range");
        }
    }
    f.sizes.resize(nblocks);
    for (auto& s : f.sizes) {
        s = r.Get<std::uint32_t>();
    }
    const auto nstrings = r.Get<std::uint32_t>();
    f.maxStringLength = r.Get<std::uint32_t>();
    if (nstrings > (b.size() - r.Pos()) / 4) {
        throw NifError("string count larger than the file");
    }
    f.strings.reserve(nstrings);
    for (std::uint32_t i = 0; i < nstrings; ++i) {
        f.strings.push_back(r.SizedString());
    }
    const auto ngroups = r.Get<std::uint32_t>();
    r.Skip(static_cast<std::size_t>(ngroups) * 4);
    f.offsets.resize(nblocks);
    for (std::uint32_t i = 0; i < nblocks; ++i) {
        f.offsets[i] = r.Pos();
        r.Skip(f.sizes[i]);
    }
    const auto nroots = r.Get<std::uint32_t>();
    if (nroots > 1024) {
        throw NifError("implausible root count");
    }
    for (std::uint32_t i = 0; i < nroots; ++i) {
        f.roots.push_back(r.Get<std::int32_t>());
    }
    f.end = r.Pos();
    return f;
}

const std::string& NifFile::BlockType(std::int32_t i) const {
    if (!Valid(i)) {
        return kEmpty;
    }
    return types[typeIndex[static_cast<std::size_t>(i)] & 0x7FFF];
}

std::span<const std::uint8_t> NifFile::Block(std::int32_t i) const {
    if (!Valid(i)) {
        throw NifError("block ref out of range");
    }
    return std::span<const std::uint8_t>(data).subspan(offsets[static_cast<std::size_t>(i)],
                                                       sizes[static_cast<std::size_t>(i)]);
}

const std::string& NifFile::String(std::int32_t idx) const noexcept {
    if (idx < 0 || static_cast<std::size_t>(idx) >= strings.size()) {
        return kEmpty;
    }
    return strings[static_cast<std::size_t>(idx)];
}

ObjectNet ReadObjectNet(ByteReader& r) {
    ObjectNet n;
    n.name = r.Get<std::int32_t>();
    const auto nextra = r.Get<std::uint32_t>();
    if (nextra > 4096) {
        throw NifError("implausible extra data count");
    }
    n.extras.resize(nextra);
    for (auto& e : n.extras) {
        e = r.Get<std::int32_t>();
    }
    n.controller = r.Get<std::int32_t>();
    return n;
}

AVObject ReadAVObject(ByteReader& r) {
    AVObject a;
    a.net = ReadObjectNet(r);
    a.flags = r.Get<std::uint32_t>();
    float t[3], m[9], s;
    for (float& v : t) {
        v = r.Get<float>();
    }
    for (float& v : m) {
        v = r.Get<float>();
    }
    s = r.Get<float>();
    a.xf.t = {t[0], t[1], t[2]};
    for (int i = 0; i < 9; ++i) {
        a.xf.r[static_cast<std::size_t>(i)] = m[i];
    }
    a.xf.s = s;
    a.collision = r.Get<std::int32_t>();
    return a;
}

bool IsNodeType(std::string_view type) noexcept {
    return std::find(std::begin(kNodeTypes), std::end(kNodeTypes), type) != std::end(kNodeTypes);
}

bool IsShapeType(std::string_view type) noexcept {
    return type == "BSTriShape" || type == "BSMeshLODTriShape" || type == "BSSubIndexTriShape";
}

NodeInfo ReadNode(const NifFile& f, std::int32_t block) {
    ByteReader r = f.BlockReader(block);
    NodeInfo n;
    n.av = ReadAVObject(r);
    const auto nkids = r.Get<std::uint32_t>();
    if (nkids > 65536) {
        throw NifError("implausible child count");
    }
    n.children.resize(nkids);
    for (auto& c : n.children) {
        c = r.Get<std::int32_t>();
    }
    return n;
}

TriShapeInfo ReadTriShape(const NifFile& f, std::int32_t block) {
    const std::string& type = f.BlockType(block);
    const auto bytes = f.Block(block);
    ByteReader r(bytes);
    TriShapeInfo s;
    s.av = ReadAVObject(r);
    for (float& v : s.centre) {
        v = r.Get<float>();
    }
    s.radius = r.Get<float>();
    s.skin = r.Get<std::int32_t>();
    s.shader = r.Get<std::int32_t>();
    s.alpha = r.Get<std::int32_t>();
    s.vdesc = r.Get<std::uint64_t>();
    s.ntris = r.Get<std::uint32_t>();
    s.nverts = r.Get<std::uint16_t>();
    s.dataSize = r.Get<std::uint32_t>();
    if (s.dataSize > 0) {
        const std::size_t vbytes = static_cast<std::size_t>(vdesc::VertexSize(s.vdesc)) * s.nverts;
        const std::size_t tbytes = static_cast<std::size_t>(s.ntris) * 6;
        if (vbytes + tbytes != s.dataSize) {
            throw NifError("shape data size does not match vertex desc and counts");
        }
        s.vertices = r.Bytes(vbytes);
        s.triangles = r.Bytes(tbytes);
    }
    if (type == "BSMeshLODTriShape") {
        if (bytes.size() < r.Pos() + 12) {
            throw NifError("short BSMeshLODTriShape");
        }
        s.meshLod = true;
        ByteReader tail(bytes, bytes.size() - 12);
        for (auto& v : s.lodSizes) {
            v = tail.Get<std::uint32_t>();
        }
    }
    return s;
}

ShaderInfo ReadShader(const NifFile& f, std::int32_t block) {
    const std::string& type = f.BlockType(block);
    ByteReader r = f.BlockReader(block);
    ShaderInfo sh;
    sh.block = block;
    if (type == "BSLightingShaderProperty") {
        sh.kind = 'L';
        sh.shaderType = r.Get<std::uint32_t>();
        const ObjectNet net = ReadObjectNet(r);
        sh.name = f.String(net.name);
        sh.tailStart = r.Pos();
        sh.flags1 = r.Get<std::uint32_t>();
        sh.flags2 = r.Get<std::uint32_t>();
        r.Skip(16);  // UV offset, UV scale
        sh.textureSetOffset = r.Pos();
        sh.textureSet = r.Get<std::int32_t>();
        r.Skip(16);  // emissive colour, emissive multiple
        sh.wetOffset = r.Pos();
        sh.wetMaterial = f.String(r.Get<std::int32_t>());
        r.Skip(4 + 4 + 4 + 4 + 12 + 4 + 4);  // clamp, alpha, refraction, glossiness, specular colour, strength, subsurface
        const float rim = r.Get<float>();
        if (rim == std::numeric_limits<float>::max()) {
            sh.backlightOffset = r.Pos();
            r.Skip(4);  // backlight power
        }
        sh.grayscaleOffset = r.Pos();
        sh.grayscaleToPaletteScale = r.Get<float>();
        r.Skip(4 + 24);  // fresnel power, wetness block
        sh.typeTailOffset = r.Pos();
    } else if (type == "BSEffectShaderProperty") {
        sh.kind = 'E';
        const ObjectNet net = ReadObjectNet(r);
        sh.name = f.String(net.name);
        sh.tailStart = r.Pos();
        sh.flags1 = r.Get<std::uint32_t>();
        sh.flags2 = r.Get<std::uint32_t>();
    } else {
        throw NifError("not a shader property: " + type);
    }
    return sh;
}

AlphaInfo ReadAlpha(const NifFile& f, std::int32_t block) {
    ByteReader r = f.BlockReader(block);
    ReadObjectNet(r);
    AlphaInfo a;
    a.flags = r.Get<std::uint16_t>();
    a.threshold = r.Get<std::uint8_t>();
    return a;
}

std::vector<std::string> ReadTextureSet(const NifFile& f, std::int32_t block) {
    ByteReader r = f.BlockReader(block);
    const auto n = r.Get<std::uint32_t>();
    if (n > 64) {
        throw NifError("implausible texture count");
    }
    std::vector<std::string> out;
    for (std::uint32_t i = 0; i < n; ++i) {
        out.push_back(r.SizedString());
    }
    return out;
}

std::vector<SceneShape> WalkScene(const NifFile& f) {
    std::vector<SceneShape> out;
    std::unordered_set<std::int32_t> seen;
    std::vector<std::string> path;
    std::vector<Transform> chain;  // local transforms of the nodes below the root on the way down
    // parent: product of all node transforms; below: the same without the root's own transform (the engine replaces
    // a model root's local transform with the reference placement).
    int billboard = 0, controlled = 0, hidden = 0;
    std::int32_t leafNode = -1;
    auto visit = [&](auto&& self, std::int32_t i, const Transform& parent, const Transform& below, bool isRoot, int depth) -> void {
        if (!f.Valid(i) || !seen.insert(i).second) {
            return;
        }
        if (depth > kMaxNodeDepth) {
            throw NifError("node tree too deep");
        }
        const std::string& type = f.BlockType(i);
        if (IsNodeType(type)) {
            const NodeInfo n = ReadNode(f, i);
            const Transform xf = Compose(parent, n.av.xf);
            const Transform xfBelow = isRoot ? below : Compose(below, n.av.xf);
            const bool bb = type == "NiBillboardNode";
            const bool ctl = n.av.net.controller >= 0;
            // App-culled: nothing below the node is drawn. Not the model root's own flag: the engine switches that one itself
            // when it enables or disables the reference, so what the file holds there says nothing about what is drawn.
            const bool hid = !isRoot && (n.av.flags & 1u) != 0;
            const bool leaf = leafNode < 0 && type == "BSLeafAnimNode";
            billboard += bb;
            controlled += ctl;
            hidden += hid;
            if (leaf) {
                leafNode = i;
            }
            path.push_back(f.String(n.av.net.name));
            if (!isRoot) {
                chain.push_back(n.av.xf);
            }
            for (const std::int32_t k : n.children) {
                self(self, k, xf, xfBelow, false, depth + 1);
            }
            if (!isRoot) {
                chain.pop_back();
            }
            path.pop_back();
            billboard -= bb;
            controlled -= ctl;
            hidden -= hid;
            if (leaf) {
                leafNode = -1;
            }
        } else if (IsShapeType(type)) {
            SceneShape s;
            s.block = i;
            s.type = type;
            s.shape = ReadTriShape(f, i);
            s.name = f.String(s.shape.av.net.name);
            s.path = path;
            s.world = Compose(parent, s.shape.av.xf);
            s.belowRoot = isRoot ? below : Compose(below, s.shape.av.xf);
            s.chain = chain;
            if (!isRoot) {
                s.chain.push_back(s.shape.av.xf);
            }
            s.skinned = s.shape.skin >= 0 || (vdesc::Attributes(s.shape.vdesc) & vdesc::kSkinned) != 0;
            s.billboard = billboard > 0;
            s.controlled = controlled > 0 || s.shape.av.net.controller >= 0;
            s.hidden = hidden > 0 || (!isRoot && (s.shape.av.flags & 1u) != 0);  // a shape that is the model root: as a root node
            s.leafNode = leafNode;
            if (f.Valid(s.shape.shader)) {
                const std::string& st = f.BlockType(s.shape.shader);
                if (st == "BSLightingShaderProperty" || st == "BSEffectShaderProperty") {
                    s.shader = ReadShader(f, s.shape.shader);
                }
            }
            out.push_back(std::move(s));
        }
    };
    for (const std::int32_t root : f.roots) {
        visit(visit, root, Transform{}, Transform{}, true, 0);
    }
    return out;
}

std::vector<CollisionNode> WalkCollision(const NifFile& f) {
    std::vector<CollisionNode> out;
    std::unordered_set<std::int32_t> seen;
    std::vector<Transform> chain;
    auto visit = [&](auto&& self, std::int32_t i, const Transform& below, bool isRoot, int depth) -> void {
        if (!f.Valid(i) || !seen.insert(i).second) {
            return;
        }
        if (depth > kMaxNodeDepth) {
            throw NifError("node tree too deep");
        }
        const std::string& type = f.BlockType(i);
        const bool node = IsNodeType(type);
        if (!node && !IsShapeType(type)) {
            return;
        }
        ByteReader r = f.BlockReader(i);
        const AVObject av = ReadAVObject(r);
        const Transform xfBelow = isRoot ? below : Compose(below, av.xf);
        if (f.BlockType(av.collision) == "bhkNPCollisionObject") {
            CollisionNode c;
            c.node = i;
            c.name = f.String(av.net.name);
            c.root = isRoot;
            c.belowRoot = xfBelow;
            c.chain = chain;
            if (!isRoot) {
                c.chain.push_back(av.xf);
            }
            c.collision = av.collision;
            ByteReader cr = f.BlockReader(av.collision);
            cr.Get<std::int32_t>();  // target
            c.flags = cr.Get<std::uint16_t>();
            c.physics = cr.Get<std::int32_t>();
            c.body = cr.Get<std::uint32_t>();
            if (f.BlockType(c.physics) == "bhkPhysicsSystem") {
                ByteReader pr = f.BlockReader(c.physics);
                const auto n = pr.Get<std::uint32_t>();
                c.blob = pr.Bytes(n);
                out.push_back(std::move(c));
            }
        }
        if (node) {
            const auto nkids = r.Get<std::uint32_t>();
            if (nkids > (r.Size() - r.Pos()) / 4) {
                throw NifError("child count larger than the block");
            }
            std::vector<std::int32_t> kids(nkids);
            for (auto& k : kids) {
                k = r.Get<std::int32_t>();
            }
            if (!isRoot) {
                chain.push_back(av.xf);
            }
            for (const std::int32_t k : kids) {
                self(self, k, xfBelow, false, depth + 1);
            }
            if (!isRoot) {
                chain.pop_back();
            }
        }
    };
    for (const std::int32_t root : f.roots) {
        visit(visit, root, Transform{}, true, 0);
    }
    return out;
}

PackedExtra ReadPackedExtra(const NifFile& f, std::int32_t block) {
    const std::string& type = f.BlockType(block);
    PackedExtra e;
    if (type == "BSPackedCombinedSharedGeomDataExtra") {
        e.shared = true;
    } else if (type != "BSPackedCombinedGeomDataExtra") {
        throw NifError("not a packed combined extra: " + type);
    }
    ByteReader r = f.BlockReader(block);
    e.name = f.String(r.Get<std::int32_t>());
    e.vdesc = r.Get<std::uint64_t>();
    e.nverts = r.Get<std::uint32_t>();
    e.ntris = r.Get<std::uint32_t>();
    e.unknown1 = r.Get<std::uint32_t>();
    e.unknown2 = r.Get<std::uint32_t>();
    const auto ndata = r.Get<std::uint32_t>();
    if (ndata > 1000000) {
        throw NifError("implausible packed object count");
    }
    if (e.shared) {
        e.ids.resize(ndata);
        for (auto& id : e.ids) {
            id = r.Get<std::uint64_t>();
        }
    }
    e.objects.resize(ndata);
    for (auto& o : e.objects) {
        o.nverts = r.Get<std::uint32_t>();
        o.lodLevels = r.Get<std::uint32_t>();
        for (int k = 0; k < 3; ++k) {
            o.triCount[static_cast<std::size_t>(k)] = r.Get<std::uint32_t>();
            o.triOffset[static_cast<std::size_t>(k)] = r.Get<std::uint32_t>();
        }
        const auto ncomb = r.Get<std::uint32_t>();
        if (ncomb > 1000000) {
            throw NifError("implausible instance count");
        }
        o.instances.resize(ncomb);
        for (auto& in : o.instances) {
            in.paletteScale = r.Get<float>();
            for (float& v : in.r) {
                v = r.Get<float>();
            }
            for (float& v : in.t) {
                v = r.Get<float>();
            }
            in.s = r.Get<float>();
            for (float& v : in.bound) {
                v = r.Get<float>();
            }
        }
        o.vdesc = r.Get<std::uint64_t>();
        if (!e.shared) {
            o.vertices = r.Bytes(static_cast<std::size_t>(vdesc::VertexSize(o.vdesc)) * o.nverts);
            o.triangles =
                r.Bytes(static_cast<std::size_t>(o.triCount[0] + o.triCount[1] + o.triCount[2]) * 6);
        }
    }
    if (r.Pos() != r.Size()) {
        throw NifError("packed extra not consumed exactly");
    }
    return e;
}

namespace {

// Gamebryo's marker for a transform channel the interpolator does not drive.
bool ValidFloat(float v) noexcept { return v != -std::numeric_limits<float>::max(); }

// One key group's value at time t, clamped at the ends. Keys: time, value (n floats), then the quadratic tangents (2 n floats)
// or the TBC triple, by key type (1 linear, 2 quadratic, 3 TBC, 5 constant).
struct KeyTrack {
    std::uint32_t type = 0;
    std::vector<float> times;
    std::vector<float> values;  // n per key
};

KeyTrack ReadKeyGroup(ByteReader& r, int n) {
    KeyTrack k;
    const auto count = r.Get<std::uint32_t>();
    if (count > 100000) {
        throw NifError("implausible key count");
    }
    if (count == 0) {
        return k;
    }
    k.type = r.Get<std::uint32_t>();
    k.times.reserve(count);
    k.values.reserve(static_cast<std::size_t>(count) * static_cast<std::size_t>(n));
    for (std::uint32_t i = 0; i < count; ++i) {
        k.times.push_back(r.Get<float>());
        for (int j = 0; j < n; ++j) {
            k.values.push_back(r.Get<float>());
        }
        if (k.type == 2) {
            r.Skip(static_cast<std::size_t>(2 * n) * 4);
        } else if (k.type == 3) {
            r.Skip(12);
        }
    }
    return k;
}

// The value at t: the first key at or before the first time, the last at or after the last time, else a linear blend of the
// two keys around t (`between` set).
void TrackAt(const KeyTrack& k, int n, float t, float* out, bool& between) {
    const std::size_t count = k.times.size();
    std::size_t at = 0;
    if (t >= k.times[count - 1]) {
        at = count - 1;
    } else if (t > k.times[0]) {
        std::size_t i = 1;
        while (i < count && k.times[i] < t) ++i;
        if (k.times[i] == t) {
            at = i;
        } else {
            between = true;
            const float a = (t - k.times[i - 1]) / (k.times[i] - k.times[i - 1]);
            for (int j = 0; j < n; ++j) {
                const float v0 = k.values[(i - 1) * static_cast<std::size_t>(n) + static_cast<std::size_t>(j)];
                const float v1 = k.values[i * static_cast<std::size_t>(n) + static_cast<std::size_t>(j)];
                out[j] = v0 + (v1 - v0) * a;
            }
            return;
        }
    }
    for (int j = 0; j < n; ++j) out[j] = k.values[at * static_cast<std::size_t>(n) + static_cast<std::size_t>(j)];
}

}  // namespace

std::vector<SequencePose> ReadSequencePose(const NifFile& f, std::int32_t manager, std::string_view sequence, bool atStart) {
    std::vector<SequencePose> out;
    if (!f.Valid(manager) || f.BlockType(manager) != "NiControllerManager") {
        return out;
    }
    ByteReader m = f.BlockReader(manager);
    m.Skip(4 + 2 + 4 * 4 + 4);  // NiTimeController: next controller, flags, frequency, phase, start, stop, target
    (void)m.Get<std::uint8_t>();  // cumulative
    const auto nseq = m.Get<std::uint32_t>();
    if (nseq > 4096) {
        throw NifError("implausible sequence count");
    }
    std::vector<std::int32_t> sequences(nseq);
    for (auto& s : sequences) s = m.Get<std::int32_t>();
    for (const std::int32_t seq : sequences) {
        if (!f.Valid(seq) || f.BlockType(seq) != "NiControllerSequence") continue;
        ByteReader r = f.BlockReader(seq);
        if (f.String(r.Get<std::int32_t>()) != sequence) continue;
        const auto nblocks = r.Get<std::uint32_t>();
        if (nblocks > 4096) {
            throw NifError("implausible controlled block count");
        }
        (void)r.Get<std::uint32_t>();  // array grow by
        struct Block {
            std::int32_t interpolator, node;
        };
        std::vector<Block> blocks;
        for (std::uint32_t i = 0; i < nblocks; ++i) {
            Block b;
            b.interpolator = r.Get<std::int32_t>();
            (void)r.Get<std::int32_t>();  // controller
            (void)r.Get<std::uint8_t>();  // priority
            b.node = r.Get<std::int32_t>();
            r.Skip(16);  // property type, controller type, controller id, interpolator id
            blocks.push_back(b);
        }
        (void)r.Get<float>();          // weight
        (void)r.Get<std::int32_t>();   // text keys
        (void)r.Get<std::uint32_t>();  // cycle type
        (void)r.Get<float>();          // frequency
        const float start = r.Get<float>();
        const float stop = r.Get<float>();
        const float when = atStart ? start : stop;
        for (const Block& b : blocks) {
            if (!f.Valid(b.interpolator) || f.BlockType(b.interpolator) != "NiTransformInterpolator") continue;
            SequencePose p;
            p.node = f.String(b.node);
            ByteReader ir = f.BlockReader(b.interpolator);
            for (float& v : p.pose.t) v = ir.Get<float>();
            for (float& v : p.pose.q) v = ir.Get<float>();
            p.pose.s = ir.Get<float>();
            p.pose.hasT = ValidFloat(p.pose.t[0]);
            p.pose.hasR = ValidFloat(p.pose.q[0]);
            p.pose.hasS = ValidFloat(p.pose.s);
            const std::int32_t data = ir.Get<std::int32_t>();
            if (f.Valid(data) && f.BlockType(data) == "NiTransformData") {
                ByteReader d = f.BlockReader(data);
                const auto nrot = d.Get<std::uint32_t>();
                if (nrot > 100000) {
                    throw NifError("implausible rotation key count");
                }
                if (nrot > 0) {
                    const auto type = d.Get<std::uint32_t>();
                    if (type == 4) {
                        p.xyzRotation = true;
                        p.pose.hasR = false;
                        for (int axis = 0; axis < 3; ++axis) {
                            const KeyTrack ak = ReadKeyGroup(d, 1);
                            if (!ak.times.empty()) TrackAt(ak, 1, when, &p.euler[static_cast<std::size_t>(axis)], p.between);
                        }
                    } else {
                        KeyTrack k;
                        k.type = type;
                        for (std::uint32_t i = 0; i < nrot; ++i) {
                            k.times.push_back(d.Get<float>());
                            for (int j = 0; j < 4; ++j) k.values.push_back(d.Get<float>());
                            if (type == 3) d.Skip(12);
                        }
                        // GUESS between keys: a normalised linear blend stands in for the engine's slerp.
                        TrackAt(k, 4, when, p.pose.q.data(), p.between);
                        p.pose.hasR = true;
                    }
                }
                const KeyTrack tk = ReadKeyGroup(d, 3);
                if (!tk.times.empty()) {
                    TrackAt(tk, 3, when, p.pose.t.data(), p.between);
                    p.pose.hasT = true;
                }
                const KeyTrack sk = ReadKeyGroup(d, 1);
                if (!sk.times.empty()) {
                    TrackAt(sk, 1, when, &p.pose.s, p.between);
                    p.pose.hasS = true;
                }
            }
            out.push_back(std::move(p));
        }
        break;
    }
    return out;
}

}  // namespace fobj::bake
