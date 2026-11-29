// Faster Objects FO4: the key gate stub and the entry switch (see CodeGate.h).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/CodeGate.h"

#include "core/Hooks.h"

#include <Windows.h>

#include <atomic>
#include <cstring>

namespace fobj {
namespace {

// Code on the first page, data on the second, so rip-relative operands reach it and nothing written at run time shares a page with code.
constexpr std::size_t kPage = 0x1000;
constexpr std::size_t kKey = 0x000, kHookSlot = 0x040, kOriginalSlot = 0x048;  // data page offsets: the key on a cache line of its own

void PutRel(unsigned char* code, std::size_t at, std::size_t instructionEnd, std::size_t target) {
    const auto rel = static_cast<std::int32_t>(static_cast<std::int64_t>(target) - static_cast<std::int64_t>(instructionEnd));
    std::memcpy(code + at, &rel, 4);
}

}  // namespace

KeyGate::~KeyGate() {
    if (code_) VirtualFree(code_, 0, MEM_RELEASE);
}

bool KeyGate::Build(std::uint32_t field, const void* hook) noexcept {
    if (code_ || !hook || field > 0x7FFFFFFFu) return false;
    auto* memory = static_cast<unsigned char*>(VirtualAlloc(nullptr, 2 * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!memory) return false;
    unsigned char* code = memory;
    unsigned char* data = memory + kPage;
    // 00 mov rax,[rcx+field]   07 cmp rax,[rip+key]   0E jne 16   10 jmp [rip+hook]   16 jmp [rip+original]   1C int3 padding
    static constexpr unsigned char kCode[] = {
        0x48, 0x8B, 0x81, 0, 0, 0, 0,     // mov rax, qword ptr [rcx + disp32]
        0x48, 0x3B, 0x05, 0, 0, 0, 0,     // cmp rax, qword ptr [rip + disp32]
        0x75, 0x06,                       // jne +6
        0xFF, 0x25, 0, 0, 0, 0,           // jmp qword ptr [rip + disp32]  (the hook)
        0xFF, 0x25, 0, 0, 0, 0,           // jmp qword ptr [rip + disp32]  (the original)
        0xCC, 0xCC, 0xCC, 0xCC,
    };
    std::memcpy(code, kCode, sizeof(kCode));
    std::memcpy(code + 3, &field, 4);
    PutRel(code, 0x0A, 0x0E, kPage + kKey);
    PutRel(code, 0x12, 0x16, kPage + kHookSlot);
    PutRel(code, 0x18, 0x1C, kPage + kOriginalSlot);
    const auto never = kNever;
    const auto target = reinterpret_cast<std::uintptr_t>(hook);
    std::memcpy(data + kKey, &never, 8);
    std::memcpy(data + kHookSlot, &target, 8);
    std::memset(data + kOriginalSlot, 0, 8);
    DWORD old = 0;
    if (!VirtualProtect(code, kPage, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(memory, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), code, kPage);
    code_ = code;
    return true;
}

std::uintptr_t* KeyGate::OriginalSlot() noexcept { return code_ ? reinterpret_cast<std::uintptr_t*>(code_ + kPage + kOriginalSlot) : nullptr; }

void KeyGate::SetKey(std::uintptr_t key) noexcept {
    if (!code_) return;
    std::atomic_ref<std::uintptr_t>(*reinterpret_cast<std::uintptr_t*>(code_ + kPage + kKey)).store(key, std::memory_order_release);
}

std::uintptr_t KeyGate::Key() const noexcept {
    if (!code_) return kNever;
    return std::atomic_ref<std::uintptr_t>(*reinterpret_cast<std::uintptr_t*>(code_ + kPage + kKey)).load(std::memory_order_acquire);
}

bool EntrySwitch::CaptureOriginal(std::uintptr_t entry) noexcept {
    ready_ = false;
    if (!entry || (entry & 7u) || !IsReadable(entry, 8)) return false;
    entry_ = entry;
    std::memcpy(&original_, reinterpret_cast<const void*>(entry), 8);
    return true;
}

bool EntrySwitch::CaptureHooked() noexcept {
    if (!entry_) return false;
    std::memcpy(&withHook_, reinterpret_cast<const void*>(entry_), 8);
    ready_ = withHook_ != original_;
    hooked_ = true;
    return ready_;
}

bool EntrySwitch::Set(bool hooked) noexcept {
    if (!ready_ || broken_) return false;
    if (hooked_ == hooked) return true;
    const std::uint64_t expected = hooked_ ? withHook_ : original_, target = hooked ? withHook_ : original_;
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(entry_), 8, PAGE_EXECUTE_READWRITE, &old)) {
        broken_ = true;
        return false;
    }
    const auto seen = static_cast<std::uint64_t>(InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(entry_), static_cast<LONG64>(target), static_cast<LONG64>(expected)));
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(entry_), 8, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(entry_), 8);
    if (seen == expected || seen == target) {
        hooked_ = hooked;
        return true;
    }
    broken_ = true;
    return false;
}

}  // namespace fobj
