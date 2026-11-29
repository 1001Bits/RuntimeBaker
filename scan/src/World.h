// Faster Objects FO4 scanner: every plugin of a load order merged into flat tables with engine form ids, plus the indexes
// the rules need (versions of a ref in load order, refs of a cell per file, copies of a cell). Plain data: built on a
// worker thread, never touches an engine object.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "LoadOrder.h"
#include "Records.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fobj::scan {

// Open-addressing map u32 -> u32. Key 0 cannot be stored (form id 0 is never a real form).
class U32Map {
public:
    void Reserve(std::size_t entries);
    u32* Find(u32 key) noexcept;
    const u32* Find(u32 key) const noexcept { return const_cast<U32Map*>(this)->Find(key); }
    u32& Insert(u32 key);  // the existing value, or a new one holding 0
    std::size_t Size() const noexcept { return size_; }
    std::size_t Bytes() const noexcept { return (keys_.size() + values_.size()) * sizeof(u32); }
    template <class F>
    void ForEachValue(F&& f) {
        for (std::size_t i = 0; i < keys_.size(); ++i) {
            if (keys_[i]) f(keys_[i], values_[i]);
        }
    }

private:
    void Grow();
    std::vector<u32> keys_, values_;
    std::size_t mask_ = 0, size_ = 0;
};

// An XCRI subrecord as the census reads it: count of mesh keys, count of words (2 per ref), the keys, then (ref, key).
struct XcriView {
    const u32* raw = nullptr;
    u32 meshes = 0;    // first word
    u32 words = 0;     // second word
    u32 keyCount = 0;  // keys actually present
    u32 refCount = 0;  // pairs actually present
    bool lenOk = false;
    bool Valid() const noexcept { return raw != nullptr; }
    u32 Key(u32 i) const noexcept { return raw[2 + i]; }
    u32 PairRef(u32 i) const noexcept { return raw[2 + meshes + 2 * i]; }
    u32 PairKey(u32 i) const noexcept { return raw[2 + meshes + 2 * i + 1]; }
};
XcriView ParseXcri(const u32* raw, u32 bytes) noexcept;

struct WorldFile {
    std::string name;   // as the load order writes it, UTF-8
    std::string lower;
    std::filesystem::path path;
    PluginHeader header;
    PluginIdentity identity;
    std::vector<int> masterFiles;  // list index of each master (-1 when missing or later in the order)
    bool vanilla = false;
};

class World {
public:
    std::vector<WorldFile> files;
    FormMap forms;
    std::vector<std::string> loadErrors;

    // merged tables (engine ids), in load order then record order
    std::vector<RefRec> refs;
    std::vector<CellRec> cells;
    std::vector<LandRec> lands;
    std::vector<BaseRec> bases;
    std::vector<ScolPartRec> parts;
    std::vector<MswpRec> mswp;
    std::vector<MswpSub> mswpSubs;
    std::vector<WorldRec> worlds;
    std::vector<LctnRec> lctn;
    std::vector<u32> cobj;       // sorted, unique after Finish()
    std::vector<LinkRec> links;
    std::vector<PrmRec> prm;
    std::vector<RmrRec> rmr;
    std::vector<LrmRec> lrm;
    std::vector<PodRec> pod;
    std::vector<u32> xcri, xpri;
    std::vector<float> floats;
    std::vector<char> strings{'\0'};
    std::vector<u32> badCells;   // sorted after Finish()
    u32 badRecords = 0;

    // ---- building ----
    // Maps one plugin's extract (local ids) to engine ids and appends it. Its references are the tail of `refs` starting at
    // refStart and are mapped in place. `file` indexes `files`.
    void Append(std::size_t file, PluginExtract&& extract, std::size_t refStart);
    // Builds every index; call once after the last Append.
    void Finish();

    // ---- queries ----
    std::string_view Str(u32 off) const noexcept { return std::string_view(strings.data() + off); }
    int FileOfForm(u32 id) const noexcept { return forms.FileOf(id); }

    // A cell id's copies in load order: indexes into `cells`.
    std::span<const u32> CopiesOf(u32 cell) const noexcept;
    // Every distinct cell id, in first-seen order.
    const std::vector<u32>& CellIds() const noexcept { return cellIds_; }

    // Calls f(recordIndex) for each version of a ref id in load order.
    template <class F>
    void ForEachVersion(u32 ref, F&& f) const {
        const u32* slot = versionStart_.Find(ref);
        if (!slot) return;
        for (const u32* p = versionOrder_.data() + *slot;; ++p) {
            f(*p & 0x7FFFFFFFu);
            if (*p & 0x80000000u) break;
        }
    }
    // Index of the winning (last) version, or -1 when the ref exists nowhere.
    i32 WinnerOf(u32 ref) const noexcept {
        const u32* slot = versionStart_.Find(ref);
        if (!slot) return -1;
        const u32* p = versionOrder_.data() + *slot;
        while (!(*p & 0x80000000u)) ++p;
        return static_cast<i32>(*p & 0x7FFFFFFFu);
    }

