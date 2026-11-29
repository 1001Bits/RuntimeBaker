// Faster Objects FO4: engine hooks and calls for the injection.
//
// Engine facts this file rests on (Ghidra Combined, OG 1.10.163; the offsets used below also read the same in the NG and AE
// disassembly of ClearPreCalcedData and QueueCombinedObjectArt):
// - Wipes: TESObjectCELL::ClearPreCalcedData is called from the ConstructObject lambda and from TESWorldSpace::LoadCell;
//   LoadAllTempData has its own copy of the wipe, armed at entry when the winning file is no master and preCombineDate is 0.
//   So one detour stops the first two and a date written at LoadAllTempData's entry disarms the third. The date is used for
//   nothing else; XCRI (0xC5) and the date are load-order data: TESObjectCELL::SaveGame writes neither.
// - Art: LoadTask::Func15 builds PreCombined[\<plugin>]\%08X_%08X_OC.NIF and %08X_Physics.NIF and passes each to
//   ModelDB::QueuedHandles::AddRequest (its only two callers). BSModelDB::NameContext prefixes meshes\, and the entry's stream
//   comes from EntryDBBaseUtil::GetOrCreateEntryStream: first SDirectory2::Retrieve (archives, plus loose files seen at
//   startup), and only on a miss the root location. So a file written during play never shadows an archive entry. What we do:
//   our names under a folder of our own, RegisterStreamAt(name, location) puts them in the directory with one engine
//   LooseFileLocation over the cache folder. No hook on any file open, no file in Data.
// - A missing file: its handle holds a null root. Attach skips that key without a crash, and its refs have no 3D (a hole).
//   Hence the presence and whitelist check before anything is kept.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "plugin/InjectEngine.h"

