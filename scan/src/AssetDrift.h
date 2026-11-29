// Faster Objects FO4 scanner: precombines built from meshes that have been replaced since. A precombined _OC.nif holds copies of
// the shapes its builder read, and its _physics.nif the merged collision; a loose file or a later archive that replaces one of
// those meshes leaves the cell drawing (and colliding with) the old art. Model E (Classify.h) compares plugin records only, so it
// calls such a cell INTACT.
//
// Which meshes a build used comes from plugin data alone, no NIF is parsed: per ref of the build's XCRI its base's model, and for
// a static collection each part's model and the collection's own (its merged collision, the plans' collision_model). Whether one
// changed is the resolver's question: the file the game loads now against the copy the builder's archives held (the builder and
// its masters, as BuilderSet gives them, and always the official masters), and only different bytes count. Materials are not looked at here: the engine is
// believed to apply a material file when it loads the NIF (umbra Scene.h ApplyMaterialData, unverified in Ghidra), so a material
// replacer would already show on the old precombine.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "World.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace fobj::scan {

enum class AssetState : u8 {
    Same,      // the game loads the bytes the build was made from
    Replaced,  // the game loads other bytes
    Unknown,   // the builder's archives do not hold the file (a mod that shipped its meshes loose, or a missing model), or it could
               // not be read: nothing to compare, never counted as replaced
};

class AssetResolver {
public:
    virtual ~AssetResolver() = default;
    // `model`: "meshes/...", lower case, forward slashes, UTF-8 (as the plans and the archive index name it). `builder`: the file
    // whose build it is; `builderSet`: what that build could see, indexed by file (BuilderSet, plus the official masters).
    virtual AssetState Compare(const std::string& model, u32 builder, const std::vector<u8>& builderSet) = 0;
};

struct AssetDrift {
    bool found = false;  // the copy has an XCRI
    u32 refs = 0;        // distinct refs of the build
    u32 models = 0;      // distinct models those refs stand on
    u32 replaced = 0;    // of them, replaced
    u32 unknown = 0;     // of them, nothing to compare against
    u32 refsUsing = 0;   // refs that stand on a replaced model
    u32 firstRef = 0;    // the first such ref, for the log
    std::string first;   // its replaced model
};

// One pass over a world: verdicts are kept per (builder, model), so a model shared by thousands of cells is asked about once.
class AssetDriftCheck {
public:
    AssetDriftCheck(const World& world, AssetResolver& resolver) : w_(world), resolver_(resolver) {}
    // The build in `file`'s copy of `cell` (the XCRI the engine uses, or the lost one of a wiped cell).
    AssetDrift Cell(u32 cell, u32 file);
    // The meshes a ref with this base stands on in a precombine.
    const std::vector<std::string>& ModelsOf(u32 base);
    std::size_t Asked() const noexcept { return asked_; }

private:
    AssetState Verdict(u32 builder, const std::vector<u8>& set, const std::string& model);

    const World& w_;
    AssetResolver& resolver_;
    std::unordered_map<u32, std::vector<u8>> sets_;
    std::unordered_map<u32, std::vector<std::string>> models_;
    std::unordered_map<u32, std::unordered_map<std::string, AssetState>> verdicts_;
    std::size_t asked_ = 0;
};

// A base's model as the plans write it: "meshes/" + the model, forward slashes, lower case, UTF-8. Empty when it has none.
std::string MeshPathOf(const World& world, u32 base);

}  // namespace fobj::scan
