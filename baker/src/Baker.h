// Faster Objects baker: bake plans, the Creation Kit chunk grouping rules and the _OC.nif chunk writer.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include "Ba2.h"
#include "Geometry.h"
#include "Havok.h"
#include "Json.h"
#include "Material.h"
#include "Nif.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace fobj::bake {

// Thrown by GroupKey and CollectCollision for source data a bake must not combine: a drawn shape without a lighting or effect
// shader, a kept collision blob the Havok reader cannot parse. Raised before any file is made. It says the cell is refused and
// stays as the game has it; it is never a fault of the baker (the same sources always refuse the same way).
class BakeRefusal : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// ---- plan ----------------------------------------------------------------------------------------------------------
struct PlanSwap {
    std::string to;      // normalised target ("materials/...")
    std::string toRaw;   // target as written in the MSWP SNAM (relative to Materials\)
    std::optional<float> colorRemap;  // MSWP CNAM
};

// One MSWP substitution; "from" may hold '*' wildcards ('*' in the target takes the matched text).
struct SwapEntry {
    std::string from;  // normalised BNAM
    PlanSwap swap;
    std::vector<std::string> pieces;  // "from" split at '*' (wildcard entries only)
};
using SwapList = std::vector<SwapEntry>;  // one MSWP record

// Applies an ordered MSWP chain (part base MODS, SCOL MODS, ref XMSP) to a normalised material (an exact entry of an MSWP
// wins, the last one, else its first matching wildcard entry). nullopt when nothing applies.
//  - A reference's own model (sequential false): each MSWP is tried on the source material first and, when it has no entry
//    for it, on the result so far; vanilla RockCliff01_Coast with a dry base swap and a wet reference swap is wet.
//  - A static collection's part (sequential true): each MSWP sees only the material the earlier ones left. The CK draws the
//    part as its combined model meshes/scol/<plugin>/cm<form>.nif holds it, with the part bases' swaps already applied and
//    renamed, so the reference's swap no longer finds the source name: vanilla keeps RockCoastCluster02's dry coastcliff01
//    under a wet reference swap (CM00097717.nif: a 1,590-vertex CoastCliff01 shape; 22 coast keys, census 12 Nov 2026).
std::optional<PlanSwap> ApplySwapChain(const std::vector<SwapList>& chain, const std::string& material, bool sequential = false);

struct PlanPart {
    std::string model;  // archive path, "meshes/..."
    Transform xf;       // ref placement (and SCOL part placement for SCOL refs)
    bool hidden = false;  // hidden-from-local-map flag 0x200 on the ref or the part's base
    std::string edid;                 // EDID of the part's base (names root-node collision in the HavokRoot)
    std::optional<float> colorRemap;  // base MODC
    std::optional<std::array<float, 2>> leaf;  // base STAT DNAM leaf amplitude, leaf frequency
    std::unordered_map<std::string, PlanSwap> swaps;  // resolved exact swaps: normalised source material -> swap
    std::vector<SwapList> swapChain;  // ordered MSWP chain with wildcards; used instead of swaps when present
};

struct PlanRef {
    std::uint32_t ref = 0;
    std::string type;     // base record type (informational), e.g. "STAT", "SCOL", "ACTI"
    bool keep3d = false;  // the ref keeps its own 3D at runtime (non-STAT/SCOL); carried to the manifest
    std::string edid;            // base EDID
    std::string collisionModel;  // SCOL refs: the SCOL's own combined model (meshes/scol/...cm*.nif)
    bool noCollision = false;    // the ref keeps its own 3D and with it its collision: none of it goes in the HavokRoot
    double refScale = 1.0;       // the ref's own XSCL (plan "ref_scale"): SCOL parts are cloned with the part scale, then with this
    // Plan "ck_rank": the ref's place in the CK's processing order of its cell (ascending; the CK walks the cell's reference
    // array backwards). Absent: plan order.
    std::optional<std::int64_t> ckRank;
    std::vector<PlanPart> parts;
};