#include "core/Addresses.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hooks.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/WorkQueue.h"
#include "plugin/Engine.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fobj::inject_engine {
namespace {
using inject::CellPlan;
using inject::PlanTable;

// ---- layouts (OG PDB; NG and AE as noted above) ----------------------------------------------------------------------------
constexpr std::ptrdiff_t kFormFlags = 0x10, kFormId = 0x14, kFormType = 0x1A;
constexpr std::uint8_t kTypeCell = 0x3F, kTypeRef = 0x40;
constexpr std::uint32_t kFlagDeleted = 0x20, kFlagAltered = 0x2, kFlagDisabled = 0x800;
constexpr std::ptrdiff_t kCellFlags = 0x40, kCellState = 0x44, kCellExtra = 0x48, kCellWorld = 0xC8, kCellLoaded = 0xD0, kCellVisDate = 0xEC,
                         kCellPreDate = 0xEE;
constexpr std::ptrdiff_t kLoadedArtCount = 0xD0, kLoadedGeometry = 0x188, kLoadedAttached = 0x210, kLoadedRegistered = 0x216;
constexpr std::ptrdiff_t kRefParent = 0xB8, kRefAngle = 0xC0, kRefLocation = 0xD0, kRefLoaded = 0xF0, kLoadedRef3D = 0x08;
constexpr std::ptrdiff_t kExtraMap = 0x20, kExtraMapCapacity = 0x24, kExtraMapFree = 0x28, kExtraMapEntries = 0x40, kExtraKeys = 0x48,
                         kExtraKeyCount = 0x58, kExtraSideCapacity = 0x6C, kExtraSideFree = 0x70, kExtraSideEntries = 0x88;
constexpr std::size_t kExtraSize = 0x90;
// NG and AE build the object inline (ExtraDataList::Load's XCRI branch, NG 0x14022256E..0x14022269F): type byte +0x12, the uint map's
// sentinel at +0x30 (map +0x10) and the reference set's at +0x78 (set +0x68, +0x10). Every other field starts at zero.
constexpr std::ptrdiff_t kExtraType = 0x12, kExtraMapSentinel = 0x30, kExtraSideSentinel = 0x78;
constexpr std::uint8_t kExtraCombinedRefs = 0xC5;
constexpr std::ptrdiff_t kAvParent = 0x28, kAvCollision = 0x100, kAvFlags = 0x108, kNodeChildren = 0x128, kNodeChildCount = 0x132;
// NiObject's vtable (OG 0x142E142C8): +0x20 IsNode, +0x40 IsGeometry, +0x50 IsTriShape. Geometry that is no tri shape (particles, lines) answers only the second.
constexpr std::ptrdiff_t kVtIsNode = 0x20, kVtIsGeometry = 0x40;
// The request's data (BGSCombinedCellGeometryDB::Data, behind the handle at loadedData+0x188): two scatter tables of 0x18-byte rows and the physics node.
// AttachCombinedObjectArt (OG 0x1403B3C20) looks every key of the 0xC5 data up in the second (key -> the file's root node), appends the root to loadedData+0xC0 and,
// through its lambda (0x1403CA2C0), one fade node per geometry from the first (geometry -> fade node); a key it does not find is skipped, the cell attached all the same.
constexpr std::ptrdiff_t kHandleData = 0x20, kDataGeometryCapacity = 0x0C, kDataGeometryEntries = 0x28, kDataRootCapacity = 0x3C, kDataRootEntries = 0x58;
constexpr std::size_t kDataSize = 0x68, kDataRow = 0x18;
constexpr std::ptrdiff_t kDataRowValue = 0x08, kDataRowNext = 0x10;
// Where these offsets were read (the root table in AttachCombinedObjectArt, the geometry table in its lambda_27a7d64a, the handle at
// loadedData+0x188 and the attached flag at +0x210 in both; dumps in build\notes-backup-20261115\versions-port\ghidra): OG above;
// NG 0x140475AD0 (ng-p2) and its lambda 0x140490CB0 (ng-p4); AE 1.11.240 0x1404C9C70 (a240-p3) and its lambda 0x1404E4FE0 (a240-p4); VR 0x14039A2F0 and
// lambda 0x1403B0DC0 (vr-p3), byte for byte OG's code; AE 1.11.191 0x1404C9940 and 1.11.221 0x1404C9950 (a191-p5, a221-p5) with
// their lambdas (a191-p4, a221-p4). Elsewhere the art data is not read and its keys are not hidden.
bool ArtLayoutRead(Runtime runtime) noexcept {
    switch (runtime) {
    case Runtime::OG_1_10_163:
    case Runtime::NG_1_10_984:
    case Runtime::AE_1_11_191:
    case Runtime::AE_1_11_221:
    case Runtime::AE_1_11_240:
    case Runtime::VR_1_2_72: return true;
    default: return false;
    }
}

// ---- a reference's material swap and object mods (parity B) ------------------------------------------------------------------
// TESObjectREFR keeps its extra data behind a pointer; ExtraDataList::GetMaterialSwap (Addr::ExtraListGetMaterialSwap, called) reads
// the ExtraMaterialSwap extra and returns its BGSMaterialSwap*. OMODs live in the object instance extra (BGSObjectInstanceExtra) and
// the instance data extra. Only where these offsets and types were read in Ghidra for the running version (SwapLayoutRead) and the
// function's bytes check out; elsewhere nothing is read and every check that needs the swap refuses (fail closed).
// OG: GetMaterialSwap (0x14009AB80) is GetExtraData(list, 0xB9) and returns the extra's +0x18 (Ghidra Combined, scratchpad
// ck-re\dumps\og-a2.txt; the CK's 0xBB is another build's numbering). TESObjectCELL::BuildCollectedObjectsForRefs' lambda (0x1403CA960)
// applies exactly that swap to the clone it combines: the ref's own swap is this extra.
// F4SE's headers (0.7.9 for AE 1.11.240 and F4SEVR for VR 1.2.72) agree on all three: extraDataList at 0x100, ObjectInstance 0x35,
// InstanceData 0xBA, and MaterialSwap 0xB9 with its swap at +0x18 (0x2F is ExtraScale there).
// Read in Ghidra Combined per version (build\notes-backup-20261115\parity-b\ghidra\sw3-<program>.txt, 20 Nov 2026): TESObjectREFR::GetExtraData
// loads the list from +0x100 and takes its lock at +0x20 (OG 0x140045EE0, NG 0x14026A590, AE 1.11.191 0x1402BE890, AE 1.11.240 0x1402BEBB0, VR 0x140046B30; AE 1.11.221 has no name for it,
// its callers of GetMaterialSwap pass ref+0x100: SpawnExplosionSpecialDebris3D, QueuedReference::Func14);
// ExtraDataList::CreateInstanceData tests the list's presence bits for 0xBA and 0x35 and walks the list for those types (OG 0x14008A260, NG
// 0x14022A880, AE 1.11.191 and 1.11.221 0x14027EB90, AE 1.11.240 0x14027EEB0, VR 0x14008AE70); GetMaterialSwap is GetExtraData(list, 0xB9), +0x18, its 25 bytes the
// table's ExtraListGetMaterialSwap row (OG, NG, AE 1.11.240 and VR checked against the executables too). OG's ExtraMaterialSwap constructor writes
// type 0xB9, its swap at +0x18. OMOD swaps never use this extra: BGSModelMaterialSwap::SwapMaterials applies the instance data's swap array
// (TBO_InstanceData vtable +0x50) after it, hence "object mods" refuse on their own.
constexpr std::ptrdiff_t kRefExtraList = 0x100;        // TESObjectREFR::extraList (BSTSmartPointer<ExtraDataList>)
constexpr std::uint8_t kExtraObjectInstance = 0x35;    // BGSObjectInstanceExtra's type (the OMOD list)
constexpr std::uint8_t kExtraInstanceData = 0xBA;      // ExtraInstanceData's type (TBO_InstanceData, its swap array)
constexpr std::uint8_t kTypeMaterialSwap = 0x91;       // BGSMaterialSwap's form type (ConcreteFormFactory<BGSMaterialSwap,145>)
bool SwapLayoutRead(Runtime runtime) noexcept {
    switch (runtime) {
    case Runtime::OG_1_10_163:
    case Runtime::NG_1_10_984:
    case Runtime::AE_1_11_191:
    case Runtime::AE_1_11_221:
    case Runtime::AE_1_11_240:
    case Runtime::VR_1_2_72: return true;
    default: return false;
    }
}

template <class T>
T Read(const void* base, std::ptrdiff_t offset) noexcept {
    T value{};
    std::memcpy(&value, static_cast<const std::byte*>(base) + offset, sizeof(T));
    return value;
}
template <class T>
void Write(void* base, std::ptrdiff_t offset, T value) noexcept {
    std::memcpy(static_cast<std::byte*>(base) + offset, &value, sizeof(T));
}
std::uint32_t FormIdOf(const void* form) noexcept { return Read<std::uint32_t>(form, kFormId); }
std::uint8_t FormTypeOf(const void* form) noexcept { return Read<std::uint8_t>(form, kFormType); }

void* (*g_getExtraForSwaps)(void* list, std::uint8_t type) = nullptr;  // ExtraDataList::GetExtraData, set by ResolveApi
const void* (*g_getMaterialSwap)(void* list) = nullptr;                // ExtraDataList::GetMaterialSwap, set by ResolveApi

// The reference's material swap (the form id of its ExtraMaterialSwap's swap, 0 = none) and whether it has object mods. Main
// thread. False when it cannot be told: the layout is not verified here, or the swap pointer is no BGSMaterialSwap.
bool ReadSwap(const void* ref, std::uint32_t& swap, bool& objectMods) noexcept {
    swap = 0;
    objectMods = false;
    if (!g_getExtraForSwaps || !g_getMaterialSwap || !SwapLayoutRead(engine::CurrentContext().runtime)) return false;
    try {
        void* list = Read<void*>(ref, kRefExtraList);
        if (!list) return true;  // no extra data at all
        if (const void* form = g_getMaterialSwap(list)) {
            // Its head through a fault-safe copy (no VirtualQuery: the poll reads refs every frame), then the form type.
            std::byte head[0x20]{};
            if (!CopyIfReadable(head, reinterpret_cast<std::uintptr_t>(form), sizeof(head)) || Read<std::uint8_t>(head, kFormType) != kTypeMaterialSwap) return false;
            swap = Read<std::uint32_t>(head, kFormId);
        }
        objectMods = g_getExtraForSwaps(list, kExtraObjectInstance) != nullptr || g_getExtraForSwaps(list, kExtraInstanceData) != nullptr;
        return true;
    } catch (...) {
        return false;
    }
}

// ---- engine entry points -----------------------------------------------------------------------------------------------------
struct Api {
    void* (*getForm)(std::uint32_t){};
    void* (*getExtra)(void* list, std::uint8_t type){};
    bool (*isCombined)(void* cell, void* ref){};
    void (*queueArt)(void* cell){};
    void (*detachArt)(void* cell){};
    void (*reAdd)(void* cell){};
    void (*addReference)(void* cell, void* ref, bool){};
    void (*set3D)(void* ref, void* node, bool queueHavokDetach){};
    void (*lockWrite)(void* lock){};
    void (*unlockWrite)(void* lock){};
    void (*removeExtra)(void* baseList, std::uint8_t type){};
    void (*addExtra)(void* list, void* extra){};
    void* (*operatorNew)(std::size_t){};
    void* (*extraCtor)(void* mem, std::uint32_t mapCapacity, std::uint32_t keyCapacity){};
    void (*arrayAdd)(void* array, const std::uint32_t* value){};
    void (*crc)(std::uint32_t* out, std::uint32_t value, std::uint32_t seed){};
    bool (*mapSetAt)(void* map, void* entries, std::uint32_t hash, const std::uint32_t* key, const std::uint32_t* value, void* outAux){};
    void (*mapRehash)(void* map){};
    void (*registerStream)(const char* name, void* location){};
    void* (*looseCtor)(void* location, const char* prefix){};
    // NG and AE: no constructor; the location is built inline from its vftable and a BSFixedString.
    const void* looseVtbl{};
    void* (*fixedStringCtor)(void* string, const char* text){};
    // NG and AE: ExtraCombinedRefs is built inline from its vftable and the two sentinels, and refs go in by the 3-argument SetAt.
    bool (*mapSetAt3)(void* map, const std::uint32_t* key, const std::uint32_t* value){};
    const void* extraVtbl{};
    const void* mapSentinel{};
    const void* setSentinel{};
};
Api g_api;
bool g_apiResolved = false;

template <class F>
void Bind(F& slot, Addr addr) noexcept {
    slot = engine::AddressOk(addr) ? reinterpret_cast<F>(engine::AddressOf(addr)) : nullptr;
}

// A callee read from a verified function's code: the call at `offset` must be there.
template <class F>
void BindCallIn(F& slot, Addr function, std::ptrdiff_t offset) noexcept {
    slot = nullptr;
    if (!engine::AddressOk(function)) return;
    const auto at = engine::AddressOf(function) + offset;
    if (!IsReadable(at, 5) || *reinterpret_cast<const std::uint8_t*>(at) != 0xE8) return;
    std::int32_t rel{};
    std::memcpy(&rel, reinterpret_cast<const void*>(at + 1), 4);
    slot = reinterpret_cast<F>(at + 5 + rel);
}

// The address a verified `lea r64,[rip+disp32]` code site names (disp32 at +3 of the 7-byte instruction), or null.
const void* SiteTarget(Addr site) noexcept {
    if (!engine::AddressOk(site)) return nullptr;
    const auto at = engine::AddressOf(site);
    std::int32_t disp{};
    std::memcpy(&disp, reinterpret_cast<const void*>(at + 3), 4);
    return reinterpret_cast<const void*>(at + 7 + disp);
}

void ResolveApi() noexcept {
    if (g_apiResolved) return;
    g_apiResolved = true;
    Bind(g_api.getForm, Addr::FormGetByNumericId);
    Bind(g_api.getExtra, Addr::ExtraListGetExtra);
    g_getExtraForSwaps = g_api.getExtra;
    Bind(g_getMaterialSwap, Addr::ExtraListGetMaterialSwap);
    Bind(g_api.isCombined, Addr::CellIsCombinedRef);
    Bind(g_api.queueArt, Addr::CellQueueCombinedObjectArt);
    Bind(g_api.detachArt, Addr::CellDetachCombinedObjectArt);
    Bind(g_api.reAdd, Addr::CellReAddCombinedRefs);
    Bind(g_api.addReference, Addr::CellAddReference);
    Bind(g_api.set3D, Addr::RefSet3D);
    // ClearPreCalcedData calls exactly these (OG 0x1403BCFEC, F7, 09; the same offsets on NG and AE).
    BindCallIn(g_api.lockWrite, Addr::CellClearPreCalcedData, 0x2C);
    BindCallIn(g_api.removeExtra, Addr::CellClearPreCalcedData, 0x37);
    BindCallIn(g_api.unlockWrite, Addr::CellClearPreCalcedData, 0x49);
    Bind(g_api.addExtra, Addr::ExtraListAddExtra);
    Bind(g_api.operatorNew, Addr::EngineOperatorNew);
    Bind(g_api.extraCtor, Addr::ExtraCombinedRefsCtor);
    Bind(g_api.arrayAdd, Addr::ArrayUIntAdd);
    Bind(g_api.crc, Addr::CrcGenerate);
    Bind(g_api.mapSetAt, Addr::MapUIntSetAt);
    Bind(g_api.mapRehash, Addr::MapUIntRehash);
    Bind(g_api.registerStream, Addr::ResourceRegisterStreamAt);
    Bind(g_api.looseCtor, Addr::LooseFileLocationCtor);
    Bind(g_api.fixedStringCtor, Addr::FixedStringCtor);
    Bind(g_api.mapSetAt3, Addr::MapUIntSetAt3);
    g_api.extraVtbl = SiteTarget(Addr::ExtraCombinedRefsVtblSite);
    g_api.mapSentinel = SiteTarget(Addr::MapUIntSentinelSite);
    g_api.setSentinel = SiteTarget(Addr::RefSetSentinelSite);
    if (engine::AddressOk(Addr::LooseFileLocationVtblSite)) {
        const auto at = engine::AddressOf(Addr::LooseFileLocationVtblSite);  // lea rax,[rip+disp32]: 48 8D 05 <disp32>
        std::int32_t disp{};
        std::memcpy(&disp, reinterpret_cast<const void*>(at + 3), 4);
        g_api.looseVtbl = reinterpret_cast<const void*>(at + 7 + disp);
    }
}

// A loose file location on a folder: the out-of-line constructor where the game has one (OG), else the inline build NG and AE use
// for their default locations (DefaultLocationData's constructor, NG 0x141595C30): +0 vftable, +8 byte 0, +0x10 BSFixedString of the
// prefix. Either way RegisterDefaultLocations' +0x18 = 0x200 and +0x1C = 1 follow. False when this game version has neither.
bool CanBuildLocation() noexcept { return g_api.looseCtor || (g_api.looseVtbl && g_api.fixedStringCtor); }
bool BuildLocation(std::byte* storage, const char* prefix) noexcept {
    if (g_api.looseCtor) {
        g_api.looseCtor(storage, prefix);
    } else if (g_api.looseVtbl && g_api.fixedStringCtor) {
        std::memset(storage, 0, 0x20);
        Write<const void*>(storage, 0, g_api.looseVtbl);
        Write<std::uint8_t>(storage, 8, 0);
        g_api.fixedStringCtor(storage + 0x10, prefix);
    } else {
        return false;
    }
    Write<std::uint32_t>(storage, 0x18, 0x200);
    Write<std::uint8_t>(storage, 0x1C, 1);
    return true;
}

bool CanDrop() noexcept {
    return g_api.getForm && g_api.getExtra && g_api.detachArt && g_api.reAdd && g_api.addReference && g_api.lockWrite && g_api.removeExtra && g_api.unlockWrite;
}
// OG (and VR) construct ExtraCombinedRefs and insert by the 6-argument SetAt with our CRC and Rehash; NG and AE build it inline and
// insert by the 3-argument SetAt, which hashes and grows the table itself.
bool CanBuildExtraByCtor() noexcept { return g_api.extraCtor && g_api.crc && g_api.mapSetAt && g_api.mapRehash; }
bool CanBuildExtraInline() noexcept { return g_api.extraVtbl && g_api.mapSentinel && g_api.setSentinel && g_api.mapSetAt3; }
bool CanBuild() noexcept {
    return g_api.getForm && g_api.getExtra && g_api.addExtra && g_api.operatorNew && g_api.arrayAdd && g_api.queueArt && g_api.set3D &&
           (CanBuildExtraByCtor() || CanBuildExtraInline());
}

// The empty object ExtraDataList::Load makes for an XCRI with no references (NG/AE): zeroed, then the vftable, the type and the two
// end-of-chain sentinels. Its map grows on the first SetAt (capacity 0, no entries: SetAt rehashes first, as Load's map would).
void* BuildExtraInline(void* memory) noexcept {
    std::memset(memory, 0, kExtraSize);
    Write<const void*>(memory, 0, g_api.extraVtbl);
    Write<std::uint8_t>(memory, kExtraType, kExtraCombinedRefs);
    Write<const void*>(memory, kExtraMapSentinel, g_api.mapSentinel);
    Write<const void*>(memory, kExtraSideSentinel, g_api.setSentinel);
    return memory;
}

std::atomic<const PlanTable*> g_table{nullptr};
std::atomic<bool> g_changesOpen{false};
// bCheckMaterialSwaps on a game version whose swap layout is not verified: every plan's refs would refuse at verify, so no wipe is
// stopped for one (the engine's own state from the start, no keep-then-drop).
std::atomic<bool> g_swapsBlockKeep{false};
std::atomic<bool> g_serveOk{false};   // our files can be asked for
std::atomic<bool> g_serveFailed{false};  // registering them failed: nothing of ours is asked for or kept on their account
std::atomic<bool> g_visOk{false};        // both tome hooks are in: our tomes can be asked for
bool g_keepOn = false;

void* ExtraOf(void* cell) noexcept {
    void* list = Read<void*>(cell, kCellExtra);
    return list && g_api.getExtra ? g_api.getExtra(list, kExtraCombinedRefs) : nullptr;
}

// ---- stopping a wipe ---------------------------------------------------------------------------------------------------------
bool ShouldKeep(void* cell) noexcept {
    try {
        if (!g_keepOn) return false;
        const auto* table = g_table.load(std::memory_order_acquire);
        if (!table) return false;
        const auto id = FormIdOf(cell);
        const auto* plan = table->Find(id);
        if (!plan) return false;
        if (plan->BakedArt() && g_serveFailed.load(std::memory_order_acquire)) {
            Stats().Refuse(Refusal::PlanPathUnusable);
            return false;
        }
        if (g_swapsBlockKeep.load(std::memory_order_acquire) && !plan->refs.empty()) {
            Stats().Refuse(Refusal::RefSwapUnknown);
            Log().Once(LogLevel::Warn, "inject:swapsUnread", id, "cell {:08X}: the engine's wipe goes ahead: material swaps cannot be read on this game version", id);
            return false;
        }
        inject::ExtraFacts facts;
        if (void* extra = ExtraOf(cell)) {
            facts.present = true;
            const auto keyCount = Read<std::uint32_t>(extra, kExtraKeyCount);
            const auto* keys = Read<const std::uint32_t*>(extra, kExtraKeys);
            if (keys && keyCount) facts.keys = {keys, keyCount};
            facts.mapCount = Read<std::uint32_t>(extra, kExtraMapCapacity) - Read<std::uint32_t>(extra, kExtraMapFree);
        }
        const auto verdict = inject::DecideKeep(plan, facts);
        if (!verdict.keep) {
            if (verdict.refusal != Refusal::Count) {
                Stats().Refuse(verdict.refusal);
                Log().Once(LogLevel::Warn, Name(verdict.refusal), id, "cell {:08X}: the engine's wipe goes ahead: {}", id, Name(verdict.refusal));
            }
            return false;
        }
        table->NoteKept(id);
        return true;
    } catch (...) {
        return false;
    }
}

std::uintptr_t g_origClear = 0, g_origLoadAll = 0, g_origAddRequest = 0;

std::uint64_t ClearPreCalcedThunk(void* cell) {
    if (cell && ShouldKeep(cell)) {
        Stats().Add(Counter::WipesPrevented);
        Log().Once(LogLevel::Info, "inject:wipeStopped", FormIdOf(cell), "cell {:08X}: wipe stopped (thread {})", FormIdOf(cell), GetCurrentThreadId());
        return 0;
    }
    return reinterpret_cast<std::uint64_t (*)(void*)>(g_origClear)(cell);
}

std::uint64_t LoadAllTempDataThunk(void* cell) {
    // The inline wipe arms itself at entry from the date. A non-zero date disarms it and changes nothing else.
    if (cell && (Read<std::uint8_t>(cell, kCellFlags) & 0x10) == 0 && Read<std::uint16_t>(cell, kCellPreDate) == 0 && ShouldKeep(cell)) {
        const auto* table = g_table.load(std::memory_order_acquire);
        const auto* plan = table ? table->Find(FormIdOf(cell)) : nullptr;
        Write<std::uint16_t>(cell, kCellPreDate, plan && plan->precombineDate ? plan->precombineDate : std::uint16_t{1});
        Stats().Add(Counter::DatesWritten);
        Stats().Add(Counter::WipesPrevented);
    }
    return reinterpret_cast<std::uint64_t (*)(void*)>(g_origLoadAll)(cell);
}

// ---- our files -----------------------------------------------------------------------------------------------------------------
// The _OC files handed over since the session reset (rewritten names). Any thread.
std::mutex* g_modelLock = new std::mutex();
std::unordered_set<std::string>* g_modelServed = new std::unordered_set<std::string>();

void NoteModelServed(const char* rewritten) noexcept {
    try {
        std::scoped_lock guard(*g_modelLock);
        g_modelServed->insert(rewritten);
    } catch (...) {
    }
}

std::int32_t AddRequestThunk(void* task, const char* path, void* args) {
    const char* use = path;
    if (path && g_serveOk.load(std::memory_order_acquire)) {
        if (const auto* table = g_table.load(std::memory_order_acquire)) {
            if (const char* rewritten = table->Rewrite(path)) {
                use = rewritten;
                Stats().Add(Counter::FilesServed);
                NoteModelServed(rewritten);
            }
        }
    }
    return reinterpret_cast<std::int32_t (*)(void*, const char*, void*)>(g_origAddRequest)(task, use, args);
}

// ---- keys after the engine's (Recipe::Added: a settlement's player-built objects) ------------------------------------------------
// QueueCombinedObjectArt asks for one _OC file per key in the cell's ExtraCombinedRefs key array (+0x48, count +0x58). A row whose
// keys go beyond the engine's (its own keys first, in the same order) gets the missing ones appended at its entry, so the art of the
// new keys loads with the rest and its chunks follow the engine's in the preCombined list (the order our tome's ids assume). The
// form -> key map is left alone: the objects of the new keys keep their own 3D (their drawn shapes hide once the chunks are in).
// ExtraDataList::Load refills the array from XCRI when the cell record loads again, so this runs at every queue. But a cell record
// that stays in memory (Sanctuary's, across loads and a trip to Vault 81) keeps the keys we appended last time: the engine's own
// count is remembered at the first append, and our old tail is cut back to it before this row's keys go on (lab u7e-edit12: 32
// keys in the array for a row of 34, keyMismatch). With no row for the cell any more the tail goes as well. Loader threads.
// The load path asks for the art without a queue: TES::GridArrayLoad and TES::LoadInterior call AttachCombinedObjectArt, whose
// UpdateRequest makes the LoadTask (it copies the key array, OG 0x1403640E0) when the cell has none yet. So every first load of a session
// took the engine's keys only ("the added keys have no model yet", every g3/g4/u7e first load, fl-<program> dumps of 21 Nov): the attach
// is hooked as well, with the same append (PlanKeyAppend).
std::uintptr_t g_origQueueArt = 0, g_origAttachArt = 0;
std::atomic<bool> g_appendOk{false};
std::mutex* g_engineKeysLock = new std::mutex();
std::unordered_map<std::uint32_t, std::uint32_t>* g_engineKeyCount = new std::unordered_map<std::uint32_t, std::uint32_t>();  // cell -> engine's key count

void AppendPlanKeys(void* cell) noexcept {
    if (!g_appendOk.load(std::memory_order_acquire) || !g_api.arrayAdd || !g_serveOk.load(std::memory_order_acquire)) return;
    const auto id = FormIdOf(cell);
    void* extra = ExtraOf(cell);
    if (!extra) return;
    const auto count = Read<std::uint32_t>(extra, kExtraKeyCount);
    const auto* have = Read<const std::uint32_t*>(extra, kExtraKeys);
    if (count && !have) return;
    std::optional<std::uint32_t> known;
    try {
        std::scoped_lock guard(*g_engineKeysLock);
        if (const auto it = g_engineKeyCount->find(id); it != g_engineKeyCount->end()) known = it->second;
    } catch (...) {
        return;
    }
    const auto* table = g_table.load(std::memory_order_acquire);
    const auto* plan = table ? table->Find(id) : nullptr;
    inject::KeyAppend step;
    try {
        step = inject::PlanKeyAppend(plan, std::span<const std::uint32_t>(have, count), known);
        if (step.rememberEngine) {
            std::scoped_lock guard(*g_engineKeysLock);
            g_engineKeyCount->emplace(id, step.engine);
        }
    } catch (...) {
        return;
    }
    if (step.keep < count) Write<std::uint32_t>(extra, kExtraKeyCount, step.keep);  // a plain uint array: cutting the count is all a shrink is
    auto* keysArray = static_cast<std::byte*>(extra) + kExtraKeys;
    for (const std::uint32_t key : step.append) {
        g_api.arrayAdd(keysArray, &key);
        Stats().Add(Counter::KeysInjected);
    }
}

std::uint64_t QueueArtThunk(void* cell, std::uint64_t rdx, std::uint64_t r8, std::uint64_t r9) {
    if (cell) AppendPlanKeys(cell);
    using Fn = std::uint64_t (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t);
    return reinterpret_cast<Fn>(g_origQueueArt)(cell, rdx, r8, r9);
}

std::uint64_t AttachArtThunk(void* cell, std::uint64_t rdx, std::uint64_t r8, std::uint64_t r9) {
    if (cell) AppendPlanKeys(cell);
    using Fn = std::uint64_t (*)(void*, std::uint64_t, std::uint64_t, std::uint64_t);
    return reinterpret_cast<Fn>(g_origAttachArt)(cell, rdx, r8, r9);
}

// ---- the engine's index preload -------------------------------------------------------------------------------------------------
// At a load, CellLoaderTask's constructors (OG 0x140391390 exterior, 0x1403914A0 interior) and PreloadCellsOnPath ask
// BGSCombinedCellGeometryDB::RequestPreload (OG 0x14035D830) for each cell's combined art before the cell is queued: when the
// combined-geometry index (CDX) has the cell, it makes the cell's EntryDB entry and a LoadTask whose keys come from the index, not
// from the cell's key array. QueueCombinedObjectArt and AttachCombinedObjectArt then find the entry and make no LoadTask
// (UpdateRequest does only for a new entry), so a row's added keys never loaded: lab d2-settle-diag (21 Nov) asked for DD61's 32
// engine keys 0.7 s before the cell's first queue, then "the added keys have no model yet" at every first load. A cell whose row
// adds keys skips the preload, as the engine itself does for an exterior cell whose last file is not a master (CellLoaderTask): its
// art loads through the queue, with our keys appended. Arguments: the worldspace's form id, grid x, y and the worldspace for an
// exterior; the cell's form id, 0, 0 and null for an interior. Returns 1, as for a cell the index does not have. Loader threads.
constexpr std::ptrdiff_t kCellData = 0x50;  // EXTERIOR_DATA* for an exterior: grid x at +0, y at +4 (TESObjectCELL::GetDataX/Y)
std::atomic<const std::unordered_set<std::uint32_t>*> g_attachedSource{nullptr};  // Features' record of attached cells (main thread)
constexpr std::size_t kGridsToLoadDisp = 2, kGridsToLoadLength = 6;  // GridsToLoadSite: mov eax, [rip+rel32]
std::uintptr_t g_origPreload = 0;

// The cell of a row that adds keys among the exterior cells x0 <= x < x0 + size, y0 <= y < y0 + size of the worldspace worldId,
// or 0. By the row's place from its plugin record; a row without one (an older bake) by the cell's form: the worldspace's form id
// (RequestPreload tests its fourth argument only for null) and the grid at cell+0x50, which a save load's first grid preload comes
// before (d4-settle-diag: the form unreadable at the first of the load's two grid preloads, read at the second).
std::uint32_t AddingCellIn(const inject::PlanTable& table, std::uint32_t worldId, std::int32_t x0, std::int32_t y0, std::int32_t size) {
    const auto inside = [&](std::int32_t x, std::int32_t y) { return x >= x0 && x < x0 + size && y >= y0 && y < y0 + size; };
    for (const auto& plan : table.Plans()) {
        if (!inject::AddsKeys(plan)) continue;
        if (plan.gridKnown) {
            if (plan.worldId == worldId && inside(plan.gridX, plan.gridY)) return plan.cell;
            continue;
        }
        if (!g_api.getForm) continue;
        void* cell = g_api.getForm(plan.cell);
        if (!cell || FormTypeOf(cell) != kTypeCell || (Read<std::uint8_t>(cell, kCellFlags) & 1) != 0) continue;
        const auto* data = Read<const std::byte*>(cell, kCellData);
        const void* cellWorld = Read<const void*>(cell, kCellWorld);
        if (!data || !cellWorld || FormIdOf(cellWorld) != worldId) continue;
        if (inside(Read<std::int32_t>(data, 0), Read<std::int32_t>(data, 4))) return plan.cell;
    }
    return 0;
}

bool PreloadSkipsOk() noexcept { return g_appendOk.load(std::memory_order_acquire) && g_serveOk.load(std::memory_order_acquire); }

void NotePreloadSkipped(std::uint32_t cell, const char* how) noexcept {
    Stats().Add(Counter::PreloadsSkipped);
    Log().Once(LogLevel::Info, "inject:preloadSkipped", cell, "cell {:08X}: the engine's index {} skipped, its art loads through the queue with the row's keys",
               cell, how);
}

std::int32_t RequestPreloadThunk(std::uint32_t id, std::int32_t x, std::int32_t y, void* world, void* out, std::uint64_t priority) {
    std::uint32_t skip = 0;
    if (PreloadSkipsOk()) {
        try {
            if (const auto* table = g_table.load(std::memory_order_acquire)) {
                if (!world) {
                    if (const auto* plan = table->Find(id); plan && inject::AddsKeys(*plan)) skip = id;
                } else {
                    skip = AddingCellIn(*table, id, x, y, 1);
                }
            }
        } catch (...) {
            skip = 0;
        }
    }
    if (skip) {
        NotePreloadSkipped(skip, "preload");
        return 1;
    }
    using Fn = std::int32_t (*)(std::uint32_t, std::int32_t, std::int32_t, void*, void*, std::uint64_t);
    return reinterpret_cast<Fn>(g_origPreload)(id, x, y, world, out, priority);
}

// At a save load or a trip into a worldspace, TES::GridArrayLoad (only while the loading menu is open) has
// BGSCombinedCellGeometryDB::PreloadGrid run CDX::PreloadGrid (OG 0x14035E370) over the whole grid: for each cell the index holds
// it makes the entry and a LoadTask from the index's keys inline, without RequestPreload (d3-settle-diag, 21 Nov: the RequestPreload
// hook in, the added keys still unloaded). A grid with a cell whose row adds keys skips it whole: each of its cells then loads its art
// through the queue, as a cell the index does not hold does. The grid's size is the engine's uGridsToLoad, read where this function
// reads it (GridsToLoadSite); unknown, a grid of 11 is assumed (the largest anyone runs), which only skips more grids. Loader thread.
std::uintptr_t g_origPreloadGrid = 0;
const std::int32_t* g_gridsToLoad = nullptr;

void PreloadGridThunk(void* cdx, std::uint32_t worldId, std::int32_t x0, std::int32_t y0, void* world, std::uint64_t priority) {
    std::uint32_t skip = 0;
    std::int32_t size = 0;
    if (PreloadSkipsOk() && world) {
        try {
            size = g_gridsToLoad ? *g_gridsToLoad : 0;
            if (size <= 0 || size > 64) size = 11;
            if (const auto* table = g_table.load(std::memory_order_acquire)) skip = AddingCellIn(*table, worldId, x0, y0, size);
        } catch (...) {
            skip = 0;
        }
    }
    Log().Info("index grid preload: worldspace {:08X} from ({}, {}), {} cells a side: {}", worldId, x0, y0, size,
               skip ? std::format("skipped, cell {:08X} adds keys", skip) : std::string("the engine's"));
    if (skip) {
        NotePreloadSkipped(skip, "grid preload");
        return;
    }
    using Fn = void (*)(void*, std::uint32_t, std::int32_t, std::int32_t, void*, std::uint64_t);
    reinterpret_cast<Fn>(g_origPreloadGrid)(cdx, worldId, x0, y0, world, priority);
}

// ---- our tomes -----------------------------------------------------------------------------------------------------------------
// TESObjectCELL::QueueVisibilityData (on every cell load) and LoadAndAttachVisibilityData ask BSVisDB::Request / Demand (char
// const*) for "Data\Vis\<plugin>\<id>.uvd"; both run BSResource::PrepareName(path, "vis\") and look the name up in SDirectory2
// (OG 0x1427B69C0 / 0x1427B6B20, dump og80). A name that is not there makes Request return 1, and QueueVisibilityData then
// zeroes the cell's visCalcDate (previs off while the camera is in it). So a tome is only handed over once it is registered:
// the table is published after RegisterPlanFilesSome has registered every file, tomes included. Any thread.
std::uintptr_t g_origVisRequest = 0, g_origVisDemand = 0;

// The tomes handed to the engine this session (their rewritten names), and the first names the engine asked for (the log shows
// whether an exterior block's tome is asked for at all). Any thread.
std::mutex* g_visLock = new std::mutex();
std::unordered_set<std::string>* g_visServed = new std::unordered_set<std::string>();
std::unordered_set<std::string>* g_visAsked = new std::unordered_set<std::string>();

const char* VisPath(const char* path) noexcept {
    if (!path || !g_visOk.load(std::memory_order_acquire) || !g_serveOk.load(std::memory_order_acquire)) return path;
    const auto* table = g_table.load(std::memory_order_acquire);
    const char* rewritten = table ? table->RewriteVis(path) : nullptr;
    try {
        std::scoped_lock guard(*g_visLock);
        if (g_visAsked->size() < 256 && g_visAsked->insert(path).second)
            Log().Info("vis: the engine asks for {}{}", path, rewritten ? " (ours)" : "");
        if (rewritten) g_visServed->insert(rewritten);
    } catch (...) {
    }
    if (!rewritten) return path;
    Stats().Add(Counter::TomesServed);
    return rewritten;
}

// BSResource::ID: three hashes. Request(ID const*) reads file (+0) and dir (+8); the extension it takes from its own VisID.
struct ResourceId {
    std::uint32_t file{0}, ext{0}, dir{0};
};
struct VisIdSwap {
    ResourceId vanilla, ours;
    std::string oursName;  // the rewritten name, as TomeServed compares
};
std::vector<VisIdSwap>* g_visIds = new std::vector<VisIdSwap>();  // under g_visLock
std::uintptr_t g_origVisRequestId = 0;
std::atomic<bool> g_visIdOk{false};
// The ids are engine code (PrepareName, ID::ID), so they are made only once the game's data is loaded (ReadyVisIds, kGameDataReady),
// never at kPostLoad or kPostPostLoad: F4SE sends those on its own thread before the game has started. Made there for the tomes of the
// early table, the process died with heap corruption (0xC0000374) before F4SE's next log line (g1-launch2-r, g2-launch3, 20 Nov).
std::atomic<bool> g_visIdsReady{false};

// The ID Request(char const*) makes of a path: PrepareName with "vis\", then ID::ID. Only after the data load (g_visIdsReady).
bool VisIdOf(const char* path, ResourceId& out) noexcept {
    using Prepare = const char* (*)(char*, std::uint64_t, const char*, const char*);
    using MakeId = void* (*)(ResourceId*, const char*);
    const auto prepare = engine::AddressOk(Addr::ResourcePrepareName) ? reinterpret_cast<Prepare>(engine::AddressOf(Addr::ResourcePrepareName)) : nullptr;
    const auto make = engine::AddressOk(Addr::ResourceIdFromPath) ? reinterpret_cast<MakeId>(engine::AddressOf(Addr::ResourceIdFromPath)) : nullptr;
    if (!prepare || !make) return false;
    char buffer[0x104]{};
    const char* name = prepare(buffer, sizeof(buffer), path, "vis\\");
    if (!name) return false;
    out = ResourceId{};
    make(&out, name);
    return out.file != 0 || out.dir != 0;
}

std::uint64_t VisRequestIdThunk(const ResourceId* id, void* handle, std::uint64_t flags, std::uint64_t r9) {
    const ResourceId* use = id;
    if (id && g_visIdOk.load(std::memory_order_acquire) && g_serveOk.load(std::memory_order_acquire)) {
        try {
            std::scoped_lock guard(*g_visLock);
            for (const auto& swap : *g_visIds) {
                if (swap.vanilla.file != id->file || swap.vanilla.dir != id->dir) continue;
                use = &swap.ours;
                g_visServed->insert(swap.oursName);
                Stats().Add(Counter::TomesServed);
                break;
            }
            // Each tome once per load (the rate limits reset with the session), not the first 64 of the process: the later
            // loads are the ones that show whether ours was served.
            Log().Once(LogLevel::Info, "vis:byId", id->file ^ (id->dir * 0x9E3779B1u) ^ (use != id ? 1u : 0u),
                       "vis: the engine asks by id for file {:08X} dir {:08X}{}", id->file, id->dir, use != id ? " (ours)" : "");
        } catch (...) {
            use = id;
        }
    }
    using Fn = std::uint64_t (*)(const ResourceId*, void*, std::uint64_t, std::uint64_t);
    return reinterpret_cast<Fn>(g_origVisRequestId)(use, handle, flags, r9);
}

// A new table, from kGameDataReady on (g_visIdsReady): the ID of each tome's vanilla name and of ours.
void PrepareVisIds(const inject::PlanTable* table) noexcept {
    std::vector<VisIdSwap> swaps;
    try {
        if (table) {
            for (const auto& vis : table->VisPlans()) {
                VisIdSwap swap;
                const auto vanillaPath = std::format("Data\\Vis\\{}\\{:08x}.uvd", vis.plugin, vis.root & 0x00FFFFFFu);
                swap.oursName = inject::VisRewrittenPath(vis);
                if (!VisIdOf(vanillaPath.c_str(), swap.vanilla) || !VisIdOf(swap.oursName.c_str(), swap.ours)) continue;
                Log().Once(LogLevel::Info, "vis:id", vis.root, "vis: block {:08X} id file {:08X} dir {:08X} -> ours file {:08X} dir {:08X}", vis.root,
                           swap.vanilla.file, swap.vanilla.dir, swap.ours.file, swap.ours.dir);
                swaps.push_back(std::move(swap));
            }
            // Then the members' own names, after every root (the thunk takes the first match), and only those the table gives the member
            // (PlanTable: a member never takes another tome's root name): the by-id path serves exactly what the by-name path does.
            for (const auto& vis : table->VisPlans()) {
                for (const auto& member : vis.members) {
                    const auto vanillaPath = std::format("Data\\Vis\\{}\\{:08x}.uvd", member.plugin, member.cell & 0x00FFFFFFu);
                    std::uint32_t asker = 0;
                    const char* ours = table->RewriteVis(vanillaPath, &asker);
                    if (!ours || asker != member.cell) continue;
                    VisIdSwap swap;
                    swap.oursName = ours;
                    if (!VisIdOf(vanillaPath.c_str(), swap.vanilla) || !VisIdOf(swap.oursName.c_str(), swap.ours)) continue;
                    Log().Once(LogLevel::Info, "vis:idMember", member.cell, "vis: cell {:08X} of block {:08X} id file {:08X} dir {:08X} -> ours file {:08X} dir {:08X}",
                               member.cell, vis.root, swap.vanilla.file, swap.vanilla.dir, swap.ours.file, swap.ours.dir);
                    swaps.push_back(std::move(swap));
                }
            }
        }
        std::scoped_lock guard(*g_visLock);
        g_visIds->swap(swaps);
    } catch (...) {
    }
}

void ForgetServedTomesNow() noexcept {
    try {
        {
            std::scoped_lock models(*g_modelLock);
            g_modelServed->clear();
        }
        std::scoped_lock guard(*g_visLock);
        g_visServed->clear();
    } catch (...) {
    }
}

std::uint64_t VisRequestThunk(const char* path, void* handle, std::uint64_t flags, std::uint64_t r9) {
    using Fn = std::uint64_t (*)(const char*, void*, std::uint64_t, std::uint64_t);
    return reinterpret_cast<Fn>(g_origVisRequest)(VisPath(path), handle, flags, r9);
}

std::uint64_t VisDemandThunk(const char* path, void* handle, std::uint64_t r8, std::uint64_t r9) {
    using Fn = std::uint64_t (*)(const char*, void*, std::uint64_t, std::uint64_t);
    return reinterpret_cast<Fn>(g_origVisDemand)(VisPath(path), handle, r8, r9);
}

alignas(16) std::byte g_locationStorage[0x40];
bool g_locationBuilt = false;

// The engine opens files through the ANSI API. A short path gets through any character; if there is none, refuse.
std::string AnsiPrefix(const std::filesystem::path& folder) {
    const auto ascii = [](std::wstring_view text) { return std::all_of(text.begin(), text.end(), [](wchar_t c) { return c > 0 && c < 0x80; }); };
    std::wstring wide = folder.wstring();
    if (!ascii(wide)) {
        std::wstring shortPath(1024, L'\0');
        const DWORD n = GetShortPathNameW(wide.c_str(), shortPath.data(), static_cast<DWORD>(shortPath.size()));
        if (n == 0 || n >= shortPath.size()) return {};
        shortPath.resize(n);
        if (!ascii(shortPath)) return {};
        wide = std::move(shortPath);
    }
    std::string out;
    for (const wchar_t c : wide) out.push_back(static_cast<char>(c));
    if (!out.empty() && out.back() != '\\' && out.back() != '/') out.push_back('\\');
    return out;
}

// ---- reference changes --------------------------------------------------------------------------------------------------------
std::uintptr_t g_origDisable = 0, g_origEnable = 0, g_origSetLocation = 0, g_origSetAngle = 0, g_origAngleX = 0, g_origAngleY = 0, g_origAngleZ = 0,
               g_origMoveSpace = 0;

// A plain REFR as it was before the engine's call. Every actor and projectile passes here too: the type test ends those calls.
struct RefBefore {
    void* cell{nullptr};
    std::uint32_t flags{0};
    float rotation[3]{};
    float position[3]{};
};
RefBefore Capture(void* ref) noexcept {
    RefBefore before;
    if (!ref || !g_changesOpen.load(std::memory_order_relaxed) || FormTypeOf(ref) != kTypeRef) return before;
    before.cell = Read<void*>(ref, kRefParent);
    before.flags = Read<std::uint32_t>(ref, kFormFlags);
    std::memcpy(before.rotation, static_cast<const std::byte*>(ref) + kRefAngle, sizeof(before.rotation));
    std::memcpy(before.position, static_cast<const std::byte*>(ref) + kRefLocation, sizeof(before.position));
    return before;
}
// Runs after the engine's call, and only when the call changed something: an unchanged SetPosition must not cost a cell its art.
void NoteChange(void* ref, const RefBefore& before, EventKind kind) noexcept {
    if (!before.cell) return;
    const auto flags = Read<std::uint32_t>(ref, kFormFlags);
    const bool changed = ((flags ^ before.flags) & (kFlagDisabled | kFlagDeleted)) != 0 ||
                         std::memcmp(before.rotation, static_cast<const std::byte*>(ref) + kRefAngle, sizeof(before.rotation)) != 0 ||
                         std::memcmp(before.position, static_cast<const std::byte*>(ref) + kRefLocation, sizeof(before.position)) != 0 ||
                         Read<void*>(ref, kRefParent) != before.cell;
    if (!changed) return;
    try {
        const auto form = FormIdOf(ref);
        const auto* table = g_table.load(std::memory_order_acquire);
        const bool planned = table && table->IsPlanRef(form);
        if (!planned && !(g_api.isCombined && g_api.isCombined(before.cell, ref))) return;
        engine::Events().Push(kind, form, FormIdOf(before.cell));
    } catch (...) {
    }
}

std::uint64_t DisableThunk(void* ref) {
    const auto before = Capture(ref);
    const auto r = reinterpret_cast<std::uint64_t (*)(void*)>(g_origDisable)(ref);
    NoteChange(ref, before, EventKind::RefDisabled);
    return r;
}
std::uint64_t EnableThunk(void* ref, std::uint64_t reset) {
    const auto before = Capture(ref);
    const auto r = reinterpret_cast<std::uint64_t (*)(void*, std::uint64_t)>(g_origEnable)(ref, reset);
    NoteChange(ref, before, EventKind::RefEnabled);
    return r;
}
std::uint64_t SetLocationThunk(void* ref, const void* point) {
    const auto before = Capture(ref);
    const auto r = reinterpret_cast<std::uint64_t (*)(void*, const void*)>(g_origSetLocation)(ref, point);
    NoteChange(ref, before, EventKind::RefMoved);
    return r;
}
std::uint64_t SetAngleThunk(void* ref, const void* angle) {
    const auto before = Capture(ref);
    const auto r = reinterpret_cast<std::uint64_t (*)(void*, const void*)>(g_origSetAngle)(ref, angle);
    NoteChange(ref, before, EventKind::RefRotated);
    return r;
}
template <std::uintptr_t& Original>
std::uint64_t SetAngleAxisThunk(void* ref, float value) {
    const auto before = Capture(ref);
    const auto r = reinterpret_cast<std::uint64_t (*)(void*, float)>(Original)(ref, value);
    NoteChange(ref, before, EventKind::RefRotated);
    return r;
}
std::uint64_t MoveSpaceThunk(void* ref, void* interior, void* world) {
    const auto before = Capture(ref);
    const auto r = reinterpret_cast<std::uint64_t (*)(void*, void*, void*)>(g_origMoveSpace)(ref, interior, world);
    NoteChange(ref, before, EventKind::RefChangedSpace);
    return r;
}

bool Hook(Addr addr, const void* replacement, std::uintptr_t* slot, bool chain) {
    if (!engine::AddressOk(addr)) {
        // Another plugin's jump at the entry fails the byte check but can still be chained; unmapped entries cannot.
        const auto* unmapped = FindAddress(engine::CurrentContext().runtime, addr);
        if (!unmapped || !unmapped->rva) {
            Log().Warn("hook {}: not mapped for this game version", Name(addr));
            return false;
        }
    }
    const auto* entry = FindAddress(engine::CurrentContext().runtime, addr);
    const auto result = HookEntry(engine::AddressOf(addr), std::span<const std::uint8_t>(entry->bytes.data(), entry->length), replacement, chain, slot);
    if (!result) {
        Stats().Refuse(Refusal::HookNotChainable);
        Log().Warn("hook {}: refused: {}", Name(addr), result.detail);
        return false;
    }
    Log().Info("hook {}: {}{}{}", Name(addr), Name(result.status), result.detail.empty() ? "" : ", ", result.detail);
    return true;
}

// ---- inject::IEngine -------------------------------------------------------------------------------------------------------------
std::uint32_t ReadFlags(std::uintptr_t node) noexcept { return Read<std::uint32_t>(reinterpret_cast<void*>(node), kAvFlags); }
void WriteFlags(std::uintptr_t node, std::uint32_t flags) noexcept { Write<std::uint32_t>(reinterpret_cast<void*>(node), kAvFlags, flags); }
std::uintptr_t ParentOf(std::uintptr_t node) noexcept { return Read<std::uintptr_t>(reinterpret_cast<void*>(node), kAvParent); }

// ---- two-tier hiding as the engine sees it (sun-shadow investigation, 21 Nov; build\notes-backup-20261115\shadow-pass-notes.txt) ----
// Every pass draws a reference's meshes from its fade node's geometry array (GatherVisible3D_Recursive for previs's main, sun and rain
// feeds, BSCullingGroup::AddP1FadeNode for the scene walk), and the fade node rebuilds that array only while it carries flags bit 29.
// NiAVObject::SetAppCulled (OG 0x141BA3D30) sets that bit on the node and up its parents; a bare write of bit 0 does not, and the mesh
// kept drawing and casting sun shadows beside our chunk. Where SetAppCulled was read, FlagRegistry marks every change the same way.
constexpr std::uint32_t kSceneGraphChanged = 0x20000000;  // NiAVObject flags +0x108 bit 29

// What a bake puts in a chunk (baker Baker.cpp `add`, excludeOdd on): a BSTriShape, BSMeshLODTriShape or BSSubIndexTriShape (BSGeometry's
// type byte: 3, 5, 8, as their constructors write it), not skinned (no skin instance), with no controller (NiObjectNET +0x18) on it or on
// a node above it and no NiBillboardNode above it (its NiRTTI's name, NiObject's vtable +0x10: NiBillboardNode::GetRTTI OG 0x140648A30).
constexpr std::ptrdiff_t kNetControllers = 0x18, kVtGetRtti = 0x10;
constexpr std::uint8_t kGeomTriShape = 3, kGeomMeshLodTriShape = 5, kGeomSubIndexTriShape = 8;

// The two-tier walk and hide per game version (dumps sh1..sh5 in build\notes-backup-20261115\parity-b\ghidra).
// OG: PDB types; SetAppCulled 0x141BA3D30, DoBuildGeomArray::Recurse 0x1427D3340 (an AppCulled mesh or one below an AppCulled node is
// left out of the array). AE 1.11.240: SetAppCulled 0x1416C86C0 and DoBuildGeomArray::Recurse 0x14217F2C0 the same, children +0x128,
// shader property +0x138 there, type byte +0x158 written by the BSTriShape/BSMeshLODTriShape/BSSubIndexTriShape constructors.
// VR 1.2.72: SetAppCulled 0x141C23380 the same, but its NiAVObject is 0x40 longer: DoBuildGeomArray::Recurse 0x1427AB9D0 reads the
// children at +0x168, their count at +0x172 and the shader property at +0x178. Elsewhere the walk stays as it was and nothing is
// hidden (changedBit 0): a bare bit-0 write would hide nothing anyway (see above).
struct TwoTierLayout {
    std::uint32_t changedBit{0};
    std::ptrdiff_t children{kNodeChildren}, childCount{kNodeChildCount};
    std::ptrdiff_t geomSkin{0}, geomType{0};  // 0: the shape gate cannot read the mesh, so no mesh hides
};
TwoTierLayout TwoTierLayoutFor(Runtime runtime) noexcept {
    switch (runtime) {
    case Runtime::OG_1_10_163:
    case Runtime::AE_1_11_240: return {kSceneGraphChanged, kNodeChildren, kNodeChildCount, 0x140, 0x158};
    case Runtime::VR_1_2_72: return {kSceneGraphChanged, 0x168, 0x172, 0x180, 0x198};
    default: return {};
    }
}
bool ChunkableGeometry(void* geometry, const TwoTierLayout& layout) noexcept {
    if (!layout.geomType || !layout.geomSkin) return false;
    const auto type = Read<std::uint8_t>(geometry, layout.geomType);
    return (type == kGeomTriShape || type == kGeomMeshLodTriShape || type == kGeomSubIndexTriShape) && Read<void*>(geometry, layout.geomSkin) == nullptr;
}
bool IsBillboardNode(void* node) noexcept {
    const auto* vtable = Read<const std::byte*>(node, 0);
    const auto* rtti = reinterpret_cast<const void* (*)(void*)>(Read<void*>(vtable, kVtGetRtti))(node);
    const char* name = rtti ? Read<const char*>(rtti, 0) : nullptr;
    return name && std::strcmp(name, "NiBillboardNode") == 0;
}

class GameEngine final : public inject::IEngine {
public:
    bool ReadCell(std::uint32_t id, inject::CellFacts& out) noexcept override {
        out = {};
        if (!g_api.getForm || !g_api.getExtra) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return true;
        out.exists = true;
        const auto state = Read<std::uint8_t>(cell, kCellState);
        out.attached = state == 7 || state == 8;
        out.visCalcDate = Read<std::uint16_t>(cell, kCellVisDate);
        void* extra = ExtraOf(cell);
        out.hasExtra = extra != nullptr;
        if (extra) {
            out.sideSet = Read<std::uint32_t>(extra, kExtraSideCapacity) - Read<std::uint32_t>(extra, kExtraSideFree);
            out.mapCount = Read<std::uint32_t>(extra, kExtraMapCapacity) - Read<std::uint32_t>(extra, kExtraMapFree);
        }
        void* loaded = Read<void*>(cell, kCellLoaded);
        out.hasLoadedData = loaded != nullptr;
        if (loaded) {
            out.artRequested = Read<void*>(loaded, kLoadedGeometry) != nullptr;
            out.artAttached = Read<std::uint32_t>(loaded, kLoadedAttached) != 0;
            out.artNodes = Read<std::uint32_t>(loaded, kLoadedArtCount);
        }
        return true;
    }

