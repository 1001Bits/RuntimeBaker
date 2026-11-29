// Faster Objects FO4: the engine's own scaled collision.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/ScaledEngine.h"

#include "core/Addresses.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hooks.h"
#include "core/Log.h"
#include "core/WorkQueue.h"
#include "plugin/Engine.h"

#include <Windows.h>

#include <atomic>
#include <cstring>
#include <format>
#include <vector>

namespace fobj::scaled_engine {
namespace {

// What the path relies on besides the functions, the same in every supported runtime and held in the verified rows' bytes (SelfTest
// reads them from each table): NiStream's reader at +0x398 and writer at +0x3A0, NiBinaryStream's read at vtable +0x28 and write at
// +0x30, the engine adding the bytes moved to the binary stream's +8 (ScaledReaderSite, ScaledWriterSite); bhkPhysicsSystem's system
// data at +0x10 (ScaledSaveBinary) and its 0x28 bytes (CreateClone allocates its clone with that size); NiCloningProcess's scale at
// +0x68 (ScaledScaleReadSite) and the other fields NiObject::Clone() stores (the Cloning*Site rows).
constexpr std::size_t kStreamReader = 0x398, kStreamWriter = 0x3A0, kSystemData = 0x10, kSystemSize = 0x28;
// NiCloningProcess (0x78 bytes): the clone map (BSTScatterTable<NiObject*, NiObject*>) at +0x08 with its terminator at +0x18, the
// process set (BSTScatterTable<NiObject*, bool>) at +0x38 with its terminator at +0x48, the copy type at +0x60, the append character at
// +0x64 and the scale at +0x68/+0x6C/+0x70; every other field of an empty table is zero.
constexpr std::size_t kCloneMap = 0x08, kCloneMapEnd = 0x18, kProcessSet = 0x38, kProcessSetEnd = 0x48, kCopyType = 0x60, kAppendChar = 0x64,
                      kScale = 0x68, kProcessSize = 0x78, kProcessBuffer = 0x100;
static_assert(kScale + 3 * sizeof(float) <= kProcessSize && kProcessSize <= kProcessBuffer);
constexpr std::size_t kSinkCapacity = 8u << 20;

struct Api {
    void* (*operatorNew)(std::size_t){};
    void* (*systemCtor)(std::uintptr_t, std::uintptr_t){};
    void (*loadBinary)(std::uintptr_t, std::uint8_t*){};
    void (*saveBinary)(std::uintptr_t, std::uint8_t*){};
    void* (*createClone)(std::uintptr_t, std::uint8_t*){};
    void (*mapDtor)(std::uint8_t*){};
    void (*setDtor)(std::uint8_t*){};
    std::uintptr_t mapEnd{}, setEnd{};  // the two tables' static terminators
    const std::uint32_t* copyType{};    // NiObjectNET::ms_eCopyType
    const std::uint8_t* appendChar{};
    const std::int32_t* layout{};       // bhkStream's CurrentLayout: 0 is Amd64, the CK's packfiles
};
Api g_api;
std::atomic<int> g_state{0};  // 0 not asked, 1 available, 2 not
std::atomic<bool> g_faulted{false};

std::uintptr_t ReadPtr(std::uintptr_t address, std::size_t offset) noexcept {
    std::uintptr_t v{};
    std::memcpy(&v, reinterpret_cast<const void*>(address + offset), sizeof(v));
    return v;
}

// The minimal NiStream bhkStream uses: a reader at +0x398 (slot 5) and a writer at +0x3A0 (slot 6).
struct FakeIo {
    void** vtable;
    std::uint64_t position;  // advanced by the engine after each call
    const std::uint8_t* data;
    std::size_t size;
    std::uint8_t* sink;
    std::size_t sinkSize;
    std::size_t sinkCapacity;
    int unexpectedSlot;
    bool overflow;
};
std::size_t IoRead(FakeIo* self, void* dst, std::size_t n) noexcept {
    const auto pos = static_cast<std::size_t>(self->position);
    const std::size_t take = pos >= self->size ? 0 : std::min(n, self->size - pos);
    if (take) std::memcpy(dst, self->data + pos, take);
    return take;
}
std::size_t IoWrite(FakeIo* self, const void* src, std::size_t n) noexcept {
    if (self->sinkSize + n > self->sinkCapacity) {
        self->overflow = true;
        return 0;
    }
    std::memcpy(self->sink + self->sinkSize, src, n);
    self->sinkSize += n;
    return n;
}
template <int Slot>
std::size_t IoTrap(FakeIo* self, void*, std::size_t) noexcept {
    if (self->unexpectedSlot < 0) self->unexpectedSlot = Slot;
    return 0;
}
void* g_ioVtable[16] = {
    reinterpret_cast<void*>(&IoTrap<0>),  reinterpret_cast<void*>(&IoTrap<1>),  reinterpret_cast<void*>(&IoTrap<2>),  reinterpret_cast<void*>(&IoTrap<3>),
    reinterpret_cast<void*>(&IoTrap<4>),  reinterpret_cast<void*>(&IoRead),     reinterpret_cast<void*>(&IoWrite),    reinterpret_cast<void*>(&IoTrap<7>),
    reinterpret_cast<void*>(&IoTrap<8>),  reinterpret_cast<void*>(&IoTrap<9>),  reinterpret_cast<void*>(&IoTrap<10>), reinterpret_cast<void*>(&IoTrap<11>),
    reinterpret_cast<void*>(&IoTrap<12>), reinterpret_cast<void*>(&IoTrap<13>), reinterpret_cast<void*>(&IoTrap<14>), reinterpret_cast<void*>(&IoTrap<15>)};

void NiAddRef(std::uintptr_t object) noexcept {
    if (object) InterlockedIncrement(reinterpret_cast<volatile LONG*>(object + 8));
}
void NiRelease(std::uintptr_t object) noexcept {
    if (!object) return;
    if (InterlockedDecrement(reinterpret_cast<volatile LONG*>(object + 8)) == 0) {
        using DeleteFn = void (*)(std::uintptr_t);
        reinterpret_cast<DeleteFn>(ReadPtr(ReadPtr(object, 0), 0x8))(object);
    }
}

// NiCloningProcess as NiObject::Clone() builds it on its stack (every runtime builds it inline; only OG and VR keep an unused
// out-of-line constructor): empty tables with their terminators, the default copy type and append character, and the scale.
void BuildProcess(std::uint8_t* process, float scale) noexcept {
    std::memset(process, 0, kProcessBuffer);
    std::memcpy(process + kCloneMapEnd, &g_api.mapEnd, sizeof g_api.mapEnd);
    std::memcpy(process + kProcessSetEnd, &g_api.setEnd, sizeof g_api.setEnd);
    const std::uint32_t copyType = *g_api.copyType;
    std::memcpy(process + kCopyType, &copyType, sizeof copyType);
    process[kAppendChar] = *g_api.appendChar;
    const float scales[3] = {scale, scale, scale};
    std::memcpy(process + kScale, scales, sizeof scales);
}
// ... and releases it: the process set's destructor, then the clone map's (which frees the entry CopyMembers added).
void ReleaseProcess(std::uint8_t* process) noexcept {
    g_api.setDtor(process + kProcessSet);
    g_api.mapDtor(process + kCloneMap);
}

struct RunResult {
    DWORD exception;
    int stage;  // 1 ctor, 2 load, 3 clone, 4 save, 5 release
    bool noSystemData, noClone;
};
// SEH only: no C++ objects in this frame.
RunResult RunEngine(std::uint8_t* stream, float scale, float thenScale) noexcept {
    RunResult r{0, 0, false, false};
    std::uintptr_t system = 0;
    const float scales[2] = {scale, thenScale};
    const int count = thenScale != 1.0f ? 2 : 1;
    __try {
        r.stage = 1;
        system = reinterpret_cast<std::uintptr_t>(g_api.operatorNew(kSystemSize));
        if (!system) {
            r.noSystemData = true;
            return r;
        }
        g_api.systemCtor(system, 0);
        NiAddRef(system);
        r.stage = 2;
        g_api.loadBinary(system, stream);
        if (!ReadPtr(system, kSystemData)) {
            r.noSystemData = true;
        } else {
            std::uintptr_t current = system;
            for (int i = 0; i < count && !r.noClone; ++i) {
                r.stage = 3;
                alignas(16) std::uint8_t process[kProcessBuffer];
                BuildProcess(process, scales[i]);
                const auto clone = reinterpret_cast<std::uintptr_t>(g_api.createClone(current, process));
                NiAddRef(clone);
                ReleaseProcess(process);
                if (!clone || !ReadPtr(clone, kSystemData)) {
                    r.noClone = true;
                    NiRelease(clone);
                    break;
                }
                if (current != system) NiRelease(current);
                current = clone;
            }
            if (!r.noClone) {
                r.stage = 4;
                g_api.saveBinary(current, stream);
            }
            r.stage = 5;
            if (current != system) NiRelease(current);
        }
        r.stage = 5;
        NiRelease(system);
        r.stage = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r.exception = GetExceptionCode();
    }
    return r;
}

// The address a verified site's RIP-relative operand names (decoded from the table's bytes, which the game's equal), or 0.
std::uintptr_t SiteTarget(Runtime runtime, std::uintptr_t base, Addr site, std::size_t dispAt, std::size_t length) noexcept {
    const auto* entry = FindAddress(runtime, site);
    const auto target = entry ? RipTarget(*entry, dispAt, length) : std::nullopt;
    return target ? base + *target : 0;
}

bool Bind() noexcept {
    const auto& context = engine::CurrentContext();
    if (!context.base) return false;
    for (const auto addr : ScaledCollisionRows()) {
        if (engine::AddressOk(addr)) continue;
        const auto* entry = FindAddress(context.runtime, addr);
        Log().Warn("scaled collision: {} {}; the unscaled copy stands", Name(addr),
                   entry && entry->rva ? "differs from the verified engine" : "is not established for this game version");
        return false;
    }
    const auto at = [](Addr addr) { return engine::AddressOf(addr); };
    Api api;
    api.operatorNew = reinterpret_cast<decltype(api.operatorNew)>(at(Addr::EngineOperatorNew));
    api.systemCtor = reinterpret_cast<decltype(api.systemCtor)>(at(Addr::ScaledSystemCtor));
    api.loadBinary = reinterpret_cast<decltype(api.loadBinary)>(at(Addr::ScaledLoadBinary));
    api.saveBinary = reinterpret_cast<decltype(api.saveBinary)>(at(Addr::ScaledSaveBinary));
    api.createClone = reinterpret_cast<decltype(api.createClone)>(at(Addr::ScaledCreateClone));
    api.mapDtor = reinterpret_cast<decltype(api.mapDtor)>(at(Addr::CloningMapDtor));
    api.setDtor = reinterpret_cast<decltype(api.setDtor)>(at(Addr::CloningSetDtor));
    // lea rax,[terminator] (disp at +3 of 7), mov eax,[copy type] (+2 of 6), movzx eax,byte [append char] (+3 of 7), mov eax,[layout] (+2 of 6)
    api.mapEnd = SiteTarget(context.runtime, context.base, Addr::CloningMapSite, 3, 7);
    api.setEnd = SiteTarget(context.runtime, context.base, Addr::CloningSetSite, 3, 7);
    api.copyType = reinterpret_cast<const std::uint32_t*>(SiteTarget(context.runtime, context.base, Addr::CloningCopyTypeSite, 2, 6));
    api.appendChar = reinterpret_cast<const std::uint8_t*>(SiteTarget(context.runtime, context.base, Addr::CloningAppendSite, 3, 7));
    api.layout = reinterpret_cast<const std::int32_t*>(SiteTarget(context.runtime, context.base, Addr::ScaledLayoutSite, 2, 6));
    if (!api.mapEnd || !api.setEnd || !IsReadable(reinterpret_cast<std::uintptr_t>(api.copyType), 4) ||
        !IsReadable(reinterpret_cast<std::uintptr_t>(api.appendChar), 1) || !IsReadable(reinterpret_cast<std::uintptr_t>(api.layout), 4)) {
        Log().Warn("scaled collision: a global the path reads is not readable; the unscaled copy stands");
        return false;
    }
    if (*api.layout != 0) {
        Log().Warn("scaled collision: bhkStream's layout is {} (not Amd64, the verified one); the unscaled copy stands", *api.layout);
        return false;
    }
    g_api = api;
    Log().Info("scaled collision: the engine path is available ({})", RuntimeName(context.runtime));
    return true;
}
}  // namespace

bool Available() noexcept {
    int state = g_state.load(std::memory_order_acquire);
    if (state) return state == 1;
    const bool ok = Bind();
    g_state.store(ok ? 1 : 2, std::memory_order_release);
    return ok;
}

pipeline::ScaledResult Produce(const pipeline::ScaledRequest& request) noexcept {
    pipeline::ScaledResult out;
    try {
        out.key = request.key;
        if (!AssertSceneThread("scaled collision")) {
            out.error = "not on the main thread";
            out.retry = true;
            return out;
        }
        if (!Available() || g_faulted.load(std::memory_order_acquire)) {
            out.error = "the engine path is not available";
            out.retry = true;
            return out;
        }
        if (request.source.size() < 16 || request.source.size() > (64u << 20)) {
            out.error = "implausible source size";
            return out;
        }
        static std::vector<std::uint8_t> sink;
        if (sink.size() != kSinkCapacity) sink.assign(kSinkCapacity, 0);
        std::vector<std::uint8_t> framed(request.source.size() + 4);
        const auto size32 = static_cast<std::uint32_t>(request.source.size());
        std::memcpy(framed.data(), &size32, 4);
        std::memcpy(framed.data() + 4, request.source.data(), request.source.size());
        FakeIo reader{g_ioVtable, 0, framed.data(), framed.size(), nullptr, 0, 0, -1, false};
        FakeIo writer{g_ioVtable, 0, nullptr, 0, sink.data(), 0, sink.size(), -1, false};
        alignas(16) std::uint8_t stream[0x400]{};
        const auto readerAddress = reinterpret_cast<std::uintptr_t>(&reader);
        const auto writerAddress = reinterpret_cast<std::uintptr_t>(&writer);
        std::memcpy(stream + kStreamReader, &readerAddress, 8);
        std::memcpy(stream + kStreamWriter, &writerAddress, 8);
        const auto r = RunEngine(stream, request.scale, request.thenScale);
        if (r.exception) {
            g_faulted.store(true, std::memory_order_release);
            Stats().Add(Counter::ExceptionsCaught);
            out.error = std::format("engine exception 0x{:08X} at stage {}; no more of these this session", r.exception, r.stage);
            return out;
        }
        if (r.noSystemData || r.noClone) {
            out.error = r.noClone ? "CreateClone made no scaled system" : "LoadBinary made no physics system";
            return out;
        }
        if (reader.unexpectedSlot >= 0 || writer.unexpectedSlot >= 0) {
            out.error = std::format("unexpected stream call (slot {})", std::max(reader.unexpectedSlot, writer.unexpectedSlot));
            return out;
        }
        if (writer.overflow || writer.sinkSize < 8) {
            out.error = writer.overflow ? "output larger than the sink" : "SaveBinary wrote nothing";
            return out;
        }
        std::uint32_t written = 0;
        std::memcpy(&written, sink.data(), 4);
        if (written + 4 != writer.sinkSize || reader.position != framed.size()) {
            out.error = std::format("size field {} vs {} written; read {} of {}", written, writer.sinkSize - 4, reader.position, framed.size());
            return out;
        }
        out.bytes.assign(sink.begin() + 4, sink.begin() + 4 + written);
    } catch (const std::exception& error) {
        try {
            out.error = error.what();
        } catch (...) {
        }
    } catch (...) {
    }
    return out;
}

}  // namespace fobj::scaled_engine