struct PlanKey {
    std::uint32_t key = 0;
    std::vector<PlanRef> refs;
};

struct PlanCell {
    std::uint32_t cell = 0;
    std::string dir;  // output subfolder ("" for Fallout4.esm naming, else e.g. "dlccoast.esm")
    std::vector<PlanKey> keys;
};

struct Plan {
    std::vector<std::string> archives;  // load order, later wins
    std::string dataRoot;               // optional loose Data root; its meshes/ and materials/ win over archives
    std::string scaledCache;            // optional folder of engine-scaled collision (census havokscale output)
    std::vector<PlanCell> cells;
};

Plan LoadPlan(const Json& doc);  // throws JsonError

// ---- material names --------------------------------------------------------------------------------------------------
// norm_mat of the parity tools: lower case, forward slashes, anything before "materials\" dropped.
std::string NormalizeMaterial(std::string_view s);

// ---- sources ---------------------------------------------------------------------------------------------------------
struct SourceMesh {
    std::string status;  // "ok", "missing", "error: ..."
    std::shared_ptr<NifFile> nif;
    std::vector<SceneShape> shapes;
    bool leafAnimRoot = false;  // root block is a BSLeafAnimNode
    SourceIdentity identity;
    std::vector<CollisionNode> collision;
    std::vector<std::optional<HavokSummary>> collisionSummary;  // per collision node (nullopt: unreadable packfile)
};

// Every source file a bake consulted, whether or not the cache already held it, with what it resolved to. An empty origin
// means it resolved nowhere: a file that appears there later changes the result too.
struct SourceRecorder {
    std::map<std::string, SourceIdentity> seen;
    std::map<std::string, std::string> unreadable;  // it exists and could not be read or parsed: why. The bake is not what the game shows.
    void Note(const std::string& name, const SourceIdentity* id) {
        SourceIdentity& row = seen[name];
        if (id) {
            row = *id;
        }
        row.path = name;
    }
};

class SourceCache {
public:
    explicit SourceCache(ArchiveSet& archives) : archives_(archives) {}
    const SourceMesh& Get(const std::string& model);
    void SetRecorder(SourceRecorder* recorder) noexcept { recorder_ = recorder; }
    void Clear() {
        cache_.clear();
        bytes_ = 0;
    }
    std::size_t Bytes() const noexcept { return bytes_; }

private:
    ArchiveSet& archives_;
    std::unordered_map<std::string, std::unique_ptr<SourceMesh>> cache_;
    std::size_t bytes_ = 0;
    SourceRecorder* recorder_ = nullptr;
};

// Materials by normalised path ("materials/..."); nullptr when missing or unreadable.
class MaterialCache {
public:
    explicit MaterialCache(ArchiveSet& archives) : archives_(archives) {}
    const Material* Get(const std::string& material);
    const SourceIdentity* Identity(const std::string& material) const;  // after Get; nullptr when not found
    // The root material a BGSM takes unset wetness values from: its own, or the engine's default when it names none.
    const Material* Root(const Material& material);
    static std::string RootName(const Material& material);  // normalised, without the "materials/" prefix when the file has none
    const Material* Cached(const std::string& material) const;  // after Get; nullptr when not found
    void SetRecorder(SourceRecorder* recorder) noexcept { recorder_ = recorder; }

private:
    struct Entry {
        std::optional<Material> material;
        std::optional<SourceIdentity> identity;
        std::string unreadable;  // it exists and could not be read or parsed: the game reads it, a bake without it is not the game's picture
    };
    ArchiveSet& archives_;
    std::unordered_map<std::string, Entry> cache_;
    SourceRecorder* recorder_ = nullptr;
};