    bool ReadRef(std::uint32_t form, std::uint32_t cellId, inject::RefFacts& out) noexcept override {
        out = {};
        if (!g_api.getForm) return false;
        void* ref = g_api.getForm(form);
        if (!ref || FormTypeOf(ref) != kTypeRef) return true;
        out.exists = true;
        void* parent = Read<void*>(ref, kRefParent);
        out.inCell = parent && FormIdOf(parent) == cellId;
        const auto flags = Read<std::uint32_t>(ref, kFormFlags);
        out.disabled = (flags & kFlagDisabled) != 0;
        out.deleted = (flags & kFlagDeleted) != 0;
        std::memcpy(out.rotation, static_cast<const std::byte*>(ref) + kRefAngle, sizeof(out.rotation));
        std::memcpy(out.position, static_cast<const std::byte*>(ref) + kRefLocation, sizeof(out.position));
        out.swapRead = ReadSwap(ref, out.materialSwap, out.objectMods);
        return true;
    }

    bool ReadKeys(std::uint32_t id, std::vector<std::uint32_t>& out) noexcept override {
        out.clear();
        if (!g_api.getForm || !g_api.getExtra) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        void* extra = ExtraOf(cell);
        if (!extra) return true;
        const auto count = Read<std::uint32_t>(extra, kExtraKeyCount);
        const auto* keys = Read<const std::uint32_t*>(extra, kExtraKeys);
        if (count && keys) {
            try {
                out.assign(keys, keys + count);
            } catch (...) {
                return false;
            }
        }
        return true;
    }

