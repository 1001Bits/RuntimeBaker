// Faster Objects FO4: per-runtime address tables.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
//
// Source of every entry: Ghidra Combined (/Fallout4/<program>), read-only headless EngineDump runs of 4 Nov 2026
// (SYM, CALLS, CALLERS, DEC, SYMBYTES; dumps in the session scratchpad, runtime-notes/ghidra/og1..3, ng1..2, ae*.txt).
// The NG and AE ModelDbAddRequest, VisRequestByName, VisDemandByName, ArrayUIntAdd, CrcGenerate, MapUIntRehash and AE 1.11.221
// EngineOperatorNew: VersionDump runs of 14 Nov 2026 (scratchpad versions\ghidra, proof per entry in versions\report.txt): found
// in NG by caller and string ("vis\\", the _OC/_Physics NIF formats, ExtraDataList::Load's XCRI branch), then in each AE build
// by a masked signature of the whole NG function with the same callers (of identical copies, the one the XCRI branch reaches).
// 17-18 Nov 2026 (dumps in build\notes-backup-20261115\versions-port\ghidra: og-p1, ng-p1, a240-p1, a191-p2, a221-p2; compared by
// compare.py / summary.py there): every NG and AE entry that had rested on the program's name and prologue alone was compared with
// OG's function: its callees in order and its callers by name. All agree (for example ClearPreCalcedData: the same four callees,
// ReAddCombinedObjectRefs, lock, RemoveExtra, unlock, and the same callers, TESWorldSpace::LoadCell and the ConstructObject lambda;
// QueueCombinedObjectArt: its one callee, UpdateRequest, and its callers AttachModels and QueueReferences), so they are S now.
// The inline ExtraCombinedRefs build (18 Nov, ng-p5/p6, ae-xcri*, a191-xcri2, a221-xcri2): NG's ExtraDataList::Load XCRI branch,
// operator_new(0x90), then lea/store of the vftable, +8 = 0, +0x10 = 0, +0x12 = 0xC5; the uint map at +0x20 (capacity +0x24, free
// +0x28/+0x2C, sentinel +0x30, entries +0x40); BSTArray<uint> at +0x48; the reference set at +0x68 (sentinel +0x78, entries +0x88);
// AddExtra; then BSTArray<uint>::Add per key and SetAt(map, key*, value*) per reference (NG 0x1401EEF90). The three lea sites are
// matched in each AE build by NG's masked bytes (one hit each, in ExtraDataList::Load) and the branch calls AddExtra, Add and the
// SetAt of the table (AE 1.11.240 checked in the exe; AE 1.11.191/.221 SetAt 0x1402380C0 called from Load at 0x140276ABD).
// New NG/AE entries of 18 Nov (same dumps, ng-p2..p3, a240-p2..p3, a191-p3, a221-p3):
// - ResourcePrepareName / ResourceIdFromPath: the two calls VisRequestByName makes with "vis\" before its FileID, as in OG. NG and AE's
//   PrepareName also calls strcat_s; since the engine's own Request(char const*) uses it, the ids we make are the engine's.
// - VisRequestById: NG and AE inline Request(ID const*) into Request(char const*) but keep the out-of-line copy for the exterior
//   blocks: its body is OG's (FileID of id.file and VisID's extension, dir from +8, the vis EntryDB lookup at +0x100) and its one code
//   caller is CDX::QueueVisibility (B-tree cursor, key type 7, TypeToExt inlined, then Request(id, data+0x120, data+0xF); callers
//   BatchRequest and PreloadGrid): NG 0x2087480 <- 0x1404312F0 (ng-p3/p4), AE 1.11.240 0x21E4620 <- 0x140485440 (a240-p3/p4); AE
//   1.11.191 0x21DCB10 <- 0x140485110 and 1.11.221 0x21DCBF0 <- 0x140485120 by the AE 1.11.240 signature (one hit each, a191/a221-p4/p5).
// The NG and AE 1.11.240 rows were checked byte for byte against the executables (NG: the unpacked Fallout4.exe 1.10.984; AE: Steam's
// Fallout4.exe 1.11.240) with versions-port\ghidra\verify_exe.py; AE 1.11.191 and .221 rows are Ghidra's bytes (no install).
// CombinedGeometryRequestPreload (21 Nov 2026, dumps build\notes-backup-20261115\parity-b\ghidra\pre*-<program>.txt, report
// preload-port.txt there): OG by the PDB name; in the other five the one caller of CDX::BatchRequest (NG 0x431470, AE 1.11.191
// 0x485290, .221 0x4852A0, .240 0x4855C0, besides UpdateRequest and PreloadTask::Run) with OG's body: the same key from id, x & 0xFFF,
// y & 0xFFF and r9 == 0, the CDX cursor, the 0x140 LoadTask and the PreloadTask branch. Callers: CellLoaderTask's two constructors and
// PreloadCellsOnPath (OG, VR); NG and AE inline both constructors into ExteriorCellLoader::QueueCellLoad. Never inlined itself.
// CdxPreloadGrid / GridsToLoadSite (21 Nov 2026, dumps build\notes-backup-20261115\parity-b\ghidra\grid-*, report grid-port.txt
// there): OG by the PDB name; elsewhere the caller of CDX::QueueVisibility that is not BatchRequest, with OG's loop (x0..x0+N, y0..y0+N,
// the master-file gate, the key, the 0x140 LoadTask) and the chain TES::GridArrayLoad -> BGSCombinedCellGeometryDB::PreloadGrid -> it.
// The site is its first read of uGridsToLoad (mov eax/edx, [rip+rel32]; the same global GridArrayLoad halves for its grid).
// CellAttachCombinedObjectArt (21 Nov 2026, dumps build\notes-backup-20261115\parity-b\ghidra\fl-<program>.txt): in all six programs the
// function calls the same BGSCombinedCellGeometryDB::UpdateRequest as QueueCombinedObjectArt (OG 0x14035D490, NG 0x14042FDB0, AE 1.11.191
// 0x140483BD0, .221 0x140483BE0, .240 0x140483F00, VR 0x140343AF0) and has the same four callers (TES::GridArrayLoad, TESObjectCELL::
// AttachToWorld, TES::LoadInterior, LoadTask::TryFinish / PostProcess); OG and VR by name, NG and AE by name or that match. The entry bytes
// equal the executables on disk for OG, NG (unpacked), AE 1.11.240 and VR (unpacked) (versions-port\ghidra\exe_bytes.py).
//
// The safe point (lesson vr-lightdata-crash, checklist 1): Main::OnIdle's call to JobListManager::WaitForThreads, the one
// call right after Main::Swap and JobListManager::CheckState, in every runtime (OG 0xD3955B, NG 0xBAEB0B, AE 1.11.191
// 0xC3419B, 1.11.221 0xC3432B, 1.11.240 0xC346BB; WaitForThreads has no other caller in any of them). Our work runs after
// the original returns: WaitForThreads blocks on the ServingThread's done event (+0x60) that StartThreads' event (+0x58)
// began, so the frame's job lists have finished. Cells attach before that point in both frame shapes: in gameplay
// JobListManager::AllRenderEndJob runs Main::StartOfFrameUpdate -> TES::HandleQueuedLoadedAreaShift ->
// GridCellArray::PerformQueuedCellAttachDetach (on a job thread), in menu mode OnIdle calls StartOfFrameUpdate itself
// (OG +0xBC) and starts no jobs. The next frame's jobs start at OnIdle's JobListManager::StartThreads call, so between
// WaitForThreads and StartThreads only the main thread touches the scene. (StartOfFrameUpdate is inlined into OnIdle in
// NG and AE, so its own call site, which the census P1 prototype used on OG, exists only there and only in menu mode.)
#include "core/Addresses.h"

#include "core/Hooks.h"

#include <cstring>
#include <format>