// ---- chunks ----------------------------------------------------------------------------------------------------------
struct ChunkSpec {
    char kind = 0;  // 'L' lighting, 'E' effect, 0 no shader
    std::string material;  // normalised, after swaps
    bool colors = false;       // vertex desc colour attribute (vdesc >> 49 & 1)
    bool vertexAlpha = false;  // source shader flags 1 bit 3
    bool alphaProperty = false;  // source NiAlphaProperty (KeyMode::Source) or final alpha property presence
    bool hidden = false;  // 0x200 on the ref or its base
    // Render-state key (KeyMode::RenderState): final lighting shader flags and, for shaders without a material file,
    // the source shader identity (texture paths; whole block for effect shaders).
    std::uint32_t flags1 = 0, flags2 = 0;
    std::int64_t alphaState = -1;  // final alpha property: -1 none, else flags | threshold << 16
    std::string identity;
    // The source vertex desc (every bake: a chunk never mixes descs), and with BakeOptions::ckCompat only, else left empty, the
    // material's content ("H" + CRC-32 of the material file, or "N" + the NIF shader's own content when there is no readable file).
    std::uint64_t vdesc = 0;
    std::string materialKey;
    // ckCompat only, for a lighting shape whose material a swap replaced (BSShaderData::SetupShaderFlags with isSwap, OG 0x1427BE080):
    // the decal and dynamic-decal flags it keeps from its original material, and whether the new material's blending is dropped
    // (BSShaderData::ApplyMaterialData: a swapped-in lighting material blends only when it is a decal itself).
    std::uint32_t swapDecal = 0;
    bool swapDecalSet = false;
    bool swapNoBlend = false;
    auto operator<=>(const ChunkSpec&) const = default;
};

// BSMeshCombiner::CanCombine (OG 0x14283B940, CK 0x142C736B0) on two specs made with ckCompat: same shader kind, identical
// vertex desc, same material content, same final alpha state, and every shader flag equal except bit 41 (flags 2 bit 9).
bool CkCompatible(const ChunkSpec& a, const ChunkSpec& b) noexcept;

struct ChunkInstance {
    Transform xf;  // world transform of the shape instance
    float paletteScale = 0.0f;
    std::uint32_t ref = 0;
    std::uint32_t variant = 0;  // Chunk::variants index: the spec and shader name this shape gives its chunk when it comes first
};

struct ChunkObject {
    const SourceMesh* mesh = nullptr;
    const SceneShape* shape = nullptr;
    std::string model;
    std::string material;  // the object's own material after swaps (ckCompat can combine several in one chunk)
    std::vector<ChunkInstance> instances;
};

struct Chunk {
    ChunkSpec spec;
    std::string materialName;  // written shader name (source name, or Materials\ + swap target)
    std::vector<ChunkObject> objects;
    std::map<std::tuple<std::string, std::int32_t, std::string>, std::size_t> objectIndex;
    std::uint32_t nverts = 0;
    std::uint64_t ntris = 0;
    std::array<float, 2> leaf{};  // packed extra unknown floats: leaf amplitude / frequency of a BSLeafAnimNode source
    bool leafSet = false;
    bool ckLeaf = false;  // ckLeafDefer: the CK entry's leaf flag (its shapes come from a BSLeafAnimNode subtree; leaf = its params)
    // The shape whose shader the chunk is drawn with (the first shape walked into it); null: objects.front()'s.
    const SourceMesh* firstMesh = nullptr;
    const SceneShape* firstShape = nullptr;
    float firstPalette = 0.0f;  // that shape's palette scale: the shader's grayscale slot (when firstShape is set)
    // ApplyChunkOrder: the existing file's spelling of this chunk's texture names (OrderChunk::textures); the writer takes each one that
    // equals its own name but for letter case.
    std::vector<std::string> textureSpelling;
    // ApplyChunkOrder: the existing file's lighting shader for this chunk (OrderChunk::lightingType / lightingTail). The writer takes
    // its material values when both shaders make the same engine material hash (TakeSharedMaterialValues).
    std::uint32_t orderLightingType = 0;
    std::vector<std::uint8_t> orderLightingTail;
    // Every distinct spec and shader name among the chunk's shapes, with the first shape that had it ([0]: the chunk's own first
    // shape). ApplyChunkOrder takes the chunk's shader from here when the existing file names another of them.
    struct Variant {
        ChunkSpec spec;
        std::string name;
        const SourceMesh* mesh = nullptr;
        const SceneShape* shape = nullptr;
        float palette = 0.0f;
    };
    std::vector<Variant> variants;
};

