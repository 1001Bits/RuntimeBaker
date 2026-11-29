// Faster Objects FO4: every engine address this plugin uses, per runtime, with the bytes that prove it (lesson: Skyrim
// AE 1.6.640 shipped from a static check that was never run against that binary; checklist 1 and 19). An address is used
// only when its bytes in the running game equal the table's; a mismatch turns off the feature that needs it (fail closed).
// The plugin does not use the Address Library: these tables are its only source of engine addresses.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "core/Runtime.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fobj {

enum class Addr : std::uint8_t {
    // the foundation
    SafePointCall,           // Main::OnIdle: the call to JobListManager::WaitForThreads right after Main::Swap (call site)
    WaitForThreads,          // JobListManager::WaitForThreads (the call's target)
    CellAttachRegisterSink,  // CellAttachDetachEventSource::RegisterSink(BSTEventSink<CellAttachDetachEvent>*)
    WorkshopRegisterPlaced,  // Workshop::RegisterForItemPlaced(BSTEventSink<Workshop::ItemPlacedEvent>*)
    WorkshopRegisterDestroyed,
    WorkshopRegisterMoved,
    // the precombine features (checked at load and logged)
    CellQueueCombinedObjectArt,
    CellDetachCombinedObjectArt,
    CellCalcCollectedObjectKey,
    CellClearPreCalcedData,
    CellAddReference,
    RefCanCollectObject,
    // injection (src/plugin/InjectEngine.cpp): checked at load, used only by the features that are switched on
    CellLoadAllTempData,    // entry hook: the inline wipe's test reads the date at entry
    CellReAddCombinedRefs,
    CellIsCombinedRef,
    RefDisable, RefEnable, RefSetLocation, RefSetAngle, RefSetAngleX, RefSetAngleY, RefSetAngleZ, RefMoveToNewSpace,  // entry hooks
    RefSet3D,
    ModelDbAddRequest,      // entry hook: LoadTask::Func15 asks for each _OC and _Physics NIF here
    VisRequestByName,       // entry hook: BSVisDB::Request(char const*, handle, flags): the .uvd TESObjectCELL::QueueVisibilityData asks for
    VisDemandByName,        // entry hook: BSVisDB::Demand(char const*, handle): the blocking twin (LoadAndAttachVisibilityData)
    VisRequestById,         // entry hook: BSVisDB::Request(ID const*, handle, flags): what an exterior block with precombines asks for,
                            // the ID read from the combined-geometry index (BGSCombinedCellGeometryDB::CDX::QueueVisibility, og90)
    ResourcePrepareName,    // BSResource::PrepareName(char* out, size, char const* path, char const* prefix)
    ResourceIdFromPath,     // BSResource::ID::ID(char const*): the hash Request(char const*) makes of the prepared name
    ResourceRegisterStreamAt,
    LooseFileLocationCtor,
    // NG and AE build a LooseFileLocation inline (no constructor to call): the `lea rax,[vftable]` in its destructor names the
    // vftable (a code site; the disp32 at +3 of the 7-byte instruction), and BSFixedString::BSFixedString(const char*) fills +0x10.
    LooseFileLocationVtblSite, FixedStringCtor,
    FormGetByNumericId,
    ExtraListGetExtra,
    ExtraListAddExtra,
    ExtraCombinedRefsCtor,
    EngineOperatorNew,
    ArrayUIntAdd, CrcGenerate, MapUIntSetAt, MapUIntRehash,  // building ExtraCombinedRefs as ExtraDataList::Load does
    // NG and AE build ExtraCombinedRefs inline in ExtraDataList::Load's XCRI branch (no constructor, no 6-argument SetAt): the
    // 3-argument SetAt(map, key*, value*) that hashes and grows the table itself, and three code sites of that branch, each a
    // `lea rax,[rip+disp32]` (disp at +3) followed by its store: the vftable (+0x00), the uint map's end-of-chain sentinel (+0x30)
    // and the reference set's sentinel (+0x78).
    MapUIntSetAt3, ExtraCombinedRefsVtblSite, MapUIntSentinelSite, RefSetSentinelSite,
    // the pipeline's plain copy of the load order: mov rcx,[TESDataHandler singleton] in the main loop (a code site, the disp is read)
    DataHandlerLoad,
    // the culler (src/cull): function entries, and code sites whose RIP-relative operand names a global (the bytes hold the displacement). OG only.
    CullAddP1FadeNode, CullAddP1, DrawMainAccum, DrawDeferredPrePass,
    PrevisQEnabled, PrevisQWantEnabled, PrevisSetWantEnabled,
    CullVisCameraSite, CullWorldCameraSite, CullRendererSite, CullTargetsSite, CullStateSite, CullDepthRangeSite, CullWaterRtti, CullSkyRtti, CullTriShapeRtti, CullMeshLodRtti, CullFeedMainSite, CullFeedSunSite,
    // iFeedMode (CullEngine.cpp): previs's query, what it fills and what we call in its place. Entry hooks, functions called, and code sites naming a global. OG only.
    PrevisLaunchQuery, PrevisDoQuery, PrevisUpdateIdMap, UmbraTestAabb,
    PrevisDynamicQuery, PrevisTrySwapTomes, ArrayUIntSetSize, SpinLockLock, UmbraBufferCtor,
    PrevisIdMapLockSite, PrevisIdMapSite,
    // iSeatHook=1: the seat calls what AddP1FadeNode calls first
    CullFadeGeomUpdate,
    // iFeedMode=2: BSPreCulledObjects' visibility callbacks. CallVisibilityCallbacks' entry (its CallbackMapsLock lea at +0xF; hooked for counters only), and code sites
    // naming the callback-by-id map and the tracked-id set. OG only.
    PrevisCallCallbacks, PrevisCallbackMapSite, PrevisTrackedSite,
    // [SizeCull] (src/cull/SizeCullEngine.cpp): BSGrassShaderProperty::GetRTTI (a code site naming its NiRTTI), and
    // BSMultiStreamInstanceTriShape::CullGroups (entry hook: the main walk tests a grass shape's groups there before it registers the shape). OG only.
    SizeGrassRtti, SizeGroupsCull,
    // Material swaps (src/plugin/InjectEngine.cpp): ExtraDataList::GetMaterialSwap, GetExtraData with the swap extra's type and then
    // its BGSMaterialSwap*. Called, and its bytes hold both values, so another build's numbering fails the check.
    ExtraListGetMaterialSwap,
    // The lab driver (src/plugin/LabDriver.cpp, LAB ONLY; OG, AE 1.11.240 and VR):Console::ExecuteCommand(const char*), called; its console-menu
    // check at +0x46 (mov rbx,[UI]; mov rsi,[ConsoleLog]; call InterfaceStrings::QConsole; mov rdx,rax; mov rcx,rbx; call UI::GetMenuOpen);
    // Main::OnIdle's MainMenu and LoadingMenu checks (mov rbx,[UI]; call QMainMenu or QLoadingMenu; mov rcx,rbx; mov rdx,rax; call
    // GetMenuOpen; test al,al); and BGSEncounterZone::GetCalcedZoneLevel, which loads the PlayerCharacter singleton at +9
    // (mov rcx,[rip+disp32], the displacement at +12).
    ConsoleExecute, ConsoleMenuSite, MainMenuSite, LoadingMenuSite, PlayerSingletonSite,
    // Scaled collision (src/plugin/ScaledEngine.cpp, iScaledCollision=1), the census havokscale path: load a bhkPhysicsSystem from
    // a packfile, clone it with a scale, save the clone. Called: the bhkPhysicsSystem constructor, LoadBinary, SaveBinary and
    // CreateClone (vtable slots 27, 30 and 26; 29, 32 and 28 on VR), and the two scatter-table destructors NiObject::Clone() releases its NiCloningProcess
    // with (the clone map at +0x08, the process set at +0x38). Checked only, so another build's path fails closed: CopyMembers,
    // ScaleSystem, ScaleShape, bhkStream's LoadBinary and SaveBinary for a class, hkSerializeUtil::savePackfile and
    // hknpPhysicsSystemData::staticClass. Code sites, whose bytes hold the operands: bhkStream::LoadBinary's reader call (mov rdi,
    // [rsi+0x398] ... call [rax+0x28]; add [rdi+8],rax), SaveBinary's writer call ([rdi+0x3A0] ... call [rax+0x30]) and its CurrentLayout
    // read (mov eax,[rip+disp32], disp at +2), CopyMembers' scale read (movss xmm0,[rbx+0x68]), and NiObject::Clone()'s inline
    // NiCloningProcess build: lea rax,[the map's terminator] and lea rax,[the set's terminator] (disp at +3), mov eax,
    // [NiObjectNET::ms_eCopyType] (disp at +2) and movzx eax,byte [the append character] (disp at +3).
    ScaledSystemCtor, ScaledLoadBinary, ScaledSaveBinary, ScaledCreateClone, CloningMapDtor, CloningSetDtor,
    ScaledCopyMembers, ScaledScaleSystem, ScaledScaleShape, ScaledStreamLoad, ScaledStreamSave, ScaledSavePackfile, ScaledStaticClass,
    ScaledReaderSite, ScaledWriterSite, ScaledLayoutSite, ScaledScaleReadSite,
    CloningMapSite, CloningSetSite, CloningCopyTypeSite, CloningAppendSite,
    // Settlement rows (src/plugin/InjectEngine.cpp): TESObjectCELL::AttachCombinedObjectArt, entry hook. The other caller of
    // BGSCombinedCellGeometryDB::UpdateRequest, whose LoadTask copies the 0xC5 key array: TES::GridArrayLoad and TES::LoadInterior call it
    // straight (no QueueCombinedObjectArt first), so at a save load or coc our keys must be appended here as well.
    CellAttachCombinedObjectArt,
    // Settlement rows: BGSCombinedCellGeometryDB::RequestPreload, entry hook. CellLoaderTask's constructors (and PreloadCellsOnPath) ask it
    // for a cell's combined art at the start of its load; when the combined-geometry index has the cell, the LoadTask it makes takes the
    // index's keys, and the queue and attach then reuse that entry, so a row's added keys never load. A cell whose row adds keys skips it.
    CombinedGeometryRequestPreload,
    // Settlement rows: BGSCombinedCellGeometryDB::CDX::PreloadGrid, entry hook. The save load's grid preload (TES::GridArrayLoad), which
    // makes each cell's LoadTask from the index's keys inline, without RequestPreload. A grid with a cell whose row adds keys skips it.
    CdxPreloadGrid,
    // Settlement rows: CDX::PreloadGrid's read of uGridsToLoad (mov eax, [rip+rel32]): the grid's size, for the hook above.
    GridsToLoadSite,
    Count
};
std::string_view Name(Addr addr) noexcept;

