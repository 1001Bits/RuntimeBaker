// Faster Objects FO4 scanner: the merged world and its indexes.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "World.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace fobj::scan {
namespace {

inline std::size_t HashU32(u32 k) noexcept {
    // Form ids are clustered: mix before masking.
    u32 h = k * 0x9E3779B1u;
    return h ^ (h >> 15);
}

template <class T>
void AppendAll(std::vector<T>& to, std::vector<T>& from) {
    if (to.empty()) {
        to = std::move(from);
    } else {
        to.insert(to.end(), from.begin(), from.end());
    }
    std::vector<T>().swap(from);
}

}  // namespace

void U32Map::Reserve(std::size_t entries) {
    std::size_t cap = std::bit_ceil(std::max<std::size_t>(16, entries + entries / 2));
    keys_.assign(cap, 0);
    values_.assign(cap, 0);
    mask_ = cap - 1;
    size_ = 0;
}

void U32Map::Grow() {
    std::vector<u32> oldKeys = std::move(keys_), oldValues = std::move(values_);
    const std::size_t cap = std::max<std::size_t>(32, oldKeys.size() * 2);
    keys_.assign(cap, 0);
    values_.assign(cap, 0);
    mask_ = cap - 1;
    for (std::size_t i = 0; i < oldKeys.size(); ++i) {
        if (!oldKeys[i]) continue;
        std::size_t p = HashU32(oldKeys[i]) & mask_;
        while (keys_[p]) p = (p + 1) & mask_;
        keys_[p] = oldKeys[i];
        values_[p] = oldValues[i];
    }
}

u32* U32Map::Find(u32 key) noexcept {
    if (keys_.empty() || !key) return nullptr;
    std::size_t p = HashU32(key) & mask_;
    for (;;) {
        const u32 k = keys_[p];
        if (k == key) return &values_[p];
        if (!k) return nullptr;
        p = (p + 1) & mask_;
    }
}

u32& U32Map::Insert(u32 key) {
    if (keys_.empty() || (size_ + 1) * 4 > keys_.size() * 3) Grow();
    std::size_t p = HashU32(key) & mask_;
    for (;;) {
        const u32 k = keys_[p];
        if (k == key) return values_[p];
        if (!k) {
            keys_[p] = key;
            values_[p] = 0;
            ++size_;
            return values_[p];
        }
        p = (p + 1) & mask_;
    }
}

XcriView ParseXcri(const u32* raw, u32 bytes) noexcept {
    XcriView v;
    if (!raw || bytes < 8) return v;
    v.raw = raw;
    v.meshes = raw[0];
    v.words = raw[1];
    u64 nr = v.words / 2;
    const u64 need = 8 + u64{4} * v.meshes + 8 * nr;
    v.lenOk = need == bytes;
    if (need > bytes) {
        const std::int64_t room = static_cast<std::int64_t>(bytes) - 8 - std::int64_t{4} * v.meshes;
        nr = room > 0 ? static_cast<u64>(room) / 8 : 0;
    }
    v.refCount = static_cast<u32>(nr);
    v.keyCount = (v.meshes && 8 + u64{4} * v.meshes <= bytes) ? v.meshes : 0;
    return v;
}

XcriView World::Xcri(const CellRec& c) const noexcept {
    return c.xcriBytes ? ParseXcri(xcri.data() + c.xcriOff, c.xcriBytes) : XcriView{};
}