    // Reference records placed in a cell's groups, ascending (grouped by file, then record order).
    std::span<const u32> ChildrenOf(u32 cell) const noexcept;
    std::span<const u32> ChildrenOf(u32 cell, u32 file) const noexcept;

    // Lands of a cell in load order: indexes into `lands`.
    std::span<const u32> LandsOf(u32 cell) const noexcept;

    // A base id's versions in load order, one per file (that file's last record): indexes into `bases`.
    std::span<const u32> BaseVersions(u32 base) const noexcept;
    const BaseRec* BaseWinner(u32 base) const noexcept {
        const auto v = BaseVersions(base);
        return v.empty() ? nullptr : &bases[v.back()];
    }
    // The winner's model; when the winner has none, the last earlier version that has one (the key and plan rules).
    std::string_view BaseModel(u32 base) const noexcept;

    bool IsCraftable(u32 base) const noexcept;  // a COBJ creates it
    bool IsBadCell(u32 cell) const noexcept;

    const MswpRec* Mswp(u32 id) const noexcept;
    // A material swap id's records in load order: indexes into `mswp`.
    std::span<const u32> MswpVersions(u32 id) const noexcept;
    // Some later record of this swap substitutes other materials than an earlier one (a build may hold the old ones).
    bool MswpEdited(u32 id) const noexcept { return std::binary_search(mswpEdited_.begin(), mswpEdited_.end(), id); }
    bool AnyMswpEdited() const noexcept { return !mswpEdited_.empty(); }
    // Both records substitute the same materials (names compared without case, either slash).
    bool SameSwap(const MswpRec& a, const MswpRec& b) const noexcept;
    std::string WorldName(u32 world) const;
    std::string_view LocationName(u32 id) const noexcept;
    // The worldspace's last record, last DNAM land height, and the parent whose land it uses (WNAM with PNAM bit 0).
    const WorldRec* WorldWinner(u32 world) const noexcept;
    std::optional<float> WorldDefaultLand(u32 world) const noexcept;
    u32 WorldParentLand(u32 world) const noexcept;
    // The winning WRLD's DATA flag 0x10 (No Landscape): its cells show no land (DiamondCity 00000F94).
    bool WorldNoLandscape(u32 world) const noexcept;

    // Exterior grid lookup (world, x, y) -> cell id, 0 when none.
    u32 GridCell(u32 world, i32 x, i32 y) const noexcept;
    // Persistent refs of a world's persistent cell whose position falls in this exterior cell (sorted).
    std::span<const u32> PersistentRefsOf(u32 cell) const noexcept;

    // Parsed XCRI of a cell record; Valid() is false when absent or under 8 bytes.
    XcriView Xcri(const CellRec& c) const noexcept;

    std::size_t MemoryBytes() const noexcept;

private:
    void BuildVersionIndex();
    void BuildChildren();
    void BuildCells();
    void BuildLands();
    void BuildBases();
    void BuildWorlds();
    void BuildGridAndPersistent();

    std::vector<u32> cellIds_, cellOrder_, cellBounds_;
    U32Map cellIndex_;

    U32Map versionStart_;
    std::vector<u32> versionOrder_;  // record index, top bit on a ref's last version

    U32Map childIndex_;
    std::vector<u32> childOrder_, childBounds_;

    U32Map landIndex_;
    std::vector<u32> landOrder_, landBounds_;

    U32Map baseIndex_;
    std::vector<u32> baseOrder_, baseBounds_, baseEnds_;

    U32Map mswpIndex_, lctnIndex_;
    std::vector<u32> mswpOrder_;   // indexes into `mswp`, by id, load order within an id
    std::vector<u32> mswpEdited_;  // sorted ids

    struct WorldInfo {
        std::string name;
        i32 last = -1;
        std::optional<float> defaultLand;
    };
    std::unordered_map<u32, WorldInfo> worldInfo_;

    struct GridKey {
        u32 world;
        i32 x, y;
        bool operator==(const GridKey&) const = default;
    };
    struct GridHash {
        std::size_t operator()(const GridKey& k) const noexcept {
            return (static_cast<std::size_t>(k.world) * 0x9E3779B97F4A7C15ull) ^
                   (static_cast<std::size_t>(static_cast<u32>(k.x)) << 20) ^ static_cast<u32>(k.y);
        }
    };
    std::unordered_map<GridKey, u32, GridHash> grid_;
    U32Map persistentIndex_;
    std::vector<u32> persistentOrder_, persistentBounds_;
};

}  // namespace fobj::scan