namespace fobj {
namespace {

consteval std::uint8_t Nibble(char c) {
    if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<std::uint8_t>(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return static_cast<std::uint8_t>(c - 'A' + 10);
    throw "bad hex digit";
}

consteval AddressEntry Fn(Addr id, std::uint32_t rva, const char* hex, Evidence evidence) {
    AddressEntry e{id, rva, 0, 0, {}, evidence};
    for (const char* p = hex; *p;) {
        if (*p == ' ') {
            ++p;
            continue;
        }
        if (e.length >= e.bytes.size()) throw "fingerprint longer than 32 bytes";
        e.bytes[e.length++] = static_cast<std::uint8_t>(Nibble(p[0]) << 4 | Nibble(p[1]));
        p += 2;
    }
    return e;
}
consteval AddressEntry Call(Addr id, std::uint32_t rva, std::uint32_t target, Evidence evidence) {
    return AddressEntry{id, rva, target, 0, {}, evidence};
}
consteval AddressEntry None(Addr id) { return AddressEntry{id, 0, 0, 0, {}, Evidence::Unmapped}; }

using A = Addr;
constexpr auto P = Evidence::PdbName, S = Evidence::Structural, N = Evidence::NamedOnly;

// The NG and AE event registration wrappers are OG's (sub rsp; get the source singleton; tail-jump to
// BSTEventSource<T>::RegisterSink with rcx = source, rdx = sink) with the two movs swapped.
constexpr std::array<AddressEntry, static_cast<std::size_t>(Addr::Count)> kOG{{
    Call(A::SafePointCall, 0xD3955B, 0xCBCFA0, P),
    Fn(A::WaitForThreads, 0xCBCFA0, "48 8b 0d e1 ed da 04 48 85 c9 74 1e 83 79 68 01 75 18 c7 41 68 00 00 00 00 48 8b 49 60 45 33 c0", P),
    Fn(A::CellAttachRegisterSink, 0x100DA0, "40 53 48 83 ec 20 48 8b d9 e8 92 a9 00 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 32 b0 00 00", P),
    Fn(A::WorkshopRegisterPlaced, 0x1F3DD0, "40 53 48 83 ec 20 48 8b d9 e8 e2 62 03 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 d2 55 05 00", P),
    Fn(A::WorkshopRegisterDestroyed, 0x1F3E90, "40 53 48 83 ec 20 48 8b d9 e8 42 60 03 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 02 50 05 00", P),
    Fn(A::WorkshopRegisterMoved, 0x1F3EF0, "40 53 48 83 ec 20 48 8b d9 e8 22 61 03 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 02 53 05 00", P),
    Fn(A::CellQueueCombinedObjectArt, 0x3B3B70, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 8b 15 2f 0c 38 06 65 48 8b 04 25 58 00 00 00 48 8b", P),
    Fn(A::CellDetachCombinedObjectArt, 0x3B42E0, "48 8b c4 57 48 83 ec 70 48 83 b9 d0 00 00 00 00 48 8b f9 0f 84 01 03 00 00 48 89 58 f0 48 89 68", P),
    Fn(A::CellCalcCollectedObjectKey, 0x3B7B30, "48 8b c4 48 89 50 10 48 89 48 08 55 41 55 48 8d 68 a8 48 81 ec 48 01 00 00 48 89 58 18 48 89 70", P),
    Fn(A::CellClearPreCalcedData, 0x3BCFC0, "40 56 48 83 ec 20 80 3d 4b cc 32 03 00 48 8b f1 74 49 48 89 5c 24 30 48 89 7c 24 38 e8 1f 66 ff", P),
    Fn(A::CellAddReference, 0x3DF920, "44 88 44 24 18 48 89 54 24 10 53 41 54 41 55 41 56 41 57 48 83 ec 60 44 8b 0d 76 4e 35 06 65 48", P),
    Fn(A::RefCanCollectObject, 0x401320, "40 53 48 83 ec 30 48 8b d9 32 c9 48 8b 83 e0 00 00 00 88 4c 24 40 0f b6 50 1a 83 c2 dc 83 fa 01", P),
    Fn(A::CellLoadAllTempData, 0x3BD6A0, "40 56 48 83 ec 40 f6 41 40 10 48 8b f1 74 08 b0 01 48 83 c4 40 5e c3 48 89 5c 24 50 48 89 6c 24", P),
    Fn(A::CellReAddCombinedRefs, 0x3B3600, "40 53 56 57 48 83 ec 60 48 8b 79 48 48 8d 5f 20 48 8b cb e8 18 d3 75 01 48 8d 4f 08 b2 c5 e8 5d", P),
    Fn(A::CellIsCombinedRef, 0x3B34C0, "40 56 48 83 ec 20 80 3d 33 67 33 03 00 48 8b f2 0f 84 a8 00 00 00 48 89 5c 24 30 48 89 7c 24 38", P),
    Fn(A::RefDisable, 0x40E0B0, "4c 8b dc 41 57 48 81 ec b0 00 00 00 8b 41 10 4c 8b f9 c1 e8 0b a8 01 0f 85 a8 05 00 00 48 3b 0d", P),
    Fn(A::RefEnable, 0x40DA90, "88 54 24 10 48 89 4c 24 08 56 48 83 ec 60 8b 41 10 48 8b f1 c1 e8 0b a8 01 0f 84 f1 05 00 00 48", P),
    Fn(A::RefSetLocation, 0x40C060, "48 89 5c 24 18 56 48 83 ec 20 8b 41 10 33 f6 4c 89 74 24 38 c1 e8 0a 4c 8b f2 48 8b d9 a8 01 74", P),
    Fn(A::RefSetAngle, 0x40BD70, "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 02 48 8b fa 48 8b d9 0f 2e 81 c0 00 00 00 75 20 f3 0f 10", P),
    Fn(A::RefSetAngleX, 0x40BE70, "40 53 48 83 ec 30 0f 29 74 24 20 0f 28 f1 48 8b d9 0f 2e b1 c0 00 00 00 74 5b e8 51 ca fe ff 48", P),
    Fn(A::RefSetAngleY, 0x40BF00, "40 53 48 83 ec 30 0f 29 74 24 20 0f 28 f1 48 8b d9 0f 2e b1 c4 00 00 00 74 5b e8 c1 c9 fe ff 48", P),
    Fn(A::RefSetAngleZ, 0x40BF90, "40 53 48 83 ec 30 0f 29 74 24 20 0f 28 f1 48 8b d9 0f 2e b1 c8 00 00 00 0f 84 92 00 00 00 e8 2d", P),
    Fn(A::RefMoveToNewSpace, 0x40D170, "48 8b c4 4c 89 40 18 55 57 48 8d 68 a1 48 81 ec 98 00 00 00 4c 89 60 d8 48 8b f9 4c 89 70 c8 4c", P),
    Fn(A::RefSet3D, 0x404B30, "44 88 44 24 18 55 56 57 41 54 41 55 41 56 48 8d ac 24 78 ff ff ff 48 81 ec 88 01 00 00 48 8b f2", P),
    Fn(A::ModelDbAddRequest, 0x35C540, "48 8b c4 4c 89 40 18 48 89 48 08 55 53 48 8d a8 d8 fe ff ff 48 81 ec 18 02 00 00 48 8b d9 48 85", P),
    Fn(A::VisRequestByName, 0x27B69C0, "48 89 5c 24 08 57 48 81 ec 40 01 00 00 41 8b d8 4c 8b c1 48 8b fa 48 8d 4c 24 30 4c 8d 0d", P),
    Fn(A::VisDemandByName, 0x27B6B20, "40 53 48 81 ec 40 01 00 00 4c 8b c1 48 8b da 4c 8d 0d", P),
    Fn(A::VisRequestById, 0x27B6880, "48 89 5c 24 10 48 89 6c 24 18 56 57 41 56 48 83 ec 50 8b 59 08 45 8b f0 44 8b 05", P),
    Fn(A::ResourcePrepareName, 0x1B7CD40, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 ec 20 33 ed 4d 8b", P),
    Fn(A::ResourceIdFromPath, 0x1B6F0E0, "40 53 48 83 ec 20 33 c0 48 8b d9 48 89 01 89 41 08 48 85 d2 74 05 e8", P),
    Fn(A::ResourceRegisterStreamAt, 0x1B7D8A0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b fa 48 8b f1 48 8b d1 48 8d 4c 24 20 e8 1e 18", P),
    Fn(A::LooseFileLocationCtor, 0x194E50, "40 53 48 83 ec 20 48 8d 05 7b 6d ac 02 48 8b d9 c6 41 08 00 48 89 01 48 83 c1 10 e8 d0 ce 9a 01", P),
    None(A::LooseFileLocationVtblSite),
    None(A::FixedStringCtor),
    Fn(A::FormGetByNumericId, 0x152C90, "48 89 5c 24 08 48 89 74 24 18 57 48 83 ec 20 8b f9 48 8d 0d 88 14 78 05 e8 83 dc 9b 01 48 8b 1d", P),
    Fn(A::ExtraListGetExtra, 0x436A0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 0f b6 f2 48 8b cb e8 6f d2 ac", P),
    Fn(A::ExtraListAddExtra, 0x42FA0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 48 8b f2 48 8b cb e8 ef d9 ac", P),
    Fn(A::ExtraCombinedRefsCtor, 0xA8FE0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 48 89 7c 24 20 41 56 48 83 ec 30 48 8d 05 a7 8f ba", P),
    Fn(A::EngineOperatorNew, 0x30D0, "40 53 48 83 ec 20 83 3d 23 9d 8c 03 02 48 8b d9 74 13 48 8d 15 17 9d 8c 03 48 8d 0d 90 98 8c 03", P),
    Fn(A::ArrayUIntAdd, 0xB08A0, "48 89 5c 24 08 57 48 83 ec 30 48 8b d9 48 8b fa 48 8d 05 91 a0 b9 02 44 8b 43 08 48 89 4c 24 28", P),
    Fn(A::CrcGenerate, 0x1B107A0, "48 89 5c 24 08 44 8b ca 41 8b c0 44 8b d2 4c 33 c8 48 8d 1d 78 a1 2f 01 41 c1 e8 08 41 0f b6 c1", P),
    Fn(A::MapUIntSetAt, 0x345A0, "40 55 56 41 57 48 83 ec 20 4d 8b f9 48 8b ea 48 8b f1 48 85 d2 0f 84 48 01 00 00 48 89 5c 24 40", P),
    Fn(A::MapUIntRehash, 0x363D0, "48 89 5c 24 10 48 89 6c 24 18 48 89 74 24 20 57 48 83 ec 20 8b 79 04 48 8b 69 20 48 8b f1 8d 1c", P),
    None(A::MapUIntSetAt3),
    None(A::ExtraCombinedRefsVtblSite),
    None(A::MapUIntSentinelSite),
    None(A::RefSetSentinelSite),
    Fn(A::DataHandlerLoad, 0xD3BFDD, "48 8b 0d 9c 30 b9 04 f3 0f 10 54 24 34 f3 0f 10", P),
    Fn(A::CullAddP1FadeNode, 0x1CD0920, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 48 89 7c 24 20 41 56 48 83 ec 40 48 8b f2 4c 8b f1", P),
    Fn(A::CullAddP1, 0x1CCDCC0, "48 89 5c 24 08 48 89 6c 24 18 48 89 74 24 20 48 89 54 24 10 57 41 54 41 55 41 56 41 57 48 83 ec", P),
    Fn(A::DrawMainAccum, 0x284F350, "40 53 56 41 55 48 83 ec 50 48 8b 0d 70 3f ed 03 48 89 6c 24 70 4c 89 a4 24 80 00 00 00 4c 89 74", P),
    Fn(A::DrawDeferredPrePass, 0x2850CB0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 81 ec 90 00 00 00 48 8b 05 e2 24 ed 03 44 8b", P),
    Fn(A::PrevisQEnabled, 0x2809E30, "80 3d 51 84 f1 03 00 74 15 80 3d 50 da 0b 01 00 74 0c 80 3d 40 84 f1 03 00 75 03 b0 01 c3 32 c0", P),
    Fn(A::PrevisQWantEnabled, 0x2809E60, "0f b6 05 21 84 f1 03 c3", P),
    Fn(A::PrevisSetWantEnabled, 0x2809E70, "88 0d 12 84 f1 03 84 c9 74 12 80 3d 0f da 0b 01 00 74 09 80 3d ff 83 f1 03 00 74 05 e9 1f 0c 00", P),
    Fn(A::CullVisCameraSite, 0x284F3D0, "48 8b 15 69 3e ed 03", P),
    Fn(A::CullWorldCameraSite, 0x2857850, "48 89 0d e1 b9 ec 03 c3", P),
    Fn(A::CullRendererSite, 0x2850E6E, "48 8d 0d 8b fa 98 03", P),
    Fn(A::CullTargetsSite, 0x2850EC8, "48 8d 0d 61 ee ff 00", P),
    Fn(A::CullStateSite, 0x284F3D7, "48 8d 0d 12 2b cf 03", P),
    Fn(A::CullDepthRangeSite, 0x2850E50, "f3 0f 10 05 24 85 07 01 f3 0f 10 0d 5c 23 ed 03", P),
    Fn(A::CullWaterRtti, 0x2832580, "48 8d 05 f9 0a ef 03 c3", P),
    Fn(A::CullSkyRtti, 0x287C700, "48 8d 05 11 64 eb 03 c3", P),
    Fn(A::CullTriShapeRtti, 0x1BB68E0, "48 8d 05 79 38 05 04 c3", P),
    Fn(A::CullMeshLodRtti, 0x28BD450, "48 8d 05 69 5d e7 03 c3", P),
    // mov r8,[rip+PreCulledIDA data]; mov eax,[rip+its count]: BSPreCulledObjects::AddToCullingGroup. The sun: mov rdx,[rip+PreCulledShadowIDA data]; mov eax,[rip+its count]: AddToShadowCullingGroup.
    Fn(A::CullFeedMainSite, 0x2809F04, "4c 8b 05 9d 83 f1 03 8b 05 a7 83 f1 03", P),
    Fn(A::CullFeedSunSite, 0x280A17F, "48 8b 15 3a 81 f1 03 8b 05 44 81 f1 03", P),
    // iFeedMode. Entries and callees by the PDB names in Combined (previs-research dumps og-a, og-b, p2, p5 of 5-8 Nov 2026); bytes from the exe at those addresses.
    Fn(A::PrevisLaunchQuery, 0x27AE2F0, "48 89 5c 24 18 56 57 41 57 48 83 ec 20 65 48 8b 04 25 58 00 00 00 48 8b f9 8b 0d a5 64 f8 03 48", P),
    Fn(A::PrevisDoQuery, 0x27AE4B0, "4c 89 4c 24 20 48 89 54 24 10 55 53 56 57 41 54 41 55 41 57 48 8d ac 24 a0 fd ff ff 48 81 ec 60", P),
    Fn(A::PrevisUpdateIdMap, 0x2809160, "89 4c 24 08 53 57 48 83 ec 58 80 3d 1f e7 0b 01 00 48 8b fa 8b d9 0f 84 87 01 00 00 48 8d 0d 1d", P),
    Fn(A::UmbraTestAabb, 0x28B8BA0, "48 89 5c 24 18 48 89 74 24 20 57 41 56 41 57 48 83 ec 20 33 f6 41 8b d9 4d 8b f0 4c 8b fa 48 85", P),
    Fn(A::PrevisDynamicQuery, 0x27AFD60, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 30 41 0f b6 d9 49 8b f8 48 8b f2 48 8b", P),
    Fn(A::PrevisTrySwapTomes, 0x27AF040, "40 57 48 83 ec 20 83 b9 00 01 00 00 00 48 8b f9 0f 85 cc 00 00 00 48 89 5c 24 30 48 8d 59 30 33", P),
    Fn(A::ArrayUIntSetSize, 0xDD160, "48 89 5c 24 08 57 48 83 ec 30 8b fa 48 8b d9 b0 01 85 d2 75 17 48 83 39 00 74 61 89 51 10 89 51", P),
    Fn(A::SpinLockLock, 0x244D0, "48 89 74 24 18 57 48 83 ec 20 48 8b f9 ff 15 dd 30 bf 02 8b f0 39 07 75 0f f0 ff 47 04 48 8b 74", P),
    Fn(A::UmbraBufferCtor, 0x28A7FC0, "40 53 48 83 ec 30 48 c7 44 24 20 fe ff ff ff 48 8b d9 48 85 c9 74 08 48 83 c1 0f 48 83 e1 f0 48", P),
    // lea rcx,[rip+BSPreCulledObjects::IDMapLock]; xor edx,edx: AddToRainCullingGroup's BSSpinLock::Lock call.
    Fn(A::PrevisIdMapLockSite, 0x280A3CC, "48 8d 0d cd 7e f1 03 33 d2", P),
    // mov rcx,[rip+the id map's entry array]; test rcx,rcx; jz; mov edx,[rip+its capacity]: BSPreCulledObjects::Get3DForID.
    Fn(A::PrevisIdMapSite, 0x280A5FD, "48 8b 0d c4 d2 0b 01 48 85 c9 74 6a 8b 15 9d d2 0b 01", P),
    Fn(A::CullFadeGeomUpdate, 0x27D25F0, "40 57 48 83 ec 20 8b 81 08 01 00 00 48 8b f9 48 c1 e8 1d a8 01 0f 84 88 00 00 00 48 89 74 24 40", P),
    // BSPreCulledObjects::CallVisibilityCallbacks (og-a, og-e dumps of 9 Nov 2026): its entry, up to lea rcx,[CallbackMapsLock]; xor edx,edx; call BSSpinLock::Lock;
    // then lea rcx,[the callback-by-id map]; call its ForEach; and mov rbx,[the tracked-id set's entry array]; xor esi,esi; test rbx,rbx; jz; mov edi,[its capacity].
    Fn(A::PrevisCallCallbacks, 0x280A7E0, "48 89 5c 24 18 48 89 74 24 20 57 48 83 ec 20 48 8d 0d fa 7a f1 03 33 d2 e8 d3 9c 81 fd 48 8d 54", P),
    Fn(A::PrevisCallbackMapSite, 0x280A802, "48 8d 0d cf d0 0b 01 e8 82 0a 00 00", P),
    Fn(A::PrevisTrackedSite, 0x280A81F, "48 8b 1d 32 d1 0b 01 33 f6 48 85 db 74 31 8b 3d 09 d1 0b 01", P),
    // [SizeCull] BSGrassShaderProperty::GetRTTI, its vtable slot 2 (vftable 0x143095B98 + 0x10): lea rax,[NiRTTI_BSGrassShaderProperty 0x146722D90]; ret (sc04).
    Fn(A::SizeGrassRtti, 0x28259C0, "48 8d 05 c9 d3 ef 03 c3", P),
    // [SizeCull] BSMultiStreamInstanceTriShape::CullGroups(shape, culler, camera): AccumulatePassesFromArena calls it for a multistream shape before RegisterObject (sc03, sc04).
    Fn(A::SizeGroupsCull, 0x1CC4870, "48 8b c4 48 89 58 08 48 89 68 10 48 89 70 18 48 89 78 20 41 56 48 81 ec 90 00 00 00 48 8b f1 41", P),
    // ExtraDataList::GetMaterialSwap: sub rsp,28h; mov dl,0B9h; call GetExtraData; test rax,rax; jz; mov rax,[rax+18h]; ret (sw3 dump, 20 Nov 2026)
    Fn(A::ExtraListGetMaterialSwap, 0x9AB80, "48 83 ec 28 b2 b9 e8 15 8b fa ff 48 85 c0 74 09 48 8b 40 18 48 83 c4 28 c3", P),
    // [Lab driver] Console::ExecuteCommand, its console-menu check (+0x46), Main::OnIdle's MainMenu and LoadingMenu checks and
    // GetCalcedZoneLevel (player singleton at +9): lab1-lab4 dumps, 20 Nov 2026 (CommonLibF4 id 1061864 agrees).
    Fn(A::ConsoleExecute, 0x125B4A0, "40 53 55 56 57 41 54 48 81 ec 40 08 00 00 8b 15 00 93 4d 05 65 48 8b 04 25 58 00 00 00 48 8b e9", P),
    Fn(A::ConsoleMenuSite, 0x125B4E6, "48 8b 1d ab 53 67 04 48 8b 35 ec 55 68 04 e8 d7 f5 de 00 48 8b d0 48 8b cb e8 5c 6c de 00", P),
    Fn(A::MainMenuSite, 0xD39128, "48 8b 1d 69 77 b9 04 e8 3c 28 31 01 48 8b cb 48 8b d0 e8 21 90 30 01 84 c0 75 70", P),
    Fn(A::LoadingMenuSite, 0xD39143, "48 8b 1d 4e 77 b9 04 e8 81 25 31 01 48 8b cb 48 8b d0 e8 06 90 30 01 84 c0", P),
    Fn(A::PlayerSingletonSite, 0x372D70, "40 53 48 83 ec 20 48 8b d9 48 8b 0d 08 16 73 05 e8 0b 71 a0 00 44 0f b7 c0 0f b6 43 31 66 44 3b", P),
    // Scaled collision (scaled-port og-s1/og-s2 dumps, 21 Nov 2026): the census havokscale path by its PDB names. NiObject::Clone()
    // 0x1B94B00 builds its NiCloningProcess inline (the out-of-line constructor 0x194EC0 and destructor 0x1956D0 have no callers;
    // 45 other functions build it the same way) and releases it with the set's destructor 0x1952F0 and then the map's 0x195230.
    Fn(A::ScaledSystemCtor, 0x1D83B60, "48 89 5c 24 08 57 48 83 ec 20 48 8b da 48 8b f9 e8 6b 13 e1 ff 48 8d 05 cc aa 0b 01 48 89 07 48", P),
    Fn(A::ScaledLoadBinary, 0x1D83730, "48 89 5c 24 10 57 48 83 ec 20 48 8b da 48 8b f9 48 c7 44 24 30 00 00 00 00 e8 e2 27 c3 ff 48 8d", P),
    Fn(A::ScaledSaveBinary, 0x1D837E0, "48 89 5c 24 08 57 48 83 ec 20 48 8b 59 10 48 8b fa e8 3a 27 c3 ff 48 8b d3 48 8b cf 4c 8b c0 48", P),
    Fn(A::ScaledCreateClone, 0x1D838B0, "48 89 5c 24 18 55 56 41 56 48 83 ec 20 44 8b 05 f0 0e 9b 04 65 48 8b 04 25 58 00 00 00 48 8b e9", P),
    Fn(A::CloningMapDtor, 0x195230, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 f6 48 8b e9 48 85 db 0f 84 81 00 00", P),
    Fn(A::CloningSetDtor, 0x1952F0, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 f6 48 8b e9 48 85 db 0f 84 81 00 00", P),
    Fn(A::ScaledCopyMembers, 0x1D839E0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 49 8b d8 48 8b f2 48 8b f9 e8 a3 0f e1 ff f3 0f 10", P),
    Fn(A::ScaledScaleSystem, 0x1D85E50, "4c 89 44 24 18 48 89 4c 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 e1 48 81 ec a8 00", P),
    Fn(A::ScaledScaleShape, 0x1D8ECA0, "48 89 5c 24 20 48 89 54 24 10 48 89 4c 24 08 55 56 57 48 8d ac 24 f0 fe ff ff 48 81 ec 10 02 00", P),
    Fn(A::ScaledStreamLoad, 0x1DBA610, "4c 8b dc 49 89 53 10 53 56 57 41 54 41 55 41 56 41 57 48 83 ec 70 44 8b 0d 87 a1 97 04 65 48 8b", P),
    Fn(A::ScaledStreamSave, 0x1DBA420, "48 89 5c 24 08 48 89 74 24 18 55 57 41 56 48 8d 6c 24 b9 48 81 ec a0 00 00 00 45 33 f6 49 8b f0", P),
    Fn(A::ScaledSavePackfile, 0x1501190, "48 8b c4 48 89 70 18 4c 89 60 20 55 41 56 41 57 48 8d a8 28 fd ff ff 48 81 ec c0 03 00 00 4d 8b", P),
    Fn(A::ScaledStaticClass, 0x19B5F30, "48 8d 05 99 37 15 04 c3", P),
    Fn(A::ScaledReaderSite, 0x1DBA65B, "48 8b be 98 03 00 00 48 8b 07 45 8d 46 04 49 8d 53 08 48 8b cf ff 50 28 48 01 47 08", P),
    Fn(A::ScaledWriterSite, 0x1DBA50F, "48 8b 9f a0 03 00 00 89 45 7f 48 8b 03 48 8d 55 7f 41 b8 04 00 00 00 48 8b cb ff 50 30", P),
    Fn(A::ScaledLayoutSite, 0x1DBA464, "8b 05 56 9e 78 04 66 44 89 75 0f 4c 89 75 17 4c 89 75 1f 44 89 75 27 c7 45 2b 00 00 00 80 ff c8", P),
    Fn(A::ScaledScaleReadSite, 0x1D839FD, "f3 0f 10 43 68 0f 2e 05 57 53 ec 00 f3 0f 11 44 24 50", P),
    Fn(A::CloningMapSite, 0x1B94B24, "48 8d 05 7d 41 b4 01 48 8d 54 24 20 49 89 4b 84 89 4c 24 34 49 89 43 90 48 8d 05 69 41 b4 01 49", P),
    Fn(A::CloningSetSite, 0x1B94B3C, "48 8d 05 69 41 b4 01 49 89 4b a0 49 89 4b b4 89 4c 24 64 49 89 43 c0", P),
    Fn(A::CloningCopyTypeSite, 0x1B94B53, "8b 05 47 43 07 04 f3 41 0f 11 43 e0 f3 0f 10 05 71 3c cb 01 f3 41 0f 11 4b e4 41 89 43 d8", P),
    Fn(A::CloningAppendSite, 0x1B94B71, "0f b6 05 84 3d cb 01 49 89 4b d0 f3 41 0f 11 43 e8 41 88 43 dc", P),
    Fn(A::CellAttachCombinedObjectArt, 0x3B3C20, "40 55 53 56 57 41 55 48 8d 6c 24 c9 48 81 ec 00 01 00 00 80 3d c6 5f 33 03 00 8b 15 74 0b 38 06", P),
    Fn(A::CombinedGeometryRequestPreload, 0x35D830, "48 89 5c 24 10 48 89 74 24 18 55 57 41 55 41 56 41 57 48 8b ec 48 81 ec 80 00 00 00 48 8b 3d 35", P),
    Fn(A::CdxPreloadGrid, 0x35E370, "44 89 4c 24 20 89 54 24 10 48 89 4c 24 08 55 53 57 41 54 41 56 48 8d ac 24 b0 fe ff ff 48 81 ec", P),
    Fn(A::GridsToLoadSite, 0x35E3C1, "8b 05 89 b7 37 03 48 89 7c 24 48 66 0f 7f 44 24 60", P),
}};

constexpr std::array<AddressEntry, static_cast<std::size_t>(Addr::Count)> kNG{{
    Call(A::SafePointCall, 0xBAEB0B, 0xB55870, S),
    Fn(A::WaitForThreads, 0xB55870, "48 8b 0d 11 d5 4a 02 48 85 c9 74 20 83 79 68 01 75 1a c7 41 68 00 00 00 00 45 33 c0 48 8b 49 60", S),
    Fn(A::CellAttachRegisterSink, 0x286350, "40 53 48 83 ec 20 48 8b d9 e8 d2 3b 00 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 92 3c 00 00", S),
    Fn(A::WorkshopRegisterPlaced, 0x32F100, "40 53 48 83 ec 20 48 8b d9 e8 f2 5e 02 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 c2 ea 03 00", S),
    Fn(A::WorkshopRegisterDestroyed, 0x32F1C0, "40 53 48 83 ec 20 48 8b d9 e8 c2 5b 02 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 f2 e4 03 00", S),
    Fn(A::WorkshopRegisterMoved, 0x32F220, "40 53 48 83 ec 20 48 8b d9 e8 02 5d 02 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 f2 e7 03 00", S),
    Fn(A::CellQueueCombinedObjectArt, 0x475A20, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 8b 15 93 1c 84 03 48 8b f1 65 48 8b 04 25 58 00 00", S),
    Fn(A::CellDetachCombinedObjectArt, 0x4761B0, "40 56 48 83 ec 70 48 83 b9 d0 00 00 00 00 48 8b f1 0f 84 60 03 00 00 48 89 5c 24 68 48 89 6c 24", S),
    Fn(A::CellCalcCollectedObjectKey, 0x47A180, "48 8b c4 48 89 50 10 48 89 48 08 55 41 54 48 8d a8 68 ff ff ff 48 81 ec 88 01 00 00 48 89 58 18", S),
    Fn(A::CellClearPreCalcedData, 0x47FC30, "40 56 48 83 ec 20 80 3d c3 33 7f 02 00 48 8b f1 74 49 48 89 5c 24 30 48 89 7c 24 38 e8 6f 58 ff", S),
    Fn(A::CellAddReference, 0x494880, "44 88 44 24 18 48 89 54 24 10 55 57 41 55 41 56 41 57 48 8b ec 48 83 ec 70 65 48 8b 04 25 58 00", S),
    Fn(A::RefCanCollectObject, 0x4B4AD0, "40 53 48 83 ec 30 48 8b d9 32 c9 88 4c 24 40 48 8b 83 e0 00 00 00 0f b6 50 1a 80 ea 24 80 fa 01", S),
    Fn(A::CellLoadAllTempData, 0x480430, "40 57 48 83 ec 40 f6 41 40 10 48 8b f9 74 08 b0 01 48 83 c4 40 5f c3 48 89 5c 24 50 ba ff ff ff", S),
    Fn(A::CellReAddCombinedRefs, 0x4754C0, "40 53 56 57 48 83 ec 60 48 8b 79 48 48 8d 5f 20 48 8b cb e8 18 99 0c 01 48 8d 4f 08 b2 c5 e8 5d", S),
    Fn(A::CellIsCombinedRef, 0x475380, "40 56 48 83 ec 20 80 3d 5b dc 7f 02 00 48 8b f2 0f 84 a8 00 00 00 48 89 5c 24 30 48 89 7c 24 38", S),
    Fn(A::RefDisable, 0x4C1D10, "4c 8b dc 41 57 48 81 ec a0 00 00 00 8b 41 10 4c 8b f9 c1 e8 0b a8 01 0f 85 47 06 00 00 48 3b 0d", S),
    Fn(A::RefEnable, 0x4C16C0, "40 55 41 57 48 83 ec 58 8b 41 10 0f b6 ea c1 e8 0b 4c 8b f9 a8 01 0f 84 1d 06 00 00 48 8b 01 b2", S),
    Fn(A::RefSetLocation, 0x4BFB00, "48 89 5c 24 18 57 48 83 ec 20 8b 41 10 33 ff c1 e8 0a 48 8b d9 4c 89 74 24 38 4c 8b f2 a8 01 74", S),
    Fn(A::RefSetAngle, 0x4BF810, "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 02 48 8b fa 0f 2e 81 c0 00 00 00 48 8b d9 75 20 f3 0f 10", S),
    Fn(A::RefSetAngleX, 0x4BF910, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c0 00 00 00 74 5b e8 61 c0 fe ff 48", S),
    Fn(A::RefSetAngleY, 0x4BF9A0, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c4 00 00 00 74 5b e8 d1 bf fe ff 48", S),
    Fn(A::RefSetAngleZ, 0x4BFA30, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c8 00 00 00 0f 84 92 00 00 00 e8 3d", S),
    Fn(A::RefMoveToNewSpace, 0x4C0CD0, "48 8b c4 4c 89 40 18 48 89 50 10 57 41 56 48 81 ec 98 00 00 00 48 89 58 e8 48 8b f9 4c 89 60 d0", S),
    Fn(A::RefSet3D, 0x4B8680, "44 88 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 56 57 41 54 41 55 41 56 48 8d ac 24 58 ff ff ff", S),
    Fn(A::ModelDbAddRequest, 0x42F090, "48 8b c4 4c 89 40 18 48 89 48 08 55 57 41 56 48 8d a8 f8 fe ff ff 48 81 ec f0 01 00 00 49 8b f8", S),
    Fn(A::VisRequestByName, 0x2087580, "48 89 5c 24 10 55 56 41 56 48 81 ec 70 01 00 00 45 8b f0 4c 8d 0d", S),
    Fn(A::VisDemandByName, 0x2087780, "48 89 5c 24 08 48 89 74 24 10 57 48 81 ec 60 01 00 00 48 8b fa 4c 8d 0d", S),
    Fn(A::VisRequestById, 0x2087480, "48 89 5c 24 18 55 56 41 56 48 83 ec 40 8b 59 08 48 8b f2 8b 11 45 8b f0 44 8b 05 8d c8 c1 01 48", S),
    Fn(A::ResourcePrepareName, 0x158CEE0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 ec 20 4d 8b f1 44", S),
    Fn(A::ResourceIdFromPath, 0x1580B70, "40 53 48 83 ec 20 33 c0 48 8b d9 48 89 01 89 41 08 48 85 d2 74 05 e8 b5 01 00 00 48 8b c3 48 83", S),
    Fn(A::ResourceRegisterStreamAt, 0x158E0B0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b fa 48 8b f1 48 8b d1 48 8d 4c 24 20 e8 9e 2a", S),
    // No out-of-line LooseFileLocation constructor, ExtraCombinedRefs constructor or 6-argument uint SetAt exists here: the first two are inlined
    // (vftable stores only in their dtors and inline builders), ExtraDataList::Load's XCRI branch inserts through the 3-argument SetAt instead.
    None(A::LooseFileLocationCtor),
    Fn(A::LooseFileLocationVtblSite, 0x2EA436, "48 8d 05 eb b5 f9 01 48 8b d9 48 89 01 48 83 c1 10 e8", S),
    Fn(A::FixedStringCtor, 0x1561AD0, "40 53 48 83 ec 20 48 c7 01 00 00 00 00 48 8b d9 48 85 d2 74 08 45 33 c0 e8", S),
    Fn(A::FormGetByNumericId, 0x2BD440, "48 89 5c 24 08 57 48 83 ec 20 8b f9 48 8d 0d 85 c5 ba 02 e8 98 19 28 01 48 8b 1d 29 c5 ba 02 48", S),
    Fn(A::ExtraListGetExtra, 0x24BD30, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8d 59 20 48 8b e9 48 8b cb 0f b6", S),
    Fn(A::ExtraListAddExtra, 0x24B2F0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 48 8b cb 48 8b f2 e8 5f 3b 2f", S),
    None(A::ExtraCombinedRefsCtor),
    Fn(A::EngineOperatorNew, 0x1D2A80, "40 53 48 83 ec 20 83 3d 73 03 c9 02 02 48 8b d9 74 13 48 8d 15 67 03 c9 02 48 8d 0d e0 fe c8 02", S),
    Fn(A::ArrayUIntAdd, 0x24B230, "48 89 5c 24 08 57 48 83 ec 30 48 8b d9 48 89 4c 24 28 48 8b fa 48 8d 05 bc a6 02 02 48 83 c1 10", S),
    Fn(A::CrcGenerate, 0x153EC80, "41 8b c0 44 8b ca 4c 33 c8 41 c1 e8 08 c1 ea 08 4c 8b d1 41 0f b6 c1 4c 8d 0d e2 73 f2 00 41 8b", S),
    None(A::MapUIntSetAt),
    Fn(A::MapUIntRehash, 0x1EF820, "40 53 55 41 54 41 55 48 83 ec 38 44 8b 61 04 48 8b e9 4c 8b 69 20 43 8d 1c 24 45 85 e4 75 05 bb", S),
    Fn(A::MapUIntSetAt3, 0x1EEF90, "48 89 5c 24 10 48 89 6c 24 18 56 57 41 54 41 56 41 57 48 83 ec 30 4d 8b f8 4c 8b f2 8b 12 48 8b", S),
    Fn(A::ExtraCombinedRefsVtblSite, 0x22256E, "48 8d 05 1b a0 05 02 49 89 04 24 89 55 7f 4d 89 74 24 08 66 45 89 74 24 10 41 c6 44 24 12 c5", S),
    Fn(A::MapUIntSentinelSite, 0x2225B8, "48 8d 05 39 52 a4 02 49 89 44 24 30 41 89 5c 24 28 41 89 5c 24 2c", S),
    Fn(A::RefSetSentinelSite, 0x22267B, "48 8d 05 da 68 a4 02 49 8b d4 49 89 44 24 78 49 8b cd 4d 89 74 24 6c 45 89 74 24 74", S),
    Fn(A::DataHandlerLoad, 0xBAE04E, "48 8b 0d 13 6e 2b 02 40 88 74 24 20 e8 21 24 6e", S),
    None(A::CullAddP1FadeNode),
    None(A::CullAddP1),
    None(A::DrawMainAccum),
    None(A::DrawDeferredPrePass),
    None(A::PrevisQEnabled),
    None(A::PrevisQWantEnabled),
    None(A::PrevisSetWantEnabled),
    None(A::CullVisCameraSite),
    None(A::CullWorldCameraSite),
    None(A::CullRendererSite),
    None(A::CullTargetsSite),
    None(A::CullStateSite),
    None(A::CullDepthRangeSite),
    None(A::CullWaterRtti),
    None(A::CullSkyRtti),
    None(A::CullTriShapeRtti),
    None(A::CullMeshLodRtti),
    None(A::CullFeedMainSite),
    None(A::CullFeedSunSite),
    None(A::PrevisLaunchQuery),
    None(A::PrevisDoQuery),
    None(A::PrevisUpdateIdMap),
    None(A::UmbraTestAabb),
    None(A::PrevisDynamicQuery),
    None(A::PrevisTrySwapTomes),
    None(A::ArrayUIntSetSize),
    None(A::SpinLockLock),
    None(A::UmbraBufferCtor),
    None(A::PrevisIdMapLockSite),
    None(A::PrevisIdMapSite),
    None(A::CullFadeGeomUpdate),
    None(A::PrevisCallCallbacks),
    None(A::PrevisCallbackMapSite),
    None(A::PrevisTrackedSite),
    None(A::SizeGrassRtti),
    None(A::SizeGroupsCull),
    // ExtraDataList::GetMaterialSwap: sub rsp,28h; mov dl,0B9h; call GetExtraData; test rax,rax; jz; mov rax,[rax+18h]; ret (sw3 dump, 20 Nov 2026)
    Fn(A::ExtraListGetMaterialSwap, 0x23D340, "48 83 ec 28 b2 b9 e8 e5 e9 00 00 48 85 c0 74 09 48 8b 40 18 48 83 c4 28 c3", S),
    None(A::ConsoleExecute),
    None(A::ConsoleMenuSite),
    None(A::MainMenuSite),
    None(A::LoadingMenuSite),
    None(A::PlayerSingletonSite),
    // Scaled collision (scaled-port ng-s1, ng-s3, ng-s5, 21 Nov 2026): the program names the whole path (bhkPhysicsSystem's constructor,
    // LoadBinary, SaveBinary, CreateClone, CopyMembers, ScaleSystem, ScaleShape, bhkStream's LoadBinary 0x1793C00 and SaveBinary 0x1793A20,
    // savePackfile, hknpPhysicsSystemData::StaticClass); its callees in order and callers by name are OG's, its vtable 0x142498230 has
    // OG's slots 26/27/30, and its code is AE's (the same bytes and rel32 distances). NiObject::Clone() 0x159FC70 (named; AE's masked
    // bytes hit only it) builds NiCloningProcess as OG's does and releases it with the set's destructor 0x2EA2B0 and the map's 0x2EA200.
    // Checked against the unpacked Fallout4.exe 1.10.984 (both copies on disk).
    Fn(A::ScaledSystemCtor, 0x17688B0, "48 89 5c 24 08 57 48 83 ec 20 48 8b da 48 8b f9 e8 3b 77 e3 ff 48 8d 05 64 f9 d2 00 48 89 07 48", S),
    Fn(A::ScaledLoadBinary, 0x1768480, "48 89 5c 24 10 57 48 83 ec 20 48 8b da 48 c7 44 24 30 00 00 00 00 48 8b f9 e8 22 bf cd ff 4c 8b", S),
    Fn(A::ScaledSaveBinary, 0x1768530, "48 89 5c 24 08 57 48 83 ec 20 48 8b 59 10 48 8b fa e8 7a be cd ff 4c 8b c0 48 8b d3 48 8b cf 48", S),
    Fn(A::ScaledCreateClone, 0x1768600, "48 89 5c 24 18 55 56 41 56 48 83 ec 20 44 8b 05 b4 f0 54 02 48 8b e9 65 48 8b 04 25 58 00 00 00", S),
    Fn(A::CloningMapDtor, 0x2EA200, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::CloningSetDtor, 0x2EA2B0, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::ScaledCopyMembers, 0x1768730, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 49 8b d8 48 8b f2 48 8b f9 e8 23 74 e3 ff f3 0f 10", S),
    Fn(A::ScaledScaleSystem, 0x176B370, "4c 89 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 e1", S),
    Fn(A::ScaledScaleShape, 0x1772850, "48 89 74 24 18 48 89 7c 24 20 55 41 54 41 56 48 8d ac 24 f0 fe ff ff 48 81 ec 10 02 00 00 48 8b", S),
    Fn(A::ScaledStreamLoad, 0x1793C00, "4c 8b dc 49 89 53 10 53 55 56 57 41 54 41 55 41 56 48 83 ec 70 44 8b 0d ac 3a 52 02 49 8d 53 08", S),
    Fn(A::ScaledStreamSave, 0x1793A20, "48 89 5c 24 08 48 89 74 24 18 55 57 41 56 48 8d 6c 24 b9 48 81 ec a0 00 00 00 45 33 f6 49 8b f0", S),
    Fn(A::ScaledSavePackfile, 0x1179AA0, "48 8b c4 48 89 70 18 4c 89 60 20 55 41 56 41 57 48 8d a8 28 fd ff ff 48 81 ec c0 03 00 00 4d 8b", S),
    Fn(A::ScaledStaticClass, 0x14443C0, "48 8d 05 a9 8d c5 01 c3", S),
    Fn(A::ScaledReaderSite, 0x1793C51, "48 8b be 98 03 00 00 48 8b cf 48 8b 07 ff 50 28 48 01 47 08", S),
    Fn(A::ScaledWriterSite, 0x1793AF6, "48 8b 9f a0 03 00 00 48 8d 55 7f 8b 45 f7 41 b8 04 00 00 00 89 45 7f 48 8b cb 48 8b 03 ff 50 30", S),
    Fn(A::ScaledLayoutSite, 0x1793A64, "8b 05 76 92 33 02 48 8d 4d e7 66 44 89 75 1f 0f 57 c0 44 89 75 37 c7 45 3b 00 00 00 80 f3 0f 7f", S),
    Fn(A::ScaledScaleReadSite, 0x176874D, "f3 0f 10 43 68 0f 2e 05 a7 b5 b0 00 f3 0f 11 44 24 50", S),
    Fn(A::CloningMapSite, 0x159FC87, "48 8d 05 12 c3 6c 01 f3 0f 10 0d 56 af 73 01 48 8d 54 24 20 48 8b f9 33 c9 49 89 4b 84 89 4c 24", S),
    Fn(A::CloningSetSite, 0x159FCAC, "48 8d 05 e9 c2 6c 01 49 89 4b a0 49 89 4b b4 89 4c 24 64 49 89 43 c0", S),
    Fn(A::CloningCopyTypeSite, 0x159FCC3, "8b 05 67 25 bf 01 41 89 43 d8 0f b6 05 6c af 73 01 41 88 43 dc", S),
    Fn(A::CloningAppendSite, 0x159FCCD, "0f b6 05 6c af 73 01 41 88 43 dc", S),
    Fn(A::CellAttachCombinedObjectArt, 0x475AD0, "40 55 56 41 55 41 57 48 8d 6c 24 f8 48 81 ec 08 01 00 00 80 3d fe d4 7f 02 00 4c 8b e9 8b 15 d5", S),
    Fn(A::CombinedGeometryRequestPreload, 0x430300, "40 55 53 56 57 41 54 41 56 41 57 48 8d 6c 24 e9 48 81 ec a0 00 00 00 48 8b 3d ca 86 a4 02 45 33", S),
    Fn(A::CdxPreloadGrid, 0x431690, "48 8b c4 44 89 48 20 44 89 40 18 89 50 10 48 89 48 08 55 53 48 8d a8 28 ff ff ff 48 81 ec c8 01", S),
    Fn(A::GridsToLoadSite, 0x4316CA, "8b 15 d0 ac 83 02 48 8d 44 24 38 33 db 48 89 44 24 40 0f 57 c0 48 89 5c", S),
}};

// AE 1.11.191, 1.11.221 and 1.11.240 share their code bytes (other addresses, same rel32 distances) except where noted.
#define FOBJ_AE_REGISTER_SINK "40 53 48 83 ec 20 48 8b d9 e8 d2 3b 00 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 92 3c 00 00"
#define FOBJ_AE_PLACED "40 53 48 83 ec 20 48 8b d9 e8 02 5f 02 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 d2 ea 03 00"
#define FOBJ_AE_DESTROYED "40 53 48 83 ec 20 48 8b d9 e8 d2 5b 02 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 02 e5 03 00"
#define FOBJ_AE_MOVED "40 53 48 83 ec 20 48 8b d9 e8 12 5d 02 00 48 8b c8 48 8b d3 48 83 c4 20 5b e9 02 e8 03 00"
#define FOBJ_AE_DETACH "40 56 48 83 ec 70 48 83 b9 d0 00 00 00 00 48 8b f1 0f 84 60 03 00 00 48 89 5c 24 68 48 89 6c 24"
#define FOBJ_AE_CALCKEY "48 8b c4 48 89 50 10 48 89 48 08 55 41 54 48 8d a8 68 ff ff ff 48 81 ec 88 01 00 00 48 89 58 18"
#define FOBJ_AE_ADDREF "44 88 44 24 18 48 89 54 24 10 55 57 41 55 41 56 41 57 48 8b ec 48 83 ec 70 65 48 8b 04 25 58 00"
#define FOBJ_AE_CANCOLLECT "40 53 48 83 ec 30 48 8b d9 32 c9 88 4c 24 40 48 8b 83 e0 00 00 00 0f b6 50 1a 80 ea 24 80 fa 01"

constexpr std::array<AddressEntry, static_cast<std::size_t>(Addr::Count)> kAE191{{
    Call(A::SafePointCall, 0xC3419B, 0xBD4CA0, S),
    Fn(A::WaitForThreads, 0xBD4CA0, "48 8b 0d 39 15 6c 02 48 85 c9 74 20 83 79 68 01 75 1a c7 41 68 00 00 00 00 45 33 c0 48 8b 49 60", S),
    Fn(A::CellAttachRegisterSink, 0x2D9F40, FOBJ_AE_REGISTER_SINK, S),
    Fn(A::WorkshopRegisterPlaced, 0x383500, FOBJ_AE_PLACED, S),
    Fn(A::WorkshopRegisterDestroyed, 0x3835C0, FOBJ_AE_DESTROYED, S),
    Fn(A::WorkshopRegisterMoved, 0x383620, FOBJ_AE_MOVED, S),
    Fn(A::CellQueueCombinedObjectArt, 0x4C9890, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 8b 15 b3 2d 99 03 48 8b f1 65 48 8b 04 25 58 00 00", S),
    Fn(A::CellDetachCombinedObjectArt, 0x4CA020, FOBJ_AE_DETACH, S),
    Fn(A::CellCalcCollectedObjectKey, 0x4CDFF0, FOBJ_AE_CALCKEY, S),
    Fn(A::CellClearPreCalcedData, 0x4D3AA0, "40 56 48 83 ec 20 80 3d 33 58 a0 02 00 48 8b f1 74 49 48 89 5c 24 30 48 89 7c 24 38 e8 6f 58 ff", S),
    Fn(A::CellAddReference, 0x4E87C0, FOBJ_AE_ADDREF, S),
    Fn(A::RefCanCollectObject, 0x5089F0, FOBJ_AE_CANCOLLECT, S),
    Fn(A::CellLoadAllTempData, 0x4D42A0, "40 57 48 83 ec 40 f6 41 40 10 48 8b f9 74 08 b0 01 48 83 c4 40 5f c3 48 89 5c 24 50 ba ff ff ff", S),
    Fn(A::CellReAddCombinedRefs, 0x4C9330, "40 53 56 57 48 83 ec 60 48 8b 79 48 48 8d 5f 20 48 8b cb e8 98 fc 18 01 48 8d 4f 08 b2 c5 e8 fd", S),
    Fn(A::CellIsCombinedRef, 0x4C91F0, "40 56 48 83 ec 20 80 3d cb 00 a1 02 00 48 8b f2 0f 84 a8 00 00 00 48 89 5c 24 30 48 89 7c 24 38", S),
    Fn(A::RefDisable, 0x515C90, "4c 8b dc 41 57 48 81 ec a0 00 00 00 8b 41 10 4c 8b f9 c1 e8 0b a8 01 0f 85 47 06 00 00 48 3b 0d", S),
    Fn(A::RefEnable, 0x515640, "40 55 41 57 48 83 ec 58 8b 41 10 0f b6 ea c1 e8 0b 4c 8b f9 a8 01 0f 84 1d 06 00 00 48 8b 01 b2", S),
    Fn(A::RefSetLocation, 0x513A80, "48 89 5c 24 18 57 48 83 ec 20 8b 41 10 33 ff c1 e8 0a 48 8b d9 4c 89 74 24 38 4c 8b f2 a8 01 74", S),
    Fn(A::RefSetAngle, 0x513790, "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 02 48 8b fa 0f 2e 81 c0 00 00 00 48 8b d9 75 20 f3 0f 10", S),
    Fn(A::RefSetAngleX, 0x513890, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c0 00 00 00 74 5b e8 11 c0 fe ff 48", S),
    Fn(A::RefSetAngleY, 0x513920, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c4 00 00 00 74 5b e8 81 bf fe ff 48", S),
    Fn(A::RefSetAngleZ, 0x5139B0, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c8 00 00 00 0f 84 92 00 00 00 e8 ed", S),
    Fn(A::RefMoveToNewSpace, 0x514C50, "48 8b c4 4c 89 40 18 48 89 50 10 57 41 56 48 81 ec 98 00 00 00 48 89 58 e8 48 8b f9 4c 89 60 d0", S),
    Fn(A::RefSet3D, 0x50C5A0, "44 88 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 56 57 41 54 41 55 41 56 48 8d ac 24 58 ff ff ff", S),
    Fn(A::ModelDbAddRequest, 0x482EB0, "48 8b c4 4c 89 40 18 48 89 48 08 55 57 41 56 48 8d a8 f8 fe ff ff 48 81 ec f0 01 00 00 49 8b f8", S),
    Fn(A::VisRequestByName, 0x21DCC10, "48 89 5c 24 10 55 56 41 56 48 81 ec 70 01 00 00 45 8b f0 4c 8d 0d", S),
    Fn(A::VisDemandByName, 0x21DCE10, "48 89 5c 24 08 48 89 74 24 10 57 48 81 ec 60 01 00 00 48 8b fa 4c 8d 0d", S),
    Fn(A::VisRequestById, 0x21DCB10, "48 89 5c 24 18 55 56 41 56 48 83 ec 40 8b 59 08 48 8b f2 8b 11 45 8b f0 44 8b 05 4d c1 c6 01 48", S),
    Fn(A::ResourcePrepareName, 0x16A78B0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 ec 20 4d 8b f1 44", S),
    Fn(A::ResourceIdFromPath, 0x169B300, "40 53 48 83 ec 20 33 c0 48 8b d9 48 89 01 89 41 08 48 85 d2 74 05 e8 b5 03 00 00 48 8b c3 48 83", S),
    Fn(A::ResourceRegisterStreamAt, 0x16A8A80, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b fa 48 8b f1 48 8b d1 48 8d 4c 24 20 e8 5e 28", S),
    // No out-of-line LooseFileLocation constructor, ExtraCombinedRefs constructor or 6-argument uint SetAt exists here: the first two are inlined
    // (vftable stores only in their dtors and inline builders), ExtraDataList::Load's XCRI branch inserts through the 3-argument SetAt instead.
    None(A::LooseFileLocationCtor),
    Fn(A::LooseFileLocationVtblSite, 0x33E7F6, "48 8d 05 ab 2c 13 02 48 8b d9 48 89 01 48 83 c1 10 e8", S),
    Fn(A::FixedStringCtor, 0x167BDC0, "40 53 48 83 ec 20 48 c7 01 00 00 00 00 48 8b d9 48 85 d2 74 08 45 33 c0 e8", S),
    Fn(A::FormGetByNumericId, 0x311850, "48 89 5c 24 08 57 48 83 ec 20 8b f9 48 8d 0d b5 f5 dc 02 e8 78 77 34 01 48 8b 1d 59 f5 dc 02 48", S),
    Fn(A::ExtraListGetExtra, 0x2A0030, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8d 59 20 48 8b e9 48 8b cb 0f b6", S),
    Fn(A::ExtraListAddExtra, 0x29F5F0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 48 8b cb 48 8b f2 e8 4f 9a 3b", S),
    None(A::ExtraCombinedRefsCtor),
    Fn(A::EngineOperatorNew, 0x1E0000, "40 53 48 83 ec 20 83 3d c3 f2 c7 03 02 48 8b d9 74 13 48 8d 15 b7 f2 c7 03 48 8d 0d d0 e0 c7 03", S),
    Fn(A::ArrayUIntAdd, 0x29F530, "48 89 5c 24 08 57 48 83 ec 30 48 8b d9 48 89 4c 24 28 48 8b fa 48 8d 05 64 0a 1c 02 48 83 c1 10", S),
    Fn(A::CrcGenerate, 0x1658E70, "41 8b c0 44 8b ca 4c 33 c8 41 c1 e8 08 c1 ea 08 4c 8b d1 41 0f b6 c1 4c 8d 0d d2 a3 01 01 41 8b", S),
    None(A::MapUIntSetAt),
    Fn(A::MapUIntRehash, 0x238950, "40 53 55 41 54 41 55 48 83 ec 38 44 8b 61 04 48 8b e9 4c 8b 69 20 43 8d 1c 24 45 85 e4 75 05 bb", S),
    Fn(A::MapUIntSetAt3, 0x2380C0, "48 89 5c 24 10 48 89 6c 24 18 56 57 41 54 41 56 41 57 48 83 ec 30 4d 8b f8 4c 8b f2 8b 12 48 8b", S),
    Fn(A::ExtraCombinedRefsVtblSite, 0x27687E, "48 8d 05 9b 16 1f 02 49 89 04 24 89 55 7f 4d 89 74 24 08 66 45 89 74 24 10 41 c6 44 24 12 c5", S),
    Fn(A::MapUIntSentinelSite, 0x2768C8, "48 8d 05 29 6f c5 02 49 89 44 24 30 41 89 5c 24 28 41 89 5c 24 2c", S),
    Fn(A::RefSetSentinelSite, 0x27698B, "48 8d 05 aa 87 c5 02 49 8b d4 49 89 44 24 78 49 8b cd 4d 89 74 24 6c 45 89 74 24 74", S),
    Fn(A::DataHandlerLoad, 0xC336DE, "48 8b 0d 1b 89 4a 02 40 88 74 24 20 e8 81 09 6b", S),
    None(A::CullAddP1FadeNode),
    None(A::CullAddP1),
    None(A::DrawMainAccum),
    None(A::DrawDeferredPrePass),
    None(A::PrevisQEnabled),
    None(A::PrevisQWantEnabled),
    None(A::PrevisSetWantEnabled),
    None(A::CullVisCameraSite),
    None(A::CullWorldCameraSite),
    None(A::CullRendererSite),
    None(A::CullTargetsSite),
    None(A::CullStateSite),
    None(A::CullDepthRangeSite),
    None(A::CullWaterRtti),
    None(A::CullSkyRtti),
    None(A::CullTriShapeRtti),
    None(A::CullMeshLodRtti),
    None(A::CullFeedMainSite),
    None(A::CullFeedSunSite),
    None(A::PrevisLaunchQuery),
    None(A::PrevisDoQuery),
    None(A::PrevisUpdateIdMap),
    None(A::UmbraTestAabb),
    None(A::PrevisDynamicQuery),
    None(A::PrevisTrySwapTomes),
    None(A::ArrayUIntSetSize),
    None(A::SpinLockLock),
    None(A::UmbraBufferCtor),
    None(A::PrevisIdMapLockSite),
    None(A::PrevisIdMapSite),
    None(A::CullFadeGeomUpdate),
    None(A::PrevisCallCallbacks),
    None(A::PrevisCallbackMapSite),
    None(A::PrevisTrackedSite),
    None(A::SizeGrassRtti),
    None(A::SizeGroupsCull),
    // ExtraDataList::GetMaterialSwap: sub rsp,28h; mov dl,0B9h; call GetExtraData; test rax,rax; jz; mov rax,[rax+18h]; ret (sw3 dump, 20 Nov 2026)
    Fn(A::ExtraListGetMaterialSwap, 0x291650, "48 83 ec 28 b2 b9 e8 d5 e9 00 00 48 85 c0 74 09 48 8b 40 18 48 83 c4 28 c3", S),
    None(A::ConsoleExecute),
    None(A::ConsoleMenuSite),
    None(A::MainMenuSite),
    None(A::LoadingMenuSite),
    None(A::PlayerSingletonSite),
    // Scaled collision (scaled-port a191-s3, a191-s5, a191-s6, 21 Nov 2026; Ghidra's bytes, no install): the program names the
    // constructor (bhkPhysicsSystem::ctor, OG's callers), LoadBinary, SaveBinary, CreateClone (vtable 0x1426A57D0 slots 27, 30, 26),
    // CopyMembers, ScaleSystem, ScaleShape, bhkStream's LoadBinary 0x18AE8F0 and SaveBinary 0x18AE710, savePackfile and StaticClass
    // 0x155E5E0 (called only by LoadBinary and SaveBinary). AE 1.11.240's masked functions hit each once (the bhkPhysicsSystem ones also
    // hit bhkRagdollSystem's twin), and every row differs from 1.11.240's only inside a rel32 or disp32. NiObject::Clone() 0x16BA800
    // (named, the only hit of 1.11.240's bytes) releases its process with the set's destructor 0x33E670 and the map's 0x33E5C0.
    Fn(A::ScaledSystemCtor, 0x18835A0, "48 89 5c 24 08 57 48 83 ec 20 48 8b da 48 8b f9 e8 db 75 e3 ff 48 8d 05 14 22 e2 00 48 89 07 48", S),
    Fn(A::ScaledLoadBinary, 0x1883170, "48 89 5c 24 10 57 48 83 ec 20 48 8b da 48 c7 44 24 30 00 00 00 00 48 8b f9 e8 52 b4 cd ff 4c 8b", S),
    Fn(A::ScaledSaveBinary, 0x1883220, "48 89 5c 24 08 57 48 83 ec 20 48 8b 59 10 48 8b fa e8 aa b3 cd ff 4c 8b c0 48 8b d3 48 8b cf 48", S),
    Fn(A::ScaledCreateClone, 0x18832F0, "48 89 5c 24 18 55 56 41 56 48 83 ec 20 44 8b 05 54 93 5d 02 48 8b e9 65 48 8b 04 25 58 00 00 00", S),
    Fn(A::CloningMapDtor, 0x33E5C0, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::CloningSetDtor, 0x33E670, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::ScaledCopyMembers, 0x1883420, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 49 8b d8 48 8b f2 48 8b f9 e8 c3 72 e3 ff f3 0f 10", S),
    Fn(A::ScaledScaleSystem, 0x1886060, "4c 89 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 e1", S),
    Fn(A::ScaledScaleShape, 0x188D540, "48 89 74 24 18 48 89 7c 24 20 55 41 54 41 56 48 8d ac 24 f0 fe ff ff 48 81 ec 10 02 00 00 48 8b", S),
    Fn(A::ScaledStreamLoad, 0x18AE8F0, "4c 8b dc 49 89 53 10 53 55 56 57 41 54 41 55 41 56 48 83 ec 70 44 8b 0d 4c dd 5a 02 49 8d 53 08", S),
    Fn(A::ScaledStreamSave, 0x18AE710, "48 89 5c 24 08 48 89 74 24 18 55 57 41 56 48 8d 6c 24 b9 48 81 ec a0 00 00 00 45 33 f6 49 8b f0", S),
    Fn(A::ScaledSavePackfile, 0x1293D20, "48 8b c4 48 89 70 18 4c 89 60 20 55 41 56 41 57 48 8d a8 28 fd ff ff 48 81 ec c0 03 00 00 4d 8b", S),
    Fn(A::ScaledStaticClass, 0x155E5E0, "48 8d 05 29 3e de 01 c3", S),
    Fn(A::ScaledReaderSite, 0x18AE941, "48 8b be 98 03 00 00 48 8b cf 48 8b 07 ff 50 28 48 01 47 08", S),
    Fn(A::ScaledWriterSite, 0x18AE7E6, "48 8b 9f a0 03 00 00 48 8d 55 7f 8b 45 f7 41 b8 04 00 00 00 89 45 7f 48 8b cb 48 8b 03 ff 50 30", S),
    Fn(A::ScaledLayoutSite, 0x18AE754, "8b 05 86 43 4c 02 48 8d 4d e7 66 44 89 75 1f 0f 57 c0 44 89 75 37 c7 45 3b 00 00 00 80 f3 0f 7f", S),
    Fn(A::ScaledScaleReadSite, 0x188343D, "f3 0f 10 43 68 0f 2e 05 57 c8 09 01 f3 0f 11 44 24 50", S),
    Fn(A::CloningMapSite, 0x16BA817, "48 8d 05 62 7a 81 01 f3 0f 10 0d 0e 6c 88 01 48 8d 54 24 20 48 8b f9 33 c9 49 89 4b 84 89 4c 24", S),
    Fn(A::CloningSetSite, 0x16BA83C, "48 8d 05 39 7a 81 01 49 89 4b a0 49 89 4b b4 89 4c 24 64 49 89 43 c0", S),
    Fn(A::CloningCopyTypeSite, 0x16BA853, "8b 05 f7 d7 d7 01 41 89 43 d8 0f b6 05 1c 6c 88 01 41 88 43 dc", S),
    Fn(A::CloningAppendSite, 0x16BA85D, "0f b6 05 1c 6c 88 01 41 88 43 dc", S),
    Fn(A::CellAttachCombinedObjectArt, 0x4C9940, "40 55 56 41 55 41 57 48 8d 6c 24 f8 48 81 ec 08 01 00 00 80 3d 6e f9 a0 02 00 4c 8b e9 8b 15 f5", S),
    Fn(A::CombinedGeometryRequestPreload, 0x484120, "40 55 53 56 57 41 54 41 56 41 57 48 8d 6c 24 e9 48 81 ec a0 00 00 00 48 8b 3d ea bc c6 02 45 33", S),
    Fn(A::CdxPreloadGrid, 0x4854B0, "48 8b c4 44 89 48 20 44 89 40 18 89 50 10 48 89 48 08 55 53 48 8d a8 28 ff ff ff 48 81 ec c8 01", S),
    Fn(A::GridsToLoadSite, 0x4854EA, "8b 15 90 d1 a4 02 48 8d 44 24 38 33 db 48 89 44 24 40 0f 57 c0 48 89 5c", S),
}};

constexpr std::array<AddressEntry, static_cast<std::size_t>(Addr::Count)> kAE221{{
    Call(A::SafePointCall, 0xC3432B, 0xBD4E30, S),
    Fn(A::WaitForThreads, 0xBD4E30, "48 8b 0d 29 14 6c 02 48 85 c9 74 20 83 79 68 01 75 1a c7 41 68 00 00 00 00 45 33 c0 48 8b 49 60", S),
    Fn(A::CellAttachRegisterSink, 0x2D9F40, FOBJ_AE_REGISTER_SINK, S),
    Fn(A::WorkshopRegisterPlaced, 0x383510, FOBJ_AE_PLACED, S),
    Fn(A::WorkshopRegisterDestroyed, 0x3835D0, FOBJ_AE_DESTROYED, S),
    Fn(A::WorkshopRegisterMoved, 0x383630, FOBJ_AE_MOVED, S),
    Fn(A::CellQueueCombinedObjectArt, 0x4C98A0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 8b 15 23 2e 99 03 48 8b f1 65 48 8b 04 25 58 00 00", S),
    Fn(A::CellDetachCombinedObjectArt, 0x4CA030, "40 56 48 83 ec 70 48 83 b9 d0 00 00 00 00 48 8b f1 0f 84 60 03 00 00 48 89 5c 24 68 48 89 6c 24", S),
    Fn(A::CellCalcCollectedObjectKey, 0x4CE000, FOBJ_AE_CALCKEY, S),
    Fn(A::CellClearPreCalcedData, 0x4D3AB0, "40 56 48 83 ec 20 80 3d 23 58 a0 02 00 48 8b f1 74 49 48 89 5c 24 30 48 89 7c 24 38 e8 6f 58 ff", S),
    Fn(A::CellAddReference, 0x4E87D0, FOBJ_AE_ADDREF, S),
    Fn(A::RefCanCollectObject, 0x508A00, FOBJ_AE_CANCOLLECT, S),
    Fn(A::CellLoadAllTempData, 0x4D42B0, "40 57 48 83 ec 40 f6 41 40 10 48 8b f9 74 08 b0 01 48 83 c4 40 5f c3 48 89 5c 24 50 ba ff ff ff", S),
    Fn(A::CellReAddCombinedRefs, 0x4C9340, "40 53 56 57 48 83 ec 60 48 8b 79 48 48 8d 5f 20 48 8b cb e8 88 fd 18 01 48 8d 4f 08 b2 c5 e8 ed", S),
    Fn(A::CellIsCombinedRef, 0x4C9200, "40 56 48 83 ec 20 80 3d bb 00 a1 02 00 48 8b f2 0f 84 a8 00 00 00 48 89 5c 24 30 48 89 7c 24 38", S),
    Fn(A::RefDisable, 0x515CA0, "4c 8b dc 41 57 48 81 ec a0 00 00 00 8b 41 10 4c 8b f9 c1 e8 0b a8 01 0f 85 47 06 00 00 48 3b 0d", S),
    Fn(A::RefEnable, 0x515650, "40 55 41 57 48 83 ec 58 8b 41 10 0f b6 ea c1 e8 0b 4c 8b f9 a8 01 0f 84 1d 06 00 00 48 8b 01 b2", S),
    Fn(A::RefSetLocation, 0x513A90, "48 89 5c 24 18 57 48 83 ec 20 8b 41 10 33 ff c1 e8 0a 48 8b d9 4c 89 74 24 38 4c 8b f2 a8 01 74", S),
    Fn(A::RefSetAngle, 0x5137A0, "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 02 48 8b fa 0f 2e 81 c0 00 00 00 48 8b d9 75 20 f3 0f 10", S),
    Fn(A::RefSetAngleX, 0x5138A0, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c0 00 00 00 74 5b e8 11 c0 fe ff 48", S),
    Fn(A::RefSetAngleY, 0x513930, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c4 00 00 00 74 5b e8 81 bf fe ff 48", S),
    Fn(A::RefSetAngleZ, 0x5139C0, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c8 00 00 00 0f 84 92 00 00 00 e8 ed", S),
    Fn(A::RefMoveToNewSpace, 0x514C60, "48 8b c4 4c 89 40 18 48 89 50 10 57 41 56 48 81 ec 98 00 00 00 48 89 58 e8 48 8b f9 4c 89 60 d0", S),
    Fn(A::RefSet3D, 0x50C5B0, "44 88 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 56 57 41 54 41 55 41 56 48 8d ac 24 58 ff ff ff", S),
    Fn(A::ModelDbAddRequest, 0x482EC0, "48 8b c4 4c 89 40 18 48 89 48 08 55 57 41 56 48 8d a8 f8 fe ff ff 48 81 ec f0 01 00 00 49 8b f8", S),
    Fn(A::VisRequestByName, 0x21DCCF0, "48 89 5c 24 10 55 56 41 56 48 81 ec 70 01 00 00 45 8b f0 4c 8d 0d", S),
    Fn(A::VisDemandByName, 0x21DCEF0, "48 89 5c 24 08 48 89 74 24 10 57 48 81 ec 60 01 00 00 48 8b fa 4c 8d 0d", S),
    Fn(A::VisRequestById, 0x21DCBF0, "48 89 5c 24 18 55 56 41 56 48 83 ec 40 8b 59 08 48 8b f2 8b 11 45 8b f0 44 8b 05 ed c0 c6 01 48", S),
    Fn(A::ResourcePrepareName, 0x16A79D0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 ec 20 4d 8b f1 44", S),
    Fn(A::ResourceIdFromPath, 0x169B420, "40 53 48 83 ec 20 33 c0 48 8b d9 48 89 01 89 41 08 48 85 d2 74 05 e8 b5 03 00 00 48 8b c3 48 83", S),
    Fn(A::ResourceRegisterStreamAt, 0x16A8BA0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b fa 48 8b f1 48 8b d1 48 8d 4c 24 20 e8 5e 28", S),
    // No out-of-line LooseFileLocation constructor, ExtraCombinedRefs constructor or 6-argument uint SetAt exists here: the first two are inlined
    // (vftable stores only in their dtors and inline builders), ExtraDataList::Load's XCRI branch inserts through the 3-argument SetAt instead.
    None(A::LooseFileLocationCtor),
    Fn(A::LooseFileLocationVtblSite, 0x33E806, "48 8d 05 9b 2c 13 02 48 8b d9 48 89 01 48 83 c1 10 e8", S),
    Fn(A::FixedStringCtor, 0x167BEC0, "40 53 48 83 ec 20 48 c7 01 00 00 00 00 48 8b d9 48 85 d2 74 08 45 33 c0 e8", S),
    Fn(A::FormGetByNumericId, 0x311860, "48 89 5c 24 08 57 48 83 ec 20 8b f9 48 8d 0d 25 f6 dc 02 e8 68 78 34 01 48 8b 1d c9 f5 dc 02 48", S),
    Fn(A::ExtraListGetExtra, 0x2A0030, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8d 59 20 48 8b e9 48 8b cb 0f b6", S),
    Fn(A::ExtraListAddExtra, 0x29F5F0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 48 8b cb 48 8b f2 e8 4f 9b 3b", S),
    None(A::ExtraCombinedRefsCtor),
    Fn(A::EngineOperatorNew, 0x1E0000, "40 53 48 83 ec 20 83 3d 43 f3 c7 03 02 48 8b d9 74 13 48 8d 15 37 f3 c7 03 48 8d 0d 50 e1 c7 03", S),
    Fn(A::ArrayUIntAdd, 0x29F530, "48 89 5c 24 08 57 48 83 ec 30 48 8b d9 48 89 4c 24 28 48 8b fa 48 8d 05 64 0a 1c 02 48 83 c1 10", S),
    Fn(A::CrcGenerate, 0x1658F70, "41 8b c0 44 8b ca 4c 33 c8 41 c1 e8 08 c1 ea 08 4c 8b d1 41 0f b6 c1 4c 8d 0d e2 a2 01 01 41 8b", S),
    None(A::MapUIntSetAt),
    Fn(A::MapUIntRehash, 0x238950, "40 53 55 41 54 41 55 48 83 ec 38 44 8b 61 04 48 8b e9 4c 8b 69 20 43 8d 1c 24 45 85 e4 75 05 bb", S),
    Fn(A::MapUIntSetAt3, 0x2380C0, "48 89 5c 24 10 48 89 6c 24 18 56 57 41 54 41 56 41 57 48 83 ec 30 4d 8b f8 4c 8b f2 8b 12 48 8b", S),
    Fn(A::ExtraCombinedRefsVtblSite, 0x27687E, "48 8d 05 9b 16 1f 02 49 89 04 24 89 55 7f 4d 89 74 24 08 66 45 89 74 24 10 41 c6 44 24 12 c5", S),
    Fn(A::MapUIntSentinelSite, 0x2768C8, "48 8d 05 29 6f c5 02 49 89 44 24 30 41 89 5c 24 28 41 89 5c 24 2c", S),
    Fn(A::RefSetSentinelSite, 0x27698B, "48 8d 05 aa 87 c5 02 49 8b d4 49 89 44 24 78 49 8b cd 4d 89 74 24 6c 45 89 74 24 74", S),
    Fn(A::DataHandlerLoad, 0xC3386E, "48 8b 0d 0b 88 4a 02 40 88 74 24 20 e8 f1 07 6b", S),
    None(A::CullAddP1FadeNode),
    None(A::CullAddP1),
    None(A::DrawMainAccum),
    None(A::DrawDeferredPrePass),
    None(A::PrevisQEnabled),
    None(A::PrevisQWantEnabled),
    None(A::PrevisSetWantEnabled),
    None(A::CullVisCameraSite),
    None(A::CullWorldCameraSite),
    None(A::CullRendererSite),
    None(A::CullTargetsSite),
    None(A::CullStateSite),
    None(A::CullDepthRangeSite),
    None(A::CullWaterRtti),
    None(A::CullSkyRtti),
    None(A::CullTriShapeRtti),
    None(A::CullMeshLodRtti),
    None(A::CullFeedMainSite),
    None(A::CullFeedSunSite),
    None(A::PrevisLaunchQuery),
    None(A::PrevisDoQuery),
    None(A::PrevisUpdateIdMap),
    None(A::UmbraTestAabb),
    None(A::PrevisDynamicQuery),
    None(A::PrevisTrySwapTomes),
    None(A::ArrayUIntSetSize),
    None(A::SpinLockLock),
    None(A::UmbraBufferCtor),
    None(A::PrevisIdMapLockSite),
    None(A::PrevisIdMapSite),
    None(A::CullFadeGeomUpdate),
    None(A::PrevisCallCallbacks),
    None(A::PrevisCallbackMapSite),
    None(A::PrevisTrackedSite),
    None(A::SizeGrassRtti),
    None(A::SizeGroupsCull),
    // ExtraDataList::GetMaterialSwap: sub rsp,28h; mov dl,0B9h; call GetExtraData; test rax,rax; jz; mov rax,[rax+18h]; ret (sw3 dump, 20 Nov 2026)
    Fn(A::ExtraListGetMaterialSwap, 0x291650, "48 83 ec 28 b2 b9 e8 d5 e9 00 00 48 85 c0 74 09 48 8b 40 18 48 83 c4 28 c3", S),
    None(A::ConsoleExecute),
    None(A::ConsoleMenuSite),
    None(A::MainMenuSite),
    None(A::LoadingMenuSite),
    None(A::PlayerSingletonSite),
    // Scaled collision (scaled-port a221-s3, a221-s5, a221-s6, 21 Nov 2026; Ghidra's bytes, no install): the program names the
    // constructor (bhkPhysicsSystem::ctor, OG's callers), LoadBinary, SaveBinary, CreateClone (its Func27, Func30, Func26), CopyMembers,
    // ScaleSystem, ScaleShape, bhkStream's LoadBinary 0x18AEA10 and SaveBinary 0x18AE830, savePackfile and StaticClass 0x155E6E0 (called
    // only by LoadBinary and SaveBinary). AE 1.11.240's masked functions hit each once (the bhkPhysicsSystem ones also hit bhkRagdollSystem's
    // twin), and every row differs from 1.11.240's only inside a rel32 or disp32. NiObject::Clone() 0x16BA920 (named, the only hit of
    // 1.11.240's bytes) releases its process with the set's destructor 0x33E680 and the map's 0x33E5D0.
    Fn(A::ScaledSystemCtor, 0x18836C0, "48 89 5c 24 08 57 48 83 ec 20 48 8b da 48 8b f9 e8 db 75 e3 ff 48 8d 05 04 21 e2 00 48 89 07 48", S),
    Fn(A::ScaledLoadBinary, 0x1883290, "48 89 5c 24 10 57 48 83 ec 20 48 8b da 48 c7 44 24 30 00 00 00 00 48 8b f9 e8 32 b4 cd ff 4c 8b", S),
    Fn(A::ScaledSaveBinary, 0x1883340, "48 89 5c 24 08 57 48 83 ec 20 48 8b 59 10 48 8b fa e8 8a b3 cd ff 4c 8b c0 48 8b d3 48 8b cf 48", S),
    Fn(A::ScaledCreateClone, 0x1883410, "48 89 5c 24 18 55 56 41 56 48 83 ec 20 44 8b 05 b4 92 5d 02 48 8b e9 65 48 8b 04 25 58 00 00 00", S),
    Fn(A::CloningMapDtor, 0x33E5D0, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::CloningSetDtor, 0x33E680, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::ScaledCopyMembers, 0x1883540, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 49 8b d8 48 8b f2 48 8b f9 e8 c3 72 e3 ff f3 0f 10", S),
    Fn(A::ScaledScaleSystem, 0x1886180, "4c 89 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 e1", S),
    Fn(A::ScaledScaleShape, 0x188D660, "48 89 74 24 18 48 89 7c 24 20 55 41 54 41 56 48 8d ac 24 f0 fe ff ff 48 81 ec 10 02 00 00 48 8b", S),
    Fn(A::ScaledStreamLoad, 0x18AEA10, "4c 8b dc 49 89 53 10 53 55 56 57 41 54 41 55 41 56 48 83 ec 70 44 8b 0d ac dc 5a 02 49 8d 53 08", S),
    Fn(A::ScaledStreamSave, 0x18AE830, "48 89 5c 24 08 48 89 74 24 18 55 57 41 56 48 8d 6c 24 b9 48 81 ec a0 00 00 00 45 33 f6 49 8b f0", S),
    Fn(A::ScaledSavePackfile, 0x1293DF0, "48 8b c4 48 89 70 18 4c 89 60 20 55 41 56 41 57 48 8d a8 28 fd ff ff 48 81 ec c0 03 00 00 4d 8b", S),
    Fn(A::ScaledStaticClass, 0x155E6E0, "48 8d 05 a9 3d de 01 c3", S),
    Fn(A::ScaledReaderSite, 0x18AEA61, "48 8b be 98 03 00 00 48 8b cf 48 8b 07 ff 50 28 48 01 47 08", S),
    Fn(A::ScaledWriterSite, 0x18AE906, "48 8b 9f a0 03 00 00 48 8d 55 7f 8b 45 f7 41 b8 04 00 00 00 89 45 7f 48 8b cb 48 8b 03 ff 50 30", S),
    Fn(A::ScaledLayoutSite, 0x18AE874, "8b 05 e6 42 4c 02 48 8d 4d e7 66 44 89 75 1f 0f 57 c0 44 89 75 37 c7 45 3b 00 00 00 80 f3 0f 7f", S),
    Fn(A::ScaledScaleReadSite, 0x188355D, "f3 0f 10 43 68 0f 2e 05 2f c7 09 01 f3 0f 11 44 24 50", S),
    Fn(A::CloningMapSite, 0x16BA937, "48 8d 05 42 79 81 01 f3 0f 10 0d 3e 6b 88 01 48 8d 54 24 20 48 8b f9 33 c9 49 89 4b 84 89 4c 24", S),
    Fn(A::CloningSetSite, 0x16BA95C, "48 8d 05 19 79 81 01 49 89 4b a0 49 89 4b b4 89 4c 24 64 49 89 43 c0", S),
    Fn(A::CloningCopyTypeSite, 0x16BA973, "8b 05 57 d7 d7 01 41 89 43 d8 0f b6 05 4c 6b 88 01 41 88 43 dc", S),
    Fn(A::CloningAppendSite, 0x16BA97D, "0f b6 05 4c 6b 88 01 41 88 43 dc", S),
    Fn(A::CellAttachCombinedObjectArt, 0x4C9950, "40 55 56 41 55 41 57 48 8d 6c 24 f8 48 81 ec 08 01 00 00 80 3d 5e f9 a0 02 00 4c 8b e9 8b 15 65", S),
    Fn(A::CombinedGeometryRequestPreload, 0x484130, "40 55 53 56 57 41 54 41 56 41 57 48 8d 6c 24 e9 48 81 ec a0 00 00 00 48 8b 3d 5a bd c6 02 45 33", S),
    Fn(A::CdxPreloadGrid, 0x4854C0, "48 8b c4 44 89 48 20 44 89 40 18 89 50 10 48 89 48 08 55 53 48 8d a8 28 ff ff ff 48 81 ec c8 01", S),
    Fn(A::GridsToLoadSite, 0x4854FA, "8b 15 80 d1 a4 02 48 8d 44 24 38 33 db 48 89 44 24 40 0f 57 c0 48 89 5c", S),
}};

constexpr std::array<AddressEntry, static_cast<std::size_t>(Addr::Count)> kAE240{{
    Call(A::SafePointCall, 0xC346BB, 0xBD51C0, S),
    Fn(A::WaitForThreads, 0xBD51C0, "48 8b 0d 29 c1 6c 02 48 85 c9 74 20 83 79 68 01 75 1a c7 41 68 00 00 00 00 45 33 c0 48 8b 49 60", S),
    Fn(A::CellAttachRegisterSink, 0x2DA260, FOBJ_AE_REGISTER_SINK, S),
    Fn(A::WorkshopRegisterPlaced, 0x383830, FOBJ_AE_PLACED, S),
    Fn(A::WorkshopRegisterDestroyed, 0x3838F0, FOBJ_AE_DESTROYED, S),
    Fn(A::WorkshopRegisterMoved, 0x383950, FOBJ_AE_MOVED, S),
    Fn(A::CellQueueCombinedObjectArt, 0x4C9BC0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 8b 15 43 94 9a 03 48 8b f1 65 48 8b 04 25 58 00 00", S),
    Fn(A::CellDetachCombinedObjectArt, 0x4CA350, FOBJ_AE_DETACH, S),
    Fn(A::CellCalcCollectedObjectKey, 0x4CE320, FOBJ_AE_CALCKEY, S),
    Fn(A::CellClearPreCalcedData, 0x4D3DD0, "40 56 48 83 ec 20 80 3d 03 05 a1 02 00 48 8b f1 74 49 48 89 5c 24 30 48 89 7c 24 38 e8 6f 58 ff", S),
    Fn(A::CellAddReference, 0x4E8AF0, "44 88 44 24 18 48 89 54 24 10 55 57 41 55 41 56 41 57 48 8b ec 48 83 ec 70 65 48 8b 04 25 58 00", S),
    Fn(A::RefCanCollectObject, 0x508D20, FOBJ_AE_CANCOLLECT, S),
    Fn(A::CellLoadAllTempData, 0x4D45D0, "40 57 48 83 ec 40 f6 41 40 10 48 8b f9 74 08 b0 01 48 83 c4 40 5f c3 48 89 5c 24 50 ba ff ff ff", S),
    Fn(A::CellReAddCombinedRefs, 0x4C9660, "40 53 56 57 48 83 ec 60 48 8b 79 48 48 8d 5f 20 48 8b cb e8 88 fd 18 01 48 8d 4f 08 b2 c5 e8 ed", S),
    Fn(A::CellIsCombinedRef, 0x4C9520, "40 56 48 83 ec 20 80 3d 9b ad a1 02 00 48 8b f2 0f 84 a8 00 00 00 48 89 5c 24 30 48 89 7c 24 38", S),
    Fn(A::RefDisable, 0x515FC0, "4c 8b dc 41 57 48 81 ec a0 00 00 00 8b 41 10 4c 8b f9 c1 e8 0b a8 01 0f 85 47 06 00 00 48 3b 0d", S),
    Fn(A::RefEnable, 0x515970, "40 55 41 57 48 83 ec 58 8b 41 10 0f b6 ea c1 e8 0b 4c 8b f9 a8 01 0f 84 1d 06 00 00 48 8b 01 b2", S),
    Fn(A::RefSetLocation, 0x513DB0, "48 89 5c 24 18 57 48 83 ec 20 8b 41 10 33 ff c1 e8 0a 48 8b d9 4c 89 74 24 38 4c 8b f2 a8 01 74", S),
    Fn(A::RefSetAngle, 0x513AC0, "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 02 48 8b fa 0f 2e 81 c0 00 00 00 48 8b d9 75 20 f3 0f 10", S),
    Fn(A::RefSetAngleX, 0x513BC0, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c0 00 00 00 74 5b e8 11 c0 fe ff 48", S),
    Fn(A::RefSetAngleY, 0x513C50, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c4 00 00 00 74 5b e8 81 bf fe ff 48", S),
    Fn(A::RefSetAngleZ, 0x513CE0, "40 53 48 83 ec 30 0f 29 74 24 20 48 8b d9 0f 28 f1 0f 2e b1 c8 00 00 00 0f 84 92 00 00 00 e8 ed", S),
    Fn(A::RefMoveToNewSpace, 0x514F80, "48 8b c4 4c 89 40 18 48 89 50 10 57 41 56 48 81 ec 98 00 00 00 48 89 58 e8 48 8b f9 4c 89 60 d0", S),
    Fn(A::RefSet3D, 0x50C8D0, "44 88 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 56 57 41 54 41 55 41 56 48 8d ac 24 58 ff ff ff", S),
    Fn(A::ModelDbAddRequest, 0x4831E0, "48 8b c4 4c 89 40 18 48 89 48 08 55 57 41 56 48 8d a8 f8 fe ff ff 48 81 ec f0 01 00 00 49 8b f8", S),
    Fn(A::VisRequestByName, 0x21E4720, "48 89 5c 24 10 55 56 41 56 48 81 ec 70 01 00 00 45 8b f0 4c 8d 0d", S),
    Fn(A::VisDemandByName, 0x21E4920, "48 89 5c 24 08 48 89 74 24 10 57 48 81 ec 60 01 00 00 48 8b fa 4c 8d 0d", S),
    Fn(A::VisRequestById, 0x21E4620, "48 89 5c 24 18 55 56 41 56 48 83 ec 40 8b 59 08 48 8b f2 8b 11 45 8b f0 44 8b 05 fd af c7 01 48", S),
    Fn(A::ResourcePrepareName, 0x16A7DD0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 ec 20 4d 8b f1 44", S),
    Fn(A::ResourceIdFromPath, 0x169B740, "40 53 48 83 ec 20 33 c0 48 8b d9 48 89 01 89 41 08 48 85 d2 74 05 e8 b5 03 00 00 48 8b c3 48 83", S),
    Fn(A::ResourceRegisterStreamAt, 0x16A8FA0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b fa 48 8b f1 48 8b d1 48 8d 4c 24 20 e8 7e 27", S),
    // No out-of-line LooseFileLocation constructor, ExtraCombinedRefs constructor or 6-argument uint SetAt exists here: the first two are inlined
    // (vftable stores only in their dtors and inline builders), ExtraDataList::Load's XCRI branch inserts through the 3-argument SetAt instead.
    None(A::LooseFileLocationCtor),
    Fn(A::LooseFileLocationVtblSite, 0x33EB26, "48 8d 05 db a9 13 02 48 8b d9 48 89 01 48 83 c1 10 e8", S),
    Fn(A::FixedStringCtor, 0x167C1E0, "40 53 48 83 ec 20 48 c7 01 00 00 00 00 48 8b d9 48 85 d2 74 08 45 33 c0 e8", S),
    Fn(A::FormGetByNumericId, 0x311B80, "48 89 5c 24 08 57 48 83 ec 20 8b f9 48 8d 0d 85 a3 dd 02 e8 68 78 34 01 48 8b 1d 29 a3 dd 02 48", S),
    Fn(A::ExtraListGetExtra, 0x2A0350, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 48 83 ec 20 48 8d 59 20 48 8b e9 48 8b cb 0f b6", S),
    Fn(A::ExtraListAddExtra, 0x29F910, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 48 8b cb 48 8b f2 e8 4f 9b 3b", S),
    None(A::ExtraCombinedRefsCtor),
    Fn(A::EngineOperatorNew, 0x1E0320, "40 53 48 83 ec 20 83 3d 63 59 c9 03 02 48 8b d9 74 13 48 8d 15 57 59 c9 03 48 8d 0d 70 47 c9 03", S),
    Fn(A::ArrayUIntAdd, 0x29F850, "48 89 5c 24 08 57 48 83 ec 30 48 8b d9 48 89 4c 24 28 48 8b fa 48 8d 05 a4 87 1c 02 48 83 c1 10", S),
    Fn(A::CrcGenerate, 0x1659290, "41 8b c0 44 8b ca 4c 33 c8 41 c1 e8 08 c1 ea 08 4c 8b d1 41 0f b6 c1 4c 8d 0d e2 20 02 01 41 8b", S),
    None(A::MapUIntSetAt),
    Fn(A::MapUIntRehash, 0x238C70, "40 53 55 41 54 41 55 48 83 ec 38 44 8b 61 04 48 8b e9 4c 8b 69 20 43 8d 1c 24 45 85 e4 75 05 bb", S),
    Fn(A::MapUIntSetAt3, 0x2383E0, "48 89 5c 24 10 48 89 6c 24 18 56 57 41 54 41 56 41 57 48 83 ec 30 4d 8b f8 4c 8b f2 8b 12 48 8b", S),
    Fn(A::ExtraCombinedRefsVtblSite, 0x276B9E, "48 8d 05 db 93 1f 02 49 89 04 24 89 55 7f 4d 89 74 24 08 66 45 89 74 24 10 41 c6 44 24 12 c5", S),
    Fn(A::MapUIntSentinelSite, 0x276BE8, "48 8d 05 09 1c c6 02 49 89 44 24 30 41 89 5c 24 28 41 89 5c 24 2c", S),
    Fn(A::RefSetSentinelSite, 0x276CAB, "48 8d 05 8a 34 c6 02 49 8b d4 49 89 44 24 78 49 8b cd 4d 89 74 24 6c 45 89 74 24 74", S),
    Fn(A::DataHandlerLoad, 0xC33BFE, "48 8b 0d fb 34 4b 02 40 88 74 24 20 e8 81 07 6b", S),
    None(A::CullAddP1FadeNode),
    None(A::CullAddP1),
    None(A::DrawMainAccum),
    None(A::DrawDeferredPrePass),
    None(A::PrevisQEnabled),
    None(A::PrevisQWantEnabled),
    None(A::PrevisSetWantEnabled),
    None(A::CullVisCameraSite),
    None(A::CullWorldCameraSite),
    None(A::CullRendererSite),
    None(A::CullTargetsSite),
    None(A::CullStateSite),
    None(A::CullDepthRangeSite),
    None(A::CullWaterRtti),
    None(A::CullSkyRtti),
    None(A::CullTriShapeRtti),
    None(A::CullMeshLodRtti),
    None(A::CullFeedMainSite),
    None(A::CullFeedSunSite),
    None(A::PrevisLaunchQuery),
    None(A::PrevisDoQuery),
    None(A::PrevisUpdateIdMap),
    None(A::UmbraTestAabb),
    None(A::PrevisDynamicQuery),
    None(A::PrevisTrySwapTomes),
    None(A::ArrayUIntSetSize),
    None(A::SpinLockLock),
    None(A::UmbraBufferCtor),
    None(A::PrevisIdMapLockSite),
    None(A::PrevisIdMapSite),
    None(A::CullFadeGeomUpdate),
    None(A::PrevisCallCallbacks),
    None(A::PrevisCallbackMapSite),
    None(A::PrevisTrackedSite),
    None(A::SizeGrassRtti),
    None(A::SizeGroupsCull),
    // ExtraDataList::GetMaterialSwap: sub rsp,28h; mov dl,0B9h; call GetExtraData; test rax,rax; jz; mov rax,[rax+18h]; ret (sw3 dump, 20 Nov 2026)
    Fn(A::ExtraListGetMaterialSwap, 0x291970, "48 83 ec 28 b2 b9 e8 d5 e9 00 00 48 85 c0 74 09 48 8b 40 18 48 83 c4 28 c3", S),
    // [Lab driver] (a240-lab1..lab4 dumps, 26 Nov 2026): Console::ExecuteCommand(const char*) is named; its console check at +0x59 is
    // OG's shape with other registers (mov rdi,[g_UI]; mov rsi,[g_ConsoleLog]; call QConsole; mov rdx,rax; mov rcx,rdi; call
    // UI::GetMenuOpen), and Main::OnIdle's MainMenu and LoadingMenu checks swap the two movs: every rel32/disp32 sits where FindMenus
    // reads it. The three sites reach g_UI 0x1430E8930, QConsole/QMainMenu/QLoadingMenu and GetMenuOpen 0x141A80320 (the program's
    // names); GetCalcedZoneLevel has OG's bytes and loads g_PlayerCharacter 0x1432DD370.
    Fn(A::ConsoleExecute, 0x1036250, "40 55 53 56 57 41 56 41 57 48 8d ac 24 78 f8 ff ff 48 81 ec 88 08 00 00 8b 15 aa cd e3 02 4c 8b", S),
    Fn(A::ConsoleMenuSite, 0x10362A9, "48 8b 3d 80 26 0b 02 48 8b 35 01 21 0c 02 e8 d4 ff a4 00 48 8b d0 48 8b cf e8 59 a0 a4 00", S),
    Fn(A::MainMenuSite, 0xC33F32, "48 8b 1d f7 49 4b 02 e8 62 3a e5 00 48 8b d0 48 8b cb e8 d7 c3 e4 00 84 c0 75 69", S),
    Fn(A::LoadingMenuSite, 0xC33F4D, "48 8b 1d dc 49 4b 02 e8 c7 35 e5 00 48 8b d0 48 8b cb e8 bc c3 e4 00 84 c0", S),
    Fn(A::PlayerSingletonSite, 0x494EC0, "40 53 48 83 ec 20 48 8b d9 48 8b 0d a0 84 e4 02 e8 0b e5 7c 00 44 0f b7 c0 0f b6 43 31 66 44 3b", S),
    // Scaled collision (scaled-port a240-s1..s3, 21 Nov 2026): the program names the constructor, CopyMembers, ScaleSystem, ScaleShape
    // and savePackfile; LoadBinary, SaveBinary and CreateClone are bhkPhysicsSystem's vtable slots 27, 30 and 26 (its Func27/30/26, the
    // slots OG's names hold; Func26 is CopyMembers' only caller and allocates the 0x28-byte clone as OG's does); bhkStream's LoadBinary
    // 0x18AEED0 and SaveBinary 0x18AECF0 and staticClass 0x155EA00 are their callees (SaveBinary: savePackfile with the CurrentLayout
    // switch, 1 Win32, 2 PS4, else Amd64). NiObject::Clone() 0x16BAD20 builds NiCloningProcess as OG's does (the same stores) and
    // releases it with the set's destructor 0x33E9A0 and the map's 0x33E8F0. Checked against Steam's Fallout4.exe 1.11.240.
    Fn(A::ScaledSystemCtor, 0x1883B80, "48 89 5c 24 08 57 48 83 ec 20 48 8b da 48 8b f9 e8 1b 75 e3 ff 48 8d 05 54 9d e2 00 48 89 07 48", S),
    Fn(A::ScaledLoadBinary, 0x1883750, "48 89 5c 24 10 57 48 83 ec 20 48 8b da 48 c7 44 24 30 00 00 00 00 48 8b f9 e8 92 b2 cd ff 4c 8b", S),
    Fn(A::ScaledSaveBinary, 0x1883800, "48 89 5c 24 08 57 48 83 ec 20 48 8b 59 10 48 8b fa e8 ea b1 cd ff 4c 8b c0 48 8b d3 48 8b cf 48", S),
    Fn(A::ScaledCreateClone, 0x18838D0, "48 89 5c 24 18 55 56 41 56 48 83 ec 20 44 8b 05 34 f7 5e 02 48 8b e9 65 48 8b 04 25 58 00 00 00", S),
    Fn(A::CloningMapDtor, 0x33E8F0, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::CloningSetDtor, 0x33E9A0, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 ed 48 8b f1 48 85 db 74 6e 48 89 7c", S),
    Fn(A::ScaledCopyMembers, 0x1883A00, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 49 8b d8 48 8b f2 48 8b f9 e8 03 72 e3 ff f3 0f 10", S),
    Fn(A::ScaledScaleSystem, 0x1886640, "4c 89 44 24 18 48 89 54 24 10 48 89 4c 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 e1", S),
    Fn(A::ScaledScaleShape, 0x188DB20, "48 89 74 24 18 48 89 7c 24 20 55 41 54 41 56 48 8d ac 24 f0 fe ff ff 48 81 ec 10 02 00 00 48 8b", S),
    Fn(A::ScaledStreamLoad, 0x18AEED0, "4c 8b dc 49 89 53 10 53 55 56 57 41 54 41 55 41 56 48 83 ec 70 44 8b 0d 2c 41 5c 02 49 8d 53 08", S),
    Fn(A::ScaledStreamSave, 0x18AECF0, "48 89 5c 24 08 48 89 74 24 18 55 57 41 56 48 8d 6c 24 b9 48 81 ec a0 00 00 00 45 33 f6 49 8b f0", S),
    Fn(A::ScaledSavePackfile, 0x1294110, "48 8b c4 48 89 70 18 4c 89 60 20 55 41 56 41 57 48 8d a8 28 fd ff ff 48 81 ec c0 03 00 00 4d 8b", S),
    Fn(A::ScaledStaticClass, 0x155EA00, "48 8d 05 09 eb de 01 c3", S),
    Fn(A::ScaledReaderSite, 0x18AEF21, "48 8b be 98 03 00 00 48 8b cf 48 8b 07 ff 50 28 48 01 47 08", S),
    Fn(A::ScaledWriterSite, 0x18AEDC6, "48 8b 9f a0 03 00 00 48 8d 55 7f 8b 45 f7 41 b8 04 00 00 00 89 45 7f 48 8b cb 48 8b 03 ff 50 30", S),
    Fn(A::ScaledLayoutSite, 0x18AED34, "8b 05 a6 a6 4d 02 48 8d 4d e7 66 44 89 75 1f 0f 57 c0 44 89 75 37 c7 45 3b 00 00 00 80 f3 0f 7f", S),
    Fn(A::ScaledScaleReadSite, 0x1883A1D, "f3 0f 10 43 68 0f 2e 05 2f 5a 0a 01 f3 0f 11 44 24 50", S),
    Fn(A::CloningMapSite, 0x16BAD37, "48 8d 05 42 25 82 01 f3 0f 10 0d 2e 17 89 01 48 8d 54 24 20 48 8b f9 33 c9 49 89 4b 84 89 4c 24", S),
    Fn(A::CloningSetSite, 0x16BAD5C, "48 8d 05 19 25 82 01 49 89 4b a0 49 89 4b b4 89 4c 24 64 49 89 43 c0", S),
    Fn(A::CloningCopyTypeSite, 0x16BAD73, "8b 05 d7 d7 d8 01 41 89 43 d8 0f b6 05 3c 17 89 01 41 88 43 dc", S),
    Fn(A::CloningAppendSite, 0x16BAD7D, "0f b6 05 3c 17 89 01 41 88 43 dc", S),
    Fn(A::CellAttachCombinedObjectArt, 0x4C9C70, "40 55 56 41 55 41 57 48 8d 6c 24 f8 48 81 ec 08 01 00 00 80 3d 3e a6 a1 02 00 4c 8b e9 8b 15 85", S),
    Fn(A::CombinedGeometryRequestPreload, 0x484450, "40 55 53 56 57 41 54 41 56 41 57 48 8d 6c 24 e9 48 81 ec a0 00 00 00 48 8b 3d ba 6a c7 02 45 33", S),
    Fn(A::CdxPreloadGrid, 0x4857E0, "48 8b c4 44 89 48 20 44 89 40 18 89 50 10 48 89 48 08 55 53 48 8d a8 28 ff ff ff 48 81 ec c8 01", S),
    Fn(A::GridsToLoadSite, 0x48581A, "8b 15 60 7e a5 02 48 8d 44 24 38 33 db 48 89 44 24 40 0f 57 c0 48 89 5c", S),
}};

// VR 1.2.72 (Fallout4VR.exe; Ghidra Combined /Fallout4/Fallout4VR_1_2_72.exe, whose names are enriched, not PDB: hints only). VR's code
// is OG's generation: each OG entry's first 40 bytes, with every rel32/disp32 masked (EngineDump FNSIG), were searched in VR (SIG,
// vr-p2) and hit once, at the function VR's names call the same; then its callees in order and its callers by name were compared with
// OG's (vr-p2s, vr-p3 against og-p1, og-p3s, og-p4; dumps in build\notes-backup-20261115\versions-port\ghidra). Struct offsets inside
// those bytes (cell +0x40/+0x48/+0xD0, ref +0xC0/+0xC4/+0xC8/+0xE0/+0xF0) match too. Notes:
// - Set3D: VR's program calls it Hazard::Set3D; its 78 callees in order and its caller Actor::Set3D are OG's TESObjectREFR::Set3D.
// - BSTArray<uint>::Add, the 6-argument uint SetAt and Rehash (rebuild, settlement keys): VR has two copies of the Add template; the
//   one taken (0xB14B0) has OG's four callers; SetAt and Rehash have OG's first 32 bytes, callees and most callers (vr-p4 vs og-p4).
// - The safe point: VR's OnIdle calls JobListManager::CheckState earlier and skips its Swap while the fader menu is open, but calls
//   WaitForThreads on every frame, and nothing else does (an in-game check of the safe point comes first on VR).
// - Not mapped: the culler (stereo rendering, its own audit) and DataHandlerLoad: VR's
//   TESDataHandler keeps a count at +0xFC0 and an inline array at +0xFC8 (AddCompiledFile 0x14011D590) and has no light files, so the
//   pipeline reads plugins.txt with VR's masters instead.
// The bytes are the unpacked Fallout4VR.exe's (Steam's exe is SteamStub-wrapped; the game runs these after it unpacks).
constexpr std::array<AddressEntry, static_cast<std::size_t>(Addr::Count)> kVR{{
    Call(A::SafePointCall, 0xD844C1, 0xD04460, S),
    Fn(A::WaitForThreads, 0xD04460, "48 8b 0d d9 9f dc 04 48 85 c9 74 1e 83 79 68 01 75 18 c7 41 68 00 00 00 00 48 8b 49 60 45 33 c0", S),
    Fn(A::CellAttachRegisterSink, 0x100D70, "40 53 48 83 ec 20 48 8b d9 e8 c2 f8 00 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 d2 fe 00 00", S),
    Fn(A::WorkshopRegisterPlaced, 0x203670, "40 53 48 83 ec 20 48 8b d9 e8 b2 66 03 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 c2 6b 05 00", S),
    Fn(A::WorkshopRegisterDestroyed, 0x203730, "40 53 48 83 ec 20 48 8b d9 e8 12 64 03 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 f2 65 05 00", S),
    Fn(A::WorkshopRegisterMoved, 0x203790, "40 53 48 83 ec 20 48 8b d9 e8 f2 64 03 00 48 8b d3 48 8b c8 48 83 c4 20 5b e9 f2 68 05 00", S),
    Fn(A::CellQueueCombinedObjectArt, 0x39A240, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 8b 15 77 28 50 06 65 48 8b 04 25 58 00 00 00 48 8b", S),
    Fn(A::CellDetachCombinedObjectArt, 0x39A9B0, "48 8b c4 57 48 83 ec 70 48 83 b9 d0 00 00 00 00 48 8b f9 0f 84 01 03 00 00 48 89 58 f0 48 89 68", S),
    Fn(A::CellCalcCollectedObjectKey, 0x39E200, "48 8b c4 48 89 50 10 48 89 48 08 55 41 55 48 8d 68 a8 48 81 ec 48 01 00 00 48 89 58 18 48 89 70", S),
    Fn(A::CellClearPreCalcedData, 0x3A3690, "40 56 48 83 ec 20 80 3d 83 d4 36 03 00 48 8b f1 74 49 48 89 5c 24 30 48 89 7c 24 38 e8 1f 66 ff", S),
    Fn(A::CellAddReference, 0x3C7BA0, "44 88 44 24 18 48 89 54 24 10 53 41 54 41 55 41 56 41 57 48 83 ec 60 44 8b 0d 0e 4f 4d 06 65 48", S),
    Fn(A::RefCanCollectObject, 0x3E9620, "40 53 48 83 ec 30 48 8b d9 32 c9 48 8b 83 e0 00 00 00 88 4c 24 40 0f b6 50 1a 83 c2 dc 83 fa 01", S),
    Fn(A::CellLoadAllTempData, 0x3A3D70, "40 56 48 83 ec 40 f6 41 40 10 48 8b f1 74 08 b0 01 48 83 c4 40 5e c3 48 89 5c 24 50 48 89 6c 24", S),
    Fn(A::CellReAddCombinedRefs, 0x399CD0, "40 53 56 57 48 83 ec 60 48 8b 79 48 48 8d 5f 20 48 8b cb e8 c8 95 7f 01 48 8d 4f 08 b2 c5 e8 9d", S),
    Fn(A::CellIsCombinedRef, 0x399B90, "40 56 48 83 ec 20 80 3d 6b 6f 37 03 00 48 8b f2 0f 84 a8 00 00 00 48 89 5c 24 30 48 89 7c 24 38", S),
    Fn(A::RefDisable, 0x3F63C0, "4c 8b dc 41 57 48 81 ec b0 00 00 00 8b 41 10 4c 8b f9 c1 e8 0b a8 01 0f 85 a8 05 00 00 48 3b 0d", S),
    Fn(A::RefEnable, 0x3F5DA0, "88 54 24 10 48 89 4c 24 08 56 48 83 ec 60 8b 41 10 48 8b f1 c1 e8 0b a8 01 0f 84 f1 05 00 00 48", S),
    Fn(A::RefSetLocation, 0x3F4370, "48 89 5c 24 18 56 48 83 ec 20 8b 41 10 33 f6 4c 89 74 24 38 c1 e8 0a 4c 8b f2 48 8b d9 a8 01 74", S),
    Fn(A::RefSetAngle, 0x3F4080, "48 89 5c 24 08 57 48 83 ec 20 f3 0f 10 02 48 8b fa 48 8b d9 0f 2e 81 c0 00 00 00 75 20 f3 0f 10", S),
    Fn(A::RefSetAngleX, 0x3F4180, "40 53 48 83 ec 30 0f 29 74 24 20 0f 28 f1 48 8b d9 0f 2e b1 c0 00 00 00 74 5b e8 a1 c9 fe ff 48", S),
    Fn(A::RefSetAngleY, 0x3F4210, "40 53 48 83 ec 30 0f 29 74 24 20 0f 28 f1 48 8b d9 0f 2e b1 c4 00 00 00 74 5b e8 11 c9 fe ff 48", S),
    Fn(A::RefSetAngleZ, 0x3F42A0, "40 53 48 83 ec 30 0f 29 74 24 20 0f 28 f1 48 8b d9 0f 2e b1 c8 00 00 00 0f 84 92 00 00 00 e8 7d", S),
    Fn(A::RefMoveToNewSpace, 0x3F5480, "48 8b c4 4c 89 40 18 55 57 48 8d 68 a1 48 81 ec 98 00 00 00 4c 89 60 d8 48 8b f9 4c 89 70 c8 4c", S),
    Fn(A::RefSet3D, 0x3ECE40, "44 88 44 24 18 55 56 57 41 54 41 55 41 56 48 8d ac 24 78 ff ff ff 48 81 ec 88 01 00 00 48 8b f2", S),
    Fn(A::ModelDbAddRequest, 0x342BA0, "48 8b c4 4c 89 40 18 48 89 48 08 55 53 48 8d a8 d8 fe ff ff 48 81 ec 18 02 00 00 48 8b d9 48 85", S),
    Fn(A::VisRequestByName, 0x2789350, "48 89 5c 24 08 57 48 81 ec 40 01 00 00 41 8b d8 4c 8b c1 48 8b fa 48 8d 4c 24 30 4c 8d 0d 1e d7", S),
    Fn(A::VisDemandByName, 0x27894B0, "40 53 48 81 ec 40 01 00 00 4c 8b c1 48 8b da 4c 8d 0d ca d5 5a 00 48 8d 4c 24 30 ba 04 01 00 00", S),
    Fn(A::VisRequestById, 0x2789210, "48 89 5c 24 10 48 89 6c 24 18 56 57 41 56 48 83 ec 50 8b 59 08 45 8b f0 44 8b 05 55 c4 0e 04 48", S),
    Fn(A::ResourcePrepareName, 0x1BFC150, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 ec 20 33 ed 4d 8b", S),
    Fn(A::ResourceIdFromPath, 0x1BEE4F0, "40 53 48 83 ec 20 33 c0 48 8b d9 48 89 01 89 41 08 48 85 d2 74 05 e8 e5 00 00 00 48 8b c3 48 83", S),
    Fn(A::ResourceRegisterStreamAt, 0x1BFCCB0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 48 8b fa 48 8b f1 48 8b d1 48 8d 4c 24 20 e8 1e 18", S),
    Fn(A::LooseFileLocationCtor, 0x19CE60, "40 53 48 83 ec 20 48 8d 05 cb 59 af 02 48 8b d9 c6 41 08 00 48 89 01 48 83 c1 10 e8 d0 47 a2 01", S),
    None(A::LooseFileLocationVtblSite),
    None(A::FixedStringCtor),
    Fn(A::FormGetByNumericId, 0x1598C0, "48 89 5c 24 08 48 89 74 24 18 57 48 83 ec 20 8b f9 48 8d 0d 78 c9 7d 05 e8 d3 99 a3 01 48 8b 1d", S),
    Fn(A::ExtraListGetExtra, 0x442F0, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 0f b6 f2 48 8b cb e8 9f ef b4", S),
    Fn(A::ExtraListAddExtra, 0x43C00, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 20 48 8d 59 20 48 8b f9 48 8b f2 48 8b cb e8 0f f7 b4", S),
    Fn(A::ExtraCombinedRefsCtor, 0xA9BF0, "48 89 5c 24 08 48 89 6c 24 10 48 89 74 24 18 48 89 7c 24 20 41 56 48 83 ec 30 48 8d 05 67 ed bd", S),
    Fn(A::EngineOperatorNew, 0x30D0, "40 53 48 83 ec 20 83 3d a3 b7 92 03 02 48 8b d9 74 13 48 8d 15 97 b7 92 03 48 8d 0d 10 b3 92 03", S),
    Fn(A::ArrayUIntAdd, 0xB14B0, "48 89 5c 24 08 57 48 83 ec 30 48 8b d9 48 8b fa 48 8d 05 81 fd bc 02 44 8b 43 08 48 89 4c 24 28", S),
    Fn(A::CrcGenerate, 0x1B93120, "48 89 5c 24 08 44 8b ca 41 8b c0 44 8b d2 4c 33 c8 48 8d 1d d8 93 2b 01 41 c1 e8 08 41 0f b6 c1", S),
    Fn(A::MapUIntSetAt, 0x351A0, "40 55 56 41 57 48 83 ec 20 4d 8b f9 48 8b ea 48 8b f1 48 85 d2 0f 84 48 01 00 00 48 89 5c 24 40", S),
    Fn(A::MapUIntRehash, 0x36FD0, "48 89 5c 24 10 48 89 6c 24 18 48 89 74 24 20 57 48 83 ec 20 8b 79 04 48 8b 69 20 48 8b f1 8d 1c", S),
    None(A::MapUIntSetAt3),
    None(A::ExtraCombinedRefsVtblSite),
    None(A::MapUIntSentinelSite),
    None(A::RefSetSentinelSite),
    None(A::DataHandlerLoad),
    None(A::CullAddP1FadeNode),
    None(A::CullAddP1),
    None(A::DrawMainAccum),
    None(A::DrawDeferredPrePass),
    None(A::PrevisQEnabled),
    None(A::PrevisQWantEnabled),
    None(A::PrevisSetWantEnabled),
    None(A::CullVisCameraSite),
    None(A::CullWorldCameraSite),
    None(A::CullRendererSite),
    None(A::CullTargetsSite),
    None(A::CullStateSite),
    None(A::CullDepthRangeSite),
    None(A::CullWaterRtti),
    None(A::CullSkyRtti),
    None(A::CullTriShapeRtti),
    None(A::CullMeshLodRtti),
    None(A::CullFeedMainSite),
    None(A::CullFeedSunSite),
    None(A::PrevisLaunchQuery),
    None(A::PrevisDoQuery),
    None(A::PrevisUpdateIdMap),
    None(A::UmbraTestAabb),
    None(A::PrevisDynamicQuery),
    None(A::PrevisTrySwapTomes),
    None(A::ArrayUIntSetSize),
    None(A::SpinLockLock),
    None(A::UmbraBufferCtor),
    None(A::PrevisIdMapLockSite),
    None(A::PrevisIdMapSite),
    None(A::CullFadeGeomUpdate),
    None(A::PrevisCallCallbacks),
    None(A::PrevisCallbackMapSite),
    None(A::PrevisTrackedSite),
    None(A::SizeGrassRtti),
    None(A::SizeGroupsCull),
    // ExtraDataList::GetMaterialSwap: sub rsp,28h; mov dl,0B9h; call GetExtraData; test rax,rax; jz; mov rax,[rax+18h]; ret (sw3 dump, 20 Nov 2026)
    Fn(A::ExtraListGetMaterialSwap, 0x9B790, "48 83 ec 28 b2 b9 e8 55 8b fa ff 48 85 c0 74 09 48 8b 40 18 48 83 c4 28 c3", S),
    // [Lab driver] Console::ExecuteCommand, its console-menu check (+0x46), Main::OnIdle's MainMenu and LoadingMenu checks and
    // GetCalcedZoneLevel (player singleton at +9): lab1-lab4 dumps, 20 Nov 2026 (CommonLibF4 id 1061864 agrees).
    Fn(A::ConsoleExecute, 0x12DC460, "40 53 55 56 57 41 54 48 81 ec 40 08 00 00 8b 15 58 06 5c 05 65 48 8b 04 25 58 00 00 00 48 8b e9", S),
    Fn(A::ConsoleMenuSite, 0x12DC4A6, "48 8b 1d 73 5e 65 04 48 8b 35 14 65 66 04 e8 27 70 df 00 48 8b d0 48 8b cb e8 5c e7 de 00", S),
    Fn(A::MainMenuSite, 0xD84122, "48 8b 1d f7 e1 ba 04 e8 f2 01 35 01 48 8b cb 48 8b d0 e8 e7 6a 34 01 84 c0 75 70", S),
    Fn(A::LoadingMenuSite, 0xD8413D, "48 8b 1d dc e1 ba 04 e8 37 ff 34 01 48 8b cb 48 8b d0 e8 cc 6a 34 01 84 c0", S),
    Fn(A::PlayerSingletonSite, 0x359480, "40 53 48 83 ec 20 48 8b d9 48 8b 0d 60 af 7a 05 e8 6b 14 a7 00 44 0f b7 c0 0f b6 43 31 66 44 3b", S),
    // Scaled collision (scaled-port vr-s1..s3, 21 Nov 2026): VR names the path as OG does, with OG's bytes; staticClass is LoadBinary's and
    // SaveBinary's first callee (0x1A38830, OG's bytes). NiObject::Clone() 0x1C13F10 is OG's, except that it calls CreateClone and
    // ProcessClone through slots 0xE0 and 0x110 (VR's NiObject has two more virtuals; bhkPhysicsSystem's slots are 28, 29 and 32).
    Fn(A::ScaledSystemCtor, 0x1E0C2B0, "48 89 5c 24 08 57 48 83 ec 20 48 8b da 48 8b f9 e8 2b 80 e0 ff 48 8d 05 bc 79 07 01 48 89 07 48", S),
    Fn(A::ScaledLoadBinary, 0x1E0BE80, "48 89 5c 24 10 57 48 83 ec 20 48 8b da 48 8b f9 48 c7 44 24 30 00 00 00 00 e8 92 c9 c2 ff 48 8d", S),
    Fn(A::ScaledSaveBinary, 0x1E0BF30, "48 89 5c 24 08 57 48 83 ec 20 48 8b 59 10 48 8b fa e8 ea c8 c2 ff 48 8b d3 48 8b cf 4c 8b c0 48", S),
    Fn(A::ScaledCreateClone, 0x1E0C000, "48 89 5c 24 18 55 56 41 56 48 83 ec 20 44 8b 05 b8 0a a9 04 65 48 8b 04 25 58 00 00 00 48 8b e9", S),
    Fn(A::CloningMapDtor, 0x19D240, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 f6 48 8b e9 48 85 db 0f 84 81 00 00", S),
    Fn(A::CloningSetDtor, 0x19D300, "48 89 5c 24 10 48 89 6c 24 18 56 48 83 ec 20 48 8b 59 20 33 f6 48 8b e9 48 85 db 0f 84 81 00 00", S),
    Fn(A::ScaledCopyMembers, 0x1E0C130, "48 89 5c 24 08 48 89 74 24 10 57 48 83 ec 30 49 8b d8 48 8b f2 48 8b f9 e8 63 7c e0 ff f3 0f 10", S),
    Fn(A::ScaledScaleSystem, 0x1E0E5A0, "4c 89 44 24 18 48 89 4c 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8d 6c 24 e1 48 81 ec a8 00", S),
    Fn(A::ScaledScaleShape, 0x1E173F0, "48 89 5c 24 20 48 89 54 24 10 48 89 4c 24 08 55 56 57 48 8d ac 24 f0 fe ff ff 48 81 ec 10 02 00", S),
    Fn(A::ScaledStreamLoad, 0x1E42F10, "4c 8b dc 49 89 53 10 53 56 57 41 54 41 55 41 56 41 57 48 83 ec 70 44 8b 0d 9f 9b a5 04 65 48 8b", S),
    Fn(A::ScaledStreamSave, 0x1E42D20, "48 89 5c 24 08 48 89 74 24 18 55 57 41 56 48 8d 6c 24 b9 48 81 ec a0 00 00 00 45 33 f6 49 8b f0", S),
    Fn(A::ScaledSavePackfile, 0x1588060, "48 8b c4 48 89 70 18 4c 89 60 20 55 41 56 41 57 48 8d a8 28 fd ff ff 48 81 ec c0 03 00 00 4d 8b", S),
    Fn(A::ScaledStaticClass, 0x1A38830, "48 8d 05 09 18 13 04 c3", S),
    Fn(A::ScaledReaderSite, 0x1E42F5B, "48 8b be 98 03 00 00 48 8b 07 45 8d 46 04 49 8d 53 08 48 8b cf ff 50 28 48 01 47 08", S),
    Fn(A::ScaledWriterSite, 0x1E42E0F, "48 8b 9f a0 03 00 00 89 45 7f 48 8b 03 48 8d 55 7f 41 b8 04 00 00 00 48 8b cb ff 50 30", S),
    Fn(A::ScaledLayoutSite, 0x1E42D64, "8b 05 b6 26 76 04 66 44 89 75 0f 4c 89 75 17 4c 89 75 1f 44 89 75 27 c7 45 2b 00 00 00 80 ff c8", S),
    Fn(A::ScaledScaleReadSite, 0x1E0C14D, "f3 0f 10 43 68 0f 2e 05 e7 34 e7 00 f3 0f 11 44 24 50", S),
    Fn(A::CloningMapSite, 0x1C13F34, "48 8d 05 25 b6 ae 01 48 8d 54 24 20 49 89 4b 84 89 4c 24 34 49 89 43 90 48 8d 05 11 b6 ae 01 49", S),
    Fn(A::CloningSetSite, 0x1C13F4C, "48 8d 05 11 b6 ae 01 49 89 4b a0 49 89 4b b4 89 4c 24 64 49 89 43 c0", S),
    Fn(A::CloningCopyTypeSite, 0x1C13F63, "8b 05 77 d8 04 04 f3 41 0f 11 43 e0 f3 0f 10 05 61 09 c7 01 f3 41 0f 11 4b e4 41 89 43 d8", S),
    Fn(A::CloningAppendSite, 0x1C13F81, "0f b6 05 74 0a c7 01 49 89 4b d0 f3 41 0f 11 43 e8 41 88 43 dc", S),
    Fn(A::CellAttachCombinedObjectArt, 0x39A2F0, "40 55 53 56 57 41 55 48 8d 6c 24 c9 48 81 ec 00 01 00 00 80 3d fe 67 37 03 00 8b 15 bc 27 50 06", S),
    Fn(A::CombinedGeometryRequestPreload, 0x343E90, "48 89 5c 24 10 48 89 74 24 18 55 57 41 55 41 56 41 57 48 8b ec 48 81 ec 80 00 00 00 48 8b 3d 0d", S),
    Fn(A::CdxPreloadGrid, 0x3449D0, "44 89 4c 24 20 89 54 24 10 48 89 4c 24 08 55 53 57 41 54 41 56 48 8d ac 24 b0 fe ff ff 48 81 ec", S),
    Fn(A::GridsToLoadSite, 0x344A21, "8b 05 01 bd 3b 03 48 89 7c 24 48 66 0f 7f 44 24 60 42 8d 0c 30 48 89 7c", S),
}};

#undef FOBJ_AE_REGISTER_SINK
#undef FOBJ_AE_PLACED
#undef FOBJ_AE_DESTROYED
#undef FOBJ_AE_MOVED
#undef FOBJ_AE_DETACH
#undef FOBJ_AE_CALCKEY
#undef FOBJ_AE_ADDREF
#undef FOBJ_AE_CANCOLLECT

// Every table lists every Addr in enum order (FindAddress indexes by it).
template <std::size_t N>
consteval bool Ordered(const std::array<AddressEntry, N>& table) {
    for (std::size_t i = 0; i < N; ++i)
        if (static_cast<std::size_t>(table[i].id) != i) return false;
    return true;
}
static_assert(Ordered(kOG) && Ordered(kNG) && Ordered(kAE191) && Ordered(kAE221) && Ordered(kAE240) && Ordered(kVR));
}  // namespace

std::string_view Name(Addr addr) noexcept {
    switch (addr) {
    case Addr::SafePointCall: return "Main::OnIdle -> JobListManager::WaitForThreads (safe point)";
    case Addr::WaitForThreads: return "JobListManager::WaitForThreads";
    case Addr::CellAttachRegisterSink: return "CellAttachDetachEventSource::RegisterSink";
    case Addr::WorkshopRegisterPlaced: return "Workshop::RegisterForItemPlaced";
    case Addr::WorkshopRegisterDestroyed: return "Workshop::RegisterForItemDestroyed";
    case Addr::WorkshopRegisterMoved: return "Workshop::RegisterForItemMoved";
    case Addr::CellQueueCombinedObjectArt: return "TESObjectCELL::QueueCombinedObjectArt";
    case Addr::CellDetachCombinedObjectArt: return "TESObjectCELL::DetachCombinedObjectArt";
    case Addr::CellCalcCollectedObjectKey: return "TESObjectCELL::CalcCollectedObjectKeyForRef";
    case Addr::CellClearPreCalcedData: return "TESObjectCELL::ClearPreCalcedData";
    case Addr::CellAddReference: return "TESObjectCELL::AddReference";
    case Addr::RefCanCollectObject: return "TESObjectREFR::CanCollectObject";
    case Addr::CellLoadAllTempData: return "TESObjectCELL::LoadAllTempData";
    case Addr::CellReAddCombinedRefs: return "TESObjectCELL::ReAddCombinedObjectRefs";
    case Addr::CellIsCombinedRef: return "TESObjectCELL::IsCombinedObjectRef";
    case Addr::RefDisable: return "TESObjectREFR::Disable";
    case Addr::RefEnable: return "TESObjectREFR::Enable";
    case Addr::RefSetLocation: return "TESObjectREFR::SetLocationOnReference";
    case Addr::RefSetAngle: return "TESObjectREFR::SetAngleOnReference";
    case Addr::RefSetAngleX: return "TESObjectREFR::SetAngleOnReferenceX";
    case Addr::RefSetAngleY: return "TESObjectREFR::SetAngleOnReferenceY";
    case Addr::RefSetAngleZ: return "TESObjectREFR::SetAngleOnReferenceZ";
    case Addr::RefMoveToNewSpace: return "TESObjectREFR::MoveRefToNewSpace";
    case Addr::RefSet3D: return "TESObjectREFR::Set3D";
    case Addr::ModelDbAddRequest: return "BGSCombinedCellGeometryDB::ModelDB::QueuedHandles::AddRequest";
    case Addr::VisRequestByName: return "BSPrecomputedVisibility::BSVisDB::Request(char const*)";
    case Addr::VisDemandByName: return "BSPrecomputedVisibility::BSVisDB::Demand(char const*)";
    case Addr::VisRequestById: return "BSPrecomputedVisibility::BSVisDB::Request(BSResource::ID const*)";
    case Addr::ResourcePrepareName: return "BSResource::PrepareName";
    case Addr::ResourceIdFromPath: return "BSResource::ID::ID(char const*)";
    case Addr::ResourceRegisterStreamAt: return "BSResource::RegisterStreamAt";
    case Addr::LooseFileLocationCtor: return "BSResource::LooseFileLocation::LooseFileLocation";
    case Addr::LooseFileLocationVtblSite: return "the LooseFileLocation destructor's load of its vftable (code site)";
    case Addr::FixedStringCtor: return "BSFixedString::BSFixedString(char const*)";
    case Addr::FormGetByNumericId: return "TESForm::GetFormByNumericID";
    case Addr::ExtraListGetExtra: return "ExtraDataList::GetExtraData";
    case Addr::ExtraListAddExtra: return "ExtraDataList::AddExtra";
    case Addr::ExtraCombinedRefsCtor: return "ExtraCombinedRefs::ExtraCombinedRefs";
    case Addr::EngineOperatorNew: return "operator new (engine heap)";
    case Addr::ArrayUIntAdd: return "BSTArray<uint>::Add";
    case Addr::CrcGenerate: return "BSCRC32::GenerateCRC";
    case Addr::MapUIntSetAt: return "BSTScatterTableKernel<uint,uint>::SetAt";
    case Addr::MapUIntRehash: return "BSTScatterTableBase<uint,uint>::Rehash";
    case Addr::MapUIntSetAt3: return "BSTScatterTableKernel<uint,uint>::SetAt(key, value)";
    case Addr::ExtraCombinedRefsVtblSite: return "ExtraDataList::Load's load of the ExtraCombinedRefs vftable (code site)";
    case Addr::MapUIntSentinelSite: return "ExtraDataList::Load's load of the uint map sentinel (code site)";
    case Addr::RefSetSentinelSite: return "ExtraDataList::Load's load of the reference set sentinel (code site)";
    case Addr::DataHandlerLoad: return "the main loop's load of the TESDataHandler singleton";
    case Addr::CullAddP1FadeNode: return "BSCullingGroup::AddP1FadeNode";
    case Addr::CullAddP1: return "BSCullingGroup::AddP1";
    case Addr::DrawMainAccum: return "DrawWorld::MainAccum";
    case Addr::DrawDeferredPrePass: return "DrawWorld::DeferredPrePass";
    case Addr::PrevisQEnabled: return "BSPreCulledObjects::QEnabled";
    case Addr::PrevisQWantEnabled: return "BSPreCulledObjects::QWantEnabled";
    case Addr::PrevisSetWantEnabled: return "BSPreCulledObjects::SetWantEnabled";
    case Addr::CullVisCameraSite: return "the load of DrawWorld::pVisCamera";
    case Addr::CullWorldCameraSite: return "the load of DrawWorld::pCamera";
    case Addr::CullRendererSite: return "the address of BSGraphics::gRenderer";
    case Addr::CullTargetsSite: return "the address of BSGraphics::RenderTargetManager";
    case Addr::CullStateSite: return "the address of BSGraphics::State";
    case Addr::CullDepthRangeSite: return "the loads of DrawWorld::fFullFar and fFullNear";
    case Addr::CullWaterRtti: return "BSWaterShaderProperty::GetRTTI";
    case Addr::CullSkyRtti: return "BSSkyShaderProperty::GetRTTI";
    case Addr::CullTriShapeRtti: return "BSTriShape::GetRTTI";
    case Addr::CullMeshLodRtti: return "BSMeshLODTriShape::GetRTTI";
    case Addr::CullFeedMainSite: return "BSPreCulledObjects::AddToCullingGroup (PreCulledIDA)";
    case Addr::CullFeedSunSite: return "BSPreCulledObjects::AddToShadowCullingGroup (PreCulledShadowIDA)";
    case Addr::PrevisLaunchQuery: return "BSPrecomputedVisibility::MultiCellVisibilityData::LaunchQuery";
    case Addr::PrevisDoQuery: return "BSPrecomputedVisibility::MultiCellVisibilityData::DoQuery";
    case Addr::PrevisUpdateIdMap: return "BSPreCulledObjects::UpdateIDto3DMap";
    case Addr::UmbraTestAabb: return "Umbra::OcclusionBuffer::testAABBVisibility";
    case Addr::PrevisDynamicQuery: return "BSPrecomputedVisibility::MultiCellVisibilityData::DoDynamicObjectQuery_OcclusionBuffer";
    case Addr::PrevisTrySwapTomes: return "BSPrecomputedVisibility::MultiCellVisibilityData::TrySwapTomes";
    case Addr::ArrayUIntSetSize: return "BSTArray<uint,BSTArrayHeapAllocator>::SetSize";
    case Addr::SpinLockLock: return "BSSpinLock::Lock";
    case Addr::UmbraBufferCtor: return "Umbra::OcclusionBuffer::OcclusionBuffer";
    case Addr::PrevisIdMapLockSite: return "the address of BSPreCulledObjects::IDMapLock";
    case Addr::PrevisIdMapSite: return "the address of BSPreCulledObjects::IDto3Dmap";
    case Addr::CullFadeGeomUpdate: return "BSFadeNode::AtomicUpdateGeomArray";
    case Addr::PrevisCallCallbacks: return "BSPreCulledObjects::CallVisibilityCallbacks";
    case Addr::PrevisCallbackMapSite: return "the address of BSPreCulledObjects' callback-by-id map";
    case Addr::PrevisTrackedSite: return "the address of BSPreCulledObjects' tracked-id set";
    case Addr::SizeGrassRtti: return "BSGrassShaderProperty::GetRTTI";
    case Addr::SizeGroupsCull: return "BSMultiStreamInstanceTriShape::CullGroups";
    case Addr::ExtraListGetMaterialSwap: return "ExtraDataList::GetMaterialSwap";
    case Addr::ConsoleExecute: return "Console::ExecuteCommand";
    case Addr::ConsoleMenuSite: return "Console::ExecuteCommand's console-menu check (site)";
    case Addr::MainMenuSite: return "Main::OnIdle's MainMenu check (site)";
    case Addr::LoadingMenuSite: return "Main::OnIdle's LoadingMenu check (site)";
    case Addr::PlayerSingletonSite: return "BGSEncounterZone::GetCalcedZoneLevel (loads the player singleton)";
    case Addr::ScaledSystemCtor: return "bhkPhysicsSystem::bhkPhysicsSystem(hknpPhysicsSystemData*)";
    case Addr::ScaledLoadBinary: return "bhkPhysicsSystem::LoadBinary";
    case Addr::ScaledSaveBinary: return "bhkPhysicsSystem::SaveBinary";
    case Addr::ScaledCreateClone: return "bhkPhysicsSystem::CreateClone";
    case Addr::CloningMapDtor: return "NiCloningProcess's clone map destructor (BSTScatterTable<NiObject*, NiObject*>)";
    case Addr::CloningSetDtor: return "NiCloningProcess's process set destructor (BSTScatterTable<NiObject*, bool>)";
    case Addr::ScaledCopyMembers: return "bhkPhysicsSystem::CopyMembers";
    case Addr::ScaledScaleSystem: return "(anonymous)::ScaleSystem";
    case Addr::ScaledScaleShape: return "bhkUtilFunctions::ScaleShape";
    case Addr::ScaledStreamLoad: return "bhkStream::LoadBinary (NiStream, hkRefPtr*, hkClass)";
    case Addr::ScaledStreamSave: return "bhkStream::SaveBinary (NiStream, object, hkClass)";
    case Addr::ScaledSavePackfile: return "hkSerializeUtil::savePackfile";
    case Addr::ScaledStaticClass: return "hknpPhysicsSystemData::staticClass";
    case Addr::ScaledReaderSite: return "bhkStream::LoadBinary's reader call (site)";
    case Addr::ScaledWriterSite: return "bhkStream::SaveBinary's writer call (site)";
    case Addr::ScaledLayoutSite: return "bhkStream::SaveBinary's CurrentLayout read (site)";
    case Addr::ScaledScaleReadSite: return "bhkPhysicsSystem::CopyMembers' scale read (site)";
    case Addr::CloningMapSite: return "NiObject::Clone()'s clone map terminator (site)";
    case Addr::CloningSetSite: return "NiObject::Clone()'s process set terminator (site)";
    case Addr::CloningCopyTypeSite: return "NiObject::Clone()'s NiObjectNET::ms_eCopyType read (site)";
    case Addr::CloningAppendSite: return "NiObject::Clone()'s append character read (site)";
    case Addr::CellAttachCombinedObjectArt: return "TESObjectCELL::AttachCombinedObjectArt";
    case Addr::CombinedGeometryRequestPreload: return "BGSCombinedCellGeometryDB::RequestPreload";
    case Addr::CdxPreloadGrid: return "BGSCombinedCellGeometryDB::CDX::PreloadGrid";
    case Addr::GridsToLoadSite: return "CDX::PreloadGrid's read of uGridsToLoad (site)";
    default: return "?";
    }
}

std::string_view Name(Evidence evidence) noexcept {
    switch (evidence) {
    case Evidence::PdbName: return "PDB name";
    case Evidence::Structural: return "structural match to OG";
    case Evidence::NamedOnly: return "program name only";
    default: return "unmapped";
    }
}

std::span<const AddressEntry> AddressTable(Runtime runtime) noexcept {
    switch (runtime) {
    case Runtime::OG_1_10_163: return kOG;
    case Runtime::NG_1_10_984: return kNG;
    case Runtime::AE_1_11_191: return kAE191;
    case Runtime::AE_1_11_221: return kAE221;
    case Runtime::AE_1_11_240: return kAE240;
    case Runtime::VR_1_2_72: return kVR;
    default: return {};
    }
}

const AddressEntry* FindAddress(Runtime runtime, Addr addr) noexcept {
    const auto table = AddressTable(runtime);
    const auto index = static_cast<std::size_t>(addr);
    return index < table.size() ? &table[index] : nullptr;
}

AddressCheck VerifyAddress(std::uintptr_t base, const AddressEntry& entry) noexcept {
    AddressCheck check{entry.id, false, {}};
    try {
        if (!entry.rva || entry.evidence == Evidence::Unmapped) {
            check.problem = "unmapped for this runtime";
            return check;
        }
        const auto at = base + entry.rva;
        if (entry.IsCallSite()) {
            if (!IsReadable(at, 5)) {
                check.problem = "unreadable";
                return check;
            }
            const auto* code = reinterpret_cast<const std::uint8_t*>(at);
            if (code[0] != 0xE8) {
                check.problem = std::format("no call at the site (first byte {:02x})", code[0]);
                return check;
            }
            std::int32_t rel{};
            std::memcpy(&rel, code + 1, 4);
            const auto target = at + 5 + rel;
            if (target != base + entry.target) {
                check.problem = std::format("redirected: the call reaches {} code", ModuleOf(FollowJumps(target)));
                return check;
            }
            check.ok = true;
            return check;
        }
        if (!IsReadable(at, entry.length)) {
            check.problem = "unreadable";
            return check;
        }
        const auto* code = reinterpret_cast<const std::uint8_t*>(at);
        for (std::size_t i = 0; i < entry.length; ++i) {
            if (code[i] != entry.bytes[i]) {
                check.problem = std::format("bytes differ at +0x{:x} ({:02x} instead of {:02x}){}", i, code[i], entry.bytes[i],
                                            i == 0 && (code[0] == 0xE9 || code[0] == 0xFF) ? ", another module's jump" : "");
                return check;
            }
        }
        check.ok = true;
    } catch (...) {
        check.problem = "exception while checking";
    }
    return check;
}

std::vector<AddressCheck> VerifyAll(std::uintptr_t base, Runtime runtime) noexcept {
    std::vector<AddressCheck> out;
    try {
        for (const auto& entry : AddressTable(runtime)) out.push_back(VerifyAddress(base, entry));
    } catch (...) {
    }
    return out;
}

std::optional<std::uint32_t> RipTarget(const AddressEntry& entry, std::size_t dispAt, std::size_t length) noexcept {
    if (!entry.rva || entry.evidence == Evidence::Unmapped || entry.IsCallSite() || dispAt + 4 > length || length > entry.length) return std::nullopt;
    std::int32_t disp{};
    std::memcpy(&disp, entry.bytes.data() + dispAt, sizeof disp);
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(entry.rva) + static_cast<std::int64_t>(length) + disp);
}

namespace {
constexpr std::array kScaledRows{
    Addr::EngineOperatorNew,
    Addr::ScaledSystemCtor, Addr::ScaledLoadBinary, Addr::ScaledSaveBinary, Addr::ScaledCreateClone, Addr::CloningMapDtor, Addr::CloningSetDtor,
    Addr::ScaledCopyMembers, Addr::ScaledScaleSystem, Addr::ScaledScaleShape, Addr::ScaledStreamLoad, Addr::ScaledStreamSave, Addr::ScaledSavePackfile,
    Addr::ScaledStaticClass, Addr::ScaledReaderSite, Addr::ScaledWriterSite, Addr::ScaledLayoutSite, Addr::ScaledScaleReadSite,
    Addr::CloningMapSite, Addr::CloningSetSite, Addr::CloningCopyTypeSite, Addr::CloningAppendSite,
};
}  // namespace

std::span<const Addr> ScaledCollisionRows() noexcept { return kScaledRows; }

bool ScaledCollisionMapped(Runtime runtime) noexcept {
    for (const auto addr : kScaledRows) {
        const auto* e = FindAddress(runtime, addr);
        if (!e || !e->rva || e->evidence == Evidence::Unmapped) return false;
    }
    return true;
}

}  // namespace fobj