    bool ReadLoadedKeys(std::uint32_t id, std::vector<std::uint32_t>& out) noexcept override {
        out.clear();
        // Only where the layout was read (ArtLayoutRead); elsewhere the caller keeps to the node count.
        if (!g_api.getForm || !ArtLayoutRead(engine::CurrentContext().runtime)) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        void* loaded = Read<void*>(cell, kCellLoaded);
        const void* handle = loaded ? Read<const void*>(loaded, kLoadedGeometry) : nullptr;
        if (!handle || Read<std::uint32_t>(loaded, kLoadedAttached) == 0) return false;
        if (!IsReadable(reinterpret_cast<std::uintptr_t>(handle), static_cast<std::size_t>(kHandleData) + sizeof(void*))) return false;
        const void* data = Read<const void*>(handle, kHandleData);
        if (!data || !IsReadable(reinterpret_cast<std::uintptr_t>(data), kDataSize)) return false;
        try {
            // Rows in use of one table (a free row has no next pointer) that hold a value; -1 when the table cannot be one.
            const auto rows = [&](std::ptrdiff_t capacityAt, std::ptrdiff_t entriesAt, std::vector<std::uint32_t>* keys) -> std::int64_t {
                const auto capacity = Read<std::uint32_t>(data, capacityAt);
                const auto* entries = Read<const std::byte*>(data, entriesAt);
                if (capacity == 0 || !entries) return 0;
                if (capacity > (1u << 20) || (capacity & (capacity - 1)) != 0) return -1;
                if (!IsReadable(reinterpret_cast<std::uintptr_t>(entries), std::size_t(capacity) * kDataRow)) return -1;
                std::int64_t count = 0;
                for (std::uint32_t i = 0; i < capacity; ++i) {
                    const auto* row = entries + std::size_t(i) * kDataRow;
                    if (!Read<void*>(row, kDataRowNext) || !Read<void*>(row, kDataRowValue)) continue;
                    ++count;
                    if (keys) keys->push_back(Read<std::uint32_t>(row, 0));
                }
                return count;
            };
            const auto roots = rows(kDataRootCapacity, kDataRootEntries, &out);
            const auto fades = rows(kDataGeometryCapacity, kDataGeometryEntries, nullptr);
            // The proof that this is the layout: the array the attach filled holds every root, every fade node, and the physics node when the cell has a physics world.
            const std::int64_t nodes = Read<std::uint32_t>(loaded, kLoadedArtCount);
            if (roots < 0 || fades < 0 || (nodes != roots + fades && nodes != roots + fades + 1)) {
                Log().Once(LogLevel::Warn, "inject:loadedKeysLayout", id, "cell {:08X}: the attached files cannot be told ({} roots, {} chunks, {} nodes); the node count decides", id,
                           roots, fades, nodes);
                out.clear();
                return false;
            }
            return true;
        } catch (...) {
            out.clear();
            return false;
        }
    }

