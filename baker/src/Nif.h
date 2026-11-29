// Faster Objects baker: Fallout 4 NIF reader (20.2.0.7, user 12, BS stream 130) for the subset a precombine baker
// needs: header, string table, the NiNode family, BSTriShape / BSMeshLODTriShape / BSSubIndexTriShape with raw vertex and
// triangle data, lighting / effect shader properties, BSShaderTextureSet, NiAlphaProperty and the packed combined geometry
// extras of _OC.nif files. Field layouts follow niftools nif.xml for User Version 2 = 130.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include "Geometry.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace fobj::bake {

class NifError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class ByteReader {
public:
    explicit ByteReader(std::span<const std::uint8_t> bytes, std::size_t pos = 0) : b_(bytes), p_(pos) {}

    template <class T>
    T Get() {
        static_assert(std::is_trivially_copyable_v<T>);
        Need(sizeof(T));
        T v;
        std::memcpy(&v, b_.data() + p_, sizeof(T));
        p_ += sizeof(T);
        return v;
    }
    std::span<const std::uint8_t> Bytes(std::size_t n) {
        Need(n);
        auto s = b_.subspan(p_, n);
        p_ += n;
        return s;
    }
    std::string SizedString() {  // u32 length + bytes
        const auto n = Get<std::uint32_t>();
        auto s = Bytes(n);
        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }
    void Skip(std::size_t n) {
        Need(n);
        p_ += n;
    }
    std::size_t Pos() const noexcept { return p_; }
    void Seek(std::size_t p) {
        if (p > b_.size()) {
            throw NifError("seek past end");
        }
        p_ = p;
    }
    std::size_t Size() const noexcept { return b_.size(); }

private:
    void Need(std::size_t n) const {
        if (p_ + n > b_.size()) {
            throw NifError("read past end of data");
        }
    }
    std::span<const std::uint8_t> b_;
    std::size_t p_;
};

class NifFile {
public:
    static NifFile Parse(std::vector<std::uint8_t> bytes);  // throws NifError

    std::uint32_t version = 0;
    std::uint32_t userVersion = 0;
    std::uint32_t bsVersion = 0;
    std::array<std::string, 4> exportInfo;  // author, process script, export script, max filepath (without NUL)
    std::vector<std::string> types;
    std::vector<std::uint16_t> typeIndex;
    std::vector<std::uint32_t> sizes;
    std::vector<std::size_t> offsets;
    std::vector<std::string> strings;
    std::uint32_t maxStringLength = 0;
    std::vector<std::int32_t> roots;
    std::size_t end = 0;  // offset after the footer
    std::vector<std::uint8_t> data;

    std::size_t BlockCount() const noexcept { return offsets.size(); }
    const std::string& BlockType(std::int32_t i) const;
    bool Valid(std::int32_t ref) const noexcept { return ref >= 0 && static_cast<std::size_t>(ref) < offsets.size(); }
    std::span<const std::uint8_t> Block(std::int32_t i) const;
    ByteReader BlockReader(std::int32_t i) const { return ByteReader(Block(i)); }
    const std::string& String(std::int32_t idx) const noexcept;
};

struct ObjectNet {
    std::int32_t name = -1;
    std::vector<std::int32_t> extras;
    std::int32_t controller = -1;
};
ObjectNet ReadObjectNet(ByteReader& r);

struct AVObject {
    ObjectNet net;
    std::uint32_t flags = 0;
    Transform xf;
    std::int32_t collision = -1;
};
AVObject ReadAVObject(ByteReader& r);

bool IsNodeType(std::string_view type) noexcept;
bool IsShapeType(std::string_view type) noexcept;

// The scene and collision walks recurse once per node level and throw NifError past this depth. No real mesh comes near it
// (a deep bone chain has a few dozen levels); a file that goes deeper would otherwise overflow the stack.
inline constexpr int kMaxNodeDepth = 128;

struct NodeInfo {
    AVObject av;
    std::vector<std::int32_t> children;
};
NodeInfo ReadNode(const NifFile& f, std::int32_t block);

struct TriShapeInfo {
    AVObject av;
    std::array<float, 3> centre{};
    float radius = 0.0f;
    std::int32_t skin = -1, shader = -1, alpha = -1;
    std::uint64_t vdesc = 0;
    std::uint32_t ntris = 0;
    std::uint16_t nverts = 0;
    std::uint32_t dataSize = 0;
    std::span<const std::uint8_t> vertices;   // nverts * vertex size bytes (empty when data size is 0)
    std::span<const std::uint8_t> triangles;  // ntris * 6 bytes
    bool meshLod = false;
    std::array<std::uint32_t, 3> lodSizes{};  // BSMeshLODTriShape only
};
TriShapeInfo ReadTriShape(const NifFile& f, std::int32_t block);

struct ShaderInfo {
    char kind = 0;  // 'L' BSLightingShaderProperty, 'E' BSEffectShaderProperty
    std::int32_t block = -1;
    std::uint32_t shaderType = 0;
    std::string name;
    std::uint32_t flags1 = 0, flags2 = 0;
    std::int32_t textureSet = -1;
    std::string wetMaterial;
    float grayscaleToPaletteScale = 0.0f;
    // Layout inside the block, for copying: bytes from tailStart to the end follow the controller ref.
    std::size_t tailStart = 0;
    std::size_t textureSetOffset = 0;  // lighting: absolute offset in the block of the texture set ref
    std::size_t wetOffset = 0;         // lighting: absolute offset of the wet material string index
    std::size_t backlightOffset = 0;   // lighting: absolute offset of the backlight power (0 when absent)
    std::size_t grayscaleOffset = 0;   // lighting: absolute offset of the grayscale to palette scale
    std::size_t typeTailOffset = 0;    // lighting: absolute offset of the shader type specific bytes (after the wetness block)
};
ShaderInfo ReadShader(const NifFile& f, std::int32_t block);