void World::Append(std::size_t file, PluginExtract&& x, std::size_t refStart) {
    const auto& masters = files[file].masterFiles;
    const FormSlot self = forms.Slot(file);
    const u32 nm = static_cast<u32>(masters.size());
    const auto g = [&](u32 id) noexcept -> u32 {
        if (!id) return 0;
        const u32 hi = id >> 24;
        if (hi < nm) {
            const int f = masters[hi];
            return f < 0 ? (0xFF000000u | (id & 0xFFFFFFu)) : forms.Slot(static_cast<std::size_t>(f)).Compose(id);
        }
        return self.Compose(id);
    };
    const u16 f16 = static_cast<u16>(file);
    const u32 f32 = static_cast<u32>(file);

    const u32 stringBase = static_cast<u32>(strings.size());
    const u32 xcriBase = static_cast<u32>(xcri.size());
    const u32 xpriBase = static_cast<u32>(xpri.size());
    const u32 partBase = static_cast<u32>(parts.size());
    const u32 floatBase = static_cast<u32>(floats.size());
    const u32 subBase = static_cast<u32>(mswpSubs.size());

    for (std::size_t i = refStart; i < refs.size(); ++i) {
        RefRec& r = refs[i];
        r.fid = g(r.fid);
        r.cell = g(r.cell);
        r.base = g(r.base);
        r.xesp = g(r.xesp);
        r.xmsp = g(r.xmsp);
        r.file = f16;
    }
    for (CellRec& c : x.cells) {
        if (c.xcriBytes >= 8) {
            const XcriView v = ParseXcri(x.xcri.data() + c.xcriOff, c.xcriBytes);
            for (u32 i = 0; i < v.refCount; ++i) {
                u32& ref = x.xcri[c.xcriOff + 2 + v.meshes + 2 * i];
                ref = g(ref);
            }
        }
        if (c.xpriCount) {
            for (u32 i = 0; i < c.xpriCount; ++i) {
                u32& ref = x.xpri[c.xpriOff + i];
                ref = g(ref);
            }
        }
        c.fid = g(c.fid);
        c.world = g(c.world);
        c.rvis = g(c.rvis);
        c.xlcn = g(c.xlcn);
        c.xcriOff += xcriBase;
        c.xpriOff += xpriBase;
        c.edidOff += stringBase;
        c.file = f16;
    }
    for (LandRec& l : x.lands) {
        l.fid = g(l.fid);
        l.cell = g(l.cell);
        l.file = f16;
    }
    for (BaseRec& b : x.bases) {
        b.fid = g(b.fid);
        b.mods = g(b.mods);
        b.modlOff += stringBase;
        b.edidOff += stringBase;
        b.partsOff += partBase;
        b.file = f16;
    }
    for (ScolPartRec& p : x.parts) {
        p.base = g(p.base);
        p.placeOff += floatBase;
    }
    for (MswpRec& m : x.mswp) {
        m.fid = g(m.fid);
        m.edidOff += stringBase;
        m.firstSub += subBase;
        m.file = f32;
    }
    for (MswpSub& s : x.mswpSubs) {
        s.bOff += stringBase;
        s.sOff += stringBase;
    }
    for (WorldRec& w : x.worlds) {
        w.fid = g(w.fid);
        w.parent = g(w.parent);
        w.edidOff += stringBase;
        w.file = f16;
    }
    for (LctnRec& l : x.lctn) {
        l.fid = g(l.fid);
        l.edidOff += stringBase;
    }
    for (u32& c : x.cobj) c = g(c);
    for (LinkRec& l : x.links) {
        l.ref = g(l.ref);
        l.keyword = g(l.keyword);
        l.target = g(l.target);
        l.file = f32;
    }
    for (PrmRec& p : x.prm) {
        p.ref = g(p.ref);
        p.file = f32;
    }
    for (RmrRec& p : x.rmr) {
        p.ref = g(p.ref);
        p.file = f32;
    }
    for (LrmRec& p : x.lrm) {
        p.ref = g(p.ref);
        p.target = g(p.target);
        p.file = f32;
    }
    for (PodRec& p : x.pod) {
        p.ref = g(p.ref);
        p.a = g(p.a);
        p.b = g(p.b);
        p.file = f32;
    }
    for (u32& c : x.badCells) c = g(c);

    AppendAll(cells, x.cells);
    AppendAll(lands, x.lands);
    AppendAll(bases, x.bases);
    AppendAll(parts, x.parts);
    AppendAll(mswp, x.mswp);
    AppendAll(mswpSubs, x.mswpSubs);
    AppendAll(worlds, x.worlds);
    AppendAll(lctn, x.lctn);
    AppendAll(cobj, x.cobj);
    AppendAll(links, x.links);
    AppendAll(prm, x.prm);
    AppendAll(rmr, x.rmr);
    AppendAll(lrm, x.lrm);
    AppendAll(pod, x.pod);
    AppendAll(xcri, x.xcri);
    AppendAll(xpri, x.xpri);
    AppendAll(floats, x.floats);
    AppendAll(badCells, x.badCells);
    strings.insert(strings.end(), x.strings.begin(), x.strings.end());
    std::vector<char>().swap(x.strings);
    badRecords += x.badRecords;
}

