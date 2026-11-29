// Faster Objects FO4: machine-code helpers for a hook whose idle path must cost next to nothing (the cull seat: tens of thousands of calls a frame,
// most of them for groups it never touches). Engine free: the offline test checks and benches them on its own functions.
//   KeyGate: a stub in front of a hook. It compares one pointer-sized field of the object in rcx (the first argument) with a key and jumps straight on
//     to the original when they differ, to the hook when they match: two loads, a compare and a jump, no call frame, nothing written to memory. Only rax
//     and the flags change, both free at a function entry in the x64 convention; every argument register and the stack reach either side untouched.
//     The key lives on a data page of its own, away from the code, so writing it every frame never touches a cache line the processor runs from.
//   EntrySwitch: swaps the first eight bytes of a hooked function's entry between the hooked and the original state with one locked compare-exchange,
//     so a hook can be taken out of the game's path and put back at a point where nothing runs the function (the safe point).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

namespace fobj {

class KeyGate {
public:
    // A key no object holds: every call goes on to the original.
    static constexpr std::uintptr_t kNever = 1;

    KeyGate() = default;
    KeyGate(const KeyGate&) = delete;
    KeyGate& operator=(const KeyGate&) = delete;
    ~KeyGate();

    // field: the offset in the object rcx points at (below 2 GiB); hook: where a match goes. False when no memory could be had.
    bool Build(std::uint32_t field, const void* hook) noexcept;
    bool Ready() const noexcept { return code_ != nullptr; }
    // The stub's first instruction: what the function's entry is pointed at.
    const void* Entry() const noexcept { return code_; }
    // Where a mismatch goes. The hook helper writes it (HookEntry's originalSlot) before any call can reach the stub.
    std::uintptr_t* OriginalSlot() noexcept;
    // The value the field must hold for the hook to run; kNever for none. Any thread, one aligned store.
    void SetKey(std::uintptr_t key) noexcept;
    std::uintptr_t Key() const noexcept;

private:
    unsigned char* code_{nullptr};  // two pages: code, then data
};

class EntrySwitch {
public:
    // Before the hook goes in: the entry's first eight bytes as they are (the engine's, or a hook's from before). False when the entry is not 8-byte
    // aligned or not readable: the switch then never works, and the hook simply stays in.
    bool CaptureOriginal(std::uintptr_t entry) noexcept;
    // Right after the hook went in: the same bytes with it. False when they did not change.
    bool CaptureHooked() noexcept;
    bool Ready() const noexcept { return ready_ && !broken_; }
    bool Hooked() const noexcept { return hooked_; }
    bool Broken() const noexcept { return broken_; }
    // Puts the hook in (true) or takes it out (false), only where nothing runs the function. True when the entry holds the state asked for. When it
    // holds anything but one of the two (another module patched it since), the switch stops for good and leaves the entry as it found it.
    bool Set(bool hooked) noexcept;

private:
    std::uintptr_t entry_{0};
    std::uint64_t original_{0}, withHook_{0};
    bool ready_{false}, hooked_{true}, broken_{false};
};

}  // namespace fobj
