// Faster Objects FO4: flag and cell ownership.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Ownership.h"

#include "core/Counters.h"
#include "core/WorkQueue.h"

#include <vector>

namespace fobj {

bool FlagRegistry::AncestorHiddenByOthers(std::uintptr_t node, std::uint32_t hiddenMask) const {
    if (!hiddenMask || !access_.parent) return false;
    std::uintptr_t at = access_.parent(node);
    for (int depth = 0; at && depth < 256; ++depth, at = access_.parent(at)) {
        const auto bits = access_.readFlags(at) & hiddenMask;
        if (!bits) continue;
        const auto it = records_.find({at, hiddenMask});
        // Hidden by us (our record wrote exactly these bits): not a reason to hold.
        if (it == records_.end() || it->second.ourBits != bits) return true;
    }
    return false;
}

void FlagRegistry::WriteChanged(std::uintptr_t node, std::uint32_t flags) const {
    const auto bit = access_.changedBit;
    if (!bit) {
        access_.writeFlags(node, flags);
        return;
    }
    // NiAVObject::SetAppCulled: the flag, the bit on the node itself, then up the parents until one already carries it.
    access_.writeFlags(node, flags | bit);
    std::uintptr_t at = access_.parent ? access_.parent(node) : 0;
    for (int depth = 0; at && depth < 256; ++depth, at = access_.parent(at)) {
        const auto up = access_.readFlags(at);
        if (up & bit) break;
        access_.writeFlags(at, up | bit);
    }
}

FlagRegistry::SetResult FlagRegistry::Set(std::uintptr_t node, std::uint32_t mask, bool on, std::uint32_t cell, std::uint32_t hiddenMask) {
    if (!AssertSceneThread("FlagRegistry::Set")) return SetResult::Refused;
    if (!node || !mask) return SetResult::Refused;
    std::scoped_lock guard(lock_);
    if (AncestorHiddenByOthers(node, hiddenMask)) {
        Stats().Add(Counter::FlagsHeld);
        return SetResult::Held;
    }
    const auto current = access_.readFlags(node);
    const std::uint32_t ours = on ? mask : 0;
    const auto it = records_.find({node, mask});
    if (it != records_.end()) {
        if ((current & mask) == ours && it->second.ourBits == ours) return SetResult::AlreadyOurs;
        it->second.ourBits = ours;  // keep the first old bits: undo restores what was there before us
    } else {
        records_.emplace(Key{node, mask}, Record{current & mask, ours, cell});
    }
    // Bits that are already ours (a file that hides the mesh itself) change nothing, and the engine marks nothing either.
    if ((current & mask) != ours) WriteChanged(node, (current & ~mask) | ours);
    Stats().Add(Counter::FlagsSet);
    return SetResult::Set;
}

std::size_t FlagRegistry::Undo(bool all, std::uint32_t cell) {
    if (!AssertSceneThread("FlagRegistry::Undo")) return 0;
    std::scoped_lock guard(lock_);
    std::size_t restored = 0;
    for (auto it = records_.begin(); it != records_.end();) {
        if (!all && it->second.cell != cell) {
            ++it;
            continue;
        }
        const auto current = access_.readFlags(it->first.node);
        if ((current & it->first.mask) == it->second.ourBits) {
            if (it->second.oldBits != it->second.ourBits) WriteChanged(it->first.node, (current & ~it->first.mask) | it->second.oldBits);
            ++restored;
            Stats().Add(Counter::FlagsUndone);
        } else {
            Stats().Add(Counter::FlagsLeftToOthers);  // another plugin changed it after us: theirs now
        }
        it = records_.erase(it);
    }
    return restored;
}

std::size_t FlagRegistry::UndoCell(std::uint32_t cell) { return Undo(false, cell); }
std::size_t FlagRegistry::UndoAll() { return Undo(true, 0); }

bool FlagRegistry::UndoNode(std::uintptr_t node, std::uint32_t mask) {
    if (!AssertSceneThread("FlagRegistry::UndoNode")) return false;
    std::scoped_lock guard(lock_);
    const auto it = records_.find({node, mask});
    if (it == records_.end()) return false;
    const auto current = access_.readFlags(node);
    bool restored = false;
    if ((current & mask) == it->second.ourBits) {
        if (it->second.oldBits != it->second.ourBits) WriteChanged(node, (current & ~mask) | it->second.oldBits);
        Stats().Add(Counter::FlagsUndone);
        restored = true;
    } else {
        Stats().Add(Counter::FlagsLeftToOthers);
    }
    records_.erase(it);
    return restored;
}

void FlagRegistry::ForgetCell(std::uint32_t cell) {
    std::scoped_lock guard(lock_);
    for (auto it = records_.begin(); it != records_.end();) {
        if (it->second.cell == cell) it = records_.erase(it);
        else ++it;
    }
}

void FlagRegistry::ForgetAll() {
    std::scoped_lock guard(lock_);
    records_.clear();
}

bool FlagRegistry::IsOurs(std::uintptr_t node, std::uint32_t mask) const {
    std::scoped_lock guard(lock_);
    return records_.contains({node, mask});
}

std::size_t FlagRegistry::Size() const {
    std::scoped_lock guard(lock_);
    return records_.size();
}

void CellOwners::SetGlobalOwner(std::string_view owner) {
    std::scoped_lock guard(lock_);
    global_ = owner;
}

void CellOwners::ClearGlobalOwner() {
    std::scoped_lock guard(lock_);
    global_.clear();
}

bool CellOwners::Claim(std::uint32_t cell) {
    std::scoped_lock guard(lock_);
    if (!global_.empty() || others_.contains(cell)) {
        Stats().Add(Counter::CellsHeldForOtherOwner);
        Stats().Refuse(Refusal::OtherCombinerOwnsCell);
        return false;
    }
    return true;
}

void CellOwners::ClaimForOther(std::uint32_t cell, std::string_view owner) {
    std::scoped_lock guard(lock_);
    others_[cell] = owner;
}

std::string CellOwners::OwnerOf(std::uint32_t cell) const {
    std::scoped_lock guard(lock_);
    if (!global_.empty()) return global_;
    const auto it = others_.find(cell);
    return it == others_.end() ? std::string() : it->second;
}

void CellOwners::Reset() {
    std::scoped_lock guard(lock_);
    others_.clear();
}

}  // namespace fobj