void World::Finish() {
    std::sort(cobj.begin(), cobj.end());
    cobj.erase(std::unique(cobj.begin(), cobj.end()), cobj.end());
    std::sort(badCells.begin(), badCells.end());
    badCells.erase(std::unique(badCells.begin(), badCells.end()), badCells.end());
    BuildCells();
    BuildVersionIndex();
    BuildChildren();
    BuildLands();
    BuildBases();
    BuildWorlds();
    BuildGridAndPersistent();
    mswpIndex_.Reserve(mswp.size());
    for (u32 i = 0; i < mswp.size(); ++i) {
        if (mswp[i].fid) mswpIndex_.Insert(mswp[i].fid) = i;
    }
    mswpOrder_.resize(mswp.size());
    for (u32 i = 0; i < mswp.size(); ++i) mswpOrder_[i] = i;
    std::stable_sort(mswpOrder_.begin(), mswpOrder_.end(), [&](u32 a, u32 b) { return mswp[a].fid < mswp[b].fid; });
    mswpEdited_.clear();
    for (std::size_t i = 1; i < mswpOrder_.size(); ++i) {
        const MswpRec& a = mswp[mswpOrder_[i - 1]];
        const MswpRec& b = mswp[mswpOrder_[i]];
        if (a.fid == b.fid && a.fid && !SameSwap(a, b) && (mswpEdited_.empty() || mswpEdited_.back() != b.fid)) mswpEdited_.push_back(b.fid);
    }
    lctnIndex_.Reserve(lctn.size());
    for (u32 i = 0; i < lctn.size(); ++i) {
        if (lctn[i].fid) lctnIndex_.Insert(lctn[i].fid) = i;
    }
}

void World::BuildCells() {
    cellIndex_.Reserve(cells.size());
    cellIds_.clear();
    std::vector<u32> counts;
    for (const CellRec& c : cells) {
        if (!c.fid) continue;
        u32& slot = cellIndex_.Insert(c.fid);
        if (slot == 0) {
            cellIds_.push_back(c.fid);
            counts.push_back(0);
            slot = static_cast<u32>(cellIds_.size());  // dense id + 1
        }
        ++counts[slot - 1];
    }
    cellBounds_.assign(counts.size() + 1, 0);
    for (std::size_t i = 0; i < counts.size(); ++i) cellBounds_[i + 1] = cellBounds_[i] + counts[i];
    cellOrder_.resize(cellBounds_.back());
    std::vector<u32> cursor(cellBounds_.begin(), cellBounds_.end() - 1);
    for (u32 i = 0; i < cells.size(); ++i) {
        if (!cells[i].fid) continue;
        cellOrder_[cursor[*cellIndex_.Find(cells[i].fid) - 1]++] = i;
    }
}

std::span<const u32> World::CopiesOf(u32 cell) const noexcept {
    const u32* slot = cellIndex_.Find(cell);
    if (!slot) return {};
    const u32 d = *slot - 1;
    return std::span<const u32>(cellOrder_.data() + cellBounds_[d], cellBounds_[d + 1] - cellBounds_[d]);
}

void World::BuildVersionIndex() {
    versionStart_.Reserve(refs.size());
    for (const RefRec& r : refs) {
        if (r.fid) ++versionStart_.Insert(r.fid);
    }
    // Counts -> end offsets; filling backwards leaves the start offsets in the map.
    u32 running = 0;
    versionStart_.ForEachValue([&](u32, u32& v) {
        running += v;
        v = running;
    });
    versionOrder_.resize(running);
    for (std::size_t i = refs.size(); i-- > 0;) {
        if (!refs[i].fid) continue;
        u32& end = *versionStart_.Find(refs[i].fid);
        versionOrder_[--end] = static_cast<u32>(i);
    }
    for (std::size_t j = 0; j < versionOrder_.size(); ++j) {
        const bool last = j + 1 == versionOrder_.size() || refs[versionOrder_[j + 1]].fid != refs[versionOrder_[j]].fid;
        if (last) versionOrder_[j] |= 0x80000000u;
    }
}