// The CK's choice of chunk for one shape (BSMeshCombiner::AddTriShape, OG 0x14283B090, CK 0x142C72C00): the existing chunks
// are searched from the NEWEST to the oldest and the first one takes the shape that is compatible with its first shape
// (CkCompatible), has the same leaf state (both without a leaf node, or both with one whose amplitude and frequency are
// within 1e-4), and has room: chunk verts + shape verts < 65,535 (countVerts false: no room test, the LOD 1/2 lists).
// A spec made without ckCompat (empty material key) is compared whole instead. Returns chunks.size() for "start a new
// chunk at the end".
std::size_t CkFitChunk(const std::vector<Chunk>& chunks, const ChunkSpec& spec, const std::optional<std::array<float, 2>>& leaf,
                       std::uint32_t nverts, bool countVerts = true);

// One per-ref collision entry of the _OC HavokRoot: a NiNode at the instance transform with a bhkNPCollisionObject
// whose bhkPhysicsSystem is a copy of the source system (shared by the entries of one source system and instance).
struct CollisionEntry {
    std::string name;
    Transform xf;
    std::uint16_t flags = 0;
    std::uint32_t body = 0;
    std::size_t physics = 0;  // index into the key's physics systems
    std::uint32_t ref = 0;
};

struct CollisionSet {
    std::vector<CollisionEntry> entries;
    std::vector<std::vector<std::uint8_t>> physics;  // physics system blobs as written
    bool Empty() const noexcept { return entries.empty(); }
};

struct BakeStats {
    std::map<std::string, std::uint64_t> counters;
    void Add(const std::string& k, std::uint64_t n = 1) { counters[k] += n; }
};

// Which source NIF transforms go into an instance: the node chain below the model root (the root's own transform is
// replaced by the ref placement, as the engine does), the full chain including the root, or none (ref placement only).
enum class ShapeTransform { SkipRoot, Full, None };

// Chunk key: the final render state of each shape (shader flags and alpha after the BGSM is applied, source shader
// identity when there is no material file), or the source-side parity key (source alpha property presence).
enum class KeyMode { RenderState, Source };

// One physics system a bake wanted at a scale other than 1.
struct ScaledUse {
    std::string key;   // ScaledCollisionKey()
    bool hit = false;  // the scaled cache held it; else the unscaled source went into the file
    float scale = 1.0f;
    float thenScale = 1.0f;  // a second clone with this scale (SCOL part of a scaled ref); 1: one clone
    std::vector<std::uint8_t> source;  // misses only: the unscaled packfile, what the engine would have to scale
};

// Material fields outside the CK's compatibility hash (measured: vanilla combines material files that differ only in these).
inline constexpr std::uint32_t kCkIgnorePalette = 1, kCkIgnoreHair = 2, kCkIgnoreSmooth = 4, kCkIgnoreSpecular = 8, kCkIgnoreSpecMult = 16;
// Instead of the measured list: the engine's own material hash (BSLightingShaderMaterialBase::ComputeCRC32, read 11 Nov 2026): the
// material type, UV offset and scale, the file names of the diffuse, normal, glow, smooth/spec and greyscale textures, the clamp mode
// and 19 values rounded to whole numbers (some multiplied by 100 first). CkBgsmKeyExact / CkShaderKeyExact.
inline constexpr std::uint32_t kCkMatExact = 32;

