// Faster Objects FO4: hook helper.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Hooks.h"

#include "core/Paths.h"

#include <Windows.h>
#include <detours/detours.h>

#include <cstring>
#include <format>
#include <mutex>
#include <vector>

namespace fobj {
namespace {

std::mutex g_lock;  // installs are rare; one at a time

// Absolute-jump thunks (FF 25 00000000 <abs64>, 16 bytes each) in pages within +-2 GB of the patched code, so a
// rel32 call or jump reaches them.
struct Pool {
    std::uintptr_t base{}, used{}, size{};
};
std::vector<Pool> g_pools;

std::uintptr_t AllocNear(std::uintptr_t hint, std::size_t size) {
    for (auto& pool : g_pools) {
        const auto distance = pool.base > hint ? pool.base - hint : hint - pool.base;
        if (distance < 0x7FF00000 && pool.used + size <= pool.size) {
            const auto at = pool.base + pool.used;
            pool.used += (size + 15) & ~std::size_t(15);
            return at;
        }
    }
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const std::uintptr_t granularity = info.dwAllocationGranularity;
    const std::uintptr_t low = hint > 0x7FF00000 ? hint - 0x7FF00000 : granularity;
    const std::uintptr_t high = hint + 0x7FF00000;
    // Search outward from `hint`, below first (the game's free space usually lies below its image).
    for (int direction = 0; direction < 2; ++direction) {
        std::uintptr_t at = (hint / granularity) * granularity;
        while (direction == 0 ? at > low : at < high) {
            at = direction == 0 ? at - granularity : at + granularity;
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) break;
            if (mbi.State != MEM_FREE) {
                at = direction == 0 ? (reinterpret_cast<std::uintptr_t>(mbi.AllocationBase) / granularity) * granularity
                                    : ((reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize + granularity - 1) / granularity) *
                                          granularity - granularity;
                continue;
            }
            void* block = VirtualAlloc(reinterpret_cast<void*>(at), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (!block) continue;
            Pool pool{reinterpret_cast<std::uintptr_t>(block), 0, 0x10000};
            g_pools.push_back(pool);
            auto& p = g_pools.back();
            const auto result = p.base;
            p.used = (size + 15) & ~std::size_t(15);
            return result;
        }
    }
    return 0;
}

bool WriteCode(std::uintptr_t at, const void* bytes, std::size_t size) {
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(at), size, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(reinterpret_cast<void*>(at), bytes, size);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(at), size, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), size);
    return true;
}

// A thunk near `hint` that jumps to `destination`.
std::uintptr_t MakeThunk(std::uintptr_t hint, const void* destination) {
    const auto thunk = AllocNear(hint, 16);
    if (!thunk) return 0;
    std::uint8_t code[16] = {0xFF, 0x25, 0, 0, 0, 0};
    const auto target = reinterpret_cast<std::uint64_t>(destination);
    std::memcpy(code + 6, &target, 8);
    code[14] = code[15] = 0xCC;
    std::memcpy(reinterpret_cast<void*>(thunk), code, sizeof(code));  // the pool is RWX
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(thunk), sizeof(code));
    return thunk;
}

bool Rel32(std::uintptr_t from, std::uintptr_t to, std::int32_t& out) {
    const auto delta = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from);
    if (delta < INT32_MIN || delta > INT32_MAX) return false;
    out = static_cast<std::int32_t>(delta);
    return true;
}

std::string Bytes(std::uintptr_t at, std::size_t n) {
    std::string out;
    if (!IsReadable(at, n)) return "(unreadable)";
    for (std::size_t i = 0; i < n; ++i) out += std::format("{}{:02x}", i ? " " : "", reinterpret_cast<const std::uint8_t*>(at)[i]);
    return out;
}
}  // namespace

const char* Name(HookResult::Status status) noexcept {
    switch (status) {
    case HookResult::Status::Installed: return "installed";
    case HookResult::Status::Chained: return "chained";
    default: return "refused";
    }
}