void World::BuildChildren() {
    childIndex_.Reserve(cellIds_.size() + 64);
    std::vector<u32> counts;
    for (const RefRec& r : refs) {
        if (!r.cell) continue;
        u32& slot = childIndex_.Insert(r.cell);
        if (slot == 0) {
            counts.push_back(0);
            slot = static_cast<u32>(counts.size());
        }
        ++counts[slot - 1];
    }
    childBounds_.assign(counts.size() + 1, 0);
    for (std::size_t i = 0; i < counts.size(); ++i) childBounds_[i + 1] = childBounds_[i] + counts[i];
    childOrder_.resize(childBounds_.back());
    std::vector<u32> cursor(childBounds_.begin(), childBounds_.end() - 1);
    for (u32 i = 0; i < refs.size(); ++i) {
        if (!refs[i].cell) continue;
        childOrder_[cursor[*childIndex_.Find(refs[i].cell) - 1]++] = i;
    }
}

std::span<const u32> World::ChildrenOf(u32 cell) const noexcept {
    const u32* slot = childIndex_.Find(cell);
    if (!slot) return {};
    const u32 d = *slot - 1;
    return std::span<const u32>(childOrder_.data() + childBounds_[d], childBounds_[d + 1] - childBounds_[d]);
}

std::span<const u32> World::ChildrenOf(u32 cell, u32 file) const noexcept {
    const auto all = ChildrenOf(cell);
    const auto lo = std::lower_bound(all.begin(), all.end(), file, [&](u32 rec, u32 f) { return refs[rec].file < f; });
    auto hi = lo;
    while (hi != all.end() && refs[*hi].file == file) ++hi;
    return all.subspan(static_cast<std::size_t>(lo - all.begin()), static_cast<std::size_t>(hi - lo));
}

void World::BuildLands() {
    landIndex_.Reserve(cellIds_.size() + 64);
    std::vector<u32> counts;
    for (const LandRec& l : lands) {
        if (!l.cell) continue;
        u32& slot = landIndex_.Insert(l.cell);
        if (slot == 0) {
            counts.push_back(0);
            slot = static_cast<u32>(counts.size());
        }
        ++counts[slot - 1];
    }
    landBounds_.assign(counts.size() + 1, 0);
    for (std::size_t i = 0; i < counts.size(); ++i) landBounds_[i + 1] = landBounds_[i] + counts[i];
    landOrder_.resize(landBounds_.back());
    std::vector<u32> cursor(landBounds_.begin(), landBounds_.end() - 1);
    for (u32 i = 0; i < lands.size(); ++i) {
        if (!lands[i].cell) continue;
        landOrder_[cursor[*landIndex_.Find(lands[i].cell) - 1]++] = i;
    }
}

std::span<const u32> World::LandsOf(u32 cell) const noexcept {
    const u32* slot = landIndex_.Find(cell);
    if (!slot) return {};
    const u32 d = *slot - 1;
    return std::span<const u32>(landOrder_.data() + landBounds_[d], landBounds_[d + 1] - landBounds_[d]);
}

void World::BuildBases() {
    baseIndex_.Reserve(bases.size());
    std::vector<u32> counts;
    for (const BaseRec& b : bases) {
        if (!b.fid) continue;
        u32& slot = baseIndex_.Insert(b.fid);
        if (slot == 0) {
            counts.push_back(0);
            slot = static_cast<u32>(counts.size());
        }
        ++counts[slot - 1];
    }
    baseBounds_.assign(counts.size() + 1, 0);
    for (std::size_t i = 0; i < counts.size(); ++i) baseBounds_[i + 1] = baseBounds_[i] + counts[i];
    baseOrder_.resize(baseBounds_.back());
    std::vector<u32> cursor(baseBounds_.begin(), baseBounds_.end() - 1);
    for (u32 i = 0; i < bases.size(); ++i) {
        if (!bases[i].fid) continue;
        const u32 d = *baseIndex_.Find(bases[i].fid) - 1;
        // Two records of one id in one file: the file's last record stands (the census keeps a per-file dictionary).
        if (cursor[d] > baseBounds_[d] && bases[baseOrder_[cursor[d] - 1]].file == bases[i].file) {
            baseOrder_[cursor[d] - 1] = i;
            continue;
        }
        baseOrder_[cursor[d]++] = i;
    }
    baseEnds_ = std::move(cursor);
}