// How an entry was established in Ghidra Combined (C:\GhidraProjects\Combined.gpr, read-only headless dumps of 4 Nov
// 2026; scratchpad runtime-notes/ghidra).
enum class Evidence : std::uint8_t {
    Unmapped,    // not found yet for this runtime: the feature that needs it stays off there
    PdbName,     // OG 1.10.163: the PDB-named program
    Structural,  // the program's name for it, plus the same code shape and call context as the OG function
    NamedOnly,   // the program's name for it and a matching prologue shape only: never enough for a table entry (SelfTest checks)
};
std::string_view Name(Evidence evidence) noexcept;

struct AddressEntry {
    Addr id;
    std::uint32_t rva;     // 0: unmapped
    std::uint32_t target;  // call sites: the rva the E8 call must reach; functions: 0
    std::uint8_t length;   // bytes to compare (functions); call sites check E8 + target instead
    std::array<std::uint8_t, 32> bytes;
    Evidence evidence;
    bool IsCallSite() const noexcept { return target != 0; }
};

// The table for a runtime (empty for Unsupported).
std::span<const AddressEntry> AddressTable(Runtime runtime) noexcept;
const AddressEntry* FindAddress(Runtime runtime, Addr addr) noexcept;

struct AddressCheck {
    Addr id;
    bool ok;
    std::string problem;  // "bytes differ at +0x3", "call targets Foo.dll code", "unmapped", ...
};
// Checks one entry against memory at base + rva (readable, bytes equal; for call sites: E8 whose target is base+target).
// A call site whose call was redirected by another plugin is reported with ok = false and problem "redirected": the
// hook helper may chain onto it (Hooks.h), but the table check itself is strict.
AddressCheck VerifyAddress(std::uintptr_t base, const AddressEntry& entry) noexcept;
std::vector<AddressCheck> VerifyAll(std::uintptr_t base, Runtime runtime) noexcept;

// The rva a mapped code site's RIP-relative operand names, from the table's own bytes (which the running game's must equal): the
// disp32 at `dispAt` of an instruction `length` bytes long at the start of the row. Nothing for an unmapped row, a call site or a
// row too short to hold the operand.
std::optional<std::uint32_t> RipTarget(const AddressEntry& entry, std::size_t dispAt, std::size_t length) noexcept;

// Every row the scaled-collision path needs (ScaledEngine.cpp): EngineOperatorNew and the Scaled*/Cloning* rows.
std::span<const Addr> ScaledCollisionRows() noexcept;
// Whether every one of them is mapped for the runtime (the engine still checks their bytes at load).
bool ScaledCollisionMapped(Runtime runtime) noexcept;

}  // namespace fobj