    bool HasChangedCombinedRef(std::uint32_t id) noexcept override {
        if (!g_api.getForm || !g_api.getExtra) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        void* extra = ExtraOf(cell);
        if (!extra) return false;
        const auto capacity = Read<std::uint32_t>(extra, kExtraSideCapacity);
        const auto* entries = Read<const std::byte*>(extra, kExtraSideEntries);
        if (!entries) return false;
        for (std::uint32_t i = 0; i < capacity; ++i) {
            const auto* row = entries + std::size_t(i) * 0x10;
            if (!Read<void*>(row, 8)) continue;  // free slot
            void* ref = Read<void*>(row, 0);
            if (ref && (Read<std::uint32_t>(ref, kFormFlags) & (kFlagDisabled | kFlagDeleted))) return true;
        }
        return false;
    }

    bool CreateCombinedExtra(std::uint32_t id, std::span<const std::uint32_t> keys, std::span<const inject::PlanRef> refs) noexcept override {
        if (!AssertSceneThread("CreateCombinedExtra") || !CanBuild()) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        void* list = Read<void*>(cell, kCellExtra);
        void* loaded = Read<void*>(cell, kCellLoaded);
        if (!list || !loaded || g_api.getExtra(list, kExtraCombinedRefs)) return false;
        void* memory = g_api.operatorNew(kExtraSize);
        if (!memory) return false;
        // As ExtraDataList::Load does for XCRI: the keys, then form -> key, then onto the cell's list.
        const bool byCtor = CanBuildExtraByCtor();
        void* extra = byCtor ? g_api.extraCtor(memory, static_cast<std::uint32_t>(refs.size()), static_cast<std::uint32_t>(keys.size()))
                             : BuildExtraInline(memory);
        auto* keysArray = static_cast<std::byte*>(extra) + kExtraKeys;
        for (const auto& key : keys) g_api.arrayAdd(keysArray, &key);
        auto* map = static_cast<std::byte*>(extra) + kExtraMap;
        for (const auto& ref : refs) {
            const std::uint32_t formId = ref.form, value = ref.key;
            if (!byCtor) {
                g_api.mapSetAt3(map, &formId, &value);
                continue;
            }
            std::uint32_t hash = 0, aux[4]{};
            g_api.crc(&hash, formId, 0);
            while (!g_api.mapSetAt(map, Read<void*>(extra, kExtraMapEntries), hash, &formId, &value, aux)) g_api.mapRehash(map);
        }
        g_api.addExtra(list, extra);
        // QueueCombinedObjectArt marked a cell without data as attached; AttachCombinedObjectArt only attaches from 0.
        Write<std::uint32_t>(loaded, kLoadedAttached, 0);
        Write<std::uint8_t>(loaded, kLoadedRegistered, 0);
        return true;
    }