bool IsReadable(std::uintptr_t address, std::size_t size) noexcept {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
    if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return address + size <= reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
}

// No C++ objects in this frame (C2712). Only a read that faults is answered here: a guard page, a stack overflow, a breakpoint or anything else is not ours to swallow.
bool CopyIfReadable(void* to, std::uintptr_t address, std::size_t size) noexcept {
    __try {
        std::memcpy(to, reinterpret_cast<const void*>(address), size);
        return true;
    } __except ((GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

bool IsExecutable(std::uintptr_t address) noexcept {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
    return (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

std::string ModuleOf(std::uintptr_t address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module) ||
        !module)
        return "unowned memory";
    std::wstring path(1024, L'\0');
    const DWORD n = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    path.resize(n);
    return Utf8(std::filesystem::path(path).filename());
}

std::uintptr_t FollowJumps(std::uintptr_t address, int maxHops) noexcept {
    for (int hop = 0; hop < maxHops && IsReadable(address, 14); ++hop) {
        const auto* code = reinterpret_cast<const std::uint8_t*>(address);
        if (code[0] == 0xE9) {
            std::int32_t rel{};
            std::memcpy(&rel, code + 1, 4);
            address = address + 5 + rel;
        } else if (code[0] == 0xEB) {
            address = address + 2 + static_cast<std::int8_t>(code[1]);
        } else if (code[0] == 0xFF && code[1] == 0x25) {
            std::int32_t rel{};
            std::memcpy(&rel, code + 2, 4);
            const auto slot = address + 6 + rel;
            if (!IsReadable(slot, 8)) break;
            std::memcpy(&address, reinterpret_cast<const void*>(slot), 8);
        } else {
            break;
        }
    }
    return address;
}

HookResult HookCallSite(std::uintptr_t site, std::uintptr_t expectedTarget, const void* replacement, bool allowChain,
                        std::uintptr_t* originalSlot) noexcept {
    HookResult result;
    try {
        std::scoped_lock guard(g_lock);
        if (!IsReadable(site, 5)) {
            result.detail = "call site unreadable";
            return result;
        }
        const auto* code = reinterpret_cast<const std::uint8_t*>(site);
        if (code[0] != 0xE8) {
            result.detail = std::format("not a call at the site (bytes {})", Bytes(site, 5));
            return result;
        }
        std::int32_t rel{};
        std::memcpy(&rel, code + 1, 4);
        const auto current = site + 5 + rel;
        if (current == expectedTarget) {
            result.status = HookResult::Status::Installed;
            result.owner = ModuleOf(current);
        } else {
            const auto leadsTo = FollowJumps(current);
            result.owner = ModuleOf(leadsTo);
            if (leadsTo == reinterpret_cast<std::uintptr_t>(replacement)) {
                result.detail = "this replacement is already installed here";
                return result;
            }
            if (!allowChain || !IsExecutable(current)) {
                result.detail = std::format("the call targets {} code instead of the engine's{}", result.owner,
                                            allowChain ? " (not executable)" : " and bChainHooks=0");
                return result;
            }
            result.status = HookResult::Status::Chained;
            result.detail = std::format("chained over {}", result.owner);
        }
        result.original = current;
        const auto thunk = MakeThunk(site, replacement);
        std::int32_t newRel{};
        if (!thunk || !Rel32(site + 5, thunk, newRel)) {
            result = {};
            result.detail = "no memory near the call site for a thunk";
            return result;
        }
        std::uint8_t patch[5] = {0xE8};
        std::memcpy(patch + 1, &newRel, 4);
        if (originalSlot) *originalSlot = result.original;  // before the call can reach the replacement
        if (!WriteCode(site, patch, sizeof(patch))) {
            result = {};
            result.detail = "the call site could not be written";
        }
    } catch (...) {
        result = {};
        result.detail = "exception while hooking";
    }
    return result;
}

HookResult HookEntry(std::uintptr_t function, std::span<const std::uint8_t> prologue, const void* replacement, bool allowChain,
                     std::uintptr_t* originalSlot) noexcept {
    HookResult result;
    try {
        std::scoped_lock guard(g_lock);
        if (!IsReadable(function, std::max<std::size_t>(prologue.size(), 14))) {
            result.detail = "function unreadable";
            return result;
        }
        const auto* code = reinterpret_cast<const std::uint8_t*>(function);
        if (!prologue.empty() && std::memcmp(code, prologue.data(), prologue.size()) == 0) {
            PVOID target = reinterpret_cast<PVOID>(function);
            PVOID* pointer = originalSlot ? reinterpret_cast<PVOID*>(originalSlot) : &target;
            *pointer = target;
            if (DetourTransactionBegin() != NO_ERROR) {
                result.detail = "Detours: no transaction";
                return result;
            }
            DetourUpdateThread(GetCurrentThread());
            const LONG attach = DetourAttach(pointer, const_cast<void*>(replacement));
            const LONG commit = attach == NO_ERROR ? DetourTransactionCommit() : (DetourTransactionAbort(), attach);
            if (commit != NO_ERROR) {
                result.detail = std::format("Detours error {}", commit);
                return result;
            }
            result.status = HookResult::Status::Installed;
            result.original = reinterpret_cast<std::uintptr_t>(*pointer);  // Detours' trampoline to the relocated prologue
            result.owner = ModuleOf(function);
            return result;
        }
        // Another hook's jump at the entry?
        std::uintptr_t destination = 0;
        std::size_t length = 0;
        bool absolute = false;
        if (code[0] == 0xE9) {
            std::int32_t rel{};
            std::memcpy(&rel, code + 1, 4);
            destination = function + 5 + rel;
            length = 5;
        } else if (code[0] == 0xFF && code[1] == 0x25) {
            std::int32_t rel{};
            std::memcpy(&rel, code + 2, 4);
            const auto slot = function + 6 + rel;
            if (IsReadable(slot, 8)) std::memcpy(&destination, reinterpret_cast<const void*>(slot), 8);
            absolute = rel == 0;
            length = absolute ? 14 : 6;
        }
        if (!destination) {
            result.detail = std::format("the entry differs from the verified engine bytes and holds no jump (bytes {})",
                                        Bytes(function, std::min<std::size_t>(16, std::max<std::size_t>(prologue.size(), 8))));
            return result;
        }
        result.owner = ModuleOf(FollowJumps(destination));
        if (FollowJumps(destination) == reinterpret_cast<std::uintptr_t>(replacement)) {
            result.detail = "this replacement is already installed here";
            return result;
        }
        if (!allowChain || !IsExecutable(destination)) {
            result.detail = std::format("another module's jump at the entry ({}){}", result.owner, allowChain ? ", not executable" : ", bChainHooks=0");
            return result;
        }
        if (originalSlot) *originalSlot = destination;  // before the entry can reach the replacement
        if (absolute) {
            // FF 25 00000000 <abs64>: swap the absolute destination in place.
            const auto ours = reinterpret_cast<std::uint64_t>(replacement);
            if (!WriteCode(function + 6, &ours, 8)) {
                result.detail = "the entry could not be written";
                return result;
            }
        } else {
            const auto thunk = MakeThunk(function, replacement);
            std::int32_t rel{};
            if (!thunk || !Rel32(function + 5, thunk, rel)) {
                result.detail = "no memory near the entry for a thunk";
                return result;
            }
            std::uint8_t patch[6] = {0xE9, 0, 0, 0, 0, 0xCC};
            std::memcpy(patch + 1, &rel, 4);
            if (!WriteCode(function, patch, length)) {
                result.detail = "the entry could not be written";
                return result;
            }
        }
        result.status = HookResult::Status::Chained;
        result.original = destination;
        result.detail = std::format("chained over {}", result.owner);
    } catch (...) {
        result = {};
        result.detail = "exception while hooking";
    }
    return result;
}

}  // namespace fobj