std::span<const u32> World::BaseVersions(u32 base) const noexcept {
    const u32* slot = baseIndex_.Find(base);
    if (!slot) return {};
    const u32 d = *slot - 1;
    return std::span<const u32>(baseOrder_.data() + baseBounds_[d], baseEnds_[d] - baseBounds_[d]);
}

std::string_view World::BaseModel(u32 base) const noexcept {
    const auto v = BaseVersions(base);
    for (std::size_t i = v.size(); i-- > 0;) {
        const std::string_view m = Str(bases[v[i]].modlOff);
        if (!m.empty()) return m;
    }
    return {};
}

bool World::IsCraftable(u32 base) const noexcept { return std::binary_search(cobj.begin(), cobj.end(), base); }
bool World::IsBadCell(u32 cell) const noexcept { return std::binary_search(badCells.begin(), badCells.end(), cell); }

const MswpRec* World::Mswp(u32 id) const noexcept {
    const u32* slot = id ? mswpIndex_.Find(id) : nullptr;
    return slot ? &mswp[*slot] : nullptr;
}

std::span<const u32> World::MswpVersions(u32 id) const noexcept {
    const auto lo = std::lower_bound(mswpOrder_.begin(), mswpOrder_.end(), id, [&](u32 i, u32 v) { return mswp[i].fid < v; });
    auto hi = lo;
    while (hi != mswpOrder_.end() && mswp[*hi].fid == id) ++hi;
    return {mswpOrder_.data() + (lo - mswpOrder_.begin()), static_cast<std::size_t>(hi - lo)};
}

bool World::SameSwap(const MswpRec& a, const MswpRec& b) const noexcept {
    if (a.subCount != b.subCount) return false;
    const auto same = [&](u32 x, u32 y) {
        const std::string_view s = Str(x), t = Str(y);
        if (s.size() != t.size()) return false;
        for (std::size_t i = 0; i < s.size(); ++i) {
            char c = s[i], d = t[i];
            if (c == '/') c = '\\';
            if (d == '/') d = '\\';
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            if (d >= 'A' && d <= 'Z') d = static_cast<char>(d + 32);
            if (c != d) return false;
        }
        return true;
    };
    for (u32 i = 0; i < a.subCount; ++i) {
        const MswpSub& x = mswpSubs[a.firstSub + i];
        const MswpSub& y = mswpSubs[b.firstSub + i];
        if (!same(x.bOff, y.bOff) || !same(x.sOff, y.sOff) || x.hasC != y.hasC || (x.hasC && x.c != y.c)) return false;
    }
    return true;
}

std::string_view World::LocationName(u32 id) const noexcept {
    const u32* slot = id ? lctnIndex_.Find(id) : nullptr;
    return slot ? Str(lctn[*slot].edidOff) : std::string_view{};
}

void World::BuildWorlds() {
    worldInfo_.clear();
    for (std::size_t i = 0; i < worlds.size(); ++i) {
        const WorldRec& w = worlds[i];
        if (!w.fid) continue;
        const auto [it, added] = worldInfo_.try_emplace(w.fid);
        WorldInfo& info = it->second;
        const std::string_view name = Str(w.edidOff);
        if (added || !name.empty()) info.name = std::string(name);
        info.last = static_cast<i32>(i);
        if (w.hasDnam) info.defaultLand = w.landHeight;
    }
}

std::string World::WorldName(u32 world) const {
    const auto it = worldInfo_.find(world);
    if (it == worldInfo_.end()) {
        char text[16];
        std::snprintf(text, sizeof text, "%08X", forms.Positional(world));
        return text;
    }
    return it->second.name;
}