    bool QueueArt(std::uint32_t id) noexcept override {
        if (!AssertSceneThread("QueueArt") || !g_api.getForm || !g_api.queueArt) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell || !Read<void*>(cell, kCellLoaded)) return false;
        g_api.queueArt(cell);
        return true;
    }

    bool UnloadLooseRef(std::uint32_t form) noexcept override {
        if (!AssertSceneThread("UnloadLooseRef") || !g_api.getForm || !g_api.set3D) return false;
        void* ref = g_api.getForm(form);
        if (!ref || FormTypeOf(ref) != kTypeRef) return false;
        g_api.set3D(ref, nullptr, true);
        return true;
    }

    bool DropCell(std::uint32_t id, inject::DropOutcome& out) noexcept override {
        out = {};
        if (!AssertSceneThread("DropCell") || !CanDrop()) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        void* list = Read<void*>(cell, kCellExtra);
        void* extra = ExtraOf(cell);
        if (!list || !extra) return false;
        try {
            // The refs the engine does not hold in its side set: persistent combined refs, and ours from a late injection. They
            // sit in the cell's list without 3D, and nothing asks for it once the map is gone.
            std::vector<std::uint32_t> mapped;
            std::vector<void*> sideSet;
            const auto mapCapacity = Read<std::uint32_t>(extra, kExtraMapCapacity);
            if (const auto* entries = Read<const std::byte*>(extra, kExtraMapEntries)) {
                for (std::uint32_t i = 0; i < mapCapacity; ++i) {
                    const auto* row = entries + std::size_t(i) * 0x10;
                    if (Read<void*>(row, 8)) mapped.push_back(Read<std::uint32_t>(row, 0));
                }
            }
            const auto sideCapacity = Read<std::uint32_t>(extra, kExtraSideCapacity);
            if (const auto* entries = Read<const std::byte*>(extra, kExtraSideEntries)) {
                for (std::uint32_t i = 0; i < sideCapacity; ++i) {
                    const auto* row = entries + std::size_t(i) * 0x10;
                    if (Read<void*>(row, 8)) sideSet.push_back(Read<void*>(row, 0));
                }
            }
            std::sort(sideSet.begin(), sideSet.end());
            // RemoveReference (inside AddReference) marks the cell, and an exterior cell's world, as altered. That flag is ours to
            // leave as it was: what we do here is not a player's change.
            const auto cellAltered = Read<std::uint32_t>(cell, kFormFlags) & kFlagAltered;
            void* world = (Read<std::uint8_t>(cell, kCellFlags) & 1) == 0 ? Read<void*>(cell, kCellWorld) : nullptr;
            const auto worldAltered = world ? Read<std::uint32_t>(world, kFormFlags) & kFlagAltered : 0;

            // The recipe: art and collision go first, the side set returns to the cell (3D queued), the data goes. Dates untouched,
            // so previs stays. Never ClearPreCalcedData, which also zeroes visCalcDate.
            g_api.detachArt(cell);
            // DetachCombinedObjectArt leaves "attached" at 0 and the request released into the engine's cache. The engine keeps a cell without a request at 1
            // (QueueCombinedObjectArt, OG 0x1403B3B70). At 0, HasLoadedCombinedObjects (0x1403B3820, asked by Main::OnIdle for the player's cell) takes the cached
            // request back, and the next AttachCombinedObjectArt then attaches its physics node although the references are loose again.
            if (void* loaded = Read<void*>(cell, kCellLoaded)) Write<std::uint32_t>(loaded, kLoadedAttached, 1);
            g_api.reAdd(cell);
            auto* lock = static_cast<std::byte*>(list) + 0x20;
            g_api.lockWrite(lock);
            g_api.removeExtra(static_cast<std::byte*>(list) + 0x8, kExtraCombinedRefs);
            g_api.unlockWrite(lock);
            out.refsReAdded = static_cast<std::uint32_t>(sideSet.size());
            for (const auto form : mapped) {
                void* ref = g_api.getForm(form);
                if (!ref || FormTypeOf(ref) != kTypeRef || Read<void*>(ref, kRefParent) != cell) continue;
                if (std::binary_search(sideSet.begin(), sideSet.end(), ref)) continue;
                g_api.addReference(cell, ref, false);
                ++out.refsReAdded;
            }
            Write<std::uint32_t>(cell, kFormFlags, (Read<std::uint32_t>(cell, kFormFlags) & ~kFlagAltered) | cellAltered);
            if (world) Write<std::uint32_t>(world, kFormFlags, (Read<std::uint32_t>(world, kFormFlags) & ~kFlagAltered) | worldAltered);
            return true;
        } catch (...) {
            return false;
        }
    }

    bool WriteVisCalcDate(std::uint32_t id, std::uint16_t date) noexcept override {
        if (!AssertSceneThread("WriteVisCalcDate") || !g_api.getForm) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        Write<std::uint16_t>(cell, kCellVisDate, date);
        return true;
    }

    bool CollectDrawnShapes(std::uint32_t form, std::vector<inject::DrawnShape>& out) noexcept override {
        out.clear();
        if (!g_api.getForm) return false;
        void* ref = g_api.getForm(form);
        if (!ref || FormTypeOf(ref) != kTypeRef) return false;
        void* loaded = Read<void*>(ref, kRefLoaded);
        void* root = loaded ? Read<void*>(loaded, kLoadedRef3D) : nullptr;
        if (!root) return true;
        const auto layout = TwoTierLayoutFor(engine::CurrentContext().runtime);
        const bool gate = layout.geomType != 0;
        try {
            // Each node with whether a node above it (or it) keeps its meshes out of a chunk: a controller or a billboard node.
            std::vector<std::pair<void*, bool>> stack{{root, false}};
            while (!stack.empty() && out.size() < 4096) {
                const auto [object, oddAbove] = stack.back();
                stack.pop_back();
                const auto* vtable = Read<const std::byte*>(object, 0);
                const bool odd = oddAbove || Read<void*>(object, kNetControllers) != nullptr;
                if (reinterpret_cast<void* (*)(void*)>(Read<void*>(vtable, kVtIsGeometry))(object)) {
                    inject::DrawnShape shape{reinterpret_cast<std::uintptr_t>(object), Read<void*>(object, kAvCollision) != nullptr};
                    shape.chunkable = gate && !odd && ChunkableGeometry(object, layout);
                    out.push_back(shape);
                } else if (reinterpret_cast<void* (*)(void*)>(Read<void*>(vtable, kVtIsNode))(object)) {
                    const bool below = odd || (gate && IsBillboardNode(object));
                    const auto count = Read<std::uint16_t>(object, layout.childCount);
                    const auto* children = Read<void* const*>(object, layout.children);
                    for (std::uint16_t i = 0; children && i < count; ++i)
                        if (children[i]) stack.push_back({children[i], below});
                }
            }
        } catch (...) {
            return false;
        }
        return true;
    }

    FlagRegistry* Flags() noexcept override {
        static FlagRegistry* registry = new FlagRegistry(NodeAccess{&ReadFlags, &WriteFlags, &ParentOf, TwoTierLayoutFor(engine::CurrentContext().runtime).changedBit});
        return registry;
    }

    bool KeyFileServed(std::uint32_t id, std::uint32_t key) noexcept override {
        try {
            const auto* table = g_table.load(std::memory_order_acquire);
            const auto* plan = table ? table->Find(id) : nullptr;
            if (!plan) return false;
            for (const auto& file : plan->files) {
                if (file.physics || file.key != key) continue;
                const auto name = inject::RewrittenPath(*plan, file.DiskName());
                std::scoped_lock guard(*g_modelLock);
                return g_modelServed->contains(name);
            }
        } catch (...) {
        }
        return false;
    }

    bool TomeServed(std::uint32_t id) noexcept override {
        try {
            const auto* table = g_table.load(std::memory_order_acquire);
            const auto* vis = table ? table->FindVis(id) : nullptr;
            if (!vis) return false;
            const auto name = inject::VisRewrittenPath(*vis);
            std::scoped_lock guard(*g_visLock);
            for (const auto& served : *g_visServed)
                if (_stricmp(served.c_str(), name.c_str()) == 0) return true;
        } catch (...) {
        }
        return false;
    }

    // TESObjectCELL::HasPrecomputedVisibilityData (OG 0x1403C2D60, Ghidra rv5): the tome handle at +0xE0 is set, its state
    // ((+0xC & 0x70000000) + 0xD0000000) & 0xEFFFFFFF is 0 (loaded), and it holds data (+0x20). LoadAndAttachVisibilityData makes the
    // same test before AddCellVisibilityData. QueueVisibilityData reads the handle at +0xE0 on OG, AE 1.11.240 (0x1404D5520) and VR
    // (0x1403A4C00) alike (rv1, rv3), as visCalcDate at +0xEC; NG and AE 1.11.191/221 lie between OG and AE 1.11.240.
    bool PrevisDataIn(std::uint32_t id) noexcept override {
        constexpr std::ptrdiff_t kCellVisData = 0xE0, kVisState = 0x0C, kVisData = 0x20;
        if (!AssertSceneThread("PrevisDataIn") || !g_api.getForm) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        const void* handle = Read<const void*>(cell, kCellVisData);
        if (!handle || !IsReadable(reinterpret_cast<std::uintptr_t>(handle), static_cast<std::size_t>(kVisData) + sizeof(void*))) return false;
        const auto state = Read<std::uint32_t>(handle, kVisState);
        return (((state & 0x70000000u) + 0xD0000000u) & 0xEFFFFFFFu) == 0 && Read<const void*>(handle, kVisData) != nullptr;
    }