struct AlphaInfo {
    std::uint16_t flags = 0;
    std::uint8_t threshold = 0;
};
AlphaInfo ReadAlpha(const NifFile& f, std::int32_t block);
std::vector<std::string> ReadTextureSet(const NifFile& f, std::int32_t block);

struct SceneShape {
    std::int32_t block = -1;
    std::string type;
    std::string name;
    std::vector<std::string> path;  // names of the ancestor nodes, root first
    Transform world;        // parent world * shape local
    Transform belowRoot;    // the same without the root node's own transform
    std::vector<Transform> chain;  // the local transforms below the root, outermost first (the shape's own last); empty for a root shape
    TriShapeInfo shape;
    std::optional<ShaderInfo> shader;
    // Odd source shapes that must not leak into a static chunk.
    bool skinned = false;     // skin instance ref or skinned vertex desc
    bool billboard = false;   // below an NiBillboardNode (camera facing)
    bool controlled = false;  // a controller on the shape or one of its ancestor nodes (animated transform)
    // App-culled: NiAVObject flag bit 0 on the shape or on one of its ancestor nodes below the model root. The engine does not
    // draw it. The model root's own flag does not count: the engine sets and clears it on a reference's root when it disables
    // and enables the reference, so a root that is hidden in the file is drawn once the reference is enabled.
    bool hidden = false;
    // The outermost BSLeafAnimNode on the path from the root (the root itself included), -1 when none. The CK queues such a
    // subtree whole and combines it after every other shape of the key (FUN_140D42600 / FUN_140D40D30).
    std::int32_t leafNode = -1;
};
// Every shape reachable from the roots with its world transform (product of the node transforms).
std::vector<SceneShape> WalkScene(const NifFile& f);

// A node or shape with a bhkNPCollisionObject (collision object -> bhkPhysicsSystem with a Havok packfile blob).
struct CollisionNode {
    std::int32_t node = -1;
    std::string name;
    bool root = false;       // the model root carries the collision
    Transform belowRoot;     // node chain below the model root, this node's own transform included (identity for root)
    std::vector<Transform> chain;  // the local transforms below the root, this node's own last; empty for the root
    std::int32_t collision = -1;
    std::uint16_t flags = 0;
    std::uint32_t body = 0;
    std::int32_t physics = -1;
    std::span<const std::uint8_t> blob;  // bhkPhysicsSystem binary data (into the NifFile bytes)
};
std::vector<CollisionNode> WalkCollision(const NifFile& f);

struct PackedInstance {
    float paletteScale = 0.0f;
    std::array<float, 9> r{};
    std::array<float, 3> t{};
    float s = 1.0f;
    std::array<float, 4> bound{};
};

struct PackedObject {
    std::uint32_t nverts = 0;
    std::uint32_t lodLevels = 0;
    std::array<std::uint32_t, 3> triCount{};
    std::array<std::uint32_t, 3> triOffset{};
    std::vector<PackedInstance> instances;
    std::uint64_t vdesc = 0;
    std::span<const std::uint8_t> vertices;   // non-shared only
    std::span<const std::uint8_t> triangles;  // non-shared only
};

struct PackedExtra {
    bool shared = false;
    std::string name;
    std::uint64_t vdesc = 0;
    std::uint32_t nverts = 0, ntris = 0, unknown1 = 0, unknown2 = 0;
    std::vector<std::uint64_t> ids;  // shared only
    std::vector<PackedObject> objects;
};
PackedExtra ReadPackedExtra(const NifFile& f, std::int32_t block);  // requires the block to be consumed exactly

// A transform interpolator's value (Gamebryo NiQuatTransform): translation, rotation quaternion (w, x, y, z) and scale. A channel
// counts only when its flag is set: the interpolator has keys for it or a valid default (Gamebryo marks an undriven channel with
// -FLT_MAX), otherwise the node keeps its own value.
struct QuatTransform {
    std::array<float, 3> t{};
    std::array<float, 4> q{1.0f, 0.0f, 0.0f, 0.0f};
    float s = 1.0f;
    bool hasT = false, hasR = false, hasS = false;
};

// One node a sequence drives with a NiTransformInterpolator, and that interpolator's value at the time asked for.
struct SequencePose {
    std::string node;
    QuatTransform pose;
    // The rotation keys are XYZ (Euler) float keys: euler holds the three angles (radians) at the time, hasR stays false; the
    // engine turns them into a matrix (NiMatrix3::FromEulerAnglesXYZ) and that into the interpolator's quaternion.
    bool xyzRotation = false;
    std::array<float, 3> euler{};
    bool between = false;      // the time falls between two keys of a channel: a linear blend stands in (GUESS)
};

// The NiControllerSequence named `sequence` of a NiControllerManager block (FO4 layouts, nif.xml for 20.2.0.7 / BS 130):
// every controlled block whose interpolator is a NiTransformInterpolator, evaluated at the sequence's start time (atStart) or
// stop time (keys clamped at the first and last key). Empty when the block is not a NiControllerManager or has no such
// sequence. Throws NifError on a block that does not read.
std::vector<SequencePose> ReadSequencePose(const NifFile& f, std::int32_t manager, std::string_view sequence, bool atStart);

}  // namespace fobj::bake