const WorldRec* World::WorldWinner(u32 world) const noexcept {
    const auto it = worldInfo_.find(world);
    return it == worldInfo_.end() || it->second.last < 0 ? nullptr : &worlds[static_cast<std::size_t>(it->second.last)];
}

std::optional<float> World::WorldDefaultLand(u32 world) const noexcept {
    const auto it = worldInfo_.find(world);
    return it == worldInfo_.end() ? std::nullopt : it->second.defaultLand;
}

u32 World::WorldParentLand(u32 world) const noexcept {
    const WorldRec* w = WorldWinner(world);
    return w && w->parent && w->hasPnam && (w->pnam & 1) ? w->parent : 0;
}

bool World::WorldNoLandscape(u32 world) const noexcept {
    const WorldRec* w = WorldWinner(world);
    return w != nullptr && (w->dataFlags & 0x10u) != 0;
}

u32 World::GridCell(u32 world, i32 x, i32 y) const noexcept {
    const auto it = grid_.find(GridKey{world, x, y});
    return it == grid_.end() ? 0 : it->second;
}

void World::BuildGridAndPersistent() {
    grid_.clear();
    grid_.reserve(cellIds_.size());
    for (const CellRec& c : cells) {
        if ((c.bits & cellbits::kHasGrid) && c.world && !(c.bits & cellbits::kPersistentWorldCell)) {
            grid_[GridKey{c.world, c.gridX, c.gridY}] = c.fid;
        }
    }
    std::vector<std::pair<u32, u32>> rows;  // (exterior cell, ref)
    for (const u32 id : cellIds_) {
        const auto copies = CopiesOf(id);
        bool persistent = false;
        u32 world = 0;
        for (const u32 ci : copies) {
            persistent = persistent || (cells[ci].bits & cellbits::kPersistentWorldCell);
            if (cells[ci].world) world = cells[ci].world;
        }
        if (!persistent || !world) continue;
        for (const u32 rec : ChildrenOf(id)) {
            const u32 ref = refs[rec].fid;
            const i32 w = WinnerOf(ref);
            if (w < 0) continue;
            const RefRec& wv = refs[static_cast<std::size_t>(w)];
            if (wv.cell != id || !(wv.bits & refbits::kHasData)) continue;
            const double fx = std::floor(static_cast<double>(wv.pos[0]) / 4096.0);
            const double fy = std::floor(static_cast<double>(wv.pos[1]) / 4096.0);
            if (!(std::abs(fx) < 2e9) || !(std::abs(fy) < 2e9)) continue;
            const u32 cell = GridCell(world, static_cast<i32>(fx), static_cast<i32>(fy));
            if (cell) rows.emplace_back(cell, ref);
        }
    }
    std::sort(rows.begin(), rows.end());
    rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
    persistentOrder_.resize(rows.size());
    persistentBounds_.clear();
    persistentIndex_.Reserve(rows.size() / 2 + 8);
    u32 current = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].first != current) {
            current = rows[i].first;
            persistentBounds_.push_back(static_cast<u32>(i));
            persistentIndex_.Insert(current) = static_cast<u32>(persistentBounds_.size());
        }
        persistentOrder_[i] = rows[i].second;
    }
    persistentBounds_.push_back(static_cast<u32>(rows.size()));
}

std::span<const u32> World::PersistentRefsOf(u32 cell) const noexcept {
    const u32* slot = persistentIndex_.Find(cell);
    if (!slot) return {};
    const u32 d = *slot - 1;
    return std::span<const u32>(persistentOrder_.data() + persistentBounds_[d], persistentBounds_[d + 1] - persistentBounds_[d]);
}

std::size_t World::MemoryBytes() const noexcept {
    std::size_t n = refs.capacity() * sizeof(RefRec) + cells.capacity() * sizeof(CellRec) + lands.capacity() * sizeof(LandRec) +
                    bases.capacity() * sizeof(BaseRec) + xcri.capacity() * 4 + xpri.capacity() * 4 + floats.capacity() * 4 +
                    strings.capacity();
    n += versionOrder_.capacity() * 4 + childOrder_.capacity() * 4 + versionStart_.Bytes() + childIndex_.Bytes();
    return n;
}

}  // namespace fobj::scan