    bool CellPlace(std::uint32_t id, std::uint32_t& world, std::int32_t& x, std::int32_t& y) noexcept override {
        if (!g_api.getForm) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell || (Read<std::uint8_t>(cell, kCellFlags) & 1) != 0) return false;  // flag 1: interior
        const auto* data = Read<const std::byte*>(cell, kCellData);
        const void* cellWorld = Read<const void*>(cell, kCellWorld);
        if (!data || !cellWorld || !IsReadable(reinterpret_cast<std::uintptr_t>(data), 8)) return false;
        world = FormIdOf(cellWorld);
        x = Read<std::int32_t>(data, 0);
        y = Read<std::int32_t>(data, 4);
        return true;
    }

    void AttachedCells(std::vector<std::uint32_t>& out) noexcept override {
        out.clear();
        const auto* cells = g_attachedSource.load(std::memory_order_acquire);
        if (!cells) return;
        try {
            out.assign(cells->begin(), cells->end());
        } catch (...) {
            out.clear();
        }
    }

    // The root table of the cell's attached art (the one ReadLoadedKeys counts): key -> the root node of that key's file. Each
    // node is checked before its flags are touched: readable, a vtable, and NiObject::IsNode says it is a node.
    bool SetKeyArtHidden(std::uint32_t id, std::span<const std::uint32_t> keys, bool hidden) noexcept override {
        if (keys.empty()) return true;
        if (!AssertSceneThread("SetKeyArtHidden") || !g_api.getForm || !ArtLayoutRead(engine::CurrentContext().runtime)) return false;
        void* cell = g_api.getForm(id);
        if (!cell || FormTypeOf(cell) != kTypeCell) return false;
        void* loaded = Read<void*>(cell, kCellLoaded);
        const void* handle = loaded ? Read<const void*>(loaded, kLoadedGeometry) : nullptr;
        if (!handle || Read<std::uint32_t>(loaded, kLoadedAttached) == 0) return false;
        if (!IsReadable(reinterpret_cast<std::uintptr_t>(handle), static_cast<std::size_t>(kHandleData) + sizeof(void*))) return false;
        const void* data = Read<const void*>(handle, kHandleData);
        if (!data || !IsReadable(reinterpret_cast<std::uintptr_t>(data), kDataSize)) return false;
        auto* flags = Flags();
        try {
            const auto capacity = Read<std::uint32_t>(data, kDataRootCapacity);
            const auto* entries = Read<const std::byte*>(data, kDataRootEntries);
            if (capacity == 0 || !entries || capacity > (1u << 20) || (capacity & (capacity - 1)) != 0) return false;
            if (!IsReadable(reinterpret_cast<std::uintptr_t>(entries), std::size_t(capacity) * kDataRow)) return false;
            std::vector<void*> nodes;
            for (const auto key : keys) {
                void* node = nullptr;
                for (std::uint32_t i = 0; i < capacity && !node; ++i) {
                    const auto* row = entries + std::size_t(i) * kDataRow;
                    if (!Read<void*>(row, kDataRowNext) || Read<std::uint32_t>(row, 0) != key) continue;
                    node = Read<void*>(row, kDataRowValue);
                }
                if (!node || !IsReadable(reinterpret_cast<std::uintptr_t>(node), 0x140)) return false;
                const auto* vtable = Read<const std::byte*>(node, 0);
                if (!vtable || !IsReadable(reinterpret_cast<std::uintptr_t>(vtable), kVtIsGeometry + sizeof(void*))) return false;
                if (!reinterpret_cast<void* (*)(void*)>(Read<void*>(vtable, kVtIsNode))(node)) return false;
                nodes.push_back(node);
            }
            for (void* node : nodes) {
                if (hidden) (void)flags->Set(reinterpret_cast<std::uintptr_t>(node), 1, true, id, 1);
                else (void)flags->UndoNode(reinterpret_cast<std::uintptr_t>(node), 1);
            }
            // 25 Nov (settlement panel after a trip, runs d8/d9): a key's root is not in the scene (parent 0), so its own flag hides
            // nothing. Its geometry draws through the data's geometry table: row key = the geometry, still under the root (its parent is
            // the root's child); row value = the fade node, in the cell's scene, holding the drawn copy. Hide every child of each fade
            // node whose geometry sits under one of these roots; the registry marks the change bit up to the fade node, which then
            // rebuilds its geometry array without them (as the two-tier hide does for a reference's meshes).
            std::size_t meshes = 0;
            const auto layout = TwoTierLayoutFor(engine::CurrentContext().runtime);
            const auto geometryCapacity = Read<std::uint32_t>(data, kDataGeometryCapacity);
            const auto* geometryEntries = Read<const std::byte*>(data, kDataGeometryEntries);
            if (layout.changedBit && geometryCapacity && geometryEntries && geometryCapacity <= (1u << 20) &&
                IsReadable(reinterpret_cast<std::uintptr_t>(geometryEntries), std::size_t(geometryCapacity) * kDataRow)) {
                std::vector<std::uintptr_t> roots;
                for (void* node : nodes) roots.push_back(reinterpret_cast<std::uintptr_t>(node));
                for (std::uint32_t i = 0; i < geometryCapacity; ++i) {
                    const auto* row = geometryEntries + std::size_t(i) * kDataRow;
                    void* fade = Read<void*>(row, kDataRowValue);
                    if (!Read<void*>(row, kDataRowNext) || !fade) continue;
                    auto up = Read<std::uintptr_t>(row, 0);
                    bool under = false;
                    for (int depth = 0; depth < 8 && up && !under; ++depth) {
                        if (!IsReadable(up, kAvParent + sizeof(void*))) break;
                        up = ParentOf(up);
                        under = std::find(roots.begin(), roots.end(), up) != roots.end();
                    }
                    if (!under || !IsReadable(reinterpret_cast<std::uintptr_t>(fade), static_cast<std::size_t>(layout.childCount) + sizeof(std::uint16_t))) continue;
                    const auto count = Read<std::uint16_t>(fade, layout.childCount);
                    const auto* kids = count ? Read<const std::byte*>(fade, layout.children) : nullptr;
                    if (!kids || count > 64 || !IsReadable(reinterpret_cast<std::uintptr_t>(kids), std::size_t(count) * sizeof(void*))) continue;
                    for (std::uint16_t c = 0; c < count; ++c) {
                        const auto child = Read<std::uintptr_t>(kids, std::ptrdiff_t(c) * std::ptrdiff_t(sizeof(void*)));
                        if (!child || !IsReadable(child, kAvFlags + sizeof(std::uint32_t))) continue;
                        if (hidden) (void)flags->Set(child, 1, true, id, 1);
                        else (void)flags->UndoNode(child, 1);
                        ++meshes;
                    }
                }
            }
            Log().Info("cell {:08X}: {} keys' art {}: {} drawn meshes", id, nodes.size(), hidden ? "hidden" : "shown again", meshes);
            return true;
        } catch (...) {
            return false;
        }
    }
};
}  // namespace

inject::IEngine& Engine() {
    static GameEngine* engine = new GameEngine();
    return *engine;
}

bool AttachedArtReadable() noexcept { return ArtLayoutRead(engine::CurrentContext().runtime); }

void SetAttachedCells(const std::unordered_set<std::uint32_t>* cells) noexcept { g_attachedSource.store(cells, std::memory_order_release); }

void SetPlans(const PlanTable* table) noexcept {
    g_table.store(table, std::memory_order_release);
    if (g_visIdOk.load(std::memory_order_acquire) && g_visIdsReady.load(std::memory_order_acquire)) PrepareVisIds(table);
}
void ReadyVisIds() noexcept {
    g_visIdsReady.store(true, std::memory_order_release);
    if (g_visIdOk.load(std::memory_order_acquire)) PrepareVisIds(g_table.load(std::memory_order_acquire));
}
bool TomesServable() noexcept { return g_visOk.load(std::memory_order_acquire) && g_serveOk.load(std::memory_order_acquire); }

// The cell's reference array (OG: TESObjectCELL::references data +0x70, size +0x80, guarded by the BSSpinLock at +0xC0: owner +0,
// count +4; GetReferenceCount 0x140109F20, ForEachReference<...> 0x140104160) and the reference's base (+0xE0) and scale (+0x108,
// hundredths; TESObjectREFR::GetScale 0x1403F8540). NG reads the same (per-cell loop 0x1405259C0, GetScale 0x1404AB5F0, 15 Nov);
// AE 1.11.240 too (TESWorldSpace::ForEachCell<ForEachReferenceFunc<LargeRefDataUpdateFunc>> 0x140579FF0), and so do 1.11.191 (the
// same loop 0x140579CC0, GetScale 0x1404FF520; versions-port a191-p3, 18 Nov) and 1.11.221 (0x140579CD0, 0x1404FF530; a221-p3).
// VR: GetScale 0x1403E07A0 is OG's byte for byte (movzx +0x108, base +0xE0), CellRefLockEnter 0x1403AADF0 takes +0xC0/+0xC4 and
// ForEachReference<lambda_40eac6fc> 0x1403B7240 walks [+0x70] for [+0x80] entries (vr-p5 and the unpacked exe's bytes).
namespace {
constexpr std::ptrdiff_t kCellRefs = 0x70, kCellRefCount = 0x80, kCellRefLock = 0xC0, kRefBase = 0xE0, kRefScale = 0x108;

bool RefArrayLayoutRead(Runtime runtime) noexcept {
    switch (runtime) {
    case Runtime::OG_1_10_163:
    case Runtime::NG_1_10_984:
    case Runtime::AE_1_11_191:
    case Runtime::AE_1_11_221:
    case Runtime::AE_1_11_240:
    case Runtime::VR_1_2_72: return true;
    default: return false;
    }
}

// BSSpinLock's protocol (owner thread, then a count taken by CAS 0 -> 1; a re-entry by the owner counts up). Bounded: false when
// another thread holds it all the time.
struct SpinGuard {
    volatile LONG* owner{};
    volatile LONG* count{};
    bool held{false};
    explicit SpinGuard(std::byte* lock) noexcept : owner(reinterpret_cast<volatile LONG*>(lock)), count(reinterpret_cast<volatile LONG*>(lock + 4)) {
        const auto self = static_cast<LONG>(GetCurrentThreadId());
        if (*owner == self) {
            InterlockedIncrement(count);
            held = true;
            return;
        }
        for (int spin = 0; spin < 20000; ++spin) {
            if (InterlockedCompareExchange(count, 1, 0) == 0) {
                *owner = self;
                held = true;
                return;
            }
            if (spin > 64) Sleep(0);
        }
    }
    ~SpinGuard() {
        if (!held) return;
        if (*count == 1) {
            *owner = 0;
            InterlockedCompareExchange(count, 0, 1);
        } else {
            InterlockedDecrement(count);
        }
    }
};
}  // namespace

bool CreatedRefsOf(std::uint32_t id, std::vector<CreatedRef>& out) noexcept {
    out.clear();
    if (!AssertSceneThread("CreatedRefsOf")) return false;
    ResolveApi();
    if (!g_api.getForm || !RefArrayLayoutRead(engine::CurrentContext().runtime)) return false;
    void* cell = g_api.getForm(id);
    if (!cell || FormTypeOf(cell) != kTypeCell) return false;
    {
        SpinGuard guard(static_cast<std::byte*>(cell) + kCellRefLock);
        if (!guard.held) return false;
        try {
            const auto count = Read<std::uint32_t>(cell, kCellRefCount);
            void* const* refs = Read<void* const*>(cell, kCellRefs);
            if (count && !refs) return false;
            if (count > 200000) return false;
            for (std::uint32_t i = 0; i < count; ++i) {
                void* ref = refs[i];
                if (!ref) continue;
                const auto fid = FormIdOf(ref);
                if ((fid >> 24) != 0xFF || FormTypeOf(ref) != kTypeRef) continue;
                const auto flags = Read<std::uint32_t>(ref, kFormFlags);
                if (flags & kFlagDeleted) continue;
                void* base = Read<void*>(ref, kRefBase);
                if (!base) continue;
                CreatedRef c;
                c.ref = fid;
                c.base = FormIdOf(base);
                for (int k = 0; k < 3; ++k) {
                    c.position[k] = Read<float>(ref, kRefLocation + 4 * k);
                    c.rotation[k] = Read<float>(ref, kRefAngle + 4 * k);
                }
                c.scale = static_cast<float>(Read<std::uint16_t>(ref, kRefScale)) / 100.0f;
                c.disabled = (flags & kFlagDisabled) != 0;
                out.push_back(c);
            }
        } catch (...) {
            out.clear();
            return false;
        }
    }
    // The extra data once the cell's lock is let go: GetExtraData takes the list's own lock, and neither is then taken inside the other.
    for (auto& c : out) {
        void* ref = g_api.getForm(c.ref);
        c.swapRead = ref && FormTypeOf(ref) == kTypeRef && ReadSwap(ref, c.materialSwap, c.objectMods);
    }
    return true;
}