struct BakeOptions {
    std::uint32_t vertexCap = 0xFFFF;
    bool firstFit = false;  // vertex cap: only the last chunk of the spec (vanilla fill points depend on CK ref order)
    ShapeTransform shapeTransform = ShapeTransform::SkipRoot;
    KeyMode keyMode = KeyMode::RenderState;
    bool verify = true;  // re-read each written file with the reader and check it against the chunk model
    bool materialShaders = true;  // fill lighting shader fields, flags and texture set from the BGSM, as the CK does
    bool fadeNodeRoot = false;    // root BSFadeNode (as plugin-made precombines) instead of the vanilla NiNode
    bool collision = true;        // per-ref HavokRoot collision (CK rule) in the _OC.nif
    bool stripMotion = true;      // make collision bodies static as the CK does (drop hknpMotionCinfo data)
    // Engine-produced scaled collision (census "havokscale"): <dir>/<key>.bin, key = ScaledCollisionKey(). Empty: none.
    std::string scaledCache;
    std::vector<ScaledUse>* scaledUses = nullptr;  // when set: every scaled system this bake asked for
    // Every ref's collision goes in the _OC HavokRoot: for a cell whose _physics.nif does not exist, or no longer fits.
    bool keepAllCollision = false;
    bool excludeOdd = true;       // leave billboard and animated (controller) shapes out; skinned shapes always are
    // Leave app-culled shapes out in every mode: NiAVObject flag bit 0 on the shape or on a node above it, below the model root.
    // The engine does not draw them and the CK does not combine them; baked, they would be drawn. The root's own flag is not
    // looked at (the engine switches it with the reference): a model is never left out whole for it. Off only for comparisons
    // (fobj_bake --keep-hidden).
    bool excludeHidden = true;
    // Creation Kit chunk order (fobj_bake --ck-order sets all, --ck <list> some): the CK's shape stream, compatibility test,
    // fit and object order, so that a re-baked cell keeps every chunk at the previs id the vanilla previs was made for
    // (id index = place in the cell's fade-node list: keys in XCRI order, then chunks in file order). Off: plan order, the
    // render-state key and the last-chunk fit.
    bool ckRefOrder = false;   // refs in the plan's ck_rank order (the CK walks the cell's reference array backwards)
    bool ckLeafDefer = false;  // BSLeafAnimNode subtrees after all other shapes of the key, chunks split by leaf amp / freq
    bool ckFit = false;        // newest compatible chunk with room first; room = chunk verts + shape verts < 65,535
    bool ckCompat = false;     // CanCombine: exact vertex desc, material content, alpha state, shader flags except bit 41
    bool ckObjects = false;    // objects keyed by source geometry only (model + shape), the CK's renderer data pointer
    bool ckCulled = false;     // leave shapes with their own app-culled flag out, as AddTriShape does (excludeHidden already covers them)
    bool ckMarkerName = false; // editor marker test on the shape's own name only (the CK's), not on its ancestor nodes
    std::uint32_t ckMatIgnore = 0;  // kCkIgnore*: material fields the compatibility test does not look at
    // With an existing file's order (ApplyChunkOrder): a lighting chunk whose shader makes the same engine material hash as the file's
    // chunk takes the file's material values (the CK's session-wide material sharing, TakeSharedMaterialValues).
    bool sharedMaterialValues = true;
    int ckScolOrder = 0;  // order of a SCOL ref's parts: 0 plan (record order), 1 reversed, 2 groups of one base reversed, 3 reversed inside each group
};

// The key's refs in the order the bake walks them: plan order, or with ckRefOrder ascending ck_rank (refs without one last).
std::vector<const PlanRef*> RefsInOrder(const PlanKey& key, const BakeOptions& opt);
// A ref's parts in the order the bake walks them (BakeOptions::ckScolOrder for SCOL refs).
std::vector<const PlanPart*> PartsInOrder(const PlanRef& ref, const BakeOptions& opt);

