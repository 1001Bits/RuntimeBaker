// Faster Objects FO4: who owns what. Two registries the cell features will use (stub API, tested in the self test):
// - FlagRegistry: every scene flag this plugin sets (node, mask, old bits, our bits), so we undo only our own and hold
//   while another plugin hides an ancestor (lesson tailor-hold-fix: Tailor's preview hid the scene and we "restored" its
//   hidden sources; FO4: LooksMenu, photo mode, workshop highlight, FRIK, the Pip-Boy; checklist 11);
// - CellOwners: one owner per cell for precombines (checklist 15; F4FS, Runtime Combiner, Precombines Be Gone).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace fobj {

// Node access through plain functions, so the registry works on engine nodes in the game and on fakes in the self test.
struct NodeAccess {
    std::uint32_t (*readFlags)(std::uintptr_t node) noexcept;
    void (*writeFlags)(std::uintptr_t node, std::uint32_t flags) noexcept;
    std::uintptr_t (*parent)(std::uintptr_t node) noexcept;
    // The engine's scene-graph-change bit, 0 = none. Every change this registry makes to a node's flags then also sets it on the node
    // and on each ancestor up to the first that already has it, as NiAVObject::SetAppCulled does (OG 0x141BA3D30: bit 29, 0x20000000).
    // A fade node rebuilds its geometry array only while it carries the bit (BSFadeNode::AtomicUpdateGeomArray 0x1427D25F0,
    // UpdateGeomArray 0x1427D26B0), and every pass that draws its meshes walks that array: without the bit a hidden mesh keeps drawing
    // and casting shadows.
    std::uint32_t changedBit{0};
};

class FlagRegistry {
public:
    explicit FlagRegistry(NodeAccess access) : access_(access) {}

    enum class SetResult : std::uint8_t { Set, AlreadyOurs, Held, Refused };
    // Main thread only (AssertSceneThread). Sets (on) or clears the `mask` bits of `node` for `cell`. Held: an ancestor
    // has `hiddenMask` bits that this registry did not set (another plugin hides that subtree), so nothing changes.
    SetResult Set(std::uintptr_t node, std::uint32_t mask, bool on, std::uint32_t cell, std::uint32_t hiddenMask);
    // Restores the old bits of this cell's records whose bits are still what we wrote; a record another plugin changed
    // since is dropped without touching the node (flags.leftToOthers). Returns the nodes restored.
    std::size_t UndoCell(std::uint32_t cell);
    std::size_t UndoAll();
    // One live node: restores its old bits when they are still ours and drops the record. The caller knows the node is alive
    // (it just walked the reference's current 3D).
    bool UndoNode(std::uintptr_t node, std::uint32_t mask);
    // This cell's remaining records: the nodes are gone with their 3D, so nothing is touched.
    void ForgetCell(std::uint32_t cell);
    // Load start: the load destroys these nodes; forget the records without touching any node.
    void ForgetAll();
    bool IsOurs(std::uintptr_t node, std::uint32_t mask) const;
    std::size_t Size() const;

private:
    struct Key {
        std::uintptr_t node;
        std::uint32_t mask;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept { return std::hash<std::uintptr_t>{}(k.node) ^ (std::size_t(k.mask) * 0x9E3779B97F4A7C15ull); }
    };
    struct Record {
        std::uint32_t oldBits, ourBits, cell;
    };
    bool AncestorHiddenByOthers(std::uintptr_t node, std::uint32_t hiddenMask) const;
    // Writes `flags` (which differ from the node's in our mask bits) and marks the change as the engine would (NodeAccess::changedBit).
    void WriteChanged(std::uintptr_t node, std::uint32_t flags) const;
    std::size_t Undo(bool all, std::uint32_t cell);

    NodeAccess access_;
    mutable std::mutex lock_;
    std::unordered_map<Key, Record, KeyHash> records_;
};

// Precombine ownership per cell. Ours by default; a cell another combiner owns is never touched by our cell features.
class CellOwners {
public:
    // A global owner (another combiner that owns every cell, e.g. F4FS with [Precombines] bEnabled = true).
    void SetGlobalOwner(std::string_view owner);
    void ClearGlobalOwner();
    // True when this plugin may change the cell (no global owner, and no other owner claimed it).
    bool Claim(std::uint32_t cell);
    void ClaimForOther(std::uint32_t cell, std::string_view owner);
    std::string OwnerOf(std::uint32_t cell) const;  // "" = ours or free
    void Reset();                                   // load start

private:
    mutable std::mutex lock_;
    std::string global_;
    std::unordered_map<std::uint32_t, std::string> others_;
};

}  // namespace fobj
