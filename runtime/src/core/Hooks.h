// Faster Objects FO4: hook helper. Lessons (report 1.12 first-frame crash: "a hook returned nothing"; checklist 15):
// - every replacement calls `original` and forwards its return value (the wrappers in Engine.cpp return what the
//   original returned, in RAX, even where the engine function is void);
// - another plugin's hook at the same place is detected (a call that no longer targets the engine function, or a JMP at
//   a function's entry), its owning module is logged, and the new hook chains onto it: ours runs first, then theirs,
//   then the engine;
// - a place that holds anything else (unknown bytes) is refused, and the feature that needed it stays off.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <span>
#include <string>

namespace fobj {

struct HookResult {
    enum class Status : std::uint8_t { Installed, Chained, Refused };
    Status status{Status::Refused};
    std::uintptr_t original{};  // what the replacement calls to continue (the engine, or the previous hook)
    std::string owner;          // module of the previous target ("Fallout4.exe" when it was the engine's)
    std::string detail;
    explicit operator bool() const noexcept { return status != Status::Refused; }
};
const char* Name(HookResult::Status status) noexcept;

// Replaces the E8 call at `site`. The call must target `expectedTarget` (Installed), or, with allowChain, executable
// memory another module put there (Chained; `original` is that target). Anything else: Refused.
// `originalSlot` (optional) receives `original` before the patch is written, so the replacement never sees it unset.
HookResult HookCallSite(std::uintptr_t site, std::uintptr_t expectedTarget, const void* replacement, bool allowChain,
                        std::uintptr_t* originalSlot = nullptr) noexcept;

// Detours a function entry. Its first bytes must equal `prologue` (Installed, through Detours); or, with allowChain, it
// must start with another hook's jump (E9 rel32, FF 25 [rip+0] abs64 or FF 25 [rip+x]): ours replaces that jump and
// `original` is its destination (Chained). Anything else: Refused.
HookResult HookEntry(std::uintptr_t function, std::span<const std::uint8_t> prologue, const void* replacement, bool allowChain,
                     std::uintptr_t* originalSlot = nullptr) noexcept;

// The module file name that owns `address` ("unowned memory" for trampoline pools and other private allocations).
std::string ModuleOf(std::uintptr_t address);
// Follows E9/EB/FF 25 jumps (trampoline thunks) to where they lead; for logging the real owner of a chained hook.
std::uintptr_t FollowJumps(std::uintptr_t address, int maxHops = 6) noexcept;
bool IsExecutable(std::uintptr_t address) noexcept;
bool IsReadable(std::uintptr_t address, std::size_t size) noexcept;
// Copies `size` bytes at `address` to `to`; false when the read faults (`to` is then not to be used). Nothing is asked
// of the system first: IsReadable is a VirtualQuery, whose cost grows with the region behind the address (milliseconds
// in a large one), too much for a read every frame. Only an access violation or an in-page error counts as "faults":
// any other exception (a guard page's among them) goes on to whoever handles it.
bool CopyIfReadable(void* to, std::uintptr_t address, std::size_t size) noexcept;

}  // namespace fobj