// Groups every drawable source shape of the key's refs into chunks (CK rules).
std::vector<Chunk> GroupKey(const PlanKey& key, SourceCache& sources, MaterialCache& materials, const BakeOptions& opt,
                            BakeStats& stats);
// Each object's instances in a fixed order of their refs (a mix of the form id; the parts of one ref keep their order). Chunks,
// objects and vertex counts stay as GroupKey made them. The runtime's bakes, before the file is written.
void OrderInstances(std::vector<Chunk>& chunks);

// The order of an existing precombined file of the same cell and key (fobj_bake --vanilla-order). The CK walks a static
// collection's parts in an order that depends on its memory (census 12 Nov 2026: 4,470 of 4,483 keys whose chunks differ only in
// order), and a merged chunk is named after its first shape. Owner's rule: use the vanilla order unless a measured better one
// exists. Keeping every chunk at its vanilla place also keeps the vanilla previs ids (keys in XCRI order, then chunks in file order).
struct OrderInstance {
    std::uint32_t nverts = 0;  // of the instance's object
    std::array<std::uint32_t, 3> tris{};  // of the instance's object, per LOD level
    std::array<float, 3> t{};
    std::array<float, 9> r{};
    std::array<float, 3> boundCentre{};  // the instance's bound centre: the source shape's bound centre placed by the instance
};
struct OrderChunk {
    std::string shader;  // the chunk's shader name in the file
    // Texture names as the file spells them: a lighting chunk's texture set (10 slots), an effect chunk's source, greyscale, env map,
    // normal and env mask textures. Empty when the chunk has neither.
    std::vector<std::string> textures;
    std::vector<std::vector<OrderInstance>> objects;  // per object, its instances in file order
    // A lighting chunk's shader type and its bytes after the controller ref (flags 1 first); empty for other chunks.
    std::uint32_t lightingType = 0;
    std::vector<std::uint8_t> lightingTail;
};
// Chunks of a precombined _OC file in file order. Empty when it cannot be read or holds no packed chunk.
std::vector<OrderChunk> ReadChunkOrder(const std::vector<std::uint8_t>& ocNif);
// Puts the chunks, each chunk's objects and each object's instances in the order of `order`: every instance is looked up there by
// vertex count and position (nearest within 0.5 units, each found instance used once). Instances go by their place in the file
// (chunk, object, instance), objects by their first instance, chunks by their first object; what is not found keeps its order
// after what is. A chunk is drawn with the shader of the first shape the CK walked into it, which the file's object order does not
// tell (the CK's objects are not in walk order: taking the first object's shader made 144 of 5,761 keys differ in name on the 115
// cells, against 11): when one of the chunk's shapes has the file chunk's shader name, the chunk takes that shape's spec and name,
// else it keeps its own.
void ApplyChunkOrder(std::vector<Chunk>& chunks, const std::vector<OrderChunk>& order, BakeStats& stats);

// The HavokRoot entries of an existing _OC file in file order (name, translation). Empty when it has none or cannot be read.
struct OrderEntry {
    std::string name;
    std::array<float, 3> t{};
};
std::vector<OrderEntry> ReadCollisionOrder(const std::vector<std::uint8_t>& ocNif);
// Puts the collision entries in the order of `order`: each entry is looked up by name (letter case aside) and position (nearest within
// 0.5 units, each file entry used once) and takes the file's spelling; what is not found keeps its order after what is. The writer places each physics system after the first entry
// that uses it, so the systems follow. 115 cells: 152 of 1,452 keys with collision held the vanilla entries in another order, all with
// a static collection (the CK's part order, as for the chunks).
void ApplyCollisionOrder(CollisionSet& collision, const std::vector<OrderEntry>& order, BakeStats& stats);