bool SwapsReadable() noexcept {
    ResolveApi();
    return g_api.getExtra && g_getMaterialSwap && SwapLayoutRead(engine::CurrentContext().runtime);
}
void ForgetServedTomes() noexcept { ForgetServedTomesNow(); }
void SetChangeHooksOpen(bool open) noexcept { g_changesOpen.store(open, std::memory_order_release); }

std::uint32_t CombinedCellOf(std::uint32_t form) noexcept {
    ResolveApi();
    if (!g_api.getForm) return 0;
    void* ref = g_api.getForm(form);
    if (!ref || FormTypeOf(ref) != kTypeRef) return 0;
    void* cell = Read<void*>(ref, kRefParent);
    if (!cell) return 0;
    const auto* table = g_table.load(std::memory_order_acquire);
    const bool planned = table && table->IsPlanRef(form);
    return planned || (g_api.isCombined && g_api.isCombined(cell, ref)) ? FormIdOf(cell) : 0;
}

std::uint32_t ParentCellOf(std::uint32_t form) noexcept {
    ResolveApi();
    if (!g_api.getForm) return 0;
    void* ref = g_api.getForm(form);
    if (!ref || FormTypeOf(ref) != kTypeRef) return 0;
    void* cell = Read<void*>(ref, kRefParent);
    return cell && FormTypeOf(cell) == kTypeCell ? FormIdOf(cell) : 0;
}

void InstallHooks(const Settings& s) {
    ResolveApi();
    if (s.checkMaterialSwaps) {
        const bool readable = SwapsReadable();
        g_swapsBlockKeep.store(!readable, std::memory_order_release);
        if (readable) Log().Info("material swaps: read and checked on this game version");
        else Log().Warn("bCheckMaterialSwaps=1, but material swaps cannot be read on this game version: no cell is repaired (bCheckMaterialSwaps=0 repairs them unchecked)");
    } else {
        Log().Warn("bCheckMaterialSwaps=0: material swaps and object mods are not checked; a repainted object can show its old material in a precombine");
    }
    if (s.repairWipedCells) {
        const bool clear = g_api.getExtra && Hook(Addr::CellClearPreCalcedData, reinterpret_cast<const void*>(&ClearPreCalcedThunk), &g_origClear, s.chainHooks);
        const bool loadAll = g_api.getExtra && Hook(Addr::CellLoadAllTempData, reinterpret_cast<const void*>(&LoadAllTempDataThunk), &g_origLoadAll, s.chainHooks);
        g_keepOn = clear && loadAll;
        if (!g_keepOn) {
            Log().Warn("bRepairWipedCells=1, but the wipe hooks are not all in: wipes go ahead (a hook that is in passes everything to the engine)");
            Faults().Fault(Feature::RepairWiped, "wipe hooks missing");
        }
    }
    if (s.serveBakedFiles) {
        const bool canRegister = g_api.registerStream && CanBuildLocation();
        const bool request = canRegister && Hook(Addr::ModelDbAddRequest, reinterpret_cast<const void*>(&AddRequestThunk), &g_origAddRequest, s.chainHooks);
        g_serveOk.store(request, std::memory_order_release);
        if (!request) {
            g_serveFailed.store(true, std::memory_order_release);
            Stats().Refuse(Refusal::PlanPathUnusable);
            Log().Warn("bServeBakedFiles=1, but the file path is not available on this game version: baked plans are not kept");
        } else if (s.settlements && !Hook(Addr::CellQueueCombinedObjectArt, reinterpret_cast<const void*>(&QueueArtThunk), &g_origQueueArt, s.chainHooks)) {
            Log().Warn("bSettlements=1, but the art queue cannot be hooked on this game version: no keys are added, settlements stay as they are");
        } else {
            g_appendOk.store(s.settlements, std::memory_order_release);
            // Without it a row goes live only once its cell's art is asked for again through the queue (a trip away and back).
            if (s.settlements && !Hook(Addr::CellAttachCombinedObjectArt, reinterpret_cast<const void*>(&AttachArtThunk), &g_origAttachArt, s.chainHooks))
                Log().Warn("bSettlements=1, but the art attach cannot be hooked on this game version: a settlement's merged objects show only after its cell loads again");
            // Without it the index's preload loads an exterior settlement's art with the engine's keys at every load (d2-settle-diag).
            if (s.settlements && !Hook(Addr::CombinedGeometryRequestPreload, reinterpret_cast<const void*>(&RequestPreloadThunk), &g_origPreload, s.chainHooks))
                Log().Warn("bSettlements=1, but the art preload cannot be hooked on this game version: a settlement's merged objects show only after its cell loads again");
            // And the save load's grid preload, which makes its LoadTasks without RequestPreload (d3-settle-diag).
            if (s.settlements) {
                if (const auto site = engine::AddressOk(Addr::GridsToLoadSite) ? FindAddress(engine::CurrentContext().runtime, Addr::GridsToLoadSite) : nullptr) {
                    if (const auto target = RipTarget(*site, kGridsToLoadDisp, kGridsToLoadLength))
                        g_gridsToLoad = reinterpret_cast<const std::int32_t*>(engine::CurrentContext().base + *target);
                }
                if (!Hook(Addr::CdxPreloadGrid, reinterpret_cast<const void*>(&PreloadGridThunk), &g_origPreloadGrid, s.chainHooks))
                    Log().Warn("bSettlements=1, but the grid preload cannot be hooked on this game version: a settlement's merged objects show only after its cell loads again");
                else if (!g_gridsToLoad)
                    Log().Info("index grid preload: uGridsToLoad is not read on this game version, a grid of 11 is assumed");
            }
        }
        if (request && s.bakePrevis) {
            // Both or neither: a tome asked for through only one of them would be ours on one path and vanilla's on the other.
            const bool visRequest = Hook(Addr::VisRequestByName, reinterpret_cast<const void*>(&VisRequestThunk), &g_origVisRequest, s.chainHooks);
            const bool visDemand = visRequest && Hook(Addr::VisDemandByName, reinterpret_cast<const void*>(&VisDemandThunk), &g_origVisDemand, s.chainHooks);
            // A hook that went in alone passes every name through (VisPath reads g_visOk).
            g_visOk.store(visRequest && visDemand, std::memory_order_release);
            if (!(visRequest && visDemand))
                Log().Warn("bBakePrevis=1, but the previs file path is not available on this game version: no tomes are baked or served, rebuilt blocks keep previs off");
            // Exterior blocks with precombines ask by ID, read from the combined-geometry index: without this hook their tome stays
            // vanilla's (lab u7e-edit9: 6 tomes registered, none asked for by name), and rows that add chunks keep them hidden.
            const bool visId = visRequest && visDemand && engine::AddressOk(Addr::ResourcePrepareName) && engine::AddressOk(Addr::ResourceIdFromPath) &&
                               Hook(Addr::VisRequestById, reinterpret_cast<const void*>(&VisRequestIdThunk), &g_origVisRequestId, s.chainHooks);
            // The early table's tome ids are made at kGameDataReady (ReadyVisIds), not here (g_visIdsReady).
            g_visIdOk.store(visId, std::memory_order_release);
            if (!visId && visRequest && visDemand) Log().Info("vis: the request by ID is not hooked on this game version: exterior blocks keep the engine's tome");
        }
    }
    if (s.runtimeChanges || s.moreObjectTypes) {
        bool all = g_api.isCombined != nullptr;
        all = Hook(Addr::RefDisable, reinterpret_cast<const void*>(&DisableThunk), &g_origDisable, s.chainHooks) && all;
        all = Hook(Addr::RefEnable, reinterpret_cast<const void*>(&EnableThunk), &g_origEnable, s.chainHooks) && all;
        all = Hook(Addr::RefSetLocation, reinterpret_cast<const void*>(&SetLocationThunk), &g_origSetLocation, s.chainHooks) && all;
        all = Hook(Addr::RefSetAngle, reinterpret_cast<const void*>(&SetAngleThunk), &g_origSetAngle, s.chainHooks) && all;
        all = Hook(Addr::RefSetAngleX, reinterpret_cast<const void*>(&SetAngleAxisThunk<g_origAngleX>), &g_origAngleX, s.chainHooks) && all;
        all = Hook(Addr::RefSetAngleY, reinterpret_cast<const void*>(&SetAngleAxisThunk<g_origAngleY>), &g_origAngleY, s.chainHooks) && all;
        all = Hook(Addr::RefSetAngleZ, reinterpret_cast<const void*>(&SetAngleAxisThunk<g_origAngleZ>), &g_origAngleZ, s.chainHooks) && all;
        all = Hook(Addr::RefMoveToNewSpace, reinterpret_cast<const void*>(&MoveSpaceThunk), &g_origMoveSpace, s.chainHooks) && all;
        if (!all) Log().Warn("not all reference hooks are in on this game version: some changes will go unseen");
        if (!CanDrop()) {
            Log().Warn("the drop recipe is not mapped on this game version: changes are counted, cells stay as they are");
            Faults().Fault(Feature::RuntimeChanges, "drop recipe not mapped");
        }
    }
    if (s.rebuildMissingCells && !CanBuild()) {
        Log().Warn("building precombine data is not mapped on this game version: bRebuildMissingCells has no effect");
        Faults().Fault(Feature::RebuildMissing, "build path not mapped");
    }
}

void RegisterPlanFiles(const PlanTable& table, const Settings& s) {
    RegisterCursor cursor;
    RegisterPlanFilesSome(table, s, cursor, std::numeric_limits<double>::infinity());
}

bool RegisterPlanFilesSome(const PlanTable& table, const Settings& s, RegisterCursor& cursor, double budgetMs) {
    ResolveApi();
    const auto fail = [](std::string_view why) {
        g_serveOk.store(false, std::memory_order_release);
        g_serveFailed.store(true, std::memory_order_release);
        Stats().Refuse(Refusal::PlanPathUnusable);
        Log().Warn("baked files not served: {}", why);
        return true;
    };
    if (!g_serveOk.load(std::memory_order_acquire) || !g_api.registerStream || !CanBuildLocation()) return fail("the engine calls are not available");
    // SDirectory2's writer takes its own lock, so this is no scene change and the thread F4SE sends the message on is fine.
    // The folder once: this may run at the safe point, frame after frame, and resolving it writes a probe file.
    static std::string prefix;
    if (!g_locationBuilt) {
        const auto root = ResolveCacheRoot(s.cacheLocation, Wide(s.cacheFolder));
        if (root.error) return fail(root.detail);
        prefix = AnsiPrefix(root.path);
        if (prefix.empty()) return fail("the cache folder has characters the engine cannot open, and no short name");
        // One engine LooseFileLocation, set up as RegisterDefaultLocations sets up its own (0x141B881D0).
        if (!BuildLocation(g_locationStorage, prefix.c_str())) return fail("the file location cannot be built on this game version");
        g_locationBuilt = true;
    }
    static std::unordered_set<std::string>* registered = new std::unordered_set<std::string>();  // main thread; never freed
    LARGE_INTEGER frequency{}, begin{};
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&begin);
    const auto plans = table.Plans();
    for (; cursor.plan < plans.size(); ++cursor.plan, cursor.file = 0) {
        const auto& plan = plans[cursor.plan];
        for (; cursor.file < plan.files.size(); ++cursor.file) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (static_cast<double>(now.QuadPart - begin.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart) >= budgetMs) return false;
            auto name = inject::RegisteredName(plan, plan.files[cursor.file].DiskName());
            if (prefix.size() + name.size() >= 250) return fail(std::format("the path of {} is too long for the engine", name));  // strcat_s aborts past 0x104
            if (!registered->insert(name).second) continue;
            g_api.registerStream(name.c_str(), g_locationStorage);
            Stats().Add(Counter::FilesRegistered);
        }
    }
    // Then the tomes, under the same location (cache root\vis\fobj\<folder>\<disk>). Without both hooks nothing asks for them.
    const auto tomes = table.VisPlans();
    for (; g_visOk.load(std::memory_order_acquire) && cursor.vis < tomes.size(); ++cursor.vis) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (static_cast<double>(now.QuadPart - begin.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart) >= budgetMs) return false;
        auto name = inject::VisRegisteredName(tomes[cursor.vis]);
        if (prefix.size() + name.size() >= 250) return fail(std::format("the path of {} is too long for the engine", name));
        if (!registered->insert(name).second) continue;
        g_api.registerStream(name.c_str(), g_locationStorage);
        Stats().Add(Counter::TomesRegistered);
    }
    Log().Info("baked files registered from {}", prefix);
    return true;
}

}  // namespace fobj::inject_engine