// Cache key of an engine-scaled physics system: "<source file CRC-32>_<bhkPhysicsSystem block>_<scale float bits>", hex
// upper case (e.g. 0011AABB_5_3F0A3D71). The clone chain follows the CK (lab run hs-01, byte equal on 716 of 716): a STAT ref
// one clone with the ref scale, a SCOL part of a ref at scale 1 one clone with the part scale, a SCOL part of a ref at another
// scale the part scale first and then the ref scale, keyed "<crc>_<block>_<part scale bits>-<ref scale bits>".
std::string ScaledCollisionKey(std::uint32_t sourceCrc, std::int32_t physicsBlock, float scale);
std::string ScaledCollisionKey(std::uint32_t sourceCrc, std::int32_t physicsBlock, float partScale, float refScale);

// The lighting shader material class the engine builds for a flag set (BSShaderData::SetupDataLightingShader 0x1427BE6F0):
// eye 16, environment map 1 (flags 1 bit 7), glow map 2 (flags 2 bit 6), face 4 (flags 1 bit 10), skin tint 5 (bit 21), hair
// tint 6 (bit 18), multi-layer parallax 11 (flags 2 bit 24), else 0. The serialized type must be this class: the renderer
// picks its technique from the flags and reads the material as that class without looking at its type
// (MakeValidForRendering 0x1427CCB70 reads the cube map at +0xC0 of a 0xC0-byte type 0 material: the m3-ultrafixbaked crash).
std::uint32_t LightingTypeFromFlags(std::uint32_t flags1, std::uint32_t flags2) noexcept;
// Empty when a lighting shader's type and flags agree and it has no technique a static chunk cannot have; else why not.
std::string LightingShaderRuleError(std::uint32_t type, std::uint32_t flags1, std::uint32_t flags2);

// The CK's per-ref collision for a key (vanilla rule, see Baker.cpp): which refs keep their collision in the _OC
// HavokRoot instead of the cell's merged _physics.nif, with names, transforms, flags and the source physics systems.
CollisionSet CollectCollision(const PlanKey& key, SourceCache& sources, const BakeOptions& opt, BakeStats& stats);

// Serialises one _OC.nif for the chunks (non-shared packed geometry) and the collision set.
std::vector<std::uint8_t> WriteOcNif(std::uint32_t cell, std::uint32_t key, const std::vector<Chunk>& chunks,
                                     const CollisionSet& collision, MaterialCache& materials, const BakeOptions& opt,
                                     BakeStats& stats);

// A _physics.nif with a root node and nothing else: replaces a vanilla file whose merged collision no longer fits the refs.
std::vector<std::uint8_t> WriteEmptyPhysicsNif(std::uint32_t cell);

// Strict structural check of an _OC.nif: only whitelisted block types, every block reachable from the root, every
// block reference and string index in range, every block parsed to its exact size. Empty string when it passes.
std::string StrictCheckOcNif(const NifFile& f);
extern const char* const kOcBlockWhitelist[];

// Sidecar manifest of one _OC.nif (JSON): every planned ref with its keep3d flag and the (chunk, object, instance)
// indices of its baked shapes, so a runtime can cull exactly those shapes; plus the identity of every source mesh and
// material the file was built from, for cache invalidation.
std::string ManifestJson(const PlanCell& cell, const PlanKey& key, const std::string& file,
                         const std::vector<Chunk>& chunks, const CollisionSet& collision, SourceCache& sources,
                         const MaterialCache& materials);

// Re-reads a written file and checks it against the chunks; returns an empty string when it matches.
std::string VerifyOcNif(const std::vector<std::uint8_t>& bytes, const std::vector<Chunk>& chunks,
                        const CollisionSet& collision);

// Structural check of any _OC.nif (shared or not): counts and totals consistent, extras consumed exactly.
std::string CheckOcNif(const std::vector<std::uint8_t>& bytes, BakeStats& stats);

}  // namespace fobj::bake
