// Faster Objects FO4: the culler's game side (see CullEngine.h). Ported from our Skyrim plugin's src/Occlusion.cpp; the hooks are not Skyrim's,
// because Fallout 4's main camera culls through BSCullingGroup blocks. Evidence for every address and offset: Ghidra Combined, program
// Fallout4_OG_1_10_163.exe (PDB-named), read-only headless dumps of 4 Nov 2026 in the session scratchpad, cull-notes\ghidra.
//
// A frame, on the main thread unless noted:
//   DrawWorld::MainAccum entry (Prepare): last frame's counts, the camera, previs on or off, the gates; the culler's BeginFrame reads its newest
//     finished result and hands its work over. Culling jobs start after this.
//   BSCullingGroup::AddP1FadeNode and AddP1 (culling job threads): the seat. Only groups whose camera is the main view's. With iSeatHook=1 only AddP1FadeNode is hooked,
//     behind a key gate on the group's camera, and the hook leaves the code while the culler rests.
//   DrawWorld::DeferredPrePass return (AfterWorldPass): the frame's main depth is complete. The culler's AfterDepth issues its GPU work; the audit
//     checks the frame's culls against that depth. Nothing waits for the GPU: results are read a frame or two later.
//   The safe point (OnFrame): previs off, the chunk table, the seat in or out.
// iFeedMode (previs stays on, no seat): MultiCellVisibilityData::LaunchQuery and DoQuery, BSPreCulledObjects::UpdateIDto3DMap and Umbra's box test; see the feed below.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "cull/CullEngine.h"

#include "core/Addresses.h"
#include "core/CodeGate.h"
#include "core/Counters.h"
#include "core/Fault.h"
#include "core/Hooks.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/WorkQueue.h"
#include "cull/BoxMath.h"
#include "cull/CullStats.h"
#include "cull/Feed.h"
#include "cull/Gates.h"
#include "cull/GpuPasses.h"
#include "cull/Seat.h"
#include "cull/ShadowCompare.h"
#include "cull/SizeCullEngine.h"
#include "cull/VisTables.h"
#include "plugin/Engine.h"
#include "plugin/PipelineHost.h"

#include <Windows.h>
#include <d3d11.h>
#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fobj::cull {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto relaxed = std::memory_order_relaxed;

// ---- engine layout, OG 1.10.163 --------------------------------------------------------------------------------------------------------
namespace layout {
constexpr std::size_t kGroupCamera = 0x160;  // BSCullingGroup::QCamera reads it, ProcessNodeCuller hands it to OnVisible
// NiAVObject. NiTransform::operator* (0x14000A540): world[i] = t[i] + s * (x * row0[i] + y * row1[i] + z * row2[i]), so the rows in memory are the local axes
// (ReadRotation turns them into columns). flags bit 11 is what BSCuller::Add forces visible; userData is what TESObjectREFR::FindReferenceFor3D reads.
constexpr std::size_t kWorldRotate = 0x70, kWorldTranslate = 0xA0, kWorldScale = 0xAC, kWorldBound = 0xB0, kFlags = 0x108, kUserData = 0x110;
constexpr std::size_t kRotateRowStride = 0x10;
// NiCamera. BSGraphics::State::BuildCameraStateData passes +0x160 as the frustum; CalculateCameraViewProj reads left, right, top, bottom, near, far (float), ortho (byte).
constexpr std::size_t kCameraFrustum = 0x160;
// BSGeometry
constexpr std::size_t kModelBound = 0x120, kShaderProperty = 0x138, kSkinInstance = 0x140, kRendererData = 0x148;
constexpr std::size_t kTriShapeVertices = 0x164;  // BSTriShape: a 16-bit count
// BSGraphics::TriShape and Buffer
constexpr std::size_t kTriVertexDesc = 0x00, kTriVertexBuffer = 0x08;
constexpr std::size_t kBufferD3D = 0x00, kBufferSize = 0x34, kBufferOffset = 0x48, kBufferPendingCopy = 0x4E;
// TESForm and TESObjectREFR
constexpr std::size_t kFormId = 0x14, kFormType = 0x1A, kRefPosition = 0xD0, kRefBase = 0xE0;
// Table format 2's placement hash: the reference's parent cell and rotation (radians) as InjectEngine.cpp has them (kRefParent, kRefAngle), and its scale, a u16 in
// hundredths (TESObjectREFR::GetScale; inferred, to check in Ghidra: a wrong one only fails every match, so every reference is drawn).
constexpr std::size_t kRefParent = 0xB8, kRefAngle = 0xC0, kRefScale = 0x108;
// The constructors of TESObjectCELL and TESObjectREFR write 0x3F and 0x40 to +0x1A; ConcreteFormFactory<TESObjectCELL,63> and <TESObjectDOOR,32>; TESObjectREFR::Set3D
// tests 0x41 for actors and 0x20 on the base object before TESObjectDOOR::ReleaseTransitionCell.
constexpr std::uint8_t kTypeRefr = 0x40, kTypeActor = 0x41, kTypeDoor = 0x20, kTypeCell = 0x3F;
// TESObjectLAND's form type, as the program's ENUM_FORM_ID type has it (og1 dump: 0x4A kWRLD, 0x4B kLAND). The land's id map row is found by its visibility callback
// instead (its node, the cell's land node, has no owner); a row whose owner is a LAND form would count as landscape too.
constexpr std::uint8_t kTypeLand = 0x4B;
constexpr std::uint32_t kPlayerRefId = 0x14;
// TESObjectCELL and LOADED_CELL_DATA
constexpr std::size_t kCellLoadedData = 0xD0, kLoadedPreCombined = 0xC0, kLoadedPreCombinedSize = 0xD0, kLoadedRegistered = 0x216;
// The cell's extra list (InjectEngine.cpp), whose ExtraCombinedRefs holds the refs of its combined art; refsFullyLoaded by the PDB's LOADED_CELL_DATA, beside the flag above. Nothing
// here has seen code read that one: a cell that never shows it is treated as loaded after VisTableCuller::kWipedScans.
constexpr std::size_t kCellExtraList = 0x48, kLoadedRefsFullyLoaded = 0x215;
// What RegisterCombinedObjectVisibility builds a chunk's id from: flags bit 0 marks an interior; EXTERIOR_DATA holds the grid X and Y first (tools/census/src/Trace.cpp).
constexpr std::size_t kCellFlags = 0x40, kCellExteriorData = 0x50;
constexpr std::uint8_t kExtraCombinedRefs = 0xC5;
// BSGraphics::gRenderer itself. Renderer::CreateDepthStencilTarget calls CreateTexture2D through +0x58 and fills the views from +0x1D60 per target; SetTextureDepth reads
// the depth view at +0x1DE0 + index * 0x98.
constexpr std::size_t kRendererDevice = 0x58, kRendererDepthTargets = 0x1D58, kDepthTargetStride = 0x98, kDepthTargets = 13;
// BSGraphics::RenderTargetManager. QGetDynamicWidthRatio and QGetDynamicHeightRatio are one load each. SetCurrentDepthStencilTarget maps an id to the renderer's index
// through +0xF54; DrawWorld::MainRenderSetup makes id 1 the current target for the world pass.
constexpr std::size_t kTargetsWidthRatio = 0xF88, kTargetsHeightRatio = 0xF8C, kTargetsDepthIds = 0xF54;
constexpr std::int32_t kWorldDepthId = 1;
// BSGraphics::State
constexpr std::size_t kStateCameraCache = 0x140, kStateCameraCacheSize = 0x150, kCameraEntryStride = 0x250;
constexpr std::size_t kEntryUp = 0x20, kEntryRight = 0x30, kEntryForward = 0x40, kEntryViewProjUnjittered = 0x110, kEntryPosAdjust = 0x210, kEntryCamera = 0x238;
// BSFadeNode's geometry array, as AddP1FadeNode walks it (og1 dump of 0x141CD0920; BSFadeNode::ForEachGeomArrayItem in og-a): data +0x168, size +0x178, 0x20 bytes an item
// {world bound +0, BSGeometry* +0x10, flags +0x18}. Flags bit 0: AddP1FadeNode passes the item over; bits 2, 4 and 3 are AddP1's three ordered-group arguments, in that order.
constexpr std::size_t kFadeGeomData = 0x168, kFadeGeomSize = 0x178, kGeomItemStride = 0x20, kGeomItemGeometry = 0x10, kGeomItemFlags = 0x18;
// iFeedMode. BSPrecomputedVisibility::MultiCellVisibilityData: +0x100 is what LaunchQuery started (0 nothing, 1 one tome, 2 a collection); DoQuery answers from it and sets it back
// to 0 (og-a dump of DoQuery, og3 of LaunchQuery).
constexpr std::size_t kVisQueryState = 0x100;
// BSPreCulledObjects::IDto3Dmap, a BSTHashMap<uint, NiPointer<NiAVObject>> (Get3DForID and UpdateIDto3DMap in p2): capacity +0x0C, entry array +0x28, 0x18 bytes an entry
// {id +0, node +8, next +0x10}; a free entry's next is null, the ForEach functors skip those.
constexpr std::size_t kIdMapCapacity = 0x0C, kIdMapEntries = 0x28, kIdEntryStride = 0x18, kIdEntryNode = 0x08, kIdEntryNext = 0x10;
// BSSpinLock {owning thread id, lock count}: BSSpinLock::Lock compares +0 with the thread id and counts at +4; every unlock is inlined by its caller (TrySwapTomes,
// AddToCullingGroup): count 1: owner 0, then the count from 1 to 0 with a locked compare-exchange; otherwise a locked decrement.
constexpr std::size_t kSpinOwner = 0x00, kSpinCount = 0x04;
// BSTArray<uint, BSTArrayHeapAllocator>: data +0, size +0x10 (AddToCullingGroup reads both; ClearPreCulledData sets the size to 0 and keeps the memory).
constexpr std::size_t kArrayData = 0x00, kArraySize = 0x10;
// Umbra::OcclusionBuffer::OcclusionBuffer(void) builds an ImpOcclusionBuffer at the next 16-byte boundary of its argument and writes up to +0x59C of it; testAABBVisibility takes
// the buffer as valid only when +0x598 is set, and answers every box visible otherwise.
constexpr std::size_t kUmbraBufferBytes = 0x800, kUmbraBufferValid = 0x598;
// The address table's PrevisIdMapSite: an instruction whose rip-relative operand (at kIdMapSiteOperand, the instruction kIdMapSiteLength bytes long) names the id map's entry
// array pointer, kIdMapSiteToBase bytes into the map.
constexpr std::size_t kIdMapSiteOperand = 3, kIdMapSiteLength = 7, kIdMapSiteToBase = kIdMapEntries;
// BSPreCulledObjects' visibility callbacks (og-a, og-e dumps of 9 Nov 2026). CallVisibilityCallbacks (PrevisCallCallbacks) locks CallbackMapsLock (its lea's operand at
// kCallbackLockOperand, the instruction ending at kCallbackLockEnd), runs the callback-by-id map's callbacks (PrevisCallbackMapSite names the map as its functions take it)
// and clears the tracked-id set (PrevisTrackedSite names that set's entry array pointer). Both are BSTScatterTables laid out as the id map, seen from the address the engine
// passes: capacity +4, free entries +8 (CallVisibilityCallbacks sets it to the capacity when it empties the set), entry array +0x20. A callback entry is 0x20 bytes: id +0,
// the callback (function, argument) +8, next +0x18, null for a free slot (TrackVisibility(uint) 0x14280A690 walks it so).
constexpr std::size_t kCallbackLockOperand = 0x12, kCallbackLockEnd = 0x16;
constexpr std::size_t kScatterCapacity = 0x04, kScatterFree = 0x08, kScatterEntries = 0x20;
constexpr std::size_t kCallbackEntryStride = 0x20, kCallbackEntryNext = 0x18;
}  // namespace layout

template <class T>
T Read(const void* object, std::size_t offset) noexcept {
    T value;
    std::memcpy(&value, static_cast<const std::byte*>(object) + offset, sizeof(T));
    return value;
}

Bound ReadBound(const void* at) noexcept {
    Bound bound;
    std::memcpy(bound.center, at, 12);
    std::memcpy(&bound.radius, static_cast<const std::byte*>(at) + 12, 4);
    return bound;
}

// ---- per-thread counts ------------------------------------------------------------------------------------------------------------------
// Each thread on its own cache line, summed once per frame: shared counters cost about 45 ns per increment with four culling threads at once,
// against 4 ns alone (Skyrim).
enum Count : std::uint32_t {
    kFadeTested, kFadeHidden, kMeshTested, kMeshHidden, kVisibleSkipped, kUntested, kMovers, kExcludedShader,
    kBoxRegistered, kBoxEdge, kBoxNoModel, kBoxWaiting, kBoxInvalid, kBoxChanged, kHiddenReused, kNodesSettled, kCounts,
    // Taken on their own: sampled frames' time and calls through the hooks; the feed's dynamic tests (job threads of the engine's dynamic query) by buffer, the main
    // view's, the sun's and the rain's, each with its visible answers right after it; the tests passed on to Umbra's own test and those it found visible.
    kSeatTicks = kCounts, kSeatCalls, kFeedMainTests, kFeedMainVisible, kFeedSunTests, kFeedSunVisible, kFeedRainTests, kFeedRainVisible, kFeedOccluded,
    kUmbraTests, kUmbraVisible, kTallyCounts
};
struct alignas(64) Tally {
    std::array<std::atomic<std::uint32_t>, kTallyCounts> count{};
};
constexpr std::uint32_t kTallies = 64;

constexpr std::uint32_t kMaxMovers = reduce::kMaxExcluded;
constexpr std::uint32_t kMaxGridAge = 6;
// A result is used while the eye stays within the shift it was eroded for, whatever its age: these only bound how long that may go on. With passes every 2 frames while moving and a
// readback of 2 or 3, 6 is what keeps results usable; a still camera's passes come every iStillEvery frames.
constexpr std::uint64_t kMaxBoxAge = 6, kMaxStillBoxAge = 16;
constexpr float kMaxCameraJump = 2048.f;

// ---- the seat's state -------------------------------------------------------------------------------------------------------------------
struct AuditEntry {
    float center[3]{};
    float radius{0.f};
    std::uint32_t form{0};  // the owner's form id, or the chunk's cell
    std::uint32_t index{0};  // the chunk index + 1, 0 for none
    std::uint8_t culler{0};
};
struct AuditSlot {
    std::vector<AuditEntry> entries;
    std::array<float, 3> eye{};
    bool pending{false};
};
struct AuditWorst {
    std::uint32_t pixels{0};
    float distance{0.f};
    AuditEntry entry;
};

using FadeFn = std::uint64_t (*)(void*, void*, void*);
using MeshFn = std::uint64_t (*)(void*, void*, const void*, char, char, char, void*);
using FrameFn = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
using QueryFn = bool (*)();
using SetWantFn = std::uint64_t (*)(bool);
using CellLookupFn = void* (*)(std::uint32_t);
using ExtraLookupFn = void* (*)(void*, std::uint8_t);
using GeomUpdateFn = std::uint32_t (*)(void*, bool);
// iFeedMode. The register-argument hooks forward four raw registers, as the frame hooks do. DoQuery's 14 arguments as the og-a decompile has them: the visibility data, the
// camera, then for the main view, the sun and the rain each its id list (BSTArray<uint>*) and dynamic arena; the sun's on/off, light and distance; the rain's on/off,
// direction and distance.
using RegFn = std::uint64_t (*)(std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t);
using DoQueryFn = std::uint64_t (*)(void* visibility, void* camera, void* ids, void* arena, bool shadows, void* light, float shadowDistance, void* shadowIds, void* shadowArena,
                                    bool rain, const void* rainDirection, float rainDistance, void* rainIds, void* rainArena);
// Umbra's box test takes its flags as 32 bits (its entry: mov ebx, r9d); the result is passed on as wide, so nothing of either is cut off on the way through.
using TestAabbFn = std::uint32_t (*)(void* buffer, const float* lo, const float* hi, std::uint32_t flags, float* out);
using DynamicQueryFn = void (*)(void* visibility, void* camera, void* buffer, bool updateFade, void* arena, void* bounds);
using SwapTomesFn = std::uint64_t (*)(void*);
using SetSizeFn = bool (*)(void* array, std::uint32_t size);
using SpinLockFn = void (*)(void* lock, const char* name);
using BufferCtorFn = void* (*)(void*);
// BSMultiStreamInstanceTriShape::CullGroups(shape, culler, camera): its result in AL, true when a group is visible (AccumulatePassesFromArena tests AL).
using CullGroupsFn = std::uint64_t (*)(void*, void*, void*);

// The seat goes out of the game's code after this many frames in a row with nothing to cull (iSeatHook=1); while the yield gate probes, whose bursts come on a known
// schedule (the seat goes back in the frame before each), after this many.
constexpr std::uint32_t kSeatRestFrames = 16, kSeatRestFramesProbing = 2;

struct State {
    Settings settings;
    int mode{0};
    bool configured{false};
    std::array<ICuller*, 4> registered{};
    ICuller* culler{nullptr};
    ICuller::Needs needs;
    // Originals and engine calls, set when the hooks go in.
    std::uintptr_t origFade{0}, origMesh{0}, origAccum{0}, origPrePass{0};
    QueryFn previsEnabled{nullptr}, previsWanted{nullptr};
    SetWantFn previsSetWanted{nullptr};
    CellLookupFn cellLookup{nullptr};
    ExtraLookupFn extraLookup{nullptr};
    void** visCamera{nullptr};
    void** worldCamera{nullptr};
    const std::byte* renderer{nullptr};
    const std::byte* targets{nullptr};
    const float* fullNear{nullptr};  // DrawWorld::fFullNear and fFullFar, the world's viewport depth range (DrawWorld::Begin writes them each frame)
    const float* fullFar{nullptr};
    ID3D11DeviceContext* context{nullptr};
    const std::byte* graphicsState{nullptr};
    const void* waterRtti{nullptr};
    const void* skyRtti{nullptr};
    const void* triShapeRtti{nullptr};
    const void* meshLodRtti{nullptr};
    bool hooked{false};
    // This frame, for the seat: what every call reads, on a line of its own, written once a frame.
    alignas(64) std::atomic<bool> live{false};
    std::atomic<bool> sampling{false};
    std::atomic<const void*> camera{nullptr};
    std::atomic<std::uint32_t> frame{0};
    std::atomic<std::uint32_t> viewEpoch{0};
    std::atomic<const ChunkTable*> chunks{nullptr};
    std::unique_ptr<VerdictCache> visible;
    std::array<Tally, kTallies> tallies{};
    std::atomic<std::uint32_t> tallyThreads{0};
    std::array<std::uint32_t, kCounts> last{};
    // Moving references the main view's culling visited this frame.
    std::array<Mover, kMaxMovers> movers{};
    alignas(64) std::atomic<std::uint32_t> moverCount{0};
    std::atomic<float> eyeExempt{0.f};
    // Main thread.
    FrameView view;
    bool frameLive{false};
    Clock::time_point lastFrame{};
    FramePacer pacer;
    YieldGate gate;
    // The view the current epoch began with: an epoch ends when the camera has moved half a pixel from it.
    Mat4d epochView{};
    bool haveEpochView{false};
    // How the renderer writes depth, read from its own projection (CrossCheck); nothing culls until it is known.
    enum class Convention : std::uint8_t { Unknown, Standard, Reversed, Mismatch } convention{Convention::Unknown};
    std::uint32_t conventionTries{0}, conventionWaits{0};
    // The main depth, through our own view: another plugin may point the engine's view at something else.
    ID3D11Texture2D* depthTexture{nullptr};
    ID3D11ShaderResourceView* depthView{nullptr};
    D3D11_TEXTURE2D_DESC depthDesc{};
    std::uint32_t reported{0};
    bool checkedBound{false};
    // Costs. The seat's time from sampled frames, net of what timing a call costs; the rest per second.
    std::uint64_t tscOverhead{0};
    std::uint64_t seatTicks{0}, seatCalls{0}, restSeatTicks{0}, restSeatCalls{0};
    std::uint32_t sampledFrames{0}, restSampledFrames{0};
    bool sampledLast{false}, restedLast{false};
    double readbackMs{0.0}, captureMs{0.0}, safePointMs{0.0}, restMs{0.0};
    std::uint32_t restThisSecond{0}, depthThisSecond{0};
    std::atomic<std::uint64_t> gridMicros{0};
    std::atomic<std::uint32_t> gridBuilds{0};
    double gpuMs{0.0};
    std::uint32_t gpuSpans{0};
    GpuTimer gpuTimer;
    // Per second.
    SecondHistory history;
    Clock::time_point secondStart{};
    std::uint64_t secondIndex{0};
    std::uint64_t tscAtSecond{0};
    std::uint32_t framesThisSecond{0}, activeThisSecond{0};
    std::array<std::uint64_t, 3> lastTotals{};
    // The audit: the culls of the current audit frame (culling threads append, the render thread draws them after the world pass) and a ring.
    std::unique_ptr<AuditEntry[]> auditEntries;
    std::atomic<bool> auditing{false};
    std::atomic<std::uint32_t> auditCount{0};
    std::array<float, 3> auditEye{};
    AuditSlot auditSlots[kReadbackSlots];
    std::uint32_t auditNext{0};
    bool auditInitTried{false}, auditInitOk{false};
    AuditPass auditPass;
    std::vector<AuditWorst> auditWorst;
    Clock::time_point auditLogged{};
    // The exact audit: an audit frame's depth and culls, kept for the frame or two after it, drawn with the culler off.
    ExactSchedule exactSchedule;
    ExactSchedule::Frame exactOff{ExactSchedule::Frame::Normal};  // what this frame is: read after the world pass
    bool exactInitTried{false}, exactInitOk{false};
    ExactPass exactPass;
    FrameView exactView;
    std::array<float, 3> exactEye{};
    std::uint32_t exactWidth{0}, exactHeight{0};
    std::vector<AuditEntry> exactEntries;
    struct ExactSlot {
        std::vector<AuditEntry> entries;
        bool pending{false}, control{false};
    } exactSlots[kReadbackSlots];
    std::uint32_t exactNext{0};
    std::set<std::uint64_t> exactWrongIds;
    std::vector<AuditWorst> exactWorst;
    float exactLargestStill{0.f}, exactSmallestMoved{std::numeric_limits<float>::infinity()};
    Clock::time_point exactLogged{};
    // bVisShadowCompare: the engine's id lists, and the chunks of the attached cells as the last scan read them. Null: the mode is off, and nothing below is touched.
    std::unique_ptr<ShadowCompare> shadow;
    std::unique_ptr<PrevisDump> previsDump;  // sVisPrevisDumpFile
    const std::byte* feedMainData{nullptr};
    const std::byte* feedMainCount{nullptr};
    const std::byte* feedSunData{nullptr};
    const std::byte* feedSunCount{nullptr};
    std::vector<ShadowChunk> shadowChunks;
    // The chunk table's inputs (safe point).
    std::set<std::uint32_t> attachedCells;
    bool chunksDirty{false};
    std::uint32_t chunkTick{0};
    std::uint64_t chunkFingerprint{0};
    std::uint64_t chunkCount{0};
    std::deque<std::unique_ptr<const ChunkTable>> chunkTables;
    // The chunk walk per cell, kept while the cell's preCombined array is the same (address, size, node pointers): the walk's virtual call a node is paid once a cell.
    struct CellWalk {
        const void* array{nullptr};
        std::uint32_t size{0}, scan{0};
        std::uint64_t pointers{0};
        std::vector<ChunkTable::Entry> entries;
        std::vector<Bound> bounds;
        bool settled{false};
    };
    std::unordered_map<std::uint32_t, CellWalk> cellWalks;
    std::uint32_t scanCount{0};
    // Our own time on the main thread: summed over a frame (the safe point opens one), the worst frame and the worst single span of each second, and the
    // per-second lines. Job threads: the slowest seat call (sampled frames) and the slowest feed hook call, in TSC ticks, taken each second.
    struct Stall {
        std::uint64_t frameMicros{0}, secondFrame{0}, secondSpan{0}, worstShown{0}, switchSecond{0}, switchShown{0};
        std::uint8_t secondSpot{0};
        std::deque<std::string> lines;
    } stall;
    // iFeedDynamicOcclusion=1: the dynamic objects the frustum passes, against our own Hi-Z of what stands still. After the world pass the depth is reduced to a grid
    // with every larger dynamic box of the frame cut out (CutMovers), read back a frame or two later; each frame's Replace builds a pyramid for its camera from the
    // newest grid, and TestAabbThunk asks it. No grid, no pyramid: visible.
    struct FeedDepth {
        ReducePass pass;
        bool initTried{false};
        struct Slot {
            std::uint64_t frame{0};
            Mat4d exact{};
            std::array<float, 3> eye{};
            bool pending{false};
        } slots[kReadbackSlots];
        std::uint64_t captures{0}, frame{0}, lastCapture{0}, gridFrame{0};
        Grid grid;
        std::array<float, 3> gridEye{};
        bool haveGrid{false}, replaced{false}, audit{false}, calibrated{false};
        Pyramid pyramid;
        FrameView view;
        void* camera{nullptr};
        // The boxes tested this frame and the frame before, by their exact bounds: one that was there before has not moved and stays an occluder.
        static constexpr std::uint32_t kSeenSlots = 1u << 15, kMoverPool = 1024;
        std::unique_ptr<std::atomic<std::uint64_t>[]> seen[2]{std::unique_ptr<std::atomic<std::uint64_t>[]>(new std::atomic<std::uint64_t>[kSeenSlots]()),
                                                              std::unique_ptr<std::atomic<std::uint64_t>[]>(new std::atomic<std::uint64_t>[kSeenSlots]())};
        std::uint32_t current{0};
        // What moved this frame (cut out of its depth), merged down to the reduce's limit at the capture.
        std::array<Mover, kMoverPool> pool{};
        std::atomic<std::uint32_t> poolCount{0};
        // The helper building the pyramid: kicked with the frame's camera, waited for (bounded) in Replace. Under mutex: the job, the grid while it builds.
        std::mutex mutex;
        std::condition_variable wake;
        bool jobPending{false}, jobBusy{false}, helper{false};
        Mat4d jobClip{};
        DepthModel jobDepth;
        std::array<float, 3> jobEye{};
        feed::Planes jobPlanes;
        std::uint64_t jobFrame{0}, builtFrame{0};
        Grid nextGrid;
    } feedDepth;
    std::atomic<const Pyramid*> dynamicPyramid{nullptr};
    bool feedOcclusion{false};
    // sCellPolicyFile: the policy, the switch, what runs now (read by LaunchQuery's thread).
    bool policyOn{false};
    feed::CellPolicy policy;
    feed::PolicySwitch policySwitch;
    std::atomic<std::uint8_t> policyRun{static_cast<std::uint8_t>(feed::CellRun::Feed)};
    std::atomic<std::uint64_t> seatCallWorst{0}, hookCallWorst{0};
    std::uint64_t seatCallShown{0}, hookCallShown{0};
    // iSeatHook=1: the gate in front of the fade node hook, the switch that takes the hook out of the code, and what decides it at the safe point.
    KeyGate seatGate;
    EntrySwitch seatSwitch;
    std::uintptr_t addP1{0};
    GeomUpdateFn geomUpdate{nullptr};
    bool seatGated{false}, seatSwitchable{false}, seatOut{false}, seatWanted{false};
    std::uint32_t restRun{0};
    // [SizeCull] (SizeCullEngine.h): AddP1 behind a key gate of its own on the group's camera, or asked from MeshThunk when the seat hooks AddP1 (iSeatHook=0); the camera
    // its gate lets through this frame (null: none).
    KeyGate sizeGate;
    std::uintptr_t origSize{0}, origCullGroups{0};
    bool sizeHooked{false}, sizeInMesh{false};
    std::atomic<const void*> sizeCamera{nullptr};
    // iFeedMode (see the feed below). Main thread unless marked.
    int feedMode{0};
    bool fed{false};
    std::uintptr_t origLaunch{0}, origDoQuery{0}, origIdMap{0}, origTestAabb{0};
    DynamicQueryFn dynamicQuery{nullptr};
    SwapTomesFn swapTomes{nullptr};
    SetSizeFn setSize{nullptr};
    SpinLockFn spinLock{nullptr};
    BufferCtorFn bufferCtor{nullptr};
    std::byte* idMap{nullptr};
    std::byte* idMapLock{nullptr};
    // Three blocks the engine's dynamic query takes for Umbra occlusion buffers. Invalid ones: Umbra's own test answers every box visible; TestAabbThunk answers them instead.
    std::unique_ptr<std::byte[]> fakeMemory;
    void* fakeMain{nullptr};
    void* fakeShadow{nullptr};
    void* fakeRain{nullptr};
    // What TestAabbThunk answers with: written on the main thread before each dynamic query, read by the query's jobs.
    feed::Planes dynamicPlanes, shadowPlanes;
    std::array<float, 3> rainEye{};
    float shadowRange{0.f}, rainRange{0.f};
    // The sun's sweep this frame (when DoUmbraQuery handed a usable direction), how far a shadow may run, and the smallest caster kept (fFeedShadowMinRatio).
    feed::Sweep shadowSweep;
    bool shadowSwept{false};
    float shadowMaxLength{0.f}, shadowMinRatio{0.f};
    std::uint32_t sweepLogged{0};  // bit 0: told the sun's casters are swept, bit 1: told they are not
    // The static set: read at the safe point (or in the frame when the log ran out), used by DoQuery. nextSet: the read under way, then swapped in.
    feed::StaticSet staticSet, nextSet;
    std::uint64_t setGeneration{0};
    std::uint32_t refreshPhase{0};
    std::uint64_t setMark{0}, setChanges{0}, setChunkFingerprint{0}, setIdsShown{0}, setWorstShown{0}, lastChanges{0};
    std::uint32_t setAge{0}, setQuickReads{0}, quietSafePoints{0};
    bool setRead{false}, idMapWarned{false};
    bool idMapUnreadable{false};  // the id map failed its checks: not read again, and the feed does not answer, until the next load
    // The id map's and the callback map's entry arrays the system said can be read (IsReadable, asked with the map's lock let go): asked again only for another array
    // or capacity, and after a load.
    struct MapSeen {
        const std::byte* entries{nullptr};
        std::uint32_t capacity{0};
    } idMapSeen, callbackMapSeen;
    // Two short spans of the sun's part, summed in nanoseconds and handed to their counters in whole microseconds: reading the direction, writing the id list.
    std::uint64_t sunReadNanos{0}, shadowWriteNanos{0};
    // What each slot of the engine's id map held at the last read, and its row in the set (the next read compares in slot order); the slot of each row added.
    struct SlotSeen {
        std::uint32_t id{0};
        std::int32_t row{-1};
        const void* node{nullptr};
    };
    std::vector<SlotSeen> slotSeen;
    std::vector<std::uint32_t> rowSlot;
    std::vector<std::int32_t> rowOld;  // the old row of each row added, -1 for a new one
    // The landscape's ids in the set (its rows with a visibility callback; self-check), and whether the feed may answer: an exterior with no landscape in the set would
    // lose its ground.
    std::vector<std::uint32_t> landIds;
    std::uint64_t landShown{0}, censusFingerprint{0};
    std::uint32_t censusCount{0};
    std::atomic<bool> feedTerrainOk{true};
    int terrainState{-1};  // in exteriors at the last safe point: 1 the feed may answer, 0 it stands down, -1 not known yet (logged when it changes)
    std::uint32_t terrainLogged{0};
    // BSPreCulledObjects' visibility callbacks: their lock, the callback-by-id map and the tracked-id set (as the engine passes them), CallVisibilityCallbacks' original;
    // the ids with a callback at the last set read.
    std::byte* callbackLock{nullptr};
    const std::byte* callbackMap{nullptr};
    const std::byte* trackedIds{nullptr};
    std::uintptr_t origCallbacks{0};
    feed::CallbackIds callbackIds;
    bool callbacksWarned{false};
    std::atomic<bool> lastQueryFed{false};  // the frame's DoQuery was ours (DoQueryThunk; read by CallbacksThunk, both on the frame's thread)
    // Id map entries in use without a node at the last read (the first kNullNodesListed listed for the census), and the gauges' last values.
    std::vector<std::uint32_t> nullNodeIds;
    std::uint32_t nullNodeRows{0};
    std::uint64_t callbackShown{0}, callbackNoRowShown{0}, nullNodeShown{0};
    // Table format 2: each reference row's match in its owner cell's manifest (made at the safe point, kept while the node and the manifests stay).
    struct RefMatch {
        const void* node{nullptr};
        std::uint64_t key{0};
        std::uint32_t owner{0};
        std::int32_t index{-1};
    };
    std::unordered_map<std::uint32_t, RefMatch> refMatches;
    std::uint64_t refMatchesKey{0};
    // The attached exterior cells by grid square (the scan's), for a reference's owner cell.
    std::unordered_map<std::uint64_t, std::uint32_t> gridCells;
    bool atSafePoint{false};
    const ChunkTable* setChunkTable{nullptr};
    // The main list: chunk rows resolved once to the answering table's bits, and what last frame's list was made from (an unmoved camera reuses it).
    std::vector<std::int32_t> chunkBits;
    std::uint64_t bitsKey{0}, bitsSet{~std::uint64_t{0}};
    feed::Planes lastMainPlanes;
    std::uint64_t lastMainKey{0}, lastMainSet{~std::uint64_t{0}};
    std::int32_t lastMainSlot{-2};
    bool lastMainValid{false}, lastMainAnswered{false};
    feed::MainCounts lastMainCounts;
    // The sun's static casters, built for a camera pose and a sun and reused while both stay within kCaster* of them (the planes they were built with are
    // widened for exactly that).
    struct CasterCache {
        bool valid{false};
        std::array<float, 3> eye{};
        float forward[3]{}, up[3]{}, sun[3]{};
        Frustum frustum{};
        float farDistance{0.f};
        std::uint64_t set{0};
        std::vector<std::uint32_t> ids;
    } casters;
    std::uint64_t castersWorstShown{0};
    feed::IdLog idLog;                          // any thread
    std::atomic<std::uint64_t> idMapChanges{0};  // any thread
    std::atomic<bool> feedReady{false};         // read by LaunchQuery's thread
    std::atomic<bool> launchSkipped{false};     // LaunchQuery's thread to DoQuery's
    std::atomic<std::uint32_t> doQueryThread{0};
    bool doQueryWarned{false};
    std::uint32_t feedFrame{0};
    std::vector<std::uint32_t> mainIds, shadowIdsOut, rainIdsOut, logIds, staleIds, twinScratch;
    // iFeedMode=1: previs id -> our chunk id and its live bound, from the chunk scan.
    std::vector<ShadowChunk> filterChunks;
    feed::IdIndex filterIndex;
    feed::FeedSecond feedSecond;
    feed::FeedHistory feedHistory;
    Clock::time_point feedSecondStart{};
};

State& S() {
    static auto* state = new State;  // never destroyed: the helper thread and engine threads may read it until the process ends
    return *state;
}

Tally& OwnTally() {
    thread_local Tally* own = &S().tallies[S().tallyThreads.fetch_add(1, relaxed) % kTallies];
    return *own;
}
// Only this thread writes its tally; a Take racing with it can carry one count into the next frame.
void Bump(Count c) noexcept {
    auto& v = OwnTally().count[c];
    v.store(v.load(relaxed) + 1, relaxed);
}
void BumpBy(Count c, std::uint32_t n) noexcept {
    auto& v = OwnTally().count[c];
    v.store(v.load(relaxed) + n, relaxed);
}
std::uint32_t Take(Count c) noexcept {
    auto& s = S();
    const std::uint32_t used = std::min(s.tallyThreads.load(relaxed), kTallies);
    std::uint32_t sum = 0;
    for (std::uint32_t i = 0; i < used; ++i) sum += s.tallies[i].count[c].exchange(0, relaxed);
    return sum;
}

// Problems, each logged once.
enum Problem : std::uint32_t {
    kNoTexture = 1u << 0, kMultisampled = 1u << 1, kTextureArray = 1u << 2, kNotReadable = 1u << 3, kFormat = 1u << 4, kViewFailed = 1u << 5, kResolution = 1u << 6,
    kNoProjection = 1u << 7, kBoxTarget = 1u << 8, kDepthRange = 1u << 9,
};
bool FirstTime(Problem problem) noexcept {
    auto& s = S();
    if (s.reported & problem) return false;
    s.reported |= problem;
    return true;
}

// ---- the camera -------------------------------------------------------------------------------------------------------------------------
Frustum ReadFrustum(const void* camera) noexcept {
    Frustum f;
    const auto* at = static_cast<const std::byte*>(camera) + layout::kCameraFrustum;
    std::memcpy(&f.left, at + 0x00, 4);
    std::memcpy(&f.right, at + 0x04, 4);
    std::memcpy(&f.top, at + 0x08, 4);
    std::memcpy(&f.bottom, at + 0x0C, 4);
    std::memcpy(&f.nearPlane, at + 0x10, 4);
    std::memcpy(&f.farPlane, at + 0x14, 4);
    f.ortho = Read<std::uint8_t>(at, 0x18) != 0;
    return f;
}

std::array<float, 3> ReadEye(const void* camera) noexcept {
    std::array<float, 3> eye;
    std::memcpy(eye.data(), static_cast<const std::byte*>(camera) + layout::kWorldTranslate, 12);
    return eye;
}

// The world rotation with the local axes as its columns: r[i][j] is the world component i of local axis j.
void ReadRotation(const void* object, float r[3][3]) noexcept {
    const auto* at = static_cast<const std::byte*>(object) + layout::kWorldRotate;
    float rows[3][3];
    for (int i = 0; i < 3; ++i) std::memcpy(rows[i], at + static_cast<std::size_t>(i) * layout::kRotateRowStride, 12);
    boxes::AxesFromRows(rows, r);
}

// The camera's local-to-world in double from its float pose (a float widens to double without rounding).
Mat4d CameraWorldExact(const void* camera) noexcept {
    Mat4d out;
    float r[3][3], t[3];
    ReadRotation(camera, r);
    std::memcpy(t, static_cast<const std::byte*>(camera) + layout::kWorldTranslate, 12);
    const double scale = Read<float>(camera, layout::kWorldScale);
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) out.m[i][j] = double(r[i][j]) * scale;
        out.m[i][3] = t[i];
    }
    out.m[3][3] = 1.0;
    return out;
}

bool BuildView(const void* camera, FrameView& view) noexcept {
    view.frustum = ReadFrustum(camera);
    Mat4d cameraToClip, inverse;
    if (!CameraToClip(view.frustum, cameraToClip) || !Invert(CameraWorldExact(camera), inverse)) return false;
    view.worldToClip = Multiply(cameraToClip, inverse);
    view.depth = DepthModel{static_cast<float>(cameraToClip.m[2][0]), static_cast<float>(cameraToClip.m[2][3])};
    view.eye = ReadEye(camera);
    return true;
}

// The renderer's own data for this camera: the entry of BSGraphics::State's camera cache.
const std::byte* CameraEntry(const void* camera) noexcept {
    auto& s = S();
    if (!s.graphicsState) return nullptr;
    const auto* data = Read<const std::byte*>(s.graphicsState, layout::kStateCameraCache);
    const auto size = Read<std::uint32_t>(s.graphicsState, layout::kStateCameraCacheSize);
    for (std::uint32_t i = 0; data && i < size && i < 64; ++i) {
        const auto* entry = data + std::size_t(layout::kCameraEntryStride) * i;
        if (Read<const void*>(entry, layout::kEntryCamera) == camera) return entry;
    }
    return nullptr;
}

// The renderer's eye relative to posAdjust: the point its projection takes to clip x = y = w = 0. posAdjust is usually the eye; in some cells the
// matrix carries the eye's translation itself (Skyrim).
bool ProjectionCentre(const Mat4& m, float out[3]) noexcept {
    constexpr int kRows[3] = {0, 1, 3};
    double a[3][3], b[3];
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) a[i][j] = m.m[kRows[i]][j];
        b[i] = -double(m.m[kRows[i]][3]);
    }
    const auto det = [](const double c[3][3]) {
        return c[0][0] * (c[1][1] * c[2][2] - c[1][2] * c[2][1]) - c[0][1] * (c[1][0] * c[2][2] - c[1][2] * c[2][0]) + c[0][2] * (c[1][0] * c[2][1] - c[1][1] * c[2][0]);
    };
    const double d = det(a);
    if (!(std::abs(d) > 1e-9)) return false;
    for (int k = 0; k < 3; ++k) {
        double c[3][3];
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) c[i][j] = j == k ? b[i] : a[i][j];
        out[k] = static_cast<float>(det(c) / d);
    }
    return true;
}

// Once: read the depth convention by comparing the renderer's projection for this camera with ours, at the pose the renderer last drew (a frame
// behind while the player moves), both relative to posAdjust. A pose within 512 units and about 6 degrees on every axis is this camera. Screen x and
// y must then agree, or the entry holds another camera's data and the next frame tries again; depth agrees as z (standard) or 1 - z (reversed), or
// matches neither and the culler stays off. A mismatch counts only with the camera standing still. Lesson: reversed depth read as standard counted every occluder beyond ~20 units as far and could hide visible objects.
void CrossCheck(const void* camera, const FrameView& view) noexcept {
    constexpr std::uint32_t kWaitReport = 600, kTries = 600;
    constexpr float kAgree = 0.02f;
    auto& s = S();
    const auto* entry = CameraEntry(camera);
    if (!entry) {
        if (++s.conventionWaits == kWaitReport) Log().Info("[Cull] calibration waiting: for {} frames the renderer's camera cache did not hold the main camera", kWaitReport);
        return;
    }
    Mat4 engineRows;
    std::memcpy(engineRows.m, entry + layout::kEntryViewProjUnjittered, sizeof(engineRows.m));
    const Mat4 renderer = Transpose(engineRows);
    float centre[3];
    if (!ProjectionCentre(renderer, centre)) return;
    float axes[3][3];  // forward, up, right: the camera's rotation columns
    std::memcpy(axes[0], entry + layout::kEntryForward, 12);
    std::memcpy(axes[1], entry + layout::kEntryUp, 12);
    std::memcpy(axes[2], entry + layout::kEntryRight, 12);
    float adjust[3];
    std::memcpy(adjust, entry + layout::kEntryPosAdjust, 12);
    float r[3][3];
    ReadRotation(camera, r);
    const auto eye = ReadEye(camera);
    const float dx = adjust[0] + centre[0] - eye[0], dy = adjust[1] + centre[1] - eye[1], dz = adjust[2] + centre[2] - eye[2];
    float aligned = 1.f;
    for (int c = 0; c < 3; ++c) aligned = std::min(aligned, axes[c][0] * r[0][c] + axes[c][1] * r[1][c] + axes[c][2] * r[2][c]);
    if (!(dx * dx + dy * dy + dz * dz <= 512.f * 512.f) || !(aligned >= 0.995f)) {
        if (++s.conventionWaits == kWaitReport)
            Log().Info("[Cull] calibration waiting: for {} frames the renderer's view was not the main camera's (last {:.0f} units and {:.4f} axis agreement away)", kWaitReport,
                       std::sqrt(dx * dx + dy * dy + dz * dz), aligned);
        return;
    }
    const bool still = std::abs(dx) <= 1.f && std::abs(dy) <= 1.f && std::abs(dz) <= 1.f && aligned >= 1.f - 1e-6f;
    float rotation[3][3];
    for (int i = 0; i < 3; ++i)
        for (int c = 0; c < 3; ++c) rotation[i][c] = axes[c][i];
    Mat4 inverse;
    if (!Invert(FromTransform(rotation, 1.f, centre), inverse)) return;
    Mat4d cameraToClip;
    if (!CameraToClip(view.frustum, cameraToClip)) return;
    const Mat4 ours = Multiply(ToFloat(cameraToClip), inverse);
    float screen = 0.f, standard = 0.f, reversed = 0.f;
    const auto apply = [](const Mat4& m, const float p[3], float out[4]) {
        for (int row = 0; row < 4; ++row) out[row] = m.m[row][0] * p[0] + m.m[row][1] * p[1] + m.m[row][2] * p[2] + m.m[row][3];
    };
    for (int i = 0; i < 8; ++i) {
        const float d = 500.f + static_cast<float>(i) * 1500.f, side = (i % 2 ? 1.f : -1.f) * 0.3f * d, up = static_cast<float>(i % 3 - 1) * 0.2f * d;
        float point[3];
        for (int k = 0; k < 3; ++k) point[k] = centre[k] + axes[0][k] * d + axes[2][k] * side + axes[1][k] * up;
        float a[4], b[4];
        apply(ours, point, a);
        apply(renderer, point, b);
        for (int c = 0; c < 2; ++c) screen = std::max(screen, std::abs(a[c] / a[3] - b[c] / b[3]));
        standard = std::max(standard, std::abs(a[2] / a[3] - b[2] / b[3]));
        reversed = std::max(reversed, std::abs(1.f - a[2] / a[3] - b[2] / b[3]));
    }
    const bool depthAgrees = standard <= kAgree || reversed <= kAgree;
    if (!(screen <= kAgree) || (!depthAgrees && !still)) {
        if (!still) {
            if (++s.conventionWaits == kWaitReport)
                Log().Info("[Cull] calibration waiting: for {} frames the renderer's projection differed by {:.2e} on screen and {:.2e} in depth (camera moving)", kWaitReport, screen, std::min(standard, reversed));
            return;
        }
        if (++s.conventionTries == kTries) {
            s.convention = State::Convention::Mismatch;
            Log().Warn("[Cull] the culler stays off: for {} frames the renderer's projection did not match the main camera's on screen (by {:.2e} in NDC)", kTries, screen);
        }
        return;
    }
    s.convention = standard <= kAgree ? State::Convention::Standard : reversed <= kAgree ? State::Convention::Reversed : State::Convention::Mismatch;
    if (s.convention == State::Convention::Mismatch)
        Log().Warn("[Cull] the culler stays off: the renderer's depth is neither standard nor reversed (near {:.1f}, far {:.0f}; differs by {:.2e} from standard and {:.2e} from reversed)",
                   view.frustum.nearPlane, view.frustum.farPlane, standard, reversed);
    else
        Log().Info("[Cull] projection from the camera frustum (near {:.1f}, far {:.0f}); the renderer agrees to {:.2e} in NDC with {} depth, eye {:.1f} units from posAdjust",
                   view.frustum.nearPlane, view.frustum.farPlane, std::max(screen, std::min(standard, reversed)), s.convention == State::Convention::Reversed ? "reversed" : "standard",
                   std::sqrt(centre[0] * centre[0] + centre[1] * centre[1] + centre[2] * centre[2]));
}

// ---- the main depth ---------------------------------------------------------------------------------------------------------------------
// Our own view of the main depth texture, or null when it is unusable this frame. The texture is validated once per texture object.
ID3D11ShaderResourceView* DepthView(ID3D11Device* device, ID3D11Texture2D* texture) noexcept {
    auto& s = S();
    if (!texture) {
        if (FirstTime(kNoTexture)) Log().Warn("[Cull] no capture: the main depth has no texture");
        return nullptr;
    }
    if (texture == s.depthTexture) return s.depthView;
    Drop(s.depthView);
    Drop(s.depthTexture);
    texture->AddRef();
    s.depthTexture = texture;
    texture->GetDesc(&s.depthDesc);
    const auto& d = s.depthDesc;
    const auto refuse = [&](Problem problem, const char* why) -> ID3D11ShaderResourceView* {
        if (FirstTime(problem)) Log().Warn("[Cull] no capture: the main depth ({}x{}, format {}, {} samples, {} slices) {}", d.Width, d.Height, static_cast<std::uint32_t>(d.Format), d.SampleDesc.Count, d.ArraySize, why);
        return nullptr;
    };
    if (d.SampleDesc.Count > 1) return refuse(kMultisampled, "is multisampled");
    if (d.ArraySize != 1) return refuse(kTextureArray, "is a texture array");
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) return refuse(kNotReadable, "cannot be read by shaders");
    const auto format = DepthViewFormat(d.Format);
    if (format == DXGI_FORMAT_UNKNOWN) return refuse(kFormat, "is not a depth format");
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = format;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MostDetailedMip = 0;
    view.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateShaderResourceView(texture, &view, &s.depthView))) {
        s.depthView = nullptr;
        return refuse(kViewFailed, "gave no shader view");
    }
    Log().Info("[Cull] reading the {}x{} main depth (format {}) through our own view (format {})", d.Width, d.Height, static_cast<std::uint32_t>(d.Format), static_cast<std::uint32_t>(format));
    return s.depthView;
}

bool CurrentDepth(DepthPass& pass) noexcept {
    auto& s = S();
    const auto* renderer = s.renderer;
    if (!renderer || !s.targets) return false;
    auto* device = Read<ID3D11Device*>(renderer, layout::kRendererDevice);
    if (!device) return false;
    if (!s.context) {
        // The device's one immediate context: the world pass's own on the main thread (Renderer::SetContext hands the main context to a thread without a deferred one).
        device->GetImmediateContext(&s.context);
        if (s.context) s.context->Release();  // the device holds it
    }
    const auto index = Read<std::int32_t>(s.targets, layout::kTargetsDepthIds + static_cast<std::size_t>(layout::kWorldDepthId) * 4);
    if (index < 0 || static_cast<std::size_t>(index) >= layout::kDepthTargets) {
        if (FirstTime(kNoTexture)) Log().Warn("[Cull] no capture: the world's depth target maps to renderer index {}", index);
        return false;
    }
    auto* texture = Read<ID3D11Texture2D*>(renderer, layout::kRendererDepthTargets + layout::kDepthTargetStride * static_cast<std::size_t>(index));
    auto* context = s.context;
    if (!context) return false;
    auto* view = DepthView(device, texture);
    if (!view) return false;
    if (!s.checkedBound) {
        // Evidence for the lab, once: what is bound for output when the world pass returns, against what is read.
        s.checkedBound = true;
        ID3D11DepthStencilView* bound{};
        context->OMGetRenderTargets(0, nullptr, &bound);
        ID3D11Resource* resource{};
        if (bound) bound->GetResource(&resource);
        Log().Info("[Cull] world depth: renderer index {}, texture {} the depth target bound after the world pass", index,
                   !bound ? "with none" : resource == texture ? "is" : "is NOT");
        if (resource) resource->Release();
        if (bound) bound->Release();
    }
    const float widthRatio = s.targets ? Read<float>(s.targets, layout::kTargetsWidthRatio) : 1.f;
    const float heightRatio = s.targets ? Read<float>(s.targets, layout::kTargetsHeightRatio) : 1.f;
    reduce::Area area;
    if (!reduce::RenderedArea(s.depthDesc.Width, s.depthDesc.Height, widthRatio, heightRatio, area)) {
        if (FirstTime(kResolution)) Log().Warn("[Cull] no capture: dynamic-resolution ratios {} x {} give no usable area of the {}x{} depth", widthRatio, heightRatio, s.depthDesc.Width, s.depthDesc.Height);
        return false;
    }
    pass.device = device;
    pass.context = context;
    pass.depthView = view;
    pass.areaWidth = area.width;
    pass.areaHeight = area.height;
    return true;
}

reduce::Area AreaOf(const DepthPass& pass) noexcept {
    reduce::Area area;
    area.width = pass.areaWidth;
    area.height = pass.areaHeight;
    return area;
}

std::span<const Mover> FrameMovers() noexcept {
    auto& s = S();
    return {s.movers.data(), std::min(s.moverCount.load(relaxed), kMaxMovers)};
}

// ---- iCullMode 1: the sphere test -------------------------------------------------------------------------------------------------------
// After the world pass a compute shader reduces the depth to a small grid of farthest depths, read back a frame or two later without stalling.
// Before the next frame's culling, the newest grid is reprojected into the current camera and turned into a max pyramid on a helper thread (plain
// data only). A sphere is hidden when the pyramid proves it.
class SphereCuller final : public ICuller {
public:
    const char* Name() const noexcept override { return "sphere Hi-Z"; }
    Needs GetNeeds() const noexcept override {
        const auto& settings = S().settings;
        Needs needs;
        needs.meshes = settings.cullMeshes;
        needs.depth = true;
        needs.visibleRetest = static_cast<std::uint32_t>(settings.cullVisibleRetest);
        needs.hiddenRetest = static_cast<std::uint32_t>(settings.cullHiddenRetest);
        return needs;
    }

    bool DepthDue() const noexcept override { return depthDue_; }

    bool BeginFrame(const FrameView& view) override {
        auto& s = S();
        ++frame_;
        depthDue_ = frame_ - lastCapture_ >= static_cast<std::uint64_t>(view.still ? s.settings.cullStillEvery : s.settings.cullMovingEvery);
        // The same camera as the pyramid in use: it stays right until a newer depth is in, and nothing has to be built or waited for.
        bool reusable = false;
        {
            std::scoped_lock lock(jobMutex_);
            jobFrame_ = frame_;
            reusable = active_.load(std::memory_order_relaxed) && view.still && pyramidEpoch_ == view.epoch && frame_ - pyramidFrame_ <= kMaxStillReuse;
            if (!reusable) active_.store(nullptr, std::memory_order_release);
        }
        // The helper still builds from the grid: leave it alone and cull nothing this frame. Its late pyramid is counted once, by the helper when it is done (gridLate).
        if (busy_.load(std::memory_order_acquire)) return true;
        if (!helperStarted_) {
            helperStarted_ = true;
            std::thread([this] { Helper(); }).detach();
        }
        bool fresh = false;
        // The newest finished readback, older ones dropped with it.
        if (pass_.Ready()) {
            for (std::uint32_t k = 1; k <= kReadbackSlots && captures_ >= k; ++k) {
                const auto index = static_cast<std::uint32_t>((captures_ - k) % kReadbackSlots);
                auto& slot = slots_[index];
                if (!slot.pending) continue;
                if (frame_ - slot.frame > kMaxGridAge) {
                    slot.pending = false;
                    continue;
                }
                const auto read = pass_.TryRead(index, grid_.depth);
                if (read == ReadResult::NotYet) continue;
                if (read == ReadResult::Failed) {
                    slot.pending = false;
                    continue;
                }
                grid_.width = pass_.Width();
                grid_.height = pass_.Height();
                grid_.captured = slot.exact;
                gridEye_ = slot.eye;
                gridFrame_ = slot.frame;
                haveGrid_ = true;
                fresh = true;
                Stats().Add(Counter::CullReadbacks);
                for (auto& other : slots_)
                    if (other.frame <= slot.frame) other.pending = false;
                break;
            }
        }
        if (!haveGrid_) return true;
        if (reusable && !fresh) return true;
        if (frame_ - gridFrame_ > kMaxGridAge) {
            Stats().Add(Counter::CullGridStale);
            return true;
        }
        if (!EyeWithin(view.eye, gridEye_, kMaxCameraJump)) {  // a teleport or a load
            Stats().Add(Counter::CullGridJump);
            return true;
        }
        // Never the pyramid the culling threads may be reading: a kept one stays in use while this one is built, and a build that came too late to publish leaves the turn on the kept one.
        if (&pyramids_[next_] == active_.load(std::memory_order_acquire)) next_ ^= 1;
        {
            std::scoped_lock lock(jobMutex_);
            job_.current = view.worldToClip;
            job_.depth = view.depth;
            job_.eye = view.eye;
            job_.frame = frame_;
            job_.epoch = view.epoch;
            job_.target = &pyramids_[next_];
            job_.nearExempt = static_cast<float>(s.settings.cullNearExempt);
            jobPending_ = true;
            busy_.store(true, std::memory_order_release);
            waitDeadline_.store((Clock::now() + std::chrono::microseconds(s.settings.cullWaitMicros)).time_since_epoch().count(), relaxed);
        }
        jobReady_.notify_one();
        next_ ^= 1;
        return true;
    }

    Verdict TestFade(const FadeCandidate& c) noexcept override { return Test(c.bound); }
    Verdict TestMesh(const MeshCandidate& c) noexcept override { return Test(c.bound); }

    void AfterDepth(const FrameView& view, const DepthPass& pass) override {
        auto& s = S();
        auto* context = static_cast<ID3D11DeviceContext*>(pass.context);
        if (!initTried_) {
            initTried_ = true;
            const auto width = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(s.settings.cullGridWidth) & ~7u, 16u, 1024u);
            std::string error;
            if (!pass_.Init(static_cast<ID3D11Device*>(pass.device), context, width, width / 2, error)) Faults().Fault(Feature::Cull, "the sphere test's GPU resources: " + error);
            else Log().Info("[Cull] sphere test ready: {}x{} grid, {} readback slots", width, width / 2, kReadbackSlots);
        }
        if (!pass_.Ready()) return;
        auto params = reduce::MakeParams(AreaOf(pass), pass_.Width(), pass_.Height(), view.depth.Ndc(static_cast<float>(s.settings.cullNearExempt)), view.reversedDepth, view.depthMin);
        if (s.settings.cullExcludeMoving &&
            !CutMovers(params, FrameMovers(), ToFloat(view.worldToClip), view.eye, static_cast<float>(s.settings.cullNearExempt), s.eyeExempt.load(relaxed), view.depth)) {
            Stats().Add(Counter::CullCapturesSkipped);
            return;
        }
        const auto index = static_cast<std::uint32_t>(captures_ % kReadbackSlots);
        pass_.Run(static_cast<ID3D11ShaderResourceView*>(pass.depthView), params, index);
        auto& slot = slots_[index];
        slot.frame = frame_;
        slot.exact = view.worldToClip;
        slot.eye = view.eye;
        slot.pending = true;
        ++captures_;
        lastCapture_ = frame_;
        Stats().Add(Counter::CullCaptures);
    }

    void Reset() noexcept override {
        active_.store(nullptr, std::memory_order_release);
        haveGrid_ = false;
        for (auto& slot : slots_) slot.pending = false;
    }

    void SkipFrame() noexcept override {
        ++frame_;
        std::scoped_lock lock(jobMutex_);
        jobFrame_ = frame_;
        active_.store(nullptr, std::memory_order_release);
    }

private:
    struct Slot {
        std::uint64_t frame{0};
        Mat4d exact{};
        std::array<float, 3> eye{};
        bool pending{false};
    };
    struct Job {
        Mat4d current{};
        DepthModel depth;
        std::array<float, 3> eye{};
        std::uint64_t frame{0};
        std::uint32_t epoch{0};
        Pyramid* target{nullptr};
        float nearExempt{64.f};
    };
    // How long a still camera may keep a pyramid while no newer depth comes in.
    static constexpr std::uint64_t kMaxStillReuse = 16;

    // This frame's pyramid, waiting for the helper until the frame's deadline when it is still being built: at a few hundred frames per second the
    // engine finished culling before the pyramid was published and Hi-Z tested nothing (Skyrim, 131,584 pyramids built, none used).
    const Pyramid* FramePyramid() noexcept {
        const auto* pyramid = active_.load(std::memory_order_acquire);
        if (pyramid || !busy_.load(std::memory_order_acquire)) return pyramid;
        const std::int64_t deadline = waitDeadline_.load(relaxed);
        if (Clock::now().time_since_epoch().count() >= deadline) return nullptr;
        for (std::uint32_t spin = 0;; ++spin) {
            if ((pyramid = active_.load(std::memory_order_acquire)) || !busy_.load(std::memory_order_acquire)) return pyramid;
            if ((spin & 63) == 0 && Clock::now().time_since_epoch().count() >= deadline) return nullptr;
            _mm_pause();
        }
    }

    Verdict Test(const Bound& bound) noexcept {
        const auto* pyramid = FramePyramid();
        if (!pyramid) {
            Bump(kUntested);
            return Verdict::Untested;
        }
        return pyramid->Occluded(bound.center, bound.radius) ? Verdict::Hidden : Verdict::Visible;
    }

    void Helper() noexcept {
        auto& s = S();
        while (true) {
            Job job;
            {
                std::unique_lock lock(jobMutex_);
                jobReady_.wait(lock, [&] { return jobPending_; });
                job = job_;
                jobPending_ = false;
            }
            const auto begin = Clock::now();
            job.target->Build(grid_, job.current, job.depth, job.eye, job.nearExempt);
            const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
            bool published = false;
            {
                std::scoped_lock lock(jobMutex_);
                if (job.frame == jobFrame_ && job.target->Ready()) {
                    pyramidEpoch_ = job.epoch;
                    pyramidFrame_ = job.frame;
                    active_.store(job.target, std::memory_order_release);
                    published = true;
                }
            }
            busy_.store(false, std::memory_order_release);
            s.gridMicros.fetch_add(static_cast<std::uint64_t>(micros), relaxed);
            s.gridBuilds.fetch_add(1, relaxed);
            Stats().Add(published ? Counter::CullGridBuilds : Counter::CullGridLate);
        }
    }

    ReducePass pass_;
    bool initTried_{false};
    Slot slots_[kReadbackSlots];
    std::uint64_t captures_{0}, frame_{0}, gridFrame_{0}, lastCapture_{0};
    bool depthDue_{true};
    // The published pyramid's view and frame, under jobMutex_.
    std::uint32_t pyramidEpoch_{0};
    std::uint64_t pyramidFrame_{0};
    Grid grid_;
    std::array<float, 3> gridEye_{};
    bool haveGrid_{false};
    Pyramid pyramids_[2];
    int next_{0};
    std::atomic<const Pyramid*> active_{nullptr};
    std::atomic<bool> busy_{false};
    std::atomic<std::int64_t> waitDeadline_{0};
    std::mutex jobMutex_;
    std::condition_variable jobReady_;
    Job job_;
    bool jobPending_{false};
    std::uint64_t jobFrame_{0};
    bool helperStarted_{false};
};

// ---- iCullMode 2: the GPU box test ------------------------------------------------------------------------------------------------------
// Each frame the main view registers the boxes of its static meshes (culling threads); after the world pass they are drawn against that frame's
// depth, eroded for fBoxMaxShift of eye motion; a frame or two later the result is read back and the hidden ones are left out while the eye stays
// within that shift of where the result was drawn. Objects new to the view have no result and are drawn; an object partly off screen or at the near
// plane is never tested.
class BoxCuller final : public ICuller {
public:
    const char* Name() const noexcept override { return "GPU box test"; }
    Needs GetNeeds() const noexcept override {
        Needs needs;
        needs.meshes = true;
        needs.depth = true;
        return needs;
    }

    bool BeginFrame(const FrameView& view) override {
        auto& s = S();
        ++frame_;
        count_.store(0, relaxed);
        epoch_.fetch_add(1, relaxed);
        if (boxes_.size() != boxes::kMaxBoxes) {
            boxes_.resize(boxes::kMaxBoxes);
            keys_.resize(boxes::kMaxBoxes);
        }
        camera_.eye = view.eye;
        camera_.toClip = Relative(view.worldToClip, view.eye);
        camera_.nearest = std::max(view.frustum.nearPlane, static_cast<float>(s.settings.cullNearExempt));
        camera_.texel = boxes::TexelSpan(view.frustum.right - view.frustum.left, view.frustum.top - view.frustum.bottom, pass_.TargetWidth(), pass_.TargetHeight());
        // How fast the eye goes: what this frame's result is eroded for.
        if (haveEye_) {
            const float dx = view.eye[0] - lastEye_[0], dy = view.eye[1] - lastEye_[1], dz = view.eye[2] - lastEye_[2];
            moved_ = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        lastEye_ = view.eye;
        haveEye_ = true;
        if (pass_.Ready() && pass_.SamplePending()) {
            BoxPass::Sample sample;
            if (pass_.TryReadSample(sampleCount_, sample) == ReadResult::Ready) LogSample(sample);
        }
        // The newest finished readback; older ones still pending are dropped with it.
        for (auto& slot : slots_)
            if (slot.pending && frame_ - slot.frame > kMaxBoxAge) slot.pending = false;
        int newest = -1;
        while (pass_.Ready()) {
            int pick = -1;
            for (std::uint32_t k = 0; k < kReadbackSlots; ++k)
                if (slots_[k].pending && (pick < 0 || slots_[k].frame > slots_[pick].frame) && (newest < 0 || slots_[k].frame < slots_[newest].frame)) pick = static_cast<int>(k);
            if (pick < 0) break;
            auto& slot = slots_[pick];
            const std::uint32_t* visible = nullptr;
            const auto read = pass_.TryRead(static_cast<std::uint32_t>(pick), visible);
            if (read == ReadResult::NotYet) {
                newest = pick;  // try an older one
                continue;
            }
            slot.pending = false;
            if (read == ReadResult::Failed) {
                newest = pick;
                continue;
            }
            const int next = current_ < 0 ? 0 : current_ ^ 1;
            auto& table = tables_[next];
            table.hidden.Build(slot.keys, visible);
            pass_.EndRead(static_cast<std::uint32_t>(pick));
            Stats().Add(Counter::CullBoxDrawn, table.hidden.Objects());
            Stats().Add(Counter::CullBoxFailed, table.hidden.Count());
            Stats().Add(Counter::CullBoxPassed, table.hidden.Objects() - table.hidden.Count());
            table.frame = slot.frame;
            table.eye = slot.eye;
            table.frustum = slot.frustum;
            table.shift = slot.shift;
            table.valid = true;
            current_ = next;
            Stats().Add(Counter::CullBoxReadbacks);
            for (auto& other : slots_)
                if (other.pending && other.frame < slot.frame) other.pending = false;
            break;
        }
        const Table* use = nullptr;
        if (current_ >= 0) {
            const auto& table = tables_[current_];
            const auto same = [](const Frustum& a, const Frustum& b) {
                const auto close = [](float x, float y) { return std::abs(x - y) <= 1e-4f * std::max(1.f, std::abs(x)); };
                return close(a.left, b.left) && close(a.right, b.right) && close(a.top, b.top) && close(a.bottom, b.bottom) && close(a.nearPlane, b.nearPlane) && close(a.farPlane, b.farPlane) && a.ortho == b.ortho;
            };
            if (!table.valid || frame_ - table.frame > (view.still ? kMaxStillBoxAge : kMaxBoxAge) || !same(view.frustum, table.frustum)) Stats().Add(Counter::CullBoxStale);
            // The shift its depth target was eroded for: beyond it, a moved eye may see past an edge.
            else if (!EyeWithin(view.eye, table.eye, table.shift)) Stats().Add(Counter::CullBoxShifted);
            else use = &table;
        }
        active_.store(use, std::memory_order_release);
        // Only on a pass's frame does anything register: every other frame the seat just reads the result, and no box costs anything at all.
        registering_.store(frame_ - lastPass_ >= static_cast<std::uint64_t>(view.still ? s.settings.cullStillEvery : s.settings.cullMovingEvery), relaxed);
        return true;
    }

    Verdict TestFade(const FadeCandidate&) noexcept override { return Verdict::Untested; }  // the meshes are tested one by one

    bool DepthDue() const noexcept override { return registering_.load(relaxed); }

    Verdict TestMesh(const MeshCandidate& c) noexcept override {
        const bool registered = registering_.load(relaxed) && Register(c);
        const auto* table = active_.load(std::memory_order_acquire);
        // A geometry's own world bound: bit for bit what was registered, or it moved and has no result.
        const auto bound = ReadBound(static_cast<const std::byte*>(c.geometry) + layout::kWorldBound);
        if (table) {
            const auto found = table->hidden.Find(c.geometry, bound.center, bound.radius);
            if (found == boxes::HiddenTable::Lookup::Hidden) return Verdict::Hidden;
            if (found == boxes::HiddenTable::Lookup::Changed) Bump(kBoxChanged);
        }
        // A lookup in a live result is a test as well: the yield gate must see what it hid between passes against something.
        return registered || table ? Verdict::Visible : Verdict::Untested;
    }

    void AfterDepth(const FrameView& view, const DepthPass& pass) override {
        auto& s = S();
        auto* context = static_cast<ID3D11DeviceContext*>(pass.context);
        auto* device = static_cast<ID3D11Device*>(pass.device);
        if (!initTried_) {
            initTried_ = true;
            std::string error;
            if (!pass_.Init(device, context, error)) Faults().Fault(Feature::Cull, "the box test's GPU resources: " + error);
            else if (!reads_.Init(device, context)) Faults().Fault(Feature::Cull, "the box test's vertex readback buffers");
            else Log().Info("[Cull] box test ready: up to {} boxes a frame, depth target 1/{} of the rendered area, {} readback slots", boxes::kMaxBoxes, s.settings.cullBoxDownsample, kReadbackSlots);
        }
        if (!pass_.Ready()) return;
        Draw(view, pass);
        const auto madeBefore = reads_.BoxesMade();
        reads_.Step(true, cache_);
        Stats().Add(Counter::CullBoxMeshReads, reads_.BoxesMade() - madeBefore);
        const auto invalid = reads_.BoxesInvalid();
        if (invalid != lastInvalid_) {
            Stats().Add(Counter::CullBoxesInvalid, invalid - lastInvalid_);
            lastInvalid_ = invalid;
        }
    }

    void Reset() noexcept override {
        registering_.store(false, relaxed);
        active_.store(nullptr, std::memory_order_release);
        for (auto& slot : slots_) slot.pending = false;
        for (auto& table : tables_) table.valid = false;
        current_ = -1;
    }

    void SkipFrame() noexcept override {
        ++frame_;
        registering_.store(false, relaxed);
        active_.store(nullptr, std::memory_order_release);
        count_.store(0, relaxed);
        epoch_.fetch_add(1, relaxed);
    }

private:
    struct Slot {
        std::vector<boxes::BoxKey> keys;
        std::uint64_t frame{0};
        std::array<float, 3> eye{};
        Frustum frustum{};
        float shift{0.f};
        bool pending{false};
    };
    struct Table {
        boxes::HiddenTable hidden;
        std::uint64_t frame{0};
        std::array<float, 3> eye{};
        Frustum frustum{};
        float shift{0.f};
        bool valid{false};
    };
    // A culling thread's slots in this frame's arrays, taken kBatch at a time (one atomic step per batch; the slots a batch leaves unused stay empty).
    struct Batch {
        std::uint32_t epoch{~0u}, next{0}, end{0};
    };
    static constexpr std::uint32_t kBatch = 16;

    // A mesh's box in its own space from its vertices, cached (MeshBoxCache). Only plain BSTriShape and BSMeshLODTriShape hold their vertices as the mesh
    // draws them: a BSMergeInstancedTriShape's buffer holds one instance's (and keeps type 5 when it came from a mesh-LOD shape, so the type byte does not tell).
    // A buffer holding less than the shape's vertices has its positions in a stream of their own and is no interleaved layout.
    enum class MeshResult : std::uint8_t { Have, Waiting, None };
    MeshResult MeshBox(const std::byte* geometry, float lo[3], float hi[3]) noexcept {
        const auto* shape = Read<const std::byte*>(geometry, layout::kRendererData);
        const auto* buffer = shape ? Read<const std::byte*>(shape, layout::kTriVertexBuffer) : nullptr;
        auto* d3d = buffer ? Read<ID3D11Buffer*>(buffer, layout::kBufferD3D) : nullptr;
        if (!d3d) return MeshResult::None;
        MeshBoxCache::Key key;
        key.shape = shape;
        key.vertexBuffer = buffer;
        key.desc = Read<std::uint64_t>(shape, layout::kTriVertexDesc);
        key.bytes = std::uint32_t(Read<std::uint16_t>(geometry, layout::kTriShapeVertices)) * boxes::Stride(key.desc);
        std::memcpy(key.bound, geometry + layout::kModelBound, 16);
        // A bound that is not a number would let every vertex through and never match a cached box.
        if (!std::isfinite(key.bound[0]) || !std::isfinite(key.bound[1]) || !std::isfinite(key.bound[2]) || !std::isfinite(key.bound[3])) return MeshResult::None;
        switch (cache_.Look(key, lo, hi)) {
        case MeshBoxCache::Source::Have: return MeshResult::Have;
        case MeshBoxCache::Source::Waiting: return MeshResult::Waiting;
        case MeshBoxCache::Source::Invalid: return MeshResult::None;
        case MeshBoxCache::Source::Request: break;
        }
        auto& s = S();
        using GetRtti = const void* (*)(const void*);
        const auto rtti = Read<GetRtti>(Read<const std::byte*>(geometry, 0), 0x10)(geometry);  // NiObject::GetRTTI
        if ((rtti != s.triShapeRtti && rtti != s.meshLodRtti) || !key.bytes || Read<std::uint32_t>(buffer, layout::kBufferSize) < key.bytes) {
            const float none[3]{};
            cache_.Store(key, false, none, none);
            return MeshResult::None;
        }
        // A buffer still being uploaded has nothing to copy yet.
        if (Read<std::uint8_t>(buffer, layout::kBufferPendingCopy) != 0) {
            cache_.Forget(key);
            return MeshResult::Waiting;
        }
        VertexReads::Request request;
        request.key = key;
        request.buffer = d3d;
        request.offset = Read<std::uint32_t>(buffer, layout::kBufferOffset);
        if (!reads_.Queue(request)) cache_.Forget(key);
        return MeshResult::Waiting;
    }

    bool Register(const MeshCandidate& c) noexcept {
        if (!(camera_.texel > 0.f)) return false;
        const auto* geometry = static_cast<const std::byte*>(c.geometry);
        const auto worldBound = ReadBound(geometry + layout::kWorldBound);
        boxes::Box box;
        float lo[3], hi[3];
        bool fits;
        switch (MeshBox(geometry, lo, hi)) {
        case MeshResult::Have: {
            float r[3][3], origin[3];
            ReadRotation(geometry, r);
            std::memcpy(origin, geometry + layout::kWorldTranslate, 12);
            fits = boxes::MakeEyeBox(lo, hi, r, Read<float>(geometry, layout::kWorldScale), origin, camera_, box);
            break;
        }
        case MeshResult::Waiting: Bump(kBoxWaiting); return false;
        default: {
            // No box of its own (merge-instanced shapes, other types): a cube around its world bound, as tight as the sphere and no tighter.
            static constexpr float kIdentity[3][3] = {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}};
            const float cubeLo[3] = {-worldBound.radius, -worldBound.radius, -worldBound.radius}, cubeHi[3] = {worldBound.radius, worldBound.radius, worldBound.radius};
            Bump(kBoxNoModel);
            fits = boxes::MakeEyeBox(cubeLo, cubeHi, kIdentity, 1.f, worldBound.center, camera_, box);
            break;
        }
        }
        if (!fits) {
            Bump(kBoxEdge);
            return false;
        }
        thread_local Batch batch;
        const std::uint32_t epoch = epoch_.load(relaxed);
        if (batch.epoch != epoch || batch.next >= batch.end) {
            batch.epoch = epoch;
            const std::uint32_t first = count_.fetch_add(kBatch, relaxed);
            if (first >= boxes::kMaxBoxes) {
                batch.next = batch.end = 0;
                return false;
            }
            batch.next = first;
            batch.end = std::min(first + kBatch, boxes::kMaxBoxes);
            for (std::uint32_t i = batch.next; i < batch.end; ++i) {
                boxes_[i] = boxes::Box{};
                keys_[i] = boxes::BoxKey{};
            }
        }
        const std::uint32_t slot = batch.next++;
        boxes_[slot] = box;
        auto& boxKey = keys_[slot];
        boxKey.object = c.geometry;
        std::memcpy(boxKey.center, worldBound.center, 12);
        boxKey.radius = worldBound.radius;
        // The frame last, once the box and the key are written: Draw takes a slot only when it reads this frame there.
        std::atomic_ref(boxKey.epoch).store(epoch, std::memory_order_release);
        Bump(kBoxRegistered);
        return true;
    }

    void Draw(const FrameView& view, const DepthPass& pass) {
        auto& s = S();
        const bool registered = registering_.exchange(false, relaxed);
        const auto factor = static_cast<std::uint32_t>(s.settings.cullBoxDownsample);
        const std::uint32_t width = boxes::TargetSide(pass.areaWidth, factor), height = boxes::TargetSide(pass.areaHeight, factor);
        if (!pass_.Target(width, height)) {
            if (FirstTime(kBoxTarget)) Log().Warn("[Cull] box test: no {}x{} depth target", width, height);
            return;
        }
        const std::uint32_t count = std::min(count_.load(relaxed), boxes::kMaxBoxes);
        if (!registered || !count) return;
        const float nearExempt = static_cast<float>(s.settings.cullNearExempt);
        auto fill = reduce::MakeParams(AreaOf(pass), width, height, view.depth.Ndc(nearExempt), view.reversedDepth, view.depthMin);
        if (s.settings.cullExcludeMoving && !CutMovers(fill, FrameMovers(), ToFloat(view.worldToClip), view.eye, nearExempt, s.eyeExempt.load(relaxed), view.depth)) return;
        // The shift the result may be used with is the one the target is eroded for, as much as the eye's speed asks for and no more than fBoxMaxShift; the nearest depth a box
        // reaches is Register's.
        const auto erode = boxes::MakeErodeParams(width, height, view.depth.a, view.depth.b, view.frustum.left, view.frustum.right, view.frustum.top, view.frustum.bottom,
                                                  boxes::ShiftForMotion(moved_, static_cast<float>(s.settings.cullBoxMaxShift)), std::max(view.frustum.nearPlane, nearExempt));
        const auto index = static_cast<std::uint32_t>(passes_ % kReadbackSlots);
        auto& slot = slots_[index];
        auto* upload = pass_.BeginUpload();
        if (!upload) return;
        // Keys and boxes in one pass, each slot's frame read first (Register writes it last): a slot without this frame's stamp (taken but not yet
        // written, or left from an earlier frame) or with a zero axis is dropped and its box uploaded empty, so registrations still running cannot pair
        // one geometry's key with another's box or with an unwritten one. From here on nothing returns before the slot is pending again.
        slot.pending = false;
        const std::uint32_t epoch = epoch_.load(relaxed);
        slot.keys.resize(count);
        std::uint32_t objects = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            const bool current = std::atomic_ref(keys_[i].epoch).load(std::memory_order_acquire) == epoch;
            auto key = keys_[i];
            auto box = boxes_[i];
            if (!current || !key.object || !boxes::Solid(box)) {
                key = boxes::BoxKey{};
                box = boxes::Box{};
            } else {
                ++objects;
            }
            upload[i] = box;
            slot.keys[i] = key;
        }
        pass_.EndUpload();
        // Every few seconds this frame also keeps what says why its boxes pass (LogSample).
        const auto now = Clock::now();
        const bool sample = now - sampleAsked_ >= std::chrono::seconds(5) && !pass_.SamplePending();
        // The boxes are relative to the culling camera's eye, and so is the matrix they are drawn with.
        if (!pass_.Draw(static_cast<ID3D11ShaderResourceView*>(pass.depthView), fill, erode, camera_.toClip, count, index, sample)) return;
        if (sample) {
            sampleAsked_ = now;
            sampleCount_ = count;
            sampleObjects_ = objects;
            sampleShift_ = erode.reach[1];
        }
        slot.frame = frame_;
        slot.eye = view.eye;
        slot.frustum = view.frustum;
        slot.shift = erode.reach[1];
        slot.pending = true;
        ++passes_;
        lastPass_ = frame_;
        Stats().Add(Counter::CullBoxPasses);
    }

    // One line every few seconds that says why boxes are or are not hidden. Since the last line: what was drawn, what passed and failed, and what became of the failed ones; from one
    // sampled frame: what the boxes did before erosion, and how much of the target was far before it and exposed by it. Failed before erosion but not after it: erosion. None failed
    // even before it: the target, the boxes or the depth. Failed but not applied: the results do not reach the seat.
    void LogSample(const BoxPass::Sample& sample) {
        const std::uint32_t plainFailed = sampleObjects_ > sample.plainVisible ? sampleObjects_ - sample.plainVisible : 0;
        Stats().Add(Counter::CullBoxPlainDrawn, sampleObjects_);
        Stats().Add(Counter::CullBoxPlainFailed, plainFailed);
        static constexpr std::array<Counter, 11> kShown{Counter::CullBoxDrawn,   Counter::CullBoxPassed, Counter::CullBoxFailed,  Counter::CullMeshHidden,  Counter::CullBoxBoundChanged, Counter::CullBoxStale,
                                                        Counter::CullBoxShifted, Counter::CullBoxesEdge, Counter::CullBoxesWaiting, Counter::CullBoxesNoModel, Counter::CullBoxPasses};
        std::array<std::uint64_t, kShown.size()> since{};
        for (std::size_t i = 0; i < kShown.size(); ++i) {
            const auto total = Stats().Get(kShown[i]);
            since[i] = total - logged_[i];
            logged_[i] = total;
        }
        Log().Info("[Cull] box test: {} passes since the last line: drawn {}, passed {}, failed {}, applied {}, failed but bound changed {}; results stale {}, eye past their shift {}; not drawn: at the edge {}, waiting for a box {}; cubes {}. "
                   "One frame: before erosion {} of {} failed; target {:.1f}% far before erosion, {:.1f}% exposed by it, for a shift of {:.2f} with the eye moving {:.2f} a frame",
                   since[10], since[0], since[1], since[2], since[3], since[4], since[5], since[6], since[7], since[8], since[9], plainFailed, sampleObjects_, sample.farShare * 100.f, sample.exposedShare * 100.f, sampleShift_, moved_);
    }

    BoxPass pass_;
    VertexReads reads_;
    MeshBoxCache cache_;
    bool initTried_{false};
    bool haveEye_{false};
    std::array<float, 3> lastEye_{};
    float moved_{0.f};
    Clock::time_point sampleAsked_{};
    std::uint32_t sampleCount_{0}, sampleObjects_{0};
    float sampleShift_{0.f};
    std::array<std::uint64_t, 11> logged_{};
    Slot slots_[kReadbackSlots];
    Table tables_[2];
    int current_{-1};
    std::atomic<const Table*> active_{nullptr};
    std::atomic<bool> registering_{false};
    std::uint64_t frame_{0}, passes_{0}, lastPass_{0};
    boxes::BoxCamera camera_;
    std::vector<boxes::Box> boxes_;
    std::vector<boxes::BoxKey> keys_;
    std::atomic<std::uint32_t> count_{0}, epoch_{0};
    std::uint64_t lastInvalid_{0};
};

// ---- the audit ---------------------------------------------------------------------------------------------------------------------------
void AuditNote(const Bound& bound, audit::Culler culler, std::uint32_t form, const ChunkId* chunk) noexcept {
    auto& s = S();
    const std::uint32_t index = s.auditCount.fetch_add(1, relaxed);
    if (index >= audit::kMaxSpheres || !s.auditEntries) return;
    auto& entry = s.auditEntries[index];
    std::memcpy(entry.center, bound.center, 12);
    entry.radius = bound.radius;
    entry.form = chunk ? chunk->cell : form;
    entry.index = chunk ? chunk->index + 1 : 0;
    entry.culler = culler;
}

// After the world pass on an audit frame: the frame's culls drawn against its own depth; their counts are read back a frame or two later.
void AuditCapture(const FrameView& view, const DepthPass& pass) {
    auto& s = S();
    if (!s.auditing.exchange(false, relaxed)) return;
    const std::uint32_t count = std::min(s.auditCount.load(relaxed), audit::kMaxSpheres);
    if (!count || !s.auditEntries) return;
    auto* context = static_cast<ID3D11DeviceContext*>(pass.context);
    if (!s.auditInitTried) {
        s.auditInitTried = true;
        std::string error;
        s.auditInitOk = s.auditPass.Init(static_cast<ID3D11Device*>(pass.device), context, error);
        if (!s.auditInitOk) Log().Error("[Cull] audit off: {}", error);
        else Log().Info("[Cull] audit ready: every {}th frame up to {} culls checked against that frame's depth ({} pixels in front by {}% and a unit make a false cull)", s.settings.cullAuditEvery, audit::kMaxSpheres, audit::kMinPixels, audit::kMargin * 100.f);
    }
    if (!s.auditInitOk) return;
    const std::uint32_t index = s.auditNext % kReadbackSlots;
    auto& slot = s.auditSlots[index];
    if (slot.pending) return;  // a full ring skips the frame
    // Relative to the culling camera's eye, as the spheres are (a world-space float projection is off far from the origin).
    const auto toClip = Relative(view.worldToClip, s.auditEye);
    Mat4 fromClip;
    if (!Invert(toClip, fromClip)) return;
    audit::Params params{};
    std::memcpy(params.toClip, toClip.m, sizeof(params.toClip));
    std::memcpy(params.fromClip, fromClip.m, sizeof(params.fromClip));
    params.area[0] = float(pass.areaWidth);
    params.area[1] = float(pass.areaHeight);
    params.area[2] = 1.f / float(pass.areaWidth);
    params.area[3] = 1.f / float(pass.areaHeight);
    params.model[0] = view.depth.a;
    params.model[1] = view.depth.b;
    params.model[2] = view.reversedDepth ? 1.f : 0.f;
    params.model[3] = audit::kMargin;
    params.range[0] = view.depthMin;
    auto* spheres = s.auditPass.BeginSpheres();
    if (!spheres) return;
    slot.entries.assign(s.auditEntries.get(), s.auditEntries.get() + count);
    slot.eye = s.auditEye;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& entry = slot.entries[i];
        for (std::size_t k = 0; k < 3; ++k) spheres[4 * i + k] = entry.center[k] - s.auditEye[k];
        spheres[4 * i + 3] = entry.radius;
    }
    s.auditPass.EndSpheres();
    s.auditPass.Draw(static_cast<ID3D11ShaderResourceView*>(pass.depthView), params, pass.areaWidth, pass.areaHeight, count, index);
    slot.pending = true;
    ++s.auditNext;
    Stats().Add(Counter::CullAuditFrames);
}

// The finished audit frames, oldest first. Every 30 s one line names the largest false culls since the last.
void AuditRead() {
    auto& s = S();
    if (!s.auditInitOk) return;
    for (std::uint32_t k = 0; k < kReadbackSlots; ++k) {
        const std::uint32_t index = (s.auditNext + k) % kReadbackSlots;
        auto& slot = s.auditSlots[index];
        if (!slot.pending) continue;
        const std::uint32_t* counts = nullptr;
        const auto read = s.auditPass.TryRead(index, counts);
        if (read == ReadResult::NotYet) break;
        slot.pending = false;
        if (read == ReadResult::Failed) continue;
        Stats().Add(Counter::CullAuditChecked, slot.entries.size());
        for (std::size_t i = 0; i < slot.entries.size(); ++i) {
            const auto pixels = counts[i];
            if (pixels < audit::kMinPixels) continue;
            Stats().Add(Counter::CullFalseCulls);
            Stats().Add(pixels < 4 ? Counter::CullFalsePixels2 : pixels < 16 ? Counter::CullFalsePixels4 : pixels < 64 ? Counter::CullFalsePixels16 : Counter::CullFalsePixels64);
            const auto& entry = slot.entries[i];
            const float dx = entry.center[0] - slot.eye[0], dy = entry.center[1] - slot.eye[1], dz = entry.center[2] - slot.eye[2];
            auto& worst = s.auditWorst;
            if (worst.size() < 8 || pixels > worst.back().pixels) {
                if (worst.size() == 8) worst.pop_back();
                const auto at = std::find_if(worst.begin(), worst.end(), [&](const auto& w) { return w.pixels < pixels; });
                worst.insert(at, AuditWorst{pixels, std::sqrt(dx * dx + dy * dy + dz * dz), entry});
            }
        }
        s.auditPass.EndRead(index);
    }
    const auto now = Clock::now();
    if (now - s.auditLogged >= std::chrono::seconds(30)) {
        s.auditLogged = now;
        std::string largest;
        static constexpr const char* kNames[audit::kCullers] = {"sphere (fade node)", "sphere (mesh)", "box", "table"};
        for (const auto& w : s.auditWorst) {
            const auto what = w.entry.index ? std::format("chunk {:08X}/{}", w.entry.form, w.entry.index - 1) : std::format("ref {:08X}", w.entry.form);
            largest += std::format("{}{} {} px {:.0f} units r {:.0f} at ({:.0f},{:.0f},{:.0f}) by {}", largest.empty() ? "" : "; ", what, w.pixels, w.distance, w.entry.radius, w.entry.center[0], w.entry.center[1],
                                   w.entry.center[2], kNames[std::min<std::uint32_t>(w.entry.culler, audit::kCullers - 1)]);
        }
        if (!largest.empty()) Log().Info("[Cull] audit: largest false culls since the last line: {}", largest);
        s.auditWorst.clear();
    }
}

// ---- the exact audit --------------------------------------------------------------------------------------------------------------------
// What the culler hid and should not have, measured without any bound: the same camera drawn with the culler on and with it off, the two depths compared (audit::kExactShader).
// The spheres only say which hidden object a changed pixel belongs to. The sphere audit above stays as it is, with its own counters.
constexpr float kExactCheckDepth = 128.f;  // the depth a moved camera's shift is judged at: nearer than most of what is hidden, so parallax counts

audit::Params ExactParams(const FrameView& view, const std::array<float, 3>& eye, const DepthPass& pass, bool& ok) noexcept {
    audit::Params params{};
    const auto toClip = Relative(view.worldToClip, eye);
    Mat4 fromClip;
    ok = Invert(toClip, fromClip);
    std::memcpy(params.toClip, toClip.m, sizeof(params.toClip));
    std::memcpy(params.fromClip, fromClip.m, sizeof(params.fromClip));
    params.area[0] = float(pass.areaWidth);
    params.area[1] = float(pass.areaHeight);
    params.area[2] = 1.f / float(pass.areaWidth);
    params.area[3] = 1.f / float(pass.areaHeight);
    params.model[0] = view.depth.a;
    params.model[1] = view.depth.b;
    params.model[2] = view.reversedDepth ? 1.f : 0.f;
    params.model[3] = audit::kMargin;
    params.range[0] = view.depthMin;
    return params;
}

// After the world pass of an audit frame with culls: its depth and its culls are kept. The next frame decides whether the camera allows a comparison.
void ExactKeep(const FrameView& view, const DepthPass& pass, std::uint32_t count, bool overflow) {
    auto& s = S();
    if (!s.exactInitTried) {
        s.exactInitTried = true;
        std::string error;
        s.exactInitOk = s.exactPass.Init(static_cast<ID3D11Device*>(pass.device), static_cast<ID3D11DeviceContext*>(pass.context), error);
        if (!s.exactInitOk) Log().Error("[Cull] exact audit off: {}", error);
        else Log().Info("[Cull] exact audit ready: after an audit frame the culler is off for two frames while the camera stays within {} pixels", s.settings.cullAuditMaxShift);
    }
    if (!s.exactInitOk) return;
    if (!s.exactPass.Keep(s.depthTexture, s.depthDesc)) {
        Stats().Add(Counter::CullExactSkippedOther);
        return;
    }
    if (overflow) Stats().Add(Counter::CullExactOverflowFrames);
    s.exactEntries.assign(s.auditEntries.get(), s.auditEntries.get() + count);
    s.exactView = view;
    s.exactEye = s.auditEye;
    s.exactWidth = pass.areaWidth;
    s.exactHeight = pass.areaHeight;
    s.exactSchedule.AuditFrameKept();
}

// After the world pass of a frame drawn with the culler off: against the kept depth.
void ExactCompare(ExactSchedule::Frame frame) {
    auto& s = S();
    const bool control = frame == ExactSchedule::Frame::Control;
    const auto skipped = [&] {
        if (!control) Stats().Add(Counter::CullExactSkippedOther);
    };
    DepthPass pass;
    if (!CurrentDepth(pass) || pass.areaWidth != s.exactWidth || pass.areaHeight != s.exactHeight || !s.exactPass.Holds(s.depthDesc)) return skipped();
    const auto index = s.exactNext % kReadbackSlots;
    auto& slot = s.exactSlots[index];
    if (slot.pending) return skipped();  // a full ring skips the frame
    bool ok = false;
    const auto params = ExactParams(s.exactView, s.exactEye, pass, ok);
    if (!ok) return skipped();
    auto* spheres = s.exactPass.BeginSpheres();
    if (!spheres) return skipped();
    const auto count = static_cast<std::uint32_t>(s.exactEntries.size());
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& entry = s.exactEntries[i];
        for (std::size_t k = 0; k < 3; ++k) spheres[4 * i + k] = entry.center[k] - s.exactEye[k];
        spheres[4 * i + 3] = entry.radius;
    }
    s.exactPass.EndSpheres();
    s.exactPass.Compare(static_cast<ID3D11ShaderResourceView*>(pass.depthView), params, pass.areaWidth, pass.areaHeight, count, index);
    slot.entries = s.exactEntries;
    slot.control = control;
    slot.pending = true;
    ++s.exactNext;
    Stats().Add(control ? Counter::CullExactControlFrames : Counter::CullExactFrames);
    // The frame just compared is the control's "before".
    if (!control && s.exactPass.Keep(s.depthTexture, s.depthDesc)) s.exactSchedule.CompareFrameKept();
}

// The finished comparisons, oldest first. Every 30 s one line names the largest and says how far the camera moved.
void ExactRead() {
    auto& s = S();
    if (!s.exactInitOk) return;
    for (std::uint32_t k = 0; k < kReadbackSlots; ++k) {
        const std::uint32_t index = (s.exactNext + k) % kReadbackSlots;
        auto& slot = s.exactSlots[index];
        if (!slot.pending) continue;
        const std::uint32_t* counts = nullptr;
        const auto read = s.exactPass.TryRead(index, counts);
        if (read == ReadResult::NotYet) break;
        slot.pending = false;
        if (read == ReadResult::Failed) continue;
        Stats().Add(slot.control ? Counter::CullExactControlAllPixels : Counter::CullExactAllPixels, counts[audit::kExactAll]);
        Stats().Add(slot.control ? Counter::CullExactControlWrongPixels : Counter::CullExactWrongPixels, counts[audit::kExactWrong]);
        if (!slot.control) Stats().Add(Counter::CullExactObjectsChecked, slot.entries.size());
        for (std::size_t i = 0; i < slot.entries.size(); ++i) {
            const auto pixels = counts[i];
            if (!pixels) continue;
            if (slot.control) {
                Stats().Add(Counter::CullExactControlWrongObjects);
                continue;
            }
            const auto& entry = slot.entries[i];
            const bool chunk = entry.index != 0;
            Stats().Add(Counter::CullExactWrongObjects);
            if (chunk) Stats().Add(Counter::CullExactWrongChunks);
            if (s.exactWrongIds.insert((std::uint64_t{entry.form} << 32) | entry.index).second) {
                Stats().Add(Counter::CullExactDistinctWrongObjects);
                if (chunk) Stats().Add(Counter::CullExactDistinctWrongChunks);
            }
            const float dx = entry.center[0] - s.exactEye[0], dy = entry.center[1] - s.exactEye[1], dz = entry.center[2] - s.exactEye[2];
            auto& worst = s.exactWorst;
            if (worst.size() < 8 || pixels > worst.back().pixels) {
                if (worst.size() == 8) worst.pop_back();
                const auto at = std::find_if(worst.begin(), worst.end(), [&](const auto& w) { return w.pixels < pixels; });
                worst.insert(at, AuditWorst{pixels, std::sqrt(dx * dx + dy * dy + dz * dz), entry});
            }
        }
        s.exactPass.EndRead(index);
    }
    const auto now = Clock::now();
    if (now - s.exactLogged >= std::chrono::seconds(30)) {
        s.exactLogged = now;
        std::string largest;
        for (const auto& w : s.exactWorst) {
            const auto what = w.entry.index ? std::format("chunk {:08X}/{}", w.entry.form, w.entry.index - 1) : std::format("ref {:08X}", w.entry.form);
            largest += std::format("{}{} {} px {:.0f} units r {:.0f} at ({:.0f},{:.0f},{:.0f})", largest.empty() ? "" : "; ", what, w.pixels, w.distance, w.entry.radius, w.entry.center[0], w.entry.center[1], w.entry.center[2]);
        }
        if (Stats().Get(Counter::CullExactSkippedMoved) || Stats().Get(Counter::CullExactFrames)) {
            Log().Info("[Cull] exact audit: {} frames compared, {} skipped because the camera moved; largest shift compared {:.3f} px, smallest skipped {:.3f} px{}{}", Stats().Get(Counter::CullExactFrames), Stats().Get(Counter::CullExactSkippedMoved),
                       s.exactLargestStill, s.exactSmallestMoved, largest.empty() ? "" : "; wrong since the last line: ", largest);
        }
        s.exactWorst.clear();
        s.exactLargestStill = 0.f;
        s.exactSmallestMoved = std::numeric_limits<float>::infinity();
    }
}

// ---- bVisShadowCompare ------------------------------------------------------------------------------------------------------------------
// One frame of the shadow compare (ShadowCompare.h). The seat stays out of it: s.live is never set, so no node can be hidden. DoUmbraQuery has run by now (Render_PreUI calls it before
// MainAccum), so the lists hold this frame's result, and they stand until BSPreCulledObjects::EndFrame. The table is asked through TestFade, so its answer is what iCullMode=3 would hide.
std::span<const std::uint32_t> FeedIds(const std::byte* data, const std::byte* count) noexcept {
    if (!data || !count) return {};
    const auto* ids = Read<const std::uint32_t*>(data, 0);
    const auto size = Read<std::uint32_t>(count, 0);
    return ids && size ? std::span<const std::uint32_t>(ids, size) : std::span<const std::uint32_t>{};
}

void ShadowFrame(void* camera, bool previsOn, std::uint32_t frame) {
    auto& s = S();
    if (!previsOn) {
        s.shadow->PrevisOff();
        return;
    }
    if (!BuildView(camera, s.view)) return;
    s.view.frame = frame;
    s.view.previsOn = true;
    const bool answered = s.culler->BeginFrame(s.view);
    s.shadow->Begin(FeedIds(s.feedMainData, s.feedMainCount), FeedIds(s.feedSunData, s.feedSunCount), s.view.eye);
    if (answered) {
        // sVisPrevisDumpFile: at a listed position not written yet, this frame's previs answer goes to the log, over the answering table's bits.
        const std::int32_t dumpAt = s.previsDump ? s.previsDump->Due(s.view.eye) : -1;
        auto* tables = dumpAt >= 0 ? dynamic_cast<VisTableCuller*>(s.culler) : nullptr;
        if (tables) s.previsDump->Start(tables->AnswerBits());
        for (const auto& chunk : s.shadowChunks) {
            FadeCandidate candidate;
            candidate.bound = chunk.bound;
            candidate.chunk = &chunk.id;
            const bool inView = SphereInFrustum(s.view.worldToClip, chunk.bound.center, chunk.bound.radius);
            s.shadow->Chunk(chunk, s.culler->TestFade(candidate), inView);
            if (tables) {
                if (const auto bit = tables->ResolveBit(chunk.id, chunk.bound); bit >= 0) s.previsDump->Mark(static_cast<std::uint32_t>(bit), !s.shadow->MainShows(chunk.previsId), inView);
            }
        }
        if (tables) {
            float r[3][3];
            ReadRotation(camera, r);  // column 0 is the camera's forward axis: a heading of 0 looks along +Y, 90 along +X
            auto yaw = static_cast<float>(std::atan2(r[0][0], r[1][0]) * 57.29577951308232);
            if (yaw < 0.f) yaw += 360.f;
            for (const auto& line : s.previsDump->Finish(dumpAt, s.view.eye, yaw, tables->AnswerCell())) Log().Info("[Cull] {}", line);
        }
    }
    s.shadow->End(answered);
    s.culler->SkipFrame();
}

// ---- costs per second -------------------------------------------------------------------------------------------------------------------
// The lines at the end of the counter file: the shadow compare's, the seat's and the feed's, whichever are on. Main thread (the seat's second and the feed's).
// Our main-thread spans. The safe point opens a frame (CloseMainFrame), every span of ours adds to it until the next.
enum MainSpot : std::uint8_t { kSpotSafePoint, kSpotPrepare, kSpotQuery, kSpotAfterWorld, kSpots };
constexpr const char* kSpotNames[kSpots] = {"safePoint", "prepare", "query", "afterWorld"};
// The worst frame we may add (the lab's target): frames above it are counted.
constexpr std::uint64_t kMainBudgetMicros = 5000;

void NoteMain(MainSpot spot, Clock::time_point begin) noexcept {
    auto& stall = S().stall;
    const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count());
    stall.frameMicros += micros;
    if (micros > stall.secondSpan) {
        stall.secondSpan = micros;
        stall.secondSpot = spot;
    }
}

void CloseMainFrame() noexcept {
    auto& stall = S().stall;
    const auto total = stall.frameMicros;
    stall.frameMicros = 0;
    stall.secondFrame = std::max(stall.secondFrame, total);
    if (total) Stats().Add(Counter::CullMainMicros, total);
    if (total > kMainBudgetMicros) Stats().Add(Counter::CullMainFramesOverBudget);
    if (total > stall.worstShown) {
        // A gauge: the worst frame of ours so far.
        Stats().Add(Counter::CullMainWorstMicros, total - stall.worstShown);
        stall.worstShown = total;
    }
}

// Once a second: the second's worsts as a line, the session's as gauges.
void RollStall(std::uint64_t second, double tscPerMs) {
    auto& s = S();
    auto& stall = s.stall;
    const auto seat = s.seatCallWorst.exchange(0, relaxed), hook = s.hookCallWorst.exchange(0, relaxed);
    const double seatMs = tscPerMs > 0.0 ? static_cast<double>(seat) / tscPerMs : 0.0, hookMs = tscPerMs > 0.0 ? static_cast<double>(hook) / tscPerMs : 0.0;
    const auto gauge = [](Counter counter, std::uint64_t value, std::uint64_t& shown) {
        if (value > shown) {
            Stats().Add(counter, value - shown);
            shown = value;
        }
    };
    gauge(Counter::CullJobHookWorstMicros, static_cast<std::uint64_t>(std::max(seatMs, hookMs) * 1000.0), s.seatCallShown);
    stall.lines.push_front(std::format("cull.stall.history={} {:.3f} {:.3f} {} {:.3f} {:.3f} {:.3f}\n", second, static_cast<double>(stall.secondFrame) / 1000.0,
                                       static_cast<double>(stall.secondSpan) / 1000.0, stall.secondSpan ? kSpotNames[stall.secondSpot] : "-", seatMs, hookMs,
                                       static_cast<double>(stall.switchSecond) / 1000.0));
    while (stall.lines.size() > static_cast<std::size_t>(std::max(1, s.settings.cullHistorySeconds))) stall.lines.pop_back();
    stall.secondFrame = stall.secondSpan = stall.switchSecond = 0;
}

std::string StallText() {
    auto& stall = S().stall;
    std::string out = "cull.stall.columns=second ourWorstFrameMs ourWorstSpanMs spanWhere seatCallWorstMs feedHookWorstMs seatSwitchMs\n";
    for (const auto& line : stall.lines) out += line;
    return out;
}

void PublishLines() {
    auto& s = S();
    std::string text;
    if (s.shadow) text += s.shadow->Text();
    if (s.hooked) text += s.history.Text();
    if (s.fed) text += s.feedHistory.Text();
    if (s.hooked || s.fed) text += StallText();
    Stats().SetExtraLines(std::move(text));
}

void RollSecond(const Clock::time_point now) {
    auto& s = S();
    if (s.secondStart.time_since_epoch().count() == 0) {
        s.secondStart = now;
        s.tscAtSecond = __rdtsc();
        return;
    }
    const double seconds = std::chrono::duration<double>(now - s.secondStart).count();
    if (seconds < 1.0) return;
    const std::uint64_t tsc = __rdtsc();
    const double tscPerMs = static_cast<double>(tsc - s.tscAtSecond) / (seconds * 1000.0);
    const auto tested = Stats().Get(Counter::CullFadeTested) + Stats().Get(Counter::CullMeshTested);
    const auto hidden = Stats().Get(Counter::CullFadeHidden) + Stats().Get(Counter::CullMeshHidden);
    const auto falseCulls = Stats().Get(Counter::CullFalseCulls);
    SecondSample sample;
    sample.second = s.secondIndex++;
    sample.frames = s.framesThisSecond;
    sample.activeFrames = s.activeThisSecond;
    sample.tested = tested - s.lastTotals[0];
    sample.hidden = hidden - s.lastTotals[1];
    sample.falseCulls = falseCulls - s.lastTotals[2];
    s.lastTotals = {tested, hidden, falseCulls};
    const double active = std::max(1u, s.activeThisSecond);
    // The readback and the main thread's sum per frame of the second, worked or not: with the feed in no frame counts as worked, and a second's sum stood as one frame's.
    const double frames = std::max(1u, s.framesThisSecond);
    const auto builds = s.gridBuilds.exchange(0, relaxed);
    const auto micros = s.gridMicros.exchange(0, relaxed);
    sample.gridMs = builds ? static_cast<double>(micros) / builds / 1000.0 : 0.0;
    sample.testsMs = s.sampledFrames && tscPerMs > 0.0 ? static_cast<double>(s.seatTicks) / s.sampledFrames / tscPerMs : 0.0;
    sample.readbackMs = s.readbackMs / frames;
    sample.captureMs = s.captureMs / active;
    // The timer runs only on frames that touch the depth: a span's cost, times the share of frames that have one.
    sample.gpuMs = s.gpuSpans ? s.gpuMs / s.gpuSpans * std::min(1.0, s.depthThisSecond / active) : 0.0;
    sample.safePointMs = s.safePointMs / std::max(1u, s.framesThisSecond);
    sample.mainMs = (s.readbackMs + s.captureMs + s.safePointMs) / frames;
    sample.workerMs = static_cast<double>(micros) / active / 1000.0;
    sample.seatMs = sample.testsMs;
    sample.seatCalls = s.sampledFrames ? static_cast<double>(s.seatCalls) / s.sampledFrames : 0.0;
    sample.restFrames = s.restThisSecond;
    sample.restMainMs = s.restThisSecond ? s.restMs / s.restThisSecond : 0.0;
    sample.restSeatMs = s.restSampledFrames && tscPerMs > 0.0 ? static_cast<double>(s.restSeatTicks) / s.restSampledFrames / tscPerMs : 0.0;
    sample.restSeatCalls = s.restSampledFrames ? static_cast<double>(s.restSeatCalls) / s.restSampledFrames : 0.0;
    s.history.Push(sample);
    RollStall(sample.second, tscPerMs);
    if (s.shadow) s.shadow->Roll();
    PublishLines();
    s.framesThisSecond = s.activeThisSecond = s.sampledFrames = s.restSampledFrames = s.gpuSpans = s.restThisSecond = s.depthThisSecond = 0;
    s.seatTicks = s.seatCalls = s.restSeatTicks = s.restSeatCalls = 0;
    s.readbackMs = s.captureMs = s.gpuMs = s.safePointMs = s.restMs = 0.0;
    s.secondStart = now;
    s.tscAtSecond = tsc;
}

// ---- one frame --------------------------------------------------------------------------------------------------------------------------
void TakeCounts() noexcept {
    auto& s = S();
    static constexpr std::array<std::pair<Count, Counter>, kCounts> kMap{{
        {kFadeTested, Counter::CullFadeTested},
        {kFadeHidden, Counter::CullFadeHidden},
        {kMeshTested, Counter::CullMeshTested},
        {kMeshHidden, Counter::CullMeshHidden},
        {kVisibleSkipped, Counter::CullVisibleSkipped},
        {kUntested, Counter::CullUntested},
        {kMovers, Counter::CullMoversNoted},
        {kExcludedShader, Counter::CullExcludedShader},
        {kBoxRegistered, Counter::CullBoxesRegistered},
        {kBoxEdge, Counter::CullBoxesEdge},
        {kBoxNoModel, Counter::CullBoxesNoModel},
        {kBoxWaiting, Counter::CullBoxesWaiting},
        {kBoxInvalid, Counter::CullBoxesInvalid},
        {kBoxChanged, Counter::CullBoxBoundChanged},
        {kHiddenReused, Counter::CullHiddenReused},
        {kNodesSettled, Counter::CullSeatNodesSettled},
    }};
    for (const auto& [count, counter] : kMap) {
        const auto value = Take(count);
        s.last[count] = value;
        if (value) Stats().Add(counter, value);
    }
    // Last frame's time in the hooks, when it was a sampled one. Timing a call costs two reads of the clock; that part is not the hooks'.
    const std::uint64_t ticks = Take(kSeatTicks), calls = Take(kSeatCalls);
    if (s.sampledLast) {
        const std::uint64_t net = ticks - std::min(ticks, calls * s.tscOverhead);
        if (s.restedLast) {
            s.restSeatTicks += net;
            s.restSeatCalls += calls;
            ++s.restSampledFrames;
        } else {
            s.seatTicks += net;
            s.seatCalls += calls;
            ++s.sampledFrames;
        }
    }
}

// Before the frame's culling jobs.
void Prepare() noexcept {
    auto& s = S();
    const auto spanBegin = Clock::now();
    struct Span {
        Clock::time_point begin;
        ~Span() { NoteMain(kSpotPrepare, begin); }
    } span{spanBegin};
    Guarded("cull prepare", Feature::Cull, [&] {
        const auto now = Clock::now();
        // The gate first: from here on no call of this frame reaches the seat until the frame is live.
        s.seatGate.SetKey(KeyGate::kNever);
        s.live.store(false, relaxed);
        s.frameLive = false;
        s.auditing.store(false, relaxed);
        Stats().Add(Counter::CullFrames);
        if (s.seatOut) Stats().Add(Counter::CullFramesSeatOutOfCode);
        ++s.framesThisSecond;
        TakeCounts();
        const auto interval = s.lastFrame.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(now - s.lastFrame).count() : 0.0;
        s.lastFrame = now;
        const std::uint32_t frame = s.frame.fetch_add(1, relaxed) + 1;
        // 7, not a power of two: captures and passes come every 2 or 4 frames, and the samples must not always land on them.
        const bool sampled = frame % 7 == 0;
        s.sampling.store(sampled, relaxed);
        s.sampledLast = sampled;
        s.restedLast = false;
        s.moverCount.store(0, relaxed);
        s.eyeExempt.store(0.f, relaxed);
        if (s.settings.cullAudit) {
            AuditRead();
            ExactRead();
        }
        // The kept depth waits for this frame only: a frame that sits out for any other reason ends the round.
        auto exact = s.exactSchedule.Take();
        s.exactOff = ExactSchedule::Frame::Normal;
        const auto skip = [&](Counter why) {
            if (exact == ExactSchedule::Frame::Compare) Stats().Add(Counter::CullExactSkippedOther);
            Stats().Add(why);
            if (why != Counter::CullExactOffFrames) {
                Stats().Add(Counter::CullFramesRested);
                s.restedLast = true;
            }
            s.culler->SkipFrame();
        };
        const auto finish = [&] {
            // Frames in a row with nothing culled: what takes the seat out of the code at the safe point (iSeatHook=1).
            s.restRun = s.frameLive ? 0 : s.restRun + 1;
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - now).count();
            if (s.restedLast) {
                s.restMs += ms;
                ++s.restThisSecond;
            } else {
                s.readbackMs += ms;
            }
            RollSecond(now);
        };
        if (!engine::Load().InjectionAllowed() || !Faults().Ok(Feature::Cull)) {
            skip(Counter::CullFramesNotReady);
            return finish();
        }
        void* camera = s.visCamera ? *s.visCamera : nullptr;
        // A free camera culls for another camera than it draws for: not this code's case.
        if (!camera || !s.worldCamera || *s.worldCamera != camera) {
            skip(Counter::CullFramesNotReady);
            return finish();
        }
        const bool previsOn = s.previsEnabled();
        if (s.shadow) {
            ShadowFrame(camera, previsOn, frame);
            return finish();
        }
        if (previsOn && !s.settings.cullWithPrevis) {
            skip(Counter::CullFramesPrevisOn);
            return finish();
        }
        // The gates first: a rested frame pays for nothing below. Hidden objects against all candidates, the cached ones too: cheaper caching must not read as a better yield.
        if (s.needs.depth) {
            if (!s.pacer.Step(interval)) {
                skip(Counter::CullFramesFast);
                return finish();
            }
            const bool testing = s.gate.Step(s.last[kFadeTested] + s.last[kMeshTested] + s.last[kVisibleSkipped] + s.last[kHiddenReused], s.last[kFadeHidden] + s.last[kMeshHidden]);
            if (!testing) {
                skip(Counter::CullFramesLowYield);
                return finish();
            }
        }
        if (!BuildView(camera, s.view)) {
            if (FirstTime(kNoProjection)) Log().Warn("[Cull] the main camera has no perspective frustum");
            skip(Counter::CullFramesNotReady);
            return finish();
        }
        s.view.frame = frame;
        s.view.previsOn = previsOn;
        // The audit reads the depth for any culler.
        if (s.needs.depth || s.settings.cullAudit) {
            if (s.convention == State::Convention::Unknown) CrossCheck(camera, s.view);
            if (s.convention == State::Convention::Unknown && s.settings.cullDepthConvention == 1 && s.conventionWaits >= 600) {
                s.convention = State::Convention::Standard;
                Log().Warn("[Cull] the renderer's projection could not be compared: assuming standard depth (iDepthConvention=1)");
            }
            if (s.convention != State::Convention::Standard && s.convention != State::Convention::Reversed) {
                skip(Counter::CullFramesNoCalibration);
                return finish();
            }
            s.view.reversedDepth = s.convention == State::Convention::Reversed;
            // DrawWorld::Begin sets the world's range: from 0.01 with the first person below it, from 0 with the first person in the world.
            const float rangeNear = *s.fullNear, rangeFar = *s.fullFar;
            if (!(rangeNear >= 0.f && rangeNear < 0.1f) || rangeFar != 1.f) {
                if (FirstTime(kDepthRange)) Log().Warn("[Cull] the world's viewport depth range is {} to {}: not what this code models; nothing culled while it holds", rangeNear, rangeFar);
                skip(Counter::CullFramesNoCalibration);
                return finish();
            }
            s.view.depthMin = rangeNear;
        }
        if (exact != ExactSchedule::Frame::Normal) {
            // The same camera, the same depth mapping: this frame draws with the culler off. Anything else: no comparison, and this frame culls as usual.
            const bool sameMapping = s.view.reversedDepth == s.exactView.reversedDepth && s.view.depthMin == s.exactView.depthMin;
            const float shift = sameMapping ? ViewShiftPixels(s.exactView.worldToClip, s.view.worldToClip, s.exactView.depth, kExactCheckDepth, s.exactWidth, s.exactHeight) : std::numeric_limits<float>::infinity();
            if (shift <= static_cast<float>(s.settings.cullAuditMaxShift)) {
                s.exactLargestStill = std::max(s.exactLargestStill, shift);
                s.exactOff = exact;
                exact = ExactSchedule::Frame::Normal;
                skip(Counter::CullExactOffFrames);
                return finish();
            }
            s.exactSmallestMoved = std::min(s.exactSmallestMoved, shift);
            if (exact == ExactSchedule::Frame::Compare) Stats().Add(Counter::CullExactSkippedMoved);
            exact = ExactSchedule::Frame::Normal;
        }
        if (s.needs.depth) {
            // Half a pixel at 128 units, against where this epoch began, so a slow drift ends it too. Results and verdicts from one epoch hold for all of it.
            s.view.still = s.haveEpochView && ViewShiftPixels(s.epochView, s.view.worldToClip, s.view.depth, kExactCheckDepth, 1920, 1080) <= 0.5f;
            if (!s.view.still) {
                s.epochView = s.view.worldToClip;
                s.haveEpochView = true;
                s.viewEpoch.fetch_add(1, relaxed);
            } else {
                Stats().Add(Counter::CullFramesStill);
            }
            s.view.epoch = s.viewEpoch.load(relaxed);
        }
        s.camera.store(camera, relaxed);
        if (s.seatOut) {
            // The seat is out of the game's code this frame (iSeatHook=1): nothing can be culled. Would the culler have worked? Then it goes back in at the next safe point
            // and culls from the frame after. A culler without depth work is asked (a table's question is cheap); one with depth work is taken to want it.
            const bool wants = s.needs.depth || s.culler->BeginFrame(s.view);
            if (!wants) return finish();
            s.seatWanted = true;
            skip(Counter::CullFramesSeatOut);
            return finish();
        }
        if (!s.culler->BeginFrame(s.view)) return finish();
        Stats().Add(Counter::CullFramesActive);
        ++s.activeThisSecond;
        s.frameLive = true;
        if (s.settings.cullAudit && frame % static_cast<std::uint32_t>(s.settings.cullAuditEvery) == 0) {
            if (!s.auditEntries) s.auditEntries = std::make_unique<AuditEntry[]>(audit::kMaxSpheres);
            s.auditCount.store(0, relaxed);
            s.auditEye = s.view.eye;
            s.auditing.store(true, relaxed);
        }
        s.live.store(true, std::memory_order_release);
        // Last: the gate lets the main view's groups through only once everything above is in place.
        s.seatGate.SetKey(reinterpret_cast<std::uintptr_t>(camera));
        finish();
    });
}

// After the world pass.
void FeedDepthCapture();

void AfterWorldPass() noexcept {
    auto& s = S();
    if (s.feedOcclusion && s.feedDepth.replaced) {
        s.feedDepth.replaced = false;
        Guarded("cull feed depth", Feature::Cull, [] { FeedDepthCapture(); });
    }
    if (s.exactOff != ExactSchedule::Frame::Normal) {
        const auto frame = s.exactOff;
        s.exactOff = ExactSchedule::Frame::Normal;
        Guarded("cull exact audit", Feature::Cull, [&] { ExactCompare(frame); });
        return;
    }
    if (!s.frameLive) return;
    s.frameLive = false;
    Guarded("cull after world pass", Feature::Cull, [&] {
        // Nothing wants this frame's depth: not one D3D call.
        const bool auditFrame = s.auditing.load(relaxed);
        const bool cullerDepth = s.needs.depth && s.culler->DepthDue();
        if (!cullerDepth && !auditFrame) return;
        if (cullerDepth) ++s.depthThisSecond;
        // What the sphere audit is about to take: the exact audit keeps the same list.
        const std::uint32_t culled = auditFrame ? s.auditCount.load(relaxed) : 0;
        const auto begin = Clock::now();
        DepthPass pass;
        if (!CurrentDepth(pass)) {
            Stats().Add(Counter::CullCapturesSkipped);
            return;
        }
        auto* context = static_cast<ID3D11DeviceContext*>(pass.context);
        const bool timed = s.sampling.load(relaxed);
        if (timed) s.gpuTimer.Begin(static_cast<ID3D11Device*>(pass.device), context);
        if (cullerDepth) s.culler->AfterDepth(s.view, pass);
        AuditCapture(s.view, pass);
        if (culled && s.auditEntries) ExactKeep(s.view, pass, std::min(culled, audit::kMaxSpheres), culled > audit::kMaxSpheres);
        if (timed) {
            s.gpuTimer.End(context);
            double ms = 0.0;
            std::uint32_t spans = 0;
            s.gpuTimer.Take(context, ms, spans);
            s.gpuMs += ms;
            s.gpuSpans += spans;
        }
        s.captureMs += std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    });
}

// ---- the seat ---------------------------------------------------------------------------------------------------------------------------
Owner OwnerOf(const void* node, const std::byte*& reference) noexcept {
    reference = Read<const std::byte*>(node, layout::kUserData);
    if (!reference) return Owner::None;
    const auto type = Read<std::uint8_t>(reference, layout::kFormType);
    if (type == layout::kTypeActor) return Owner::Actor;
    if (type != layout::kTypeRefr) return Owner::Other;
    const auto* base = Read<const std::byte*>(reference, layout::kRefBase);
    return base && Read<std::uint8_t>(base, layout::kFormType) == layout::kTypeDoor ? Owner::Door : Owner::Static;
}

// A visible root of an actor or a door in the main view: recorded for this frame's depth. At the eye: the player is left out (first-person depth is
// out of the world's range anyway) and so is a door (walking through it); another actor there widens the near exemption to the far side of its bounds.
void NoteMover(const Bound& bound, const std::byte* reference, Owner owner) noexcept {
    auto& s = S();
    if (!s.settings.cullExcludeMoving || !(bound.radius > 0.f)) return;
    float position[3];
    std::memcpy(position, reference + layout::kRefPosition, 12);
    const bool actor = owner == Owner::Actor;
    const Mover mover = MoverBound(bound, position, actor);
    const auto& eye = s.view.eye;
    const float dx = mover.center[0] - eye[0], dy = mover.center[1] - eye[1], dz = mover.center[2] - eye[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    const float atEye = mover.radius + 16.f;
    if (d2 <= atEye * atEye) {
        if (actor && Read<std::uint32_t>(reference, layout::kFormId) != layout::kPlayerRefId) {
            const float reach = std::sqrt(d2) + atEye;
            for (float prior = s.eyeExempt.load(relaxed); reach > prior && !s.eyeExempt.compare_exchange_weak(prior, reach, relaxed);) {
            }
        }
        return;
    }
    const std::uint32_t index = s.moverCount.fetch_add(1, relaxed);
    if (index < kMaxMovers) s.movers[index] = mover;
    Bump(kMovers);
}

// The whole node was found hidden: its meshes go one by one through the mesh seat, so AddP1FadeNode's own bookkeeping still runs. Water and sky stay
// (Skyrim lessons 23 and 24), and so does any mesh with ordered-group state.
struct SeatScope {
    bool open{false};      // the fade node's meshes come through this thread now
    bool dropAll{false};   // the node was found hidden
    bool visible{false};   // the node was found visible (now or cached): if all its meshes are too, FadeNodeThunk settles it
    const ChunkId* chunk{nullptr};
    std::uint32_t form{0};
};
thread_local SeatScope t_seat;

bool ExcludedShader(const void* geometry) noexcept {
    auto& s = S();
    const auto* property = Read<const std::byte*>(geometry, layout::kShaderProperty);
    if (!property) return false;
    using GetRtti = const void* (*)(const void*);
    const auto* table = Read<const std::byte*>(property, 0);
    const auto rtti = Read<GetRtti>(table, 0x10)(property);  // NiObject::GetRTTI
    return rtti == s.waterRtti || rtti == s.skyRtti;
}

// A sampled frame's time for one call through a hook, up to the engine's own function. Per thread and added up once a frame: a shared counter here cost more than what it measured.
void MaxTicks(std::atomic<std::uint64_t>& worst, std::uint64_t ticks) noexcept {
    for (auto seen = worst.load(relaxed); ticks > seen && !worst.compare_exchange_weak(seen, ticks, relaxed);) {
    }
}
void NoteSeatTicks(std::uint64_t ticks, std::uint32_t calls) noexcept {
    MaxTicks(S().seatCallWorst, ticks);
    auto& tally = OwnTally();
    tally.count[kSeatTicks].store(tally.count[kSeatTicks].load(relaxed) + static_cast<std::uint32_t>(ticks), relaxed);
    tally.count[kSeatCalls].store(tally.count[kSeatCalls].load(relaxed) + calls, relaxed);
}
void NoteSeat(std::uint64_t begin) noexcept { NoteSeatTicks(__rdtsc() - begin, 1); }

// The seat's decision for one fade node of the main view: whether its meshes are looked at one by one (open), and whether every one of them goes (dropAll).
SeatScope DecideFade(void* node) noexcept {
    auto& s = S();
    const auto& needs = s.needs;
    const std::uint32_t frame = s.frame.load(relaxed);
    const std::uint32_t epoch = s.viewEpoch.load(relaxed);
    SeatScope seat;
    // A table culler (chunks only, no depth, no verdict cache): a node that is no chunk is never a candidate, and movers matter only to a depth. One probe of the chunk table
    // answers for most nodes without touching anything behind the node.
    if (needs.chunksOnly && !needs.depth && needs.visibleRetest < 2) {
        const auto* chunks = s.chunks.load(std::memory_order_acquire);
        const ChunkId* chunk = chunks ? chunks->Find(node) : nullptr;
        if (!chunk) return seat;
        const std::byte* reference = nullptr;
        FadeFacts facts;
        const auto bound = ReadBound(static_cast<const std::byte*>(node) + layout::kWorldBound);
        facts.flags = Read<std::uint64_t>(node, layout::kFlags);
        facts.radius = bound.radius;
        facts.owner = OwnerOf(node, reference);
        facts.isChunk = true;
        if (!FadeCandidateAllowed(facts, true)) return seat;
        FadeCandidate candidate;
        candidate.node = node;
        candidate.bound = bound;
        candidate.chunk = chunk;
        seat.chunk = chunk;
        seat.form = reference ? Read<std::uint32_t>(reference, layout::kFormId) : 0;
        const auto verdict = s.culler->TestFade(candidate);
        if (verdict != Verdict::Untested) Bump(kFadeTested);
        if (verdict == Verdict::Hidden) {
            Bump(kFadeHidden);
            seat.open = seat.dropAll = true;
            if (s.auditing.load(relaxed)) AuditNote(bound, audit::kTable, seat.form, chunk);
        }
        return seat;
    }
    // The bound in place: the cache reads it only for a Hidden entry, so a node it answers for is touched no further here.
    const auto* boundAt = static_cast<const std::byte*>(node) + layout::kWorldBound;
    using Cached = VerdictCache::Cached;
    const Cached cached = needs.visibleRetest > 1 ? s.visible->Look(node, boundAt, frame, epoch) : Cached::None;
    if (cached == Cached::Visible) {
        Bump(kVisibleSkipped);
        seat.open = needs.meshes;
        seat.visible = true;
    } else if (cached == Cached::Settled) {
        // Visible with all its meshes (FadeNodeThunk): the engine adds it. Counted as the node and its meshes skipped, as each was counted while it was opened, so caching
        // does not read as a better yield. The count is a line the engine reads next anyway.
        BumpBy(kVisibleSkipped, 1 + std::min<std::uint32_t>(Read<std::uint32_t>(node, layout::kFadeGeomSize), 4096u));
    } else if (cached == Cached::Hidden) {
        const auto bound = ReadBound(boundAt);
        Bump(kFadeHidden);
        Bump(kHiddenReused);
        seat.open = seat.dropAll = true;
        if (s.auditing.load(relaxed)) {
            // An audit frame is the one time a reused verdict needs to say whose it is.
            const std::byte* reference = nullptr;
            OwnerOf(node, reference);
            const auto* chunks = s.chunks.load(std::memory_order_acquire);
            const ChunkId* chunk = chunks ? chunks->Find(node) : nullptr;
            AuditNote(bound, audit::kSphereFade, reference ? Read<std::uint32_t>(reference, layout::kFormId) : 0, chunk);
        }
    } else if (cached == Cached::None) {
        const auto bound = ReadBound(boundAt);
        const std::byte* reference = nullptr;
        FadeFacts facts;
        facts.flags = Read<std::uint64_t>(node, layout::kFlags);
        facts.radius = bound.radius;
        facts.owner = OwnerOf(node, reference);
        if (IsMover(facts.owner)) {
            NoteMover(bound, reference, facts.owner);
        } else {
            const auto* chunks = s.chunks.load(std::memory_order_acquire);
            const ChunkId* chunk = chunks && (facts.owner == Owner::None || needs.chunksOnly) ? chunks->Find(node) : nullptr;
            facts.isChunk = chunk != nullptr;
            if (FadeCandidateAllowed(facts, needs.chunksOnly)) {
                FadeCandidate candidate;
                candidate.node = node;
                candidate.bound = bound;
                candidate.chunk = chunk;
                seat.chunk = chunk;
                seat.form = reference ? Read<std::uint32_t>(reference, layout::kFormId) : 0;
                const auto verdict = s.culler->TestFade(candidate);
                if (verdict != Verdict::Untested) Bump(kFadeTested);
                if (verdict == Verdict::Hidden) {
                    Bump(kFadeHidden);
                    seat.open = seat.dropAll = true;
                    if (s.auditing.load(relaxed)) AuditNote(bound, s.mode == 3 ? audit::kTable : audit::kSphereFade, seat.form, chunk);
                    if (needs.visibleRetest > 1 && s.view.still) s.visible->Hidden(node, &bound, frame, needs.hiddenRetest, epoch);
                } else {
                    if (verdict == Verdict::Visible) {
                        s.visible->Visible(node, frame, needs.visibleRetest);
                        seat.visible = true;
                    }
                    seat.open = needs.meshes;
                }
            } else {
                // Actors and doors are the movers above, noted every frame. What is left here is never hidden: no need to look at its owner again next frame.
                s.visible->NotCandidate(node, frame, needs.visibleRetest);
            }
        }
    }
    return seat;
}

// The seat's rules for one mesh of a fade node it opened: true leaves the mesh out. The three flags are AddP1's ordered-group arguments for it. settled: the mesh was
// found visible (now or cached) or is no candidate, an answer that holds for the cache's interval.
bool HideMesh(const SeatScope& seat, void* geometry, const Bound& world, bool orderedStart, bool fromFirstOrdered, bool orderedEnd, bool& settled) noexcept {
    auto& s = S();
    const auto& needs = s.needs;
    const std::uint32_t frame = s.frame.load(relaxed);
    const std::uint32_t epoch = s.viewEpoch.load(relaxed);
    using Cached = VerdictCache::Cached;
    // Read before the mesh itself: most calls end here and never touch its cache lines. Hidden was only stored for a mesh that may be dropped, with its shader looked at. Ordered-group
    // state comes with the call, not with the mesh: such a call goes the whole way, where MeshMayBeCulled keeps it.
    const bool ordered = orderedStart || fromFirstOrdered || orderedEnd;
    const Cached cached = needs.visibleRetest > 1 && !ordered ? s.visible->Look(geometry, &world, frame, epoch) : Cached::None;
    bool hide = false;
    settled = false;
    if (cached == Cached::Hidden) {
        hide = true;
        if (!seat.dropAll) {
            Bump(kMeshHidden);
            Bump(kHiddenReused);
            if (s.auditing.load(relaxed)) AuditNote(world, audit::kSphereMesh, seat.form, seat.chunk);
        }
    } else if (cached == Cached::Visible && !seat.dropAll) {
        Bump(kVisibleSkipped);
        settled = true;
    } else if (cached == Cached::NotCandidate || cached == Cached::Settled) {
        settled = true;
    } else {
        MeshFacts facts;
        facts.flags = Read<std::uint64_t>(geometry, layout::kFlags);
        facts.orderedGroupStart = orderedStart;
        facts.fromFirstOrderedGroup = fromFirstOrdered;
        facts.orderedGroupEnd = orderedEnd;
        facts.skinned = Read<const void*>(geometry, layout::kSkinInstance) != nullptr;
        facts.radius = world.radius;
        if (MeshMayBeCulled(facts)) {
            if (seat.dropAll) {
                hide = true;
            } else {
                MeshCandidate candidate;
                candidate.geometry = geometry;
                candidate.bound = world;
                candidate.chunk = seat.chunk;
                const auto verdict = s.culler->TestMesh(candidate);
                if (verdict != Verdict::Untested) Bump(kMeshTested);
                if (verdict == Verdict::Hidden) {
                    hide = true;
                    Bump(kMeshHidden);
                    if (s.auditing.load(relaxed)) AuditNote(world, s.mode == 2 ? audit::kBox : audit::kSphereMesh, seat.form, seat.chunk);
                } else if (verdict == Verdict::Visible) {
                    s.visible->Visible(geometry, frame, needs.visibleRetest);
                    settled = true;
                }
            }
            if (hide && ExcludedShader(geometry)) {
                hide = false;
                Bump(kExcludedShader);
            }
            if (hide && needs.visibleRetest > 1 && s.view.still) s.visible->Hidden(geometry, &world, frame, needs.hiddenRetest, epoch);
        } else {
            s.visible->NotCandidate(geometry, frame, needs.visibleRetest);
            settled = true;
        }
    }
    return hide;
}

// iSeatHook=0: BSCullingGroup::AddP1FadeNode for every group, its meshes through MeshThunk on BSCullingGroup::AddP1.
std::uint64_t FadeThunk(void* group, void* node, void* sub) {
    auto& s = S();
    const auto original = reinterpret_cast<FadeFn>(s.origFade);
    // Timed from the entry on every path, the inert one too: every call pays it.
    const bool timed = s.sampling.load(relaxed);
    const std::uint64_t begin = timed ? __rdtsc() : 0;
    if (!s.live.load(std::memory_order_acquire) || !group || !node || Read<const void*>(group, layout::kGroupCamera) != s.camera.load(relaxed)) {
        if (timed) NoteSeat(begin);
        return original(group, node, sub);
    }
    const SeatScope seat = DecideFade(node);
    if (!seat.open) {
        if (timed) NoteSeat(begin);
        return original(group, node, sub);
    }
    const auto previous = t_seat;
    t_seat = seat;
    if (timed) NoteSeat(begin);
    const auto result = original(group, node, sub);
    t_seat = previous;
    return result;
}

std::uint64_t MeshThunk(void* group, void* geometry, const void* bound, char orderedStart, char fromFirstOrdered, char orderedEnd, void* sub) {
    auto& s = S();
    const auto original = reinterpret_cast<MeshFn>(s.origMesh);
    // Size culling first (iSeatHook=0 leaves it no AddP1 entry of its own): a mesh it leaves out never reaches the seat.
    if (s.sizeInMesh) {
        const void* sizeCamera = s.sizeCamera.load(relaxed);
        if (sizeCamera && group && Read<const void*>(group, layout::kGroupCamera) == sizeCamera &&
            !sizecull::Keep(geometry, bound, orderedStart != 0 || fromFirstOrdered != 0 || orderedEnd != 0))
            return 0;
    }
    const auto& seat = t_seat;
    const bool timed = s.sampling.load(relaxed);
    const std::uint64_t begin = timed ? __rdtsc() : 0;
    if (!seat.open) {
        if (timed) NoteSeat(begin);
        return original(group, geometry, bound, orderedStart, fromFirstOrdered, orderedEnd, sub);
    }
    bool settled = false;
    const bool hide = HideMesh(seat, geometry, ReadBound(bound), orderedStart != 0, fromFirstOrdered != 0, orderedEnd != 0, settled);
    if (timed) NoteSeat(begin);
    if (hide) return 0;
    return original(group, geometry, bound, orderedStart, fromFirstOrdered, orderedEnd, sub);
}

// iSeatHook=1. Only calls whose group culls for the main camera get here: the key gate in front of AddP1FadeNode compares the group's camera with the frame's, and while the
// switch has the hook out of the code nothing gets here at all. AddP1 is not hooked: a fade node the seat opens is added here, mesh by mesh, as AddP1FadeNode itself does it (og1
// decompile of 0x141CD0920: the geometry array brought up to date, then AddP1 for every item without flag bit 0, with the item's ordered-group bits), minus the meshes the seat
// leaves out. Timed on sampled frames like the hooks above; the engine's own AddP1 calls are left out of the time.
std::uint64_t FadeNodeThunk(void* group, void* node, void* sub) {
    auto& s = S();
    const auto original = reinterpret_cast<FadeFn>(s.origFade);
    const bool timed = s.sampling.load(relaxed);
    std::uint64_t mark = timed ? __rdtsc() : 0;
    if (!s.live.load(std::memory_order_acquire) || !group || !node || Read<const void*>(group, layout::kGroupCamera) != s.camera.load(relaxed)) {
        if (timed) NoteSeat(mark);
        return original(group, node, sub);
    }
    const SeatScope seat = DecideFade(node);
    if (!seat.open) {
        if (timed) NoteSeat(mark);
        return original(group, node, sub);
    }
    s.geomUpdate(node, true);
    const auto* items = Read<const std::byte*>(node, layout::kFadeGeomData);
    const auto count = Read<std::uint32_t>(node, layout::kFadeGeomSize);
    const auto addMesh = reinterpret_cast<MeshFn>(s.addP1);
    std::uint64_t ticks = 0;
    std::uint32_t spans = 0;
    // A node found visible whose meshes all hold their answers is handed to the engine whole until its cache entry runs out (VerdictCache::Settled).
    bool allSettled = seat.visible && !seat.dropAll && s.needs.visibleRetest > 1;
    for (std::uint32_t i = 0; items && i < count; ++i) {
        const auto* item = items + std::size_t(i) * layout::kGeomItemStride;
        const auto flags = Read<std::uint32_t>(item, layout::kGeomItemFlags);
        if (flags & 1u) continue;
        auto* geometry = Read<void*>(item, layout::kGeomItemGeometry);
        const bool orderedStart = ((flags >> 2) & 1u) != 0, fromFirstOrdered = ((flags >> 4) & 1u) != 0, orderedEnd = ((flags >> 3) & 1u) != 0;
        bool settled = true;
        if (geometry && HideMesh(seat, geometry, ReadBound(item), orderedStart, fromFirstOrdered, orderedEnd, settled)) {
            allSettled = false;
            continue;
        }
        allSettled = allSettled && settled;
        if (timed) {
            ticks += __rdtsc() - mark;
            ++spans;
        }
        addMesh(group, geometry, item, static_cast<char>(orderedStart), static_cast<char>(fromFirstOrdered), static_cast<char>(orderedEnd), sub);
        if (timed) mark = __rdtsc();
    }
    if (allSettled) {
        s.visible->Settled(node, s.frame.load(relaxed), s.needs.visibleRetest);
        Bump(kNodesSettled);
    }
    if (timed) NoteSeatTicks(ticks + (__rdtsc() - mark), spans + 1);
    return 0;
}

// [SizeCull]: BSCullingGroup::AddP1 behind size culling's key gate: only the main camera's calls get here, in frames size culling works. The seat's own calls to AddP1
// (FadeNodeThunk, iSeatHook=1) come through here as well, so a mesh the seat keeps can still be too small.
std::uint64_t SizeThunk(void* group, void* geometry, const void* bound, char orderedStart, char fromFirstOrdered, char orderedEnd, void* sub) {
    const auto original = reinterpret_cast<MeshFn>(S().origSize);
    if (!sizecull::Keep(geometry, bound, orderedStart != 0 || fromFirstOrdered != 0 || orderedEnd != 0)) return 0;
    return original(group, geometry, bound, orderedStart, fromFirstOrdered, orderedEnd, sub);
}

// [SizeCull]: BSMultiStreamInstanceTriShape::CullGroups, which AccumulatePassesFromArena calls for every walk's multistream shapes (grass, distant tree blocks)
// with the accumulator's camera ([accumulator+0x10]) right before it registers the shape. The original tests the groups against the culler's planes (+0x50); for
// the main camera, in frames size culling works, the visible groups are measured then, and a shape whose every visible group is small is not registered.
std::uint64_t CullGroupsThunk(void* shape, void* culler, void* camera) {
    auto& s = S();
    const auto result = reinterpret_cast<CullGroupsFn>(s.origCullGroups)(shape, culler, camera);
    const void* sizeCamera = s.sizeCamera.load(relaxed);
    if ((result & 0xFF) == 0 || !sizeCamera || camera != sizeCamera) return result;
    return sizecull::KeepGroups(shape) ? result : 0;
}

// [SizeCull], DrawWorld::MainAccum's entry: the frame's main camera (the culler's rules: none during a load or with a free camera), and the gate opened for it last.
void SizeBegin() noexcept {
    auto& s = S();
    s.sizeGate.SetKey(KeyGate::kNever);
    s.sizeCamera.store(nullptr, relaxed);
    void* camera = engine::Load().InjectionAllowed() && s.visCamera ? *s.visCamera : nullptr;
    if (camera && (!s.worldCamera || *s.worldCamera != camera)) camera = nullptr;
    FrameView view;
    if (camera && !BuildView(camera, view)) camera = nullptr;
    if (!sizecull::BeginFrame(camera, view.worldToClip, view.eye, view.frustum)) return;
    s.sizeCamera.store(camera, relaxed);
    if (s.sizeGate.Ready()) s.sizeGate.SetKey(reinterpret_cast<std::uintptr_t>(camera));
}

// [SizeCull], DrawWorld::DeferredPrePass's return: the gate closed, the frame's cleared bytes back, before anything else of the frame runs.
void SizeEnd() noexcept {
    auto& s = S();
    s.sizeGate.SetKey(KeyGate::kNever);
    s.sizeCamera.store(nullptr, relaxed);
    sizecull::EndWorldPass();
}

std::uint64_t AccumThunk(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) {
    auto& s = S();
    if (s.sizeHooked) SizeBegin();
    if (s.culler) Prepare();
    return reinterpret_cast<FrameFn>(s.origAccum)(a, b, c, d);
}

std::uint64_t PrePassThunk(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) {
    auto& s = S();
    const auto result = reinterpret_cast<FrameFn>(s.origPrePass)(a, b, c, d);
    if (s.sizeHooked) SizeEnd();
    if (s.culler) {
        const auto begin = Clock::now();
        AfterWorldPass();
        NoteMain(kSpotAfterWorld, begin);
    }
    return result;
}

// ---- wiring -----------------------------------------------------------------------------------------------------------------------------
bool Hook(Addr addr, const void* replacement, std::uintptr_t* slot, bool chain) {
    const auto* entry = FindAddress(engine::CurrentContext().runtime, addr);
    if (!entry || !entry->rva) {
        Log().Warn("[Cull] {}: not mapped for this game version", Name(addr));
        return false;
    }
    const auto result = HookEntry(engine::AddressOf(addr), std::span<const std::uint8_t>(entry->bytes.data(), entry->length), replacement, chain, slot);
    if (!result) {
        Stats().Refuse(Refusal::HookNotChainable);
        Log().Warn("[Cull] {}: hook refused: {}", Name(addr), result.detail);
        return false;
    }
    Log().Info("[Cull] {} {}{}", Name(addr), Name(result.status), result.detail.empty() ? "" : ", " + result.detail);
    return true;
}

// The pointer a code site's RIP-relative operand names: the site's bytes are verified with the address table, operand included.
const std::byte* RipTarget(Addr addr, std::size_t operandAt, std::size_t instructionLength) noexcept {
    if (!engine::AddressOk(addr)) return nullptr;
    const auto at = engine::AddressOf(addr);
    std::int32_t displacement = 0;
    std::memcpy(&displacement, reinterpret_cast<const void*>(at + operandAt), 4);
    return reinterpret_cast<const std::byte*>(at + instructionLength + displacement);
}

template <class T>
T FunctionAt(Addr addr) noexcept {
    return engine::AddressOk(addr) ? reinterpret_cast<T>(engine::AddressOf(addr)) : nullptr;
}

// BSPreCulledObjects::IDto3Dmap, from its code site in the address table.
std::byte* IdMapFromSite() noexcept {
    const auto* named = RipTarget(Addr::PrevisIdMapSite, layout::kIdMapSiteOperand, layout::kIdMapSiteLength);
    return named ? const_cast<std::byte*>(named) - layout::kIdMapSiteToBase : nullptr;
}

bool ResolveData() {
    auto& s = S();
    s.visCamera = reinterpret_cast<void**>(const_cast<std::byte*>(RipTarget(Addr::CullVisCameraSite, 3, 7)));
    s.worldCamera = reinterpret_cast<void**>(const_cast<std::byte*>(RipTarget(Addr::CullWorldCameraSite, 3, 7)));
    s.renderer = RipTarget(Addr::CullRendererSite, 3, 7);
    s.fullFar = reinterpret_cast<const float*>(RipTarget(Addr::CullDepthRangeSite, 4, 8));
    s.fullNear = reinterpret_cast<const float*>(RipTarget(Addr::CullDepthRangeSite, 12, 16));
    s.targets = RipTarget(Addr::CullTargetsSite, 3, 7);
    s.graphicsState = RipTarget(Addr::CullStateSite, 3, 7);
    s.waterRtti = RipTarget(Addr::CullWaterRtti, 3, 7);
    s.skyRtti = RipTarget(Addr::CullSkyRtti, 3, 7);
    s.triShapeRtti = RipTarget(Addr::CullTriShapeRtti, 3, 7);
    s.meshLodRtti = RipTarget(Addr::CullMeshLodRtti, 3, 7);
    s.previsEnabled = FunctionAt<QueryFn>(Addr::PrevisQEnabled);
    return s.visCamera && s.worldCamera && s.renderer && s.fullFar && s.fullNear && s.targets && s.graphicsState && s.waterRtti && s.skyRtti && s.triShapeRtti && s.meshLodRtti && s.previsEnabled;
}

// ---- the chunk table --------------------------------------------------------------------------------------------------------------------
std::uint64_t GridKey(std::int32_t x, std::int32_t y) noexcept { return (std::uint64_t{static_cast<std::uint32_t>(x)} << 32) | static_cast<std::uint32_t>(y); }
// Walks the attached cells' preCombined arrays once they are complete (RegisterCombinedObjectVisibility has run: the flag is set after its last id), and
// publishes the table when anything changed. Between WaitForThreads and StartThreads only the main thread touches the scene, so the arrays hold still.
// Each cell's id, its array and that array's size: what tells the table is still right, without touching a node.
std::uint64_t ChunkFingerprint() {
    auto& s = S();
    std::uint64_t fingerprint = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) { fingerprint = (fingerprint ^ value) * 0x100000001b3ull; };
    for (const auto id : s.attachedCells) {
        const auto* cell = static_cast<const std::byte*>(s.cellLookup(id));
        if (!cell || Read<std::uint8_t>(cell, layout::kFormType) != layout::kTypeCell) continue;
        const auto* loaded = Read<const std::byte*>(cell, layout::kCellLoadedData);
        if (!loaded || !Read<std::uint8_t>(loaded, layout::kLoadedRegistered)) continue;
        const auto* array = Read<void* const*>(loaded, layout::kLoadedPreCombined);
        const auto size = Read<std::uint32_t>(loaded, layout::kLoadedPreCombinedSize);
        if (!array || !size) continue;
        mix(id);
        mix(size);
        mix(reinterpret_cast<std::uintptr_t>(array));
    }
    return fingerprint;
}

void ScanChunks() {
    auto& s = S();
    if (!s.cellLookup) return;
    // A culler that does not read the scene wants the walk only when something changed: thousands of nodes and a virtual call each, every 16 frames, and no timer saw it.
    if (!s.needs.scene && ChunkFingerprint() == s.chunkFingerprint) return;
    // Only a culler that asks gets the scene, in plain data, with the chunks' live bounds. Its time is the safe point's (OnFrame times the whole scan), counted there only.
    const bool wantScene = s.needs.scene;
    std::vector<SceneCell> sceneCells;
    std::vector<Bound> sceneChunks;
    std::vector<ShadowChunk> shadowChunks;
    std::vector<ChunkTable::Entry> entries;
    std::uint64_t fingerprint = 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) { fingerprint = (fingerprint ^ value) * 0x100000001b3ull; };
    const std::uint32_t scan = ++s.scanCount;
    std::uint32_t walked = 0;
    s.gridCells.clear();
    for (const auto id : s.attachedCells) {
        const auto* cell = static_cast<const std::byte*>(s.cellLookup(id));
        if (!cell || Read<std::uint8_t>(cell, layout::kFormType) != layout::kTypeCell) continue;
        const auto* loaded = Read<const std::byte*>(cell, layout::kCellLoadedData);
        const bool registered = loaded && Read<std::uint8_t>(loaded, layout::kLoadedRegistered);
        if (const auto* place = Read<const std::byte*>(cell, layout::kCellExteriorData); place && !(Read<std::uint16_t>(cell, layout::kCellFlags) & 1u))
            s.gridCells[GridKey(Read<std::int32_t>(place, 0), Read<std::int32_t>(place, 4))] = id;
        if (wantScene) {
            SceneCell row{id, registered, static_cast<std::uint32_t>(sceneChunks.size()), 0};
            if (!registered && loaded && s.extraLookup) {
                // A cell that holds no combined art and has no refs set aside for any: wiped, with nothing to wait for. Without a way to ask, the art may still come.
                auto* list = Read<void*>(cell, layout::kCellExtraList);
                row.noCombinedArt = !Read<std::uint32_t>(loaded, layout::kLoadedPreCombinedSize) && !(list && s.extraLookup(list, layout::kExtraCombinedRefs));
                row.refsLoaded = Read<std::uint8_t>(loaded, layout::kLoadedRefsFullyLoaded) != 0;
            }
            sceneCells.push_back(row);
        }
        if (!registered) continue;
        const auto* array = Read<void* const*>(loaded, layout::kLoadedPreCombined);
        const auto size = Read<std::uint32_t>(loaded, layout::kLoadedPreCombinedSize);
        if (!array || !size) continue;
        mix(id);
        mix(size);
        mix(reinterpret_cast<std::uintptr_t>(array));
        const auto firstEntry = entries.size();
        // The walk (a flag read and a virtual call a node) only for a cell whose array changed since the last scan; the same address, size and node pointers
        // hold the same chunks.
        std::uint64_t pointers = 0xcbf29ce484222325ull;
        for (std::uint32_t k = 0; k < size; ++k) pointers = (pointers ^ reinterpret_cast<std::uintptr_t>(array[k])) * 0x100000001b3ull;
        auto& walk = s.cellWalks[id];
        walk.scan = scan;
        const bool same = walk.array == array && walk.size == size && walk.pointers == pointers;
        if (!same) {
            walk.entries.clear();
            walk.bounds.clear();
            walk.settled = false;
            walk.array = array;
            walk.size = size;
            walk.pointers = pointers;
            CountChunks<void>(std::span<void* const>(array, size), id,
                              [](const void* node) {
                                  // RegisterCombinedObjectVisibility's own test: bit 14 of the flags, then the AsFadeNode virtual.
                                  if (!(Read<std::uint32_t>(node, layout::kFlags) & kNodeFadeNode)) return false;
                                  using AsFade = const void* (*)(const void*);
                                  return Read<AsFade>(Read<const std::byte*>(node, 0), 0x30)(node) != nullptr;
                              },
                              [&](const ChunkTable::Entry& entry) { walk.entries.push_back(entry); });
            ++walked;
        }
        entries.insert(entries.end(), walk.entries.begin(), walk.entries.end());
        if (wantScene) {
            // The bounds afresh while any is unset (the cell still settles), and for a settled cell one scan in eight (by cell): a bound that changed shows within
            // eight scans, a change of art at once (its array changes).
            if (!same || !walk.settled || ((id + scan) & 7u) == 0) {
                walk.bounds.resize(walk.entries.size());
                bool settled = true;
                for (std::size_t k = 0; k < walk.entries.size(); ++k) {
                    walk.bounds[k] = ReadBound(static_cast<const std::byte*>(walk.entries[k].node) + layout::kWorldBound);
                    settled = settled && walk.bounds[k].radius > 0.f;
                }
                walk.settled = settled;
            }
            sceneChunks.insert(sceneChunks.end(), walk.bounds.begin(), walk.bounds.end());
            sceneCells.back().chunks = static_cast<std::uint32_t>(entries.size() - firstEntry);
            // The engine's previs id of each chunk, for the shadow compare and for iFeedMode=1's filter.
            if (s.shadow || s.feedMode == 1) {
                const auto* place = Read<const std::byte*>(cell, layout::kCellExteriorData);
                const bool exterior = !(Read<std::uint16_t>(cell, layout::kCellFlags) & 1u) && place;
                const auto gridX = exterior ? Read<std::int32_t>(place, 0) : 0, gridY = exterior ? Read<std::int32_t>(place, 4) : 0;
                for (auto i = firstEntry; i < entries.size(); ++i)
                    shadowChunks.push_back(ShadowChunk{PrevisIdOfChunk(gridX, gridY, exterior, entries[i].id.index), entries[i].id, sceneChunks[sceneCells.back().firstChunk + (i - firstEntry)]});
            }
        }
    }
    // Cells not attached any more: their walks go (their nodes may be freed).
    std::erase_if(s.cellWalks, [&](const auto& entry) { return entry.second.scan != scan; });
    if (walked) Stats().Add(Counter::CullCellsWalked, walked);
    if (s.feedMode == 1) {
        std::vector<std::uint32_t> previsIds;
        previsIds.reserve(shadowChunks.size());
        for (const auto& chunk : shadowChunks) previsIds.push_back(chunk.previsId);
        s.filterIndex.Build(previsIds);
        s.filterChunks = std::move(shadowChunks);
    } else if (s.shadow) {
        s.shadowChunks = std::move(shadowChunks);
    }
    if (wantScene) s.culler->OnScene(SceneScan{sceneCells, sceneChunks});
    if (fingerprint == s.chunkFingerprint) return;
    s.chunkFingerprint = fingerprint;
    auto table = std::make_unique<const ChunkTable>(std::span<const ChunkTable::Entry>(entries));
    s.chunks.store(table.get(), std::memory_order_release);
    Stats().Add(Counter::CullChunkTables);
    // Holds the current count: the difference wraps correctly when the table shrinks.
    Stats().Add(Counter::CullChunksKnown, table->Size() - s.chunkCount);
    s.chunkCount = table->Size();
    s.chunkTables.push_back(std::move(table));
    // The frame's jobs have finished at the safe point; a few old tables are kept all the same.
    while (s.chunkTables.size() > 8) s.chunkTables.pop_front();
}

// ---- iFeedMode: the table's answer handed to the engine ------------------------------------------------------------------------------------
// The engine's previs path, OG 1.10.163 (previs-research findings of 8 Nov 2026, dumps og-a, og-b, p2, p5, og3):
//   Main::LaunchVisibilityQueries -> MultiCellVisibilityData::LaunchQuery(visibility, camera): four Umbra portal jobs, state +0x100 = 1 or 2 (main thread in OnIdle, or a job of
//     JobListManager::ActorAndCellUpdates; either way never during the safe point).
//   DrawWorld::Render_PreUI -> DoUmbraQuery -> DoQuery(visibility, camera, ...): waits for the jobs, fills PreCulledIDA with the visible static ids, runs the dynamic objects' query
//     against Umbra's occlusion buffer into the main arena, and for the sun and the rain the same into their lists and arenas; then TrySwapTomes; state back to 0.
//   DrawWorld::BuildSceneLists -> AddToCullingGroup: each id through the id map (Get3DForID, under IDMapLock) into the main view's culling group, marked visible there (no frustum
//     test of its own while previs is on), TrackVisibility(id); then the arena's records; then the visibility callbacks (lights, grass, LOD blocks) with what was tracked.
// iFeedMode=1: DoQuery runs; afterwards the chunks the table hides leave PreCulledIDA. iFeedMode=2: where a live table holds a view cell at the camera, LaunchQuery starts nothing
// and DoQuery is ours: the main list is every id in the id map whose bound touches the frustum, minus the chunks the table hides; the dynamic objects go through the engine's own
// query with an occlusion buffer of ours, whose tests TestAabbThunk answers (frustum for the main view, the sun's sweep for the sun, range for the rain), so their records, fade
// state, bit 42 and TrackVisibility are the engine's; the sun's list gets the static casters whose shadow can reach the view (chosen once for a pose and reused), the rain's every
// static id in its column (their own passes frustum-test them); TrySwapTomes last, as DoQuery does it. An unmoved camera reuses the main list.
// Anything we cannot answer for draws: an id with no bound, an id registered since the set was read, a camera without a table (Umbra runs as before). The landscape's
// rows (an id with a visibility callback: TESObjectLAND's, og-e) always go in, so AddToCullingGroup draws the land and marks it visible for its grass; TrackVisibility(id)
// has no caller in DoQuery or BackgroundQuery::CombineResult, only AddToCullingGroup and its twin, so a fed id is tracked as previs's own would be. In exteriors the feed
// answers only while the set holds such rows (TerrainOk).

void SpinUnlock(std::byte* lock) noexcept {
    auto* count = reinterpret_cast<volatile LONG*>(lock + layout::kSpinCount);
    auto* owner = reinterpret_cast<volatile LONG*>(lock + layout::kSpinOwner);
    if (*count == 1) {
        *owner = 0;
        InterlockedCompareExchange(count, 0, 1);
    } else {
        InterlockedDecrement(count);
    }
}

// Every id of BSPreCulledObjects' id map with its node's world bound and the chunk it is, read under the map's own lock: no entry can leave (and free its node) while it is held,
// and every node read is one the map holds. The log's head and the change count are taken before the lock: an id the hook pushed before then was in the map before the lock.
// Most of a read is what the last one saw: a map slot holding the id and node it held then is that row again (slotSeen, a sequential compare), and the row keeps its bound
// and chunk. Only new rows, an eighth of the old ones in turn (a static that moved is seen within eight reads, which FeedSafePoint spaces 32 safe points apart at most) and
// rows without a bound touch their node; only 0xFD ids (PrevisIdOfChunk) can be chunks, and an old one keeps its chunk while the chunk table is the one the last read used.
// A read that finds every row as it was, where it was, keeps the set's generation.
bool MatchRefs();

// What the id map holds, for the log: rows by id high byte, by the raw form type of the node's owner (userData; none: no owner) with how many have a bound, and by
// the node's class (NiObject::GetRTTI's name), the 16 commonest.
void LogSetCensus(const feed::StaticSet& set) {
    std::uint32_t high[256]{};
    std::map<std::uint32_t, std::array<std::uint32_t, 2>> types;
    std::map<const void*, std::uint32_t> classes;
    using GetRtti = const void* (*)(const void*);
    for (std::size_t i = 0; i < set.Size(); ++i) {
        ++high[set.ids[i] >> 24];
        const auto* node = static_cast<const std::byte*>(set.node[i]);
        const auto* owner = node ? Read<const std::byte*>(node, layout::kUserData) : nullptr;
        const std::uint32_t type = owner ? Read<std::uint8_t>(owner, layout::kFormType) : 0x100u;
        auto& count = types[type];
        ++count[0];
        if (set.r[i] >= 0.f) ++count[1];
        const auto* table = node ? Read<const std::byte*>(node, 0) : nullptr;
        ++classes[table ? Read<GetRtti>(table, 0x10)(node) : nullptr];
    }
    std::string text = std::format("[Cull] feed census: {} rows ({} chunks, {} without a bound, {} as LAND); by id high byte:", set.Size(), set.chunks, set.unknownBounds,
                                   S().landIds.size());
    for (std::uint32_t h = 0; h < 256; ++h)
        if (high[h]) text += std::format(" {:02X}={}", h, high[h]);
    text += "; by owner form type (rows/with a bound):";
    for (const auto& [type, count] : types) text += type == 0x100u ? std::format(" none={}/{}", count[0], count[1]) : std::format(" {:02X}={}/{}", type, count[0], count[1]);
    text += "; by node class:";
    std::vector<std::pair<std::uint32_t, const void*>> sorted;
    for (const auto& [rtti, count] : classes) sorted.emplace_back(count, rtti);
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.first > b.first; });
    for (std::size_t k = 0; k < sorted.size() && k < 16; ++k) {
        const auto* rtti = static_cast<const std::byte*>(sorted[k].second);
        const char* name = rtti && IsReadable(reinterpret_cast<std::uintptr_t>(rtti), 8) ? Read<const char*>(rtti, 0) : nullptr;
        std::string shown = "?";
        if (name && IsReadable(reinterpret_cast<std::uintptr_t>(name), 1)) {
            shown.clear();
            for (std::size_t c = 0; c < 48 && name[c] >= 0x20 && name[c] < 0x7F; ++c) shown += name[c];
        }
        text += std::format(" {}={}", shown, sorted[k].first);
    }
    Log().Info("{}", text);
}

constexpr std::size_t kNullNodesListed = 1024;

// The landscape and the visibility callbacks, for the log (safe point: the ids' forms are looked up): the id callbacks and how many have a row; the rows that are
// neither a chunk nor a reference's own 3D, by the id's form type, and how many have a callback; id map entries in use without a node, by id high byte and form type.
void LogLandCensus(const feed::StaticSet& set) {
    auto& s = S();
    const auto formType = [&](std::uint32_t id) -> std::uint32_t {
        const auto* form = s.cellLookup ? static_cast<const std::byte*>(s.cellLookup(id)) : nullptr;
        return form ? Read<std::uint8_t>(form, layout::kFormType) : 0x100u;
    };
    const auto typeText = [](const std::map<std::uint32_t, std::uint32_t>& counts) {
        std::string text;
        for (const auto& [type, count] : counts) text += type == 0x100u ? std::format(" none={}", count) : std::format(" {:02X}={}", type, count);
        return text.empty() ? std::string(" -") : text;
    };
    std::uint32_t withRow = 0;
    for (const auto id : s.callbackIds.Ids()) withRow += set.Contains(id) ? 1u : 0u;
    std::map<std::uint32_t, std::uint32_t> otherTypes, nullTypes;
    std::uint32_t others = 0, othersWithCallback = 0, nullHigh[256]{};
    for (std::size_t i = 0; i < set.Size(); ++i) {
        const std::uint32_t id = set.ids[i];
        if ((id >> 24) == 0xFDu) continue;
        const auto* node = static_cast<const std::byte*>(set.node[i]);
        const auto* owner = node ? Read<const std::byte*>(node, layout::kUserData) : nullptr;
        if (owner && Read<std::uint8_t>(owner, layout::kFormType) == layout::kTypeRefr) continue;
        ++others;
        ++otherTypes[formType(id)];
        if (s.callbackIds.Contains(id)) ++othersWithCallback;
    }
    for (const auto id : s.nullNodeIds) {
        ++nullHigh[id >> 24];
        ++nullTypes[formType(id)];
    }
    const auto callbacks = static_cast<std::uint32_t>(s.callbackIds.Size());
    std::string text = std::format("[Cull] feed census, landscape: {} id callbacks ({} with a row, {} without); {} rows neither chunk nor reference ({} with a callback), "
                                   "by the id's form type:{}; {} id map entries in use without a node",
                                   callbacks, withRow, callbacks - withRow, others, othersWithCallback, typeText(otherTypes), s.nullNodeRows);
    if (s.nullNodeRows) {
        text += ", by id high byte:";
        for (std::uint32_t h = 0; h < 256; ++h)
            if (nullHigh[h]) text += std::format(" {:02X}={}", h, nullHigh[h]);
        text += std::format("; by the id's form type{}:{}", s.nullNodeIds.size() < s.nullNodeRows ? " (the first listed)" : "", typeText(nullTypes));
    }
    Log().Info("{}", text);
}

// Whether an engine map's entry array can be read, asked of the system (IsReadable: a VirtualQuery, milliseconds for a large region) once per array and capacity and
// never under the map's lock. The caller holds `lock` and read `entries` and `capacity` under it; for a pair not asked about before, the lock is let go for the
// question and taken again. `moved`: the map held another array or capacity afterwards, about which nothing is known yet: the caller skips this read.
bool MapReadable(State::MapSeen& seen, std::byte* lock, const std::byte* map, std::size_t capacityAt, std::size_t entriesAt, const std::byte* entries, std::uint32_t capacity,
                 std::size_t stride, bool& moved) noexcept {
    moved = false;
    if (seen.entries == entries && seen.capacity == capacity) return true;
    SpinUnlock(lock);
    const bool readable = IsReadable(reinterpret_cast<std::uintptr_t>(entries), std::size_t(capacity) * stride);
    S().spinLock(lock, nullptr);
    moved = Read<std::uint32_t>(map, capacityAt) != capacity || Read<const std::byte*>(map, entriesAt) != entries;
    if (!readable || moved) return false;
    seen = State::MapSeen{entries, capacity};
    return true;
}

// The ids with a visibility callback, under the callback maps' own lock, taken alone (the engine takes the id map's lock first where it holds both; this never holds
// both). False when the map is not mapped or does not look like one: no row is known as landscape then, and exteriors keep Umbra (TerrainOk).
bool ReadCallbackIds() {
    auto& s = S();
    if (!s.callbackMap || !s.callbackLock || !s.spinLock) {
        s.callbackIds.Clear();
        return false;
    }
    s.spinLock(s.callbackLock, nullptr);
    struct Release {
        std::byte* lock;
        ~Release() { SpinUnlock(lock); }
    } release{s.callbackLock};
    const auto capacity = Read<std::uint32_t>(s.callbackMap, layout::kScatterCapacity);
    const auto* entries = Read<const std::byte*>(s.callbackMap, layout::kScatterEntries);
    bool moved = false;
    if (capacity && (!entries || (capacity & (capacity - 1)) != 0 || capacity > (1u << 20) ||
                     !MapReadable(s.callbackMapSeen, s.callbackLock, s.callbackMap, layout::kScatterCapacity, layout::kScatterEntries, entries, capacity,
                                  layout::kCallbackEntryStride, moved))) {
        if (moved) {
            Stats().Add(Counter::CullFeedMapsMoved);
        } else if (!s.callbacksWarned) {
            s.callbacksWarned = true;
            Log().Warn("[Cull] feed: the engine's visibility callback map does not look like one (capacity {}, entries {}): no landscape row is known, exteriors keep Umbra",
                       capacity, static_cast<const void*>(entries));
        }
        s.callbackIds.Clear();
        return false;
    }
    s.callbackIds.Read(capacity ? entries : nullptr, capacity, layout::kCallbackEntryStride, layout::kCallbackEntryNext);
    return true;
}

bool ReadStaticSet() {
    auto& s = S();
    if (!s.idMap || !s.idMapLock || !s.spinLock || s.idMapUnreadable) return false;
    // First the ids with a visibility callback (the landscape's), so the rows read next can be told by them.
    ReadCallbackIds();
    std::uint32_t nullNodes = 0;
    s.nullNodeIds.clear();
    const auto mark = s.idLog.Head();
    const auto changes = s.idMapChanges.load(std::memory_order_acquire);
    const auto begin = Clock::now();
    const auto& old = s.staticSet;
    auto& set = s.nextSet;
    auto& seen = s.slotSeen;
    auto& rowSlot = s.rowSlot;
    auto& rowOld = s.rowOld;
    const auto* chunks = s.chunks.load(std::memory_order_acquire);
    const bool sameChunks = s.setRead && chunks == s.setChunkTable;
    const std::uint32_t phase = s.refreshPhase & 7u;
    std::uint32_t nodesRead = 0;
    bool changed = !s.setRead;
    {
        s.spinLock(s.idMapLock, nullptr);
        struct Release {
            std::byte* lock;
            ~Release() { SpinUnlock(lock); }
        } release{s.idMapLock};
        const auto capacity = Read<std::uint32_t>(s.idMap, layout::kIdMapCapacity);
        const auto* entries = Read<const std::byte*>(s.idMap, layout::kIdMapEntries);
        bool moved = false;
        if (capacity && (!entries || (capacity & (capacity - 1)) != 0 || capacity > (1u << 24) ||
                         !MapReadable(s.idMapSeen, s.idMapLock, s.idMap, layout::kIdMapCapacity, layout::kIdMapEntries, entries, capacity, layout::kIdEntryStride, moved))) {
            if (moved) {
                Stats().Add(Counter::CullFeedMapsMoved);
            } else {
                // Latched until the next load (Reset): asked again at every safe point this costs both locks and, for an array the system will not read, a
                // VirtualQuery each time. The feed stands down meanwhile (FeedSafePoint) and the engine's own query answers.
                s.idMapUnreadable = true;
                if (!s.idMapWarned) {
                    s.idMapWarned = true;
                    Log().Warn("[Cull] feed: the engine's id map does not look like one (capacity {}, entries {}): previs runs as before", capacity, static_cast<const void*>(entries));
                }
            }
            return false;
        }
        // A map that grew was rehashed: its slots hold other entries now.
        if (!s.setRead || seen.size() != capacity) seen.assign(capacity, State::SlotSeen{});
        set.Clear();
        set.Reserve(std::max<std::size_t>({old.Size() + 1024, capacity / 2, 1024}));
        rowSlot.clear();
        rowSlot.reserve(set.ids.capacity());
        rowOld.clear();
        rowOld.reserve(set.ids.capacity());
        s.landIds.clear();
        for (std::uint32_t i = 0; i < capacity; ++i) {
            const auto* entry = entries + std::size_t(i) * layout::kIdEntryStride;
            const bool inUse = Read<const void*>(entry, layout::kIdEntryNext) != nullptr;
            const auto* node = inUse ? Read<const std::byte*>(entry, layout::kIdEntryNode) : nullptr;
            if (!node) {
                seen[i] = State::SlotSeen{};
                // UpdateIDto3DMap removes an id it is given no node for (og-b), so an entry in use without one is not expected: counted, and listed for the census.
                if (inUse) {
                    ++nullNodes;
                    if (s.nullNodeIds.size() < kNullNodesListed) s.nullNodeIds.push_back(Read<std::uint32_t>(entry, 0));
                }
                continue;
            }
            const auto id = Read<std::uint32_t>(entry, 0);
            std::int32_t row = -1;
            if (s.setRead) {
                const auto& last = seen[i];
                if (last.id == id && last.node == node) {
                    row = last.row;
                } else {
                    row = old.Find(id);
                    if (row >= 0 && old.node[static_cast<std::size_t>(row)] != node) row = -1;
                }
            }
            const auto at = static_cast<std::size_t>(row);
            Bound bound;
            bool landOwner = false;
            if (row >= 0 && old.r[at] >= 0.f && ((id * 0x9E3779B1u) >> 29) != phase) {
                bound = old.BoundOf(at);
            } else {
                bound = ReadBound(node + layout::kWorldBound);
                ++nodesRead;
                // Only what the feed understands is culled: a chunk, or a reference's own 3D. Anything else (the landscape among it: the cell's land node, drawn
                // only when AddToCullingGroup finds its id in the list, its id callback the land's grass) goes in every frame as an unknown bound, as previs would
                // have it when in doubt. Such a row has no bound to keep, so it is looked at again at every read.
                if ((id >> 24) != 0xFDu) {
                    const auto* owner = Read<const std::byte*>(node, layout::kUserData);
                    const std::uint8_t type = owner ? Read<std::uint8_t>(owner, layout::kFormType) : 0;
                    if (type != layout::kTypeRefr) {
                        bound.radius = 0.f;
                        landOwner = type == layout::kTypeLand;
                    }
                }
            }
            // The landscape: a row with a visibility callback (only TESObjectLAND registers one by id; its node is the cell's land node, with no owner) always goes in as
            // an unknown bound, so AddToCullingGroup draws the land and marks its id visible (TrackVisibility), and the callback keeps the land's grass.
            if (s.callbackIds.Contains(id)) {
                bound.radius = 0.f;
                s.landIds.push_back(id);
            } else if (landOwner) {
                s.landIds.push_back(id);
            }
            ChunkId carried;
            const ChunkId* chunk = nullptr;
            if ((id >> 24) == 0xFDu) {
                if (row >= 0 && sameChunks) {
                    if (old.IsChunk(at)) {
                        carried = old.chunk[at];
                        chunk = &carried;
                    }
                } else if (chunks) {
                    chunk = chunks->Find(node);
                }
            }
            rowSlot.push_back(i);
            rowOld.push_back(row);
            set.Add(id, bound, chunk, node);
            // As stored (an unknown bound as unknown), against the old row.
            if (row < 0 || set.x.back() != old.x[at] || set.y.back() != old.y[at] || set.z.back() != old.z[at] || set.r.back() != old.r[at] ||
                set.chunk.back().cell != old.chunk[at].cell || set.chunk.back().index != old.chunk[at].index)
                changed = true;
        }
    }
    // The lock is released: what follows is our own data only.
    set.Seal();
    if (set.Size() != old.Size()) changed = true;
    for (std::size_t k = 0; k < rowSlot.size(); ++k) {
        const std::uint32_t row = set.placed[k];
        seen[rowSlot[k]] = State::SlotSeen{set.ids[row], static_cast<std::int32_t>(row), set.node[row]};
        // Every row where it stood: the set is the old one exactly, and what was built on its rows (the table's bits, the sun's casters, the main list) holds.
        if (!changed && static_cast<std::int32_t>(row) != rowOld[k]) changed = true;
    }
    std::swap(s.staticSet, s.nextSet);
    if (s.atSafePoint && MatchRefs()) changed = true;
    if (changed) ++s.setGeneration;
    else Stats().Add(Counter::CullFeedSetsSame);
    ++s.refreshPhase;
    const auto& now = s.staticSet;
    s.setMark = mark;
    s.setChanges = changes;
    s.setChunkFingerprint = s.chunkFingerprint;
    s.setChunkTable = chunks;
    s.setAge = 0;
    s.setRead = true;
    // The frame's lists are built in these: room for all of it once, so the frame allocates nothing.
    const std::size_t room = now.Size() + feed::IdLog::kSlots;
    s.mainIds.reserve(room);
    s.shadowIdsOut.reserve(room);
    s.rainIdsOut.reserve(room);
    s.casters.ids.reserve(room);
    s.chunkBits.reserve(now.Size());
    s.logIds.reserve(feed::IdLog::kSlots);
    s.staleIds.reserve(feed::IdLog::kSlots);
    s.twinScratch.reserve(room);
    Stats().Add(Counter::CullFeedSets);
    Stats().Add(Counter::CullFeedSetNodesRead, nodesRead);
    Stats().Add(Counter::CullFeedLandRows, s.landIds.size() - s.landShown);  // a gauge
    s.landShown = s.landIds.size();
    {
        // Gauges: the ids with a visibility callback, those of them with no row (nothing marks them visible, previs's own lists neither), in-use entries without a node.
        std::uint64_t noRow = 0;
        for (const auto id : s.callbackIds.Ids()) noRow += now.Contains(id) ? 0u : 1u;
        s.nullNodeRows = nullNodes;
        const auto gauge = [](Counter counter, std::uint64_t value, std::uint64_t& shown) {
            Stats().Add(counter, value - shown);
            shown = value;
        };
        gauge(Counter::CullFeedCallbackIds, s.callbackIds.Size(), s.callbackShown);
        gauge(Counter::CullFeedCallbackIdsNoRow, noRow, s.callbackNoRowShown);
        gauge(Counter::CullFeedNullNodeRows, nullNodes, s.nullNodeShown);
    }
    // The read ends here for its time counters (microsSet, setWorstMicros, the per-second setMs): the census below is the log's, and a walk of every node of its own.
    const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count());
    // The census (log only): once per exterior cell set, the first eight, at the safe point (it reads every node once).
    if (s.atSafePoint && !s.gridCells.empty() && s.censusCount < 8 && s.chunkFingerprint != s.censusFingerprint) {
        s.censusFingerprint = s.chunkFingerprint;
        ++s.censusCount;
        Guarded("cull feed census", Feature::Cull, [&] {
            LogSetCensus(now);
            LogLandCensus(now);
        });
    }
    // Gauges: the current size and the slowest read so far (the differences wrap correctly when a value goes down).
    Stats().Add(Counter::CullFeedSetIds, now.Size() - s.setIdsShown);
    s.setIdsShown = now.Size();
    Stats().Add(Counter::CullFeedMicrosSet, micros);
    if (micros > s.setWorstShown) {
        Stats().Add(Counter::CullFeedSetWorstMicros, micros - s.setWorstShown);
        s.setWorstShown = micros;
    }
    s.feedSecond.setMs += static_cast<double>(micros) / 1000.0;
    return true;
}

// Table format 2: every reference row of the set matched in its owner cell's manifest (the grid square of its position; an interior's own cell), as the spec has it:
// FindRef, then MatchesRef on RefPlacementHash(form, base, position, rotation, scale) and the live bound. A row keeps its match while its node and the manifests stay.
// Only the reference whose own form id is the row's id: an id the engine looks up in every file may stand for another file's reference. Safe point only (engine
// data). True when any row's match changed.
bool MatchRefs() {
    auto& s = S();
    auto* tables = dynamic_cast<VisTableCuller*>(s.culler);
    if (!tables || !tables->AnyRefs()) {
        const bool had = !s.refMatches.empty();
        s.refMatches.clear();
        return had;
    }
    const auto key = tables->RefsKey();
    const auto& set = s.staticSet;
    bool changed = false;
    for (std::size_t i = 0; i < set.Size(); ++i) {
        if (set.IsChunk(i) || !(set.r[i] >= 0.f)) continue;
        const std::uint32_t id = set.ids[i];
        if ((id >> 24) == 0xFDu) continue;
        auto& match = s.refMatches[id];
        if (match.node == set.node[i] && match.key == key) continue;
        const auto before = match.index;
        match.node = set.node[i];
        match.key = key;
        match.owner = 0;
        match.index = -1;
        const auto* ref = Read<const std::byte*>(set.node[i], layout::kUserData);
        if (ref && Read<std::uint8_t>(ref, layout::kFormType) == layout::kTypeRefr && Read<std::uint32_t>(ref, layout::kFormId) == id) {
            const auto* base = Read<const std::byte*>(ref, layout::kRefBase);
            const auto* parent = Read<const std::byte*>(ref, layout::kRefParent);
            if (base && parent && Read<std::uint8_t>(parent, layout::kFormType) == layout::kTypeCell) {
                float pos[3], rot[3];
                std::memcpy(pos, ref + layout::kRefPosition, 12);
                std::memcpy(rot, ref + layout::kRefAngle, 12);
                const float scale = static_cast<float>(Read<std::uint16_t>(ref, layout::kRefScale)) / 100.f;
                std::uint32_t owner = 0;
                if (Read<std::uint16_t>(parent, layout::kCellFlags) & 1u) {
                    owner = Read<std::uint32_t>(parent, layout::kFormId);
                } else if (std::isfinite(pos[0]) && std::isfinite(pos[1])) {
                    const auto gx = static_cast<std::int32_t>(std::floor(std::clamp(pos[0] / 4096.f, -1.0e6f, 1.0e6f)));
                    const auto gy = static_cast<std::int32_t>(std::floor(std::clamp(pos[1] / 4096.f, -1.0e6f, 1.0e6f)));
                    const auto at = s.gridCells.find(GridKey(gx, gy));
                    owner = at == s.gridCells.end() ? 0 : at->second;
                }
                if (owner) {
                    const auto hash = vis::RefPlacementHash(id, Read<std::uint32_t>(base, layout::kFormId), pos, rot, scale, false);
                    match.owner = owner;
                    match.index = tables->MatchRef(owner, id, hash, set.BoundOf(i));
                }
            }
        }
        if (match.index != before) changed = true;
    }
    // Ids that left the set.
    if (s.refMatches.size() > set.Size() / 2 + 1024 || key != s.refMatchesKey) std::erase_if(s.refMatches, [&](const auto& entry) { return !set.Contains(entry.first); });
    s.refMatchesKey = key;
    return changed;
}

// The ids the log holds since the set was read that go into every list unculled, each once: those not in the set, and those the set holds with another node than the
// engine mapped the id to since (staleIds as well: the row is the old node's, with its bound and its table bit; every list takes the id from the log's side only).
// False: the log ran out (or a writer is mid-way): read the set again.
bool TakeLoggedIds() {
    auto& s = S();
    return feed::TakeLogged(s.idLog, s.setMark, s.staticSet, s.logIds, s.staleIds);
}

// One of the engine's id lists set to `ids`, as DoQuery fills it: SetSize, then the ids from the start. An empty answer leaves the list as it is (EndFrame emptied it).
void WriteIds(void* array, const std::vector<std::uint32_t>& ids) {
    auto& s = S();
    if (!array || ids.empty()) return;
    const auto count = static_cast<std::uint32_t>(ids.size());
    s.setSize(array, count);
    auto* data = Read<std::uint32_t*>(array, layout::kArrayData);
    if (!data || Read<std::uint32_t>(array, layout::kArraySize) != count) throw std::runtime_error("an id list did not take its size");
    std::memcpy(data, ids.data(), ids.size() * sizeof(std::uint32_t));
}

// The sun's static casters are reused while the eye stays within kCasterMove of where they were chosen, the view turns less than kCasterTurn (radians) and keeps its
// frustum, the sun turns less than kCasterSunTurn and the shadow reach is the same or up to kCasterMove shorter. They were chosen with planes widened for exactly that
// (the frustum's sides turned out by twice kCasterTurn: a side plane turned about its own edge moves less than the turn near the frustum's corners), and with the sun
// lowered by kCasterSunTurn (a lower sun throws longer shadows), so a reused list holds what a fresh one would.
constexpr float kCasterMove = 128.f, kCasterTurn = 0.0524f, kCasterSunTurn = 0.0087f;
// Without a shadow distance from the engine, how far a sun shadow may run. Without a sun direction, how far around the view the dynamic casters are taken (as before).
constexpr float kNoShadowDistanceLength = 20000.f, kShadowSideUnswept = 1024.f;

// The camera's forward and up axes (rotation columns 0 and 1: local X forward, Y up).
void CameraAxes(const void* camera, float forward[3], float up[3]) noexcept {
    float r[3][3];
    ReadRotation(camera, r);
    for (int i = 0; i < 3; ++i) {
        forward[i] = r[i][0];
        up[i] = r[i][1];
    }
}

// The camera's frustum planes with every side turned out by `turn` radians.
bool EnlargedPlanes(const void* camera, float turn, feed::Planes& out) noexcept {
    Frustum f = ReadFrustum(camera);
    const auto widen = [&](float& low, float& high) {
        if (!(low < high)) return false;
        low = std::tan(std::max(std::atan(low) - turn, -1.5f));
        high = std::tan(std::min(std::atan(high) + turn, 1.5f));
        return true;
    };
    if (f.ortho || !widen(f.left, f.right) || !widen(f.bottom, f.top)) return false;
    Mat4d cameraToClip, inverse;
    if (!CameraToClip(f, cameraToClip) || !Invert(CameraWorldExact(camera), inverse)) return false;
    return feed::MakePlanes(Multiply(cameraToClip, inverse), ReadEye(camera), out);
}

bool SameFrustum(const Frustum& a, const Frustum& b) noexcept {
    return a.left == b.left && a.right == b.right && a.top == b.top && a.bottom == b.bottom && a.nearPlane == b.nearPlane && a.farPlane == b.farPlane && a.ortho == b.ortho;
}

bool CastersHold(const State::CasterCache& cache, const std::array<float, 3>& eye, const float forward[3], const float up[3], const Frustum& frustum, const float sun[3],
                 float farDistance, std::uint64_t set) noexcept {
    if (!cache.valid || cache.set != set || !SameFrustum(cache.frustum, frustum) || !EyeWithin(eye, cache.eye, kCasterMove)) return false;
    if (!(farDistance <= cache.farDistance && farDistance >= cache.farDistance - kCasterMove)) return false;
    const auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    return dot(forward, cache.forward) >= std::cos(kCasterTurn) && dot(up, cache.up) >= std::cos(kCasterTurn) && dot(sun, cache.sun) >= std::cos(kCasterSunTurn);
}

// The sun's static casters for this pose and sun, into s.casters: what can throw a shadow into the view or near it for as long as the cache holds (CastersHold).
void BuildCasters(void* camera, const feed::Planes& planes, const float forward[3], const float up[3], const Frustum& frustum, float farDistance) {
    auto& s = S();
    const auto begin = Clock::now();
    auto& cache = s.casters;
    feed::Planes wide;
    if (!EnlargedPlanes(camera, 2.f * kCasterTurn, wide)) wide = feed::Widened(planes, kCasterMove);
    const float side = feed::kShadowSide + kCasterMove + s.shadowMaxLength * kCasterSunTurn;
    const auto cachePlanes = feed::ShadowPlanes(wide, side, farDistance + kCasterMove);
    feed::Sweep lowered = s.shadowSweep;
    lowered.sinElevation = std::sin(std::asin(std::clamp(lowered.sinElevation, -1.f, 1.f)) - kCasterSunTurn);
    lowered.oneWay = lowered.sinElevation >= feed::kFlatSun;
    cache.ids.clear();
    feed::SelectCasters(s.staticSet, cachePlanes, lowered, feed::kStaticRelief, s.shadowMaxLength, s.shadowMinRatio, cache.ids);
    feed::DropExpandedTwins(cache.ids, s.twinScratch);
    cache.valid = true;
    cache.eye = planes.eye;
    std::memcpy(cache.forward, forward, sizeof cache.forward);
    std::memcpy(cache.up, up, sizeof cache.up);
    std::memcpy(cache.sun, s.shadowSweep.dir, sizeof cache.sun);
    cache.frustum = frustum;
    cache.farDistance = farDistance;
    cache.set = s.setGeneration;
    const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count());
    Stats().Add(Counter::CullFeedCastersBuilt);
    Stats().Add(Counter::CullFeedMicrosCasters, micros);
    if (micros > s.castersWorstShown) {
        // A gauge: the slowest build so far.
        Stats().Add(Counter::CullFeedCastersWorstMicros, micros - s.castersWorstShown);
        s.castersWorstShown = micros;
    }
    ++s.feedSecond.castersBuilt;
}

// ---- iFeedDynamicOcclusion=1: the dynamic objects against our Hi-Z ------------------------------------------------------------------------
// What moves is cut out of the depth before it is reduced, so what occludes is what stood still. A box counts as moved when its exact bound was not among the boxes
// the main query tested the frame before: a static (a previs-dead cell's loose statics are dynamic objects too) keeps its bound bit for bit and stays an occluder. Only
// moved boxes at least kDynamicOccluderRadius large are cut (a smaller one fills no grid texel); above the reduce's kMaxMovers they are merged into the nearest kept one
// (a larger cut-out: less occlusion, never a wrong one), above kMoverPool the frame gets no capture.
constexpr float kDynamicOccluderRadius = 24.f;
// How long Replace waits for the helper's pyramid; past it the frame tests the frustum only.
constexpr auto kPyramidWait = std::chrono::microseconds(500);
bool SamePlanes(const feed::Planes& a, const feed::Planes& b) noexcept;

std::uint64_t BoxKey(const float* lo, const float* hi) noexcept {
    std::uint32_t v[6];
    std::memcpy(v, lo, 12);
    std::memcpy(v + 3, hi, 12);
    std::uint64_t h = 0x9E3779B97F4A7C15ull;
    for (const auto x : v) h = vis::Mix64(h ^ x);
    return h | 1u;  // 0 is a free slot
}
void SeenInsert(std::atomic<std::uint64_t>* table, std::uint64_t key) noexcept {
    constexpr std::uint32_t mask = State::FeedDepth::kSeenSlots - 1;
    auto at = static_cast<std::uint32_t>(key >> 40) & mask;
    for (std::uint32_t n = 0; n < 64; ++n, at = (at + 1) & mask) {
        std::uint64_t slot = table[at].load(relaxed);
        if (slot == key) return;
        if (slot == 0) {
            if (table[at].compare_exchange_strong(slot, key, relaxed) || slot == key) return;
        }
    }
}
bool SeenHas(const std::atomic<std::uint64_t>* table, std::uint64_t key) noexcept {
    constexpr std::uint32_t mask = State::FeedDepth::kSeenSlots - 1;
    auto at = static_cast<std::uint32_t>(key >> 40) & mask;
    for (std::uint32_t n = 0; n < 64; ++n, at = (at + 1) & mask) {
        const std::uint64_t slot = table[at].load(relaxed);
        if (slot == key) return true;
        if (slot == 0) return false;
    }
    return false;
}

// The helper thread: builds the pyramid from the grid for the job's camera. Plain data only.
void FeedDepthHelper() noexcept {
    auto& s = S();
    auto& d = s.feedDepth;
    for (;;) {
        Mat4d clip;
        DepthModel depth;
        std::array<float, 3> eye;
        std::uint64_t frame;
        {
            std::unique_lock lock(d.mutex);
            d.wake.wait(lock, [&] { return d.jobPending; });
            d.jobPending = false;
            d.jobBusy = true;
            clip = d.jobClip;
            depth = d.jobDepth;
            eye = d.jobEye;
            frame = d.jobFrame;
        }
        const auto begin = Clock::now();
        d.pyramid.Build(d.grid, clip, depth, eye, static_cast<float>(s.settings.cullNearExempt));
        Stats().Add(Counter::CullFeedMicrosPyramid, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count()));
        {
            std::scoped_lock lock(d.mutex);
            d.jobBusy = false;
            d.builtFrame = d.pyramid.Ready() ? frame : 0;
        }
        d.wake.notify_all();
    }
}

// A job for the helper (the caller holds nothing). False: no grid to build from, or the helper is still on the last one.
bool FeedDepthJob(const FrameView& view, const feed::Planes& planes, std::uint64_t frame) {
    auto& d = S().feedDepth;
    {
        std::scoped_lock lock(d.mutex);
        if (!d.haveGrid || !d.calibrated || d.jobBusy || d.jobPending) return false;
        if (frame - d.gridFrame > kMaxGridAge || !EyeWithin(view.eye, d.gridEye, kMaxCameraJump)) return false;
        d.jobClip = view.worldToClip;
        d.jobDepth = view.depth;
        d.jobEye = view.eye;
        d.jobPlanes = planes;
        d.jobFrame = frame;
        d.jobPending = true;
        if (!d.helper) {
            d.helper = true;
            std::thread([] { FeedDepthHelper(); }).detach();
        }
    }
    d.wake.notify_all();
    return true;
}

// LaunchQuery's hook, the frame the feed will answer: the camera is known, the pyramid starts building.
void FeedDepthKick(const void* camera) noexcept {
    auto& d = S().feedDepth;
    FrameView view;
    feed::Planes planes;
    if (!BuildView(camera, view) || !feed::MakePlanes(view.worldToClip, view.eye, planes)) return;
    try {
        FeedDepthJob(view, planes, d.frame + 1);
    } catch (...) {
    }
}

// Replace, before the main dynamic query: this frame's boxes go to the other table, and the helper's pyramid is taken when it was built for this very camera; for
// another camera it is built again and waited for. No pyramid in time: the frustum only.
void FeedDepthBegin(void* camera, const FrameView& view, const feed::Planes& planes, bool haveView) {
    auto& s = S();
    auto& d = s.feedDepth;
    ++d.frame;
    d.current ^= 1u;
    auto* fresh = d.seen[d.current].get();
    for (std::uint32_t i = 0; i < State::FeedDepth::kSeenSlots; ++i) fresh[i].store(0, relaxed);
    d.poolCount.store(0, relaxed);
    d.replaced = haveView && !planes.all;
    d.camera = camera;
    d.view = view;
    d.audit = false;
    s.dynamicPyramid.store(nullptr, std::memory_order_release);
    if (!d.replaced) return;
    // The depth's convention, as the seat finds it: until it is known nothing is captured or hidden.
    if (s.convention == State::Convention::Unknown) CrossCheck(camera, view);
    if (s.convention != State::Convention::Standard && s.convention != State::Convention::Reversed) return;
    d.view.reversedDepth = s.convention == State::Convention::Reversed;
    d.calibrated = true;
    // The sphere audit takes this frame's hidden boxes (bAudit): checked against the frame's own depth after the world pass.
    if (s.settings.cullAudit && d.frame % static_cast<std::uint64_t>(std::max(1, s.settings.cullAuditEvery)) == 0) {
        if (!s.auditEntries) s.auditEntries = std::make_unique<AuditEntry[]>(audit::kMaxSpheres);
        s.auditCount.store(0, relaxed);
        s.auditEye = view.eye;
        d.audit = true;
    }
    const auto ready = [&] {
        std::unique_lock lock(d.mutex);
        d.wake.wait_for(lock, kPyramidWait, [&] { return !d.jobPending && !d.jobBusy; });
        return !d.jobPending && !d.jobBusy && d.builtFrame == d.frame && SamePlanes(d.jobPlanes, planes);
    };
    bool have = ready();
    if (!have && FeedDepthJob(view, planes, d.frame)) {
        Stats().Add(Counter::CullFeedOcclusionRebuilt);
        have = ready();
    }
    if (have) s.dynamicPyramid.store(&d.pyramid, std::memory_order_release);
    else Stats().Add(Counter::CullFeedOcclusionNoGrid);
}

// TestAabbThunk, the main view (job threads): the frustum, then our Hi-Z. Every box goes into this frame's table first, so the next frame knows it stood still.
bool FeedMainTest(const float* lo, const float* hi) noexcept {
    auto& s = S();
    if (!s.feedOcclusion) return feed::BoxTouches(s.dynamicPlanes, lo, hi, feed::kSlack);
    auto& d = s.feedDepth;
    const bool box = lo[0] <= hi[0] && lo[1] <= hi[1] && lo[2] <= hi[2];
    const std::uint64_t key = box ? BoxKey(lo, hi) : 0;
    if (box) SeenInsert(d.seen[d.current].get(), key);
    if (!feed::BoxTouches(s.dynamicPlanes, lo, hi, feed::kSlack)) return false;
    if (!box) return true;
    const float ex = hi[0] - lo[0], ey = hi[1] - lo[1], ez = hi[2] - lo[2];
    const Bound bound{{(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f}, 0.5f * std::sqrt(ex * ex + ey * ey + ez * ez)};
    if (!(bound.radius > 0.f) || !std::isfinite(bound.radius)) return true;
    // Moved (or new to the query): cut out of this frame's depth.
    if (bound.radius >= kDynamicOccluderRadius && !SeenHas(d.seen[d.current ^ 1u].get(), key)) {
        const auto index = d.poolCount.fetch_add(1, relaxed);
        if (index < State::FeedDepth::kMoverPool) d.pool[index] = Mover{{bound.center[0], bound.center[1], bound.center[2]}, bound.radius};
    }
    const auto* pyramid = s.dynamicPyramid.load(std::memory_order_acquire);
    if (!pyramid || !pyramid->Occluded(bound.center, bound.radius)) return true;
    Bump(kFeedOccluded);
    if (d.audit) AuditNote(bound, audit::kSphereFade, 0, nullptr);
    return false;
}

// After the world pass of a frame the feed answered: the audit's check of the hidden boxes; the newest readback taken in (D3D: the main thread's); the depth captured
// (every iMovingEvery frames) with what moved cut out.
void FeedDepthCapture() {
    auto& s = S();
    auto& d = s.feedDepth;
    const bool audit = d.audit;
    d.audit = false;
    if (!d.calibrated) return;
    const float rangeNear = *s.fullNear, rangeFar = *s.fullFar;
    if (!(rangeNear >= 0.f && rangeNear < 0.1f) || rangeFar != 1.f) return;
    d.view.depthMin = rangeNear;
    DepthPass pass;
    if (!CurrentDepth(pass)) {
        Stats().Add(Counter::CullCapturesSkipped);
        return;
    }
    auto* context = static_cast<ID3D11DeviceContext*>(pass.context);
    if (audit) {
        s.auditing.store(true, relaxed);
        AuditCapture(d.view, pass);
    }
    if (!d.initTried) {
        d.initTried = true;
        const auto width = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(s.settings.cullGridWidth) & ~7u, 16u, 1024u);
        std::string error;
        if (!d.pass.Init(static_cast<ID3D11Device*>(pass.device), context, width, width / 2, error)) Log().Warn("[Cull] feed: no Hi-Z for dynamic objects: {}", error);
        else Log().Info("[Cull] feed: dynamic objects are also tested against a {}x{} Hi-Z of the depth of what stands still", width, width / 2);
    }
    if (!d.pass.Ready()) return;
    // The newest finished readback, into the grid the helper builds from (not while it builds).
    for (std::uint32_t k = 1; k <= kReadbackSlots && d.captures >= k; ++k) {
        const auto index = static_cast<std::uint32_t>((d.captures - k) % kReadbackSlots);
        auto& slot = d.slots[index];
        if (!slot.pending) continue;
        if (d.frame - slot.frame > kMaxGridAge) {
            slot.pending = false;
            continue;
        }
        const auto read = d.pass.TryRead(index, d.nextGrid.depth);
        if (read == ReadResult::NotYet) continue;
        if (read == ReadResult::Failed) {
            slot.pending = false;
            continue;
        }
        std::scoped_lock lock(d.mutex);
        if (d.jobBusy || d.jobPending) break;  // the next frame takes it
        std::swap(d.grid.depth, d.nextGrid.depth);
        d.grid.width = d.pass.Width();
        d.grid.height = d.pass.Height();
        d.grid.captured = slot.exact;
        d.gridEye = slot.eye;
        d.gridFrame = slot.frame;
        d.haveGrid = true;
        for (auto& other : d.slots)
            if (other.frame <= slot.frame) other.pending = false;
        break;
    }
    if (d.frame - d.lastCapture < static_cast<std::uint64_t>(std::max(1, s.settings.cullMovingEvery))) return;
    const auto moved = d.poolCount.load(relaxed);
    if (moved > State::FeedDepth::kMoverPool) {
        Stats().Add(Counter::CullFeedMoversOverflow);
        return;
    }
    // Above the reduce's limit: each extra cut-out merged into the nearest kept one (the sphere around both).
    const std::uint32_t kept = std::min<std::uint32_t>(moved, kMaxMovers);
    for (std::uint32_t j = kept; j < moved; ++j) {
        const auto& extra = d.pool[j];
        std::uint32_t best = 0;
        float bestDistance = std::numeric_limits<float>::infinity();
        for (std::uint32_t k = 0; k < kept; ++k) {
            const float dx = d.pool[k].center[0] - extra.center[0], dy = d.pool[k].center[1] - extra.center[1], dz = d.pool[k].center[2] - extra.center[2];
            const float distance = dx * dx + dy * dy + dz * dz;
            if (distance < bestDistance) {
                bestDistance = distance;
                best = k;
            }
        }
        auto& into = d.pool[best];
        const float distance = std::sqrt(bestDistance);
        if (distance + extra.radius <= into.radius) continue;
        if (distance + into.radius <= extra.radius) {
            into = extra;
            continue;
        }
        const float radius = 0.5f * (distance + into.radius + extra.radius);
        const float t = distance > 0.f ? (radius - into.radius) / distance : 0.f;
        for (int a = 0; a < 3; ++a) into.center[a] += (extra.center[a] - into.center[a]) * t;
        into.radius = radius * 1.0001f + 1.f;
    }
    if (moved > kept) Stats().Add(Counter::CullFeedMoversMerged, moved - kept);
    const float nearExempt = static_cast<float>(s.settings.cullNearExempt);
    auto params = reduce::MakeParams(AreaOf(pass), d.pass.Width(), d.pass.Height(), d.view.depth.Ndc(nearExempt), d.view.reversedDepth, d.view.depthMin);
    if (!CutMovers(params, std::span<const Mover>(d.pool.data(), kept), ToFloat(d.view.worldToClip), d.view.eye, nearExempt, 0.f, d.view.depth)) {
        Stats().Add(Counter::CullCapturesSkipped);
        return;
    }
    const auto index = static_cast<std::uint32_t>(d.captures % kReadbackSlots);
    d.pass.Run(static_cast<ID3D11ShaderResourceView*>(pass.depthView), params, index);
    auto& slot = d.slots[index];
    slot.frame = d.frame;
    slot.exact = d.view.worldToClip;
    slot.eye = d.view.eye;
    slot.pending = true;
    ++d.captures;
    d.lastCapture = d.frame;
    Stats().Add(Counter::CullFeedOcclusionCaptures);
}

// The very same planes, bit for bit (field by field: the struct's padding is no part of it).
bool SamePlanes(const feed::Planes& a, const feed::Planes& b) noexcept {
    return a.all == b.all && std::memcmp(a.eye.data(), b.eye.data(), sizeof(float) * 3) == 0 && std::memcmp(a.nx, b.nx, sizeof a.nx) == 0 && std::memcmp(a.ny, b.ny, sizeof a.ny) == 0 &&
           std::memcmp(a.nz, b.nz, sizeof a.nz) == 0 && std::memcmp(a.d, b.d, sizeof a.d) == 0;
}

// Our answer in place of DoQuery's. False before anything was written: the caller lets the engine's own call run.
bool Replace(void* visibility, void* camera, void* ids, void* arena, bool shadows, const void* light, float shadowDistance, void* shadowIds, void* shadowArena, bool rain,
             float rainDistance, void* rainIds, void* rainArena) {
    auto& s = S();
    if (!s.setRead || !visibility || !camera) return false;
    const auto begin = Clock::now();
    if (!TakeLoggedIds()) {
        Stats().Add(Counter::CullFeedLogOverflows);
        if (!ReadStaticSet()) return false;
        Stats().Add(Counter::CullFeedSetsInFrame);
        if (!TakeLoggedIds()) return false;
    }
    FrameView view;
    feed::Planes planes;
    const bool haveView = BuildView(camera, view);
    if (!haveView || !feed::MakePlanes(view.worldToClip, view.eye, planes)) {
        planes = feed::Planes{};
        planes.all = true;
        planes.eye = ReadEye(camera);
    }
    view.frame = ++s.feedFrame;
    view.previsOn = true;
    const bool answered = haveView && !planes.all && s.culler->BeginFrame(view);
    const auto& set = s.staticSet;
    const auto micros = [](Clock::time_point a, Clock::time_point b) { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count()); };
    const auto nanos = [](Clock::time_point a, Clock::time_point b) { return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count()); };
    auto& second = s.feedSecond;

    // The main view. Our own tables answer through bits resolved once per answering table and set (the same verdict TestFade gives: a chunk the table names whose bound
    // is the manifest's); another culler is asked chunk by chunk.
    auto* tables = answered ? dynamic_cast<VisTableCuller*>(s.culler) : nullptr;
    const std::uint64_t key = tables ? tables->AnswerKey() : 0;
    if (tables && (key != s.bitsKey || s.bitsSet != s.setGeneration)) {
        const auto resolveBegin = Clock::now();
        s.chunkBits.assign(set.Size(), -1);
        // References through their match in the owner cell's manifest (MatchRefs), once the answering table validated that cell's refs.
        const bool refs = tables->HasRefs() && !s.refMatches.empty();
        for (std::size_t i = 0; i < set.Size(); ++i) {
            if (!(set.r[i] >= 0.f)) continue;
            if (set.IsChunk(i)) {
                s.chunkBits[i] = tables->ResolveBit(set.chunk[i], set.BoundOf(i));
            } else if (refs) {
                const auto at = s.refMatches.find(set.ids[i]);
                if (at != s.refMatches.end() && at->second.node == set.node[i]) s.chunkBits[i] = tables->RefBit(at->second.owner, at->second.index);
            }
        }
        s.bitsKey = key;
        s.bitsSet = s.setGeneration;
        Stats().Add(Counter::CullFeedMicrosResolve, micros(resolveBegin, Clock::now()));
    }
    const std::int32_t slot = tables ? tables->AnswerSlot() : -1;
    // An unmoved camera (the very same planes), the same answering table, view cell and set, and no ids registered since the set was read: last frame's list stands.
    // Only for our tables or no answer at all; another culler's answer can change while the camera holds.
    const bool reuse = s.lastMainValid && s.logIds.empty() && s.lastMainSet == s.setGeneration && s.lastMainAnswered == answered && (!answered || tables) && s.lastMainKey == key &&
                       s.lastMainSlot == slot && SamePlanes(planes, s.lastMainPlanes);
    feed::MainCounts counts;
    if (reuse) {
        Stats().Add(Counter::CullFeedMainReused);
        ++second.mainReused;
    } else {
        s.mainIds.clear();
        if (tables) {
            const auto* words = tables->AnswerWords();
            const float nearExempt = tables->NearExempt();
            std::uint32_t lookups = 0, hiddenCount = 0, nearKept = 0;
            std::uint32_t refsHidden = 0;
            counts = feed::SelectMain(set, planes, feed::kSlack, [&](std::size_t i) {
                const std::int32_t bit = s.chunkBits[i];
                if (bit < 0 || !words) return false;
                ++lookups;
                if (!vis::IsHidden(words, static_cast<std::uint32_t>(bit))) return false;
                if (nearExempt > 0.f) {
                    const float dx = set.x[i] - planes.eye[0], dy = set.y[i] - planes.eye[1], dz = set.z[i] - planes.eye[2], reach = set.r[i] + nearExempt;
                    if (dx * dx + dy * dy + dz * dz <= reach * reach) {
                        ++nearKept;
                        return false;
                    }
                }
                ++hiddenCount;
                if (!set.IsChunk(i)) ++refsHidden;
                return true;
            }, s.mainIds);
            tables->CountAnswers(lookups, hiddenCount, nearKept);
            if (refsHidden) Stats().Add(Counter::CullFeedRefsHidden, refsHidden);
        } else {
            counts = feed::SelectMain(set, planes, feed::kSlack, [&](std::size_t i) {
                if (!answered || !set.IsChunk(i)) return false;
                FadeCandidate candidate;
                candidate.bound = set.BoundOf(i);
                candidate.chunk = &set.chunk[i];
                return s.culler->TestFade(candidate) == Verdict::Hidden;
            }, s.mainIds);
        }
        feed::DropIds(s.mainIds, s.staleIds);  // a stale row's id goes in once, with the log's ids, whatever its old row said
        s.mainIds.insert(s.mainIds.end(), s.logIds.begin(), s.logIds.end());
        feed::DropExpandedTwins(s.mainIds, s.twinScratch);
        s.lastMainPlanes = planes;
        s.lastMainKey = key;
        s.lastMainSlot = slot;
        s.lastMainSet = s.setGeneration;
        s.lastMainAnswered = answered;
        s.lastMainValid = s.logIds.empty();
        s.lastMainCounts = counts;
        // Self-check, every 32nd list: the landscape the set holds, all of it fed?
        if ((s.feedFrame & 31u) == 0 && !s.landIds.empty()) {
            const auto missing = feed::CountNotFed(s.mainIds, s.landIds);
            if (missing) Stats().Add(Counter::CullFeedLandNotFed, missing);
        }
    }
    if (reuse) counts = s.lastMainCounts;
    WriteIds(ids, s.mainIds);
    const auto staticDone = Clock::now();

    // The dynamic objects: the engine's own query, its tests answered by TestAabbThunk against the frustum (and our Hi-Z, iFeedDynamicOcclusion=1).
    s.dynamicPlanes = planes;
    if (s.feedOcclusion) FeedDepthBegin(camera, view, planes, haveView);
    if (arena) s.dynamicQuery(visibility, camera, s.fakeMain, true, arena, nullptr);
    s.dynamicPyramid.store(nullptr, std::memory_order_release);
    const auto dynamicDone = Clock::now();

    // The sun. With its direction (the sun light's +0x170, what DoQuery gives Umbra's shadow culler; a unit vector checked each frame): the casters, static and dynamic,
    // whose shadow can land within kShadowSide of the view frustum and before the shadow distance, swept down the light as far as their height and the relief below
    // carry a shadow. The static ones are chosen once for a pose and reused (CastersHold). Without a usable direction, as before: every static id in range, and the
    // dynamic objects near the view. The cascades frustum-test whatever they get.
    std::uint32_t shadowCount = 0, rainCount = 0;
    auto shadowStaticDone = dynamicDone;
    if (shadows && shadowIds) {
        const bool distance = shadowDistance > 0.f && std::isfinite(shadowDistance);
        const float farDistance = distance ? shadowDistance : std::numeric_limits<float>::infinity();
        s.shadowMaxLength = distance ? shadowDistance + feed::kShadowReach : kNoShadowDistanceLength;
        s.shadowRange = distance ? shadowDistance + feed::kShadowReach : std::numeric_limits<float>::infinity();
        const auto lightAt = reinterpret_cast<std::uintptr_t>(light);
        // The direction through a guarded copy, not IsReadable: a VirtualQuery every frame costs up to milliseconds (it grows with the region behind the address).
        const auto sunReadBegin = Clock::now();
        float sun[3]{};
        s.shadowSwept = !planes.all && lightAt > 0x10000 && CopyIfReadable(sun, lightAt, sizeof sun) && feed::MakeSweep(sun, s.shadowSweep);
        s.sunReadNanos += nanos(sunReadBegin, Clock::now());
        if (!(s.sweepLogged & (s.shadowSwept ? 1u : 2u))) {
            s.sweepLogged |= s.shadowSwept ? 1u : 2u;
            Log().Info("[Cull] feed: the sun's casters {}", s.shadowSwept ? "are what can throw a shadow into the view down the sun's direction" : "are all in its range (no usable sun direction this frame)");
        }
        const std::vector<std::uint32_t>* list = &s.shadowIdsOut;
        if (s.shadowSwept) {
            s.shadowPlanes = feed::ShadowPlanes(planes, feed::kShadowSide, farDistance);
            float forward[3], up[3];
            CameraAxes(camera, forward, up);
            const Frustum frustum = ReadFrustum(camera);
            if (CastersHold(s.casters, planes.eye, forward, up, frustum, s.shadowSweep.dir, farDistance, s.setGeneration)) {
                Stats().Add(Counter::CullFeedCastersReused);
                ++second.castersReused;
            } else {
                BuildCasters(camera, planes, forward, up, frustum, farDistance);
            }
            shadowCount = static_cast<std::uint32_t>(s.casters.ids.size());
            if (s.logIds.empty()) {
                list = &s.casters.ids;  // twins already dropped
            } else {
                s.shadowIdsOut.assign(s.casters.ids.begin(), s.casters.ids.end());
                feed::DropIds(s.shadowIdsOut, s.staleIds);
                s.shadowIdsOut.insert(s.shadowIdsOut.end(), s.logIds.begin(), s.logIds.end());
                feed::DropExpandedTwins(s.shadowIdsOut, s.twinScratch);
            }
        } else {
            s.casters.valid = false;
            s.shadowPlanes = feed::Widened(planes, kShadowSideUnswept);
            s.shadowIdsOut.clear();
            shadowCount = feed::SelectSphere(set, planes.eye, s.shadowRange, s.shadowIdsOut);
            feed::DropIds(s.shadowIdsOut, s.staleIds);
            s.shadowIdsOut.insert(s.shadowIdsOut.end(), s.logIds.begin(), s.logIds.end());
            feed::DropExpandedTwins(s.shadowIdsOut, s.twinScratch);
        }
        const auto shadowWriteBegin = Clock::now();
        WriteIds(shadowIds, *list);
        shadowStaticDone = Clock::now();
        s.shadowWriteNanos += nanos(shadowWriteBegin, shadowStaticDone);
        if (shadowArena) s.dynamicQuery(visibility, camera, s.fakeShadow, false, shadowArena, nullptr);
    }
    const auto shadowDynamicDone = Clock::now();
    // The rain: what stands within its distance of the camera in the plane, at any height (a roof overhead is out of view and still keeps the rain off).
    if (rain && rainDistance > 0.f && rainIds) {
        s.rainIdsOut.clear();
        rainCount = feed::SelectColumn(set, planes.eye, rainDistance, s.rainIdsOut);
        feed::DropIds(s.rainIdsOut, s.staleIds);
        s.rainIdsOut.insert(s.rainIdsOut.end(), s.logIds.begin(), s.logIds.end());
        feed::DropExpandedTwins(s.rainIdsOut, s.twinScratch);
        WriteIds(rainIds, s.rainIdsOut);
        if (rainArena) {
            s.rainEye = planes.eye;
            s.rainRange = rainDistance;
            s.dynamicQuery(visibility, camera, s.fakeRain, false, rainArena, nullptr);
        }
    }
    s.swapTomes(visibility);
    const auto end = Clock::now();
    const auto logged = static_cast<std::uint32_t>(s.logIds.size());
    Stats().Add(Counter::CullFeedFramesReplaced);
    if (!answered) Stats().Add(Counter::CullFeedFramesNoAnswer);
    Stats().Add(Counter::CullFeedIds, s.mainIds.size());
    Stats().Add(Counter::CullFeedIdsHidden, counts.hidden);
    Stats().Add(Counter::CullFeedIdsOutside, counts.outside);
    Stats().Add(Counter::CullFeedIdsUnknown, counts.unknown + logged);
    Stats().Add(Counter::CullFeedIdsExpanded, counts.expanded);
    Stats().Add(Counter::CullFeedShadowIds, shadowCount);
    Stats().Add(Counter::CullFeedRainIds, rainCount);
    // The dynamic tests by buffer; dynamicTests and dynamicVisible stay the sums they were.
    const std::uint64_t mainTests = Take(kFeedMainTests), mainVisible = Take(kFeedMainVisible), sunTests = Take(kFeedSunTests), sunVisible = Take(kFeedSunVisible);
    const std::uint64_t rainTests = Take(kFeedRainTests), rainVisible = Take(kFeedRainVisible);
    Stats().Add(Counter::CullFeedDynamicTests, mainTests + sunTests + rainTests);
    Stats().Add(Counter::CullFeedDynamicVisible, mainVisible + sunVisible + rainVisible);
    Stats().Add(Counter::CullFeedDynamicTestsMain, mainTests);
    Stats().Add(Counter::CullFeedDynamicVisibleMain, mainVisible);
    Stats().Add(Counter::CullFeedDynamicTestsSun, sunTests);
    Stats().Add(Counter::CullFeedDynamicVisibleSun, sunVisible);
    Stats().Add(Counter::CullFeedDynamicTestsRain, rainTests);
    Stats().Add(Counter::CullFeedDynamicVisibleRain, rainVisible);
    if (s.feedOcclusion) Stats().Add(Counter::CullFeedOccluded, Take(kFeedOccluded));
    Stats().Add(Counter::CullFeedMicrosStatic, micros(begin, staticDone));
    Stats().Add(Counter::CullFeedMicrosDynamic, micros(staticDone, dynamicDone));
    Stats().Add(Counter::CullFeedMicrosShadow, micros(dynamicDone, end));
    Stats().Add(Counter::CullFeedMicrosShadowDynamic, micros(shadowStaticDone, shadowDynamicDone));
    // The two short spans in whole microseconds; what is left below one waits for the next frame.
    Stats().Add(Counter::CullFeedMicrosSunRead, s.sunReadNanos / 1000);
    s.sunReadNanos %= 1000;
    Stats().Add(Counter::CullFeedMicrosShadowWrite, s.shadowWriteNanos / 1000);
    s.shadowWriteNanos %= 1000;
    ++second.replaced;
    if (!answered) ++second.noAnswer;
    second.staticMs += std::chrono::duration<double, std::milli>(staticDone - begin).count();
    second.dynamicMs += std::chrono::duration<double, std::milli>(dynamicDone - staticDone).count();
    second.shadowMs += std::chrono::duration<double, std::milli>(end - dynamicDone).count();
    second.shadowStaticMs += std::chrono::duration<double, std::milli>(shadowStaticDone - dynamicDone).count();
    second.shadowDynamicMs += std::chrono::duration<double, std::milli>(shadowDynamicDone - shadowStaticDone).count();
    second.fed += s.mainIds.size();
    second.hidden += counts.hidden;
    second.shadowIds += shadowCount;
    second.rainIds += rainCount;
    return true;
}

// iFeedMode=1, after DoQuery answered: the chunks the table hides leave the main list, the rest keeps its order.
void Filter(void* camera, void* ids) {
    auto& s = S();
    if (!camera || !ids || s.filterChunks.empty()) return;
    auto* data = Read<std::uint32_t*>(ids, layout::kArrayData);
    const auto size = Read<std::uint32_t>(ids, layout::kArraySize);
    if (!data || !size) return;
    const auto begin = Clock::now();
    FrameView view;
    if (!BuildView(camera, view)) return;
    view.frame = ++s.feedFrame;
    view.previsOn = true;
    if (!s.culler->BeginFrame(view)) {
        Stats().Add(Counter::CullFeedFramesNoAnswer);
        ++s.feedSecond.noAnswer;
        return;
    }
    std::uint32_t kept = 0, hidden = 0;
    for (std::uint32_t i = 0; i < size; ++i) {
        const std::uint32_t id = data[i];
        if ((id >> 24) == 0xFDu) {
            const auto at = s.filterIndex.Find(id);
            if (at >= 0) {
                const auto& chunk = s.filterChunks[static_cast<std::size_t>(at)];
                FadeCandidate candidate;
                candidate.bound = chunk.bound;
                candidate.chunk = &chunk.id;
                if (s.culler->TestFade(candidate) == Verdict::Hidden) {
                    ++hidden;
                    continue;
                }
            }
        }
        data[kept++] = id;
    }
    // Shorter only: the memory stays the list's, as ClearPreCulledData leaves it.
    *reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(ids) + layout::kArraySize) = kept;
    const auto micros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count());
    Stats().Add(Counter::CullFeedFramesFiltered);
    Stats().Add(Counter::CullFeedIds, kept);
    Stats().Add(Counter::CullFeedIdsHidden, hidden);
    Stats().Add(Counter::CullFeedMicrosFilter, micros);
    ++s.feedSecond.filtered;
    s.feedSecond.filterMs += static_cast<double>(micros) / 1000.0;
    s.feedSecond.fed += kept;
    s.feedSecond.hidden += hidden;
}

// LaunchQuery: nothing starts where our answer will stand in (iFeedMode=2).
std::uint64_t LaunchThunk(std::uint64_t visibility, std::uint64_t camera, std::uint64_t r8, std::uint64_t r9) {
    auto& s = S();
    // Not after a fault: feedReady is only taken back at the next safe point (and not at all in the one that faulted), and no frame may be answered from what a fault left.
    if (s.feedMode == 2 && camera && s.feedReady.load(std::memory_order_acquire) && Faults().Ok(Feature::Cull) &&
        s.policyRun.load(relaxed) == static_cast<std::uint8_t>(feed::CellRun::Feed) && s.feedTerrainOk.load(relaxed)) {
        bool skip = false;
        const auto begin = __rdtsc();
        Guarded("cull feed launch", Feature::Cull, [&] {
            skip = s.previsEnabled() && s.culler->Covers(ReadEye(reinterpret_cast<const void*>(camera)));
            // The frame is ours: the dynamic objects' pyramid can start building now, off the main thread.
            if (skip && s.feedOcclusion) FeedDepthKick(reinterpret_cast<const void*>(camera));
        });
        MaxTicks(s.hookCallWorst, __rdtsc() - begin);
        if (skip) {
            s.launchSkipped.store(true, std::memory_order_release);
            Stats().Add(Counter::CullFeedLaunchesSkipped);
            return 0;
        }
    }
    s.launchSkipped.store(false, std::memory_order_release);
    return reinterpret_cast<RegFn>(s.origLaunch)(visibility, camera, r8, r9);
}

std::uint64_t DoQueryThunk(void* visibility, void* camera, void* ids, void* arena, bool shadows, void* light, float shadowDistance, void* shadowIds, void* shadowArena, bool rain,
                           const void* rainDirection, float rainDistance, void* rainIds, void* rainArena) {
    auto& s = S();
    const auto original = reinterpret_cast<DoQueryFn>(s.origDoQuery);
    // Which thread runs it: the safe point lets the feed answer only once that is the main thread (the static set and the table are the main thread's).
    const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
    if (s.doQueryThread.load(relaxed) != thread) s.doQueryThread.store(thread, relaxed);
    // Nor after a fault (see LaunchThunk): the set, the bits and the lists may be half of one state and half of another.
    const bool mine = s.feedReady.load(std::memory_order_acquire) && main_thread::IsCurrent() && Faults().Ok(Feature::Cull);
    const bool skipped = s.launchSkipped.exchange(false, std::memory_order_acq_rel);
    const std::int32_t state = visibility ? Read<std::int32_t>(visibility, layout::kVisQueryState) : 0;
    s.lastQueryFed.store(false, relaxed);
    if (mine) ++s.feedSecond.frames;
    if (skipped && mine && s.feedMode == 2 && state == 0) {
        bool replaced = false;
        const auto begin = Clock::now();
        Guarded("cull feed query", Feature::Cull,
                [&] { replaced = Replace(visibility, camera, ids, arena, shadows, light, shadowDistance, shadowIds, shadowArena, rain, rainDistance, rainIds, rainArena); });
        NoteMain(kSpotQuery, begin);
        if (replaced) {
            s.lastQueryFed.store(true, relaxed);
            return 1;
        }
        // Nothing was launched, so the engine's call answers nothing this frame, as it does without a tome; a fault has turned the feed off from the next frame on.
        Stats().Add(Counter::CullFeedFramesFailed);
    }
    // Umbra's query answers this frame: only the box tests it makes are counted, so what the tallies hold from before goes.
    const bool umbra = mine && state != 0 && s.feedMode == 2;
    if (umbra) {
        Take(kUmbraTests);
        Take(kUmbraVisible);
    }
    const auto result = original(visibility, camera, ids, arena, shadows, light, shadowDistance, shadowIds, shadowArena, rain, rainDirection, rainDistance, rainIds, rainArena);
    if (umbra) {
        Stats().Add(Counter::CullFeedUmbraTests, Take(kUmbraTests));
        Stats().Add(Counter::CullFeedUmbraVisible, Take(kUmbraVisible));
    }
    if (mine && state != 0) {
        if (s.feedMode == 2) {
            Stats().Add(Counter::CullFeedFramesUmbra);
            ++s.feedSecond.umbra;
        } else if (s.feedMode == 1 && (result & 0xFFu)) {
            const auto begin = Clock::now();
            Guarded("cull feed filter", Feature::Cull, [&] { Filter(camera, ids); });
            NoteMain(kSpotQuery, begin);
        }
    }
    return result;
}

// CallVisibilityCallbacks, which AddToCullingGroup ends with (its only caller): before the engine runs the callbacks and empties the sets, how many ids the frame
// marked visible (TrackVisibility; each an id with a callback, the land's), apart for frames the feed answered and all others. Counters only.
std::uint64_t CallbacksThunk(std::uint64_t rcx, std::uint64_t rdx, std::uint64_t r8, std::uint64_t r9) {
    auto& s = S();
    if (s.trackedIds && s.callbackLock && s.spinLock) {
        s.spinLock(s.callbackLock, nullptr);
        const auto capacity = Read<std::uint32_t>(s.trackedIds, layout::kScatterCapacity);
        const auto free = Read<std::uint32_t>(s.trackedIds, layout::kScatterFree);
        SpinUnlock(s.callbackLock);
        const std::uint32_t tracked = free <= capacity ? capacity - free : 0;
        const bool fed = s.lastQueryFed.exchange(false, relaxed);
        Stats().Add(fed ? Counter::CullFeedTrackedFramesFed : Counter::CullFeedTrackedFramesUmbra);
        if (tracked) Stats().Add(fed ? Counter::CullFeedTrackedIdsFed : Counter::CullFeedTrackedIdsUmbra, tracked);
    }
    return reinterpret_cast<RegFn>(s.origCallbacks)(rcx, rdx, r8, r9);
}

// UpdateIDto3DMap(id, node): after the engine's own call, so an id pushed here is in its map. Any thread.
std::uint64_t IdMapThunk(std::uint64_t id, std::uint64_t node, std::uint64_t r8, std::uint64_t r9) {
    auto& s = S();
    const auto result = reinterpret_cast<RegFn>(s.origIdMap)(id, node, r8, r9);
    const auto begin = __rdtsc();
    // With the node: an id the set already holds, mapped to another node now, must not be answered from its old row (TakeLoggedIds).
    if (node) s.idLog.Push(static_cast<std::uint32_t>(id), reinterpret_cast<const void*>(node));
    s.idMapChanges.fetch_add(1, std::memory_order_release);
    MaxTicks(s.hookCallWorst, __rdtsc() - begin);
    return result;
}

// The sun's test of a dynamic object's box: within the shadow's range, then (with a sun direction) big enough for its distance (fFeedShadowMinRatio, half its diagonal
// against its centre's distance) and swept down the light as far as its height and kDynamicRelief carry a shadow; without a direction, near the view as before.
// Anything that is no box is kept.
bool DynamicCasts(const float* lo, const float* hi) noexcept {
    auto& s = S();
    if (!feed::BoxWithin(s.shadowPlanes.eye, lo, hi, s.shadowRange)) return false;
    if (!s.shadowSwept) return feed::BoxTouches(s.shadowPlanes, lo, hi, feed::kSlack);
    const bool box = lo[0] <= hi[0] && lo[1] <= hi[1] && lo[2] <= hi[2];
    if (box && s.shadowMinRatio > 0.f) {
        const auto& eye = s.shadowPlanes.eye;
        const float ex = hi[0] - lo[0], ey = hi[1] - lo[1], ez = hi[2] - lo[2];
        const float cx = (lo[0] + hi[0]) * 0.5f - eye[0], cy = (lo[1] + hi[1]) * 0.5f - eye[1], cz = (lo[2] + hi[2]) * 0.5f - eye[2];
        if ((ex * ex + ey * ey + ez * ez) * 0.25f < s.shadowMinRatio * s.shadowMinRatio * (cx * cx + cy * cy + cz * cz)) return false;
    }
    const float length = box ? feed::SweepLength(s.shadowSweep, hi[2] - lo[2], feed::kDynamicRelief, s.shadowMaxLength) : s.shadowMaxLength;
    return feed::BoxSweepTouches(s.shadowPlanes, lo, hi, s.shadowSweep, length, feed::kSlack);
}

// Umbra::OcclusionBuffer::testAABBVisibility(buffer, min, max, flags, out): returns bit 0 visible, bit 1 wholly visible. Our three buffers get our answer; any other call is Umbra's.
// Never "wholly visible" from us: a caller that would skip a node's children on it tests them instead. The dynamic query's jobs call this many at once: read only.
std::uint32_t TestAabbThunk(void* buffer, const float* lo, const float* hi, std::uint32_t flags, float* out) {
    auto& s = S();
    if (buffer && lo && hi && !out && (buffer == s.fakeMain || buffer == s.fakeShadow || buffer == s.fakeRain)) {
        bool visible;
        Count tests;
        if (buffer == s.fakeMain) {
            visible = FeedMainTest(lo, hi);
            tests = kFeedMainTests;
        } else if (buffer == s.fakeShadow) {
            visible = DynamicCasts(lo, hi);
            tests = kFeedSunTests;
        } else {
            visible = feed::BoxWithinColumn(s.rainEye, lo, hi, s.rainRange);
            tests = kFeedRainTests;
        }
        // A buffer's visible count stands right after its tests.
        Bump(tests);
        if (visible) Bump(static_cast<Count>(tests + 1));
        return visible ? 1u : 0u;
    }
    // Umbra's own test, counted for the frames its query answers (DoQueryThunk takes the counts).
    const auto result = reinterpret_cast<TestAabbFn>(s.origTestAabb)(buffer, lo, hi, flags, out);
    Bump(kUmbraTests);
    if (result & 1u) Bump(kUmbraVisible);
    return result;
}

// The safe point: whether the feed may answer, and the static set read again. Ids registered since the last read are drawn unseen through the log meanwhile, and ids that left
// resolve to nothing, so a change waits until the id map has been quiet for two safe points (cells attach in bursts), or the log is half full. Otherwise every 32 safe points,
// for bounds that moved (an eighth of them a read); every 16 for the first eight reads after a change while some node had no bound yet. A read that finds the set as it was
// keeps its generation, and with it the table's bits, the sun's casters and the main list.
void FeedSafePoint() {
    auto& s = S();
    const bool running = engine::Load().InjectionAllowed() && Faults().Ok(Feature::Cull);
    const auto queryThread = s.doQueryThread.load(relaxed);
    const bool onMain = queryThread != 0 && queryThread == main_thread::Id();
    if (queryThread != 0 && !onMain && !s.doQueryWarned) {
        s.doQueryWarned = true;
        Log().Warn("[Cull] feed: previs's query runs on thread {}, not the main thread ({}): the feed stays out and previs runs as before", queryThread, main_thread::Id());
    }
    bool ready = running && onMain;
    if (ready && s.feedMode == 2) {
        const auto changes = s.idMapChanges.load(std::memory_order_acquire);
        if (changes != s.lastChanges) {
            s.lastChanges = changes;
            s.quietSafePoints = 0;
        } else if (s.quietSafePoints < 1000) {
            ++s.quietSafePoints;
        }
        const bool pending = changes != s.setChanges || s.setChunkFingerprint != s.chunkFingerprint;
        const bool logFilling = s.idLog.Head() - s.setMark > feed::IdLog::kSlots / 2;
        // A read takes an eighth of the bounds afresh (ReadStaticSet): every 32 safe points, each bound is read within 256, as it was when a read took them all.
        const std::uint32_t every = s.staticSet.unknownBounds && s.setQuickReads < 8 ? 16u : 32u;
        const bool changed = !s.setRead || (pending && (s.quietSafePoints >= 2 || logFilling));
        const bool aged = !changed && ++s.setAge >= every;
        if (changed || aged) {
            s.setQuickReads = changed ? 0 : s.setQuickReads + 1;
            ReadStaticSet();
        }
        // A map that failed its checks is not read again before the next load (ReadStaticSet returns at once): no set, or one that can no longer be kept up, so previs's own query answers.
        ready = s.setRead && !s.idMapUnreadable;
    }
    // The landscape (TerrainOk): with exterior cells attached the feed answers only while the set holds the land's rows (rows with a visibility callback), which always
    // go in. None: the ground would reach the engine by a way the feed does not know, and Umbra answers instead.
    const bool exterior = !s.gridCells.empty();
    const bool terrainOk = feed::TerrainOk(s.setRead, exterior, s.landIds.size());
    s.feedTerrainOk.store(terrainOk, relaxed);
    if (ready && !terrainOk) Stats().Add(Counter::CullFeedTerrainBlocked);
    if (s.setRead && exterior) {
        const int state = terrainOk ? 1 : 0;
        if (state != s.terrainState && s.terrainLogged < 16) {
            ++s.terrainLogged;
            if (terrainOk)
                Log().Info("[Cull] feed: {} landscape rows in the set ({} ids with a visibility callback): they always go in, the feed may answer in exteriors",
                           s.landIds.size(), s.callbackIds.Size());
            else
                Log().Warn("[Cull] feed: exterior cells attached and no landscape row in the set ({} ids with a visibility callback{}): Umbra answers there",
                           s.callbackIds.Size(), s.callbackMap ? "" : "; the callback map is not mapped");
        }
        s.terrainState = state;
    }
    s.feedReady.store(ready, std::memory_order_release);
    // Once a second: the feed's lines at the end of the counter file.
    const auto now = Clock::now();
    if (s.feedSecondStart.time_since_epoch().count() == 0) s.feedSecondStart = now;
    if (now - s.feedSecondStart >= std::chrono::seconds(1)) {
        s.feedHistory.Push(s.feedSecond);
        const auto next = s.feedSecond.second + 1;
        s.feedSecond = feed::FeedSecond{};
        s.feedSecond.second = next;
        s.feedSecondStart = now;
        PublishLines();
    }
}

// The three blocks the dynamic query takes for Umbra occlusion buffers, built by Umbra's own constructor: invalid, so any call of Umbra's on them answers "visible".
bool MakeFakeBuffers() {
    auto& s = S();
    constexpr std::size_t kBlock = layout::kUmbraBufferBytes + 16;
    s.fakeMemory = std::make_unique<std::byte[]>(3 * kBlock);
    std::memset(s.fakeMemory.get(), 0, 3 * kBlock);
    void** blocks[3] = {&s.fakeMain, &s.fakeShadow, &s.fakeRain};
    for (std::size_t i = 0; i < 3; ++i) {
        auto* block = s.fakeMemory.get() + i * kBlock;
        s.bufferCtor(block);
        const auto aligned = (reinterpret_cast<std::uintptr_t>(block) + 15u) & ~std::uintptr_t{15};
        if (*reinterpret_cast<const std::uint8_t*>(aligned + layout::kUmbraBufferValid) != 0) return false;
        *blocks[i] = block;
    }
    return true;
}

// The previs feed's hooks. DoQuery's goes in first and LaunchQuery's last: a launch is never skipped without our DoQuery in place to answer.
bool InstallFeed() {
    auto& s = S();
    const bool chain = s.settings.chainHooks;
    if (s.feedMode == 1) return Hook(Addr::PrevisDoQuery, reinterpret_cast<const void*>(&DoQueryThunk), &s.origDoQuery, chain);
    s.dynamicQuery = FunctionAt<DynamicQueryFn>(Addr::PrevisDynamicQuery);
    s.swapTomes = FunctionAt<SwapTomesFn>(Addr::PrevisTrySwapTomes);
    s.setSize = FunctionAt<SetSizeFn>(Addr::ArrayUIntSetSize);
    s.spinLock = FunctionAt<SpinLockFn>(Addr::SpinLockLock);
    s.bufferCtor = FunctionAt<BufferCtorFn>(Addr::UmbraBufferCtor);
    s.idMapLock = const_cast<std::byte*>(RipTarget(Addr::PrevisIdMapLockSite, 3, 7));
    s.idMap = IdMapFromSite();
    const std::pair<const char*, bool> needed[] = {{"DoDynamicObjectQuery_OcclusionBuffer", s.dynamicQuery != nullptr}, {"TrySwapTomes", s.swapTomes != nullptr},
                                                   {"BSTArray<uint>::SetSize", s.setSize != nullptr},          {"BSSpinLock::Lock", s.spinLock != nullptr},
                                                   {"OcclusionBuffer::OcclusionBuffer", s.bufferCtor != nullptr}, {"IDMapLock", s.idMapLock != nullptr},
                                                   {"IDto3Dmap", s.idMap != nullptr}};
    for (const auto& [what, ok] : needed) {
        if (!ok) {
            // Buffout 4 and Addictol (and X-Cell before it) replace the BSPreCulledObjects functions these sites are read from, with
            // their own ID map and lock (desk audit, 28 Nov 2026: Buffout4 BSPreCulledObjectsPatch, Addictol AdModuleBSPreCulledObjects).
            // Then the bytes differ for that reason, not because of the game version: say which plugin it is and how to choose ours.
            const char* replacer = nullptr;
            for (const auto* dll : {L"Buffout4.dll", L"Addictol.dll", L"x-cell-og.dll", L"x-cell-ng2.dll", L"x-cell-ae.dll"})
                if (GetModuleHandleW(dll)) replacer = dll == std::wstring_view(L"Buffout4.dll") ? "Buffout 4" : dll == std::wstring_view(L"Addictol.dll") ? "Addictol" : "X-Cell";
            if (replacer)
                Log().Warn("[Cull] iFeedMode=2: {} is replaced by {} (its BSPreCulledObjects patch), so the culler stays off; to use this culler, turn "
                           "that patch off in {}'s settings",
                           what, replacer, replacer);
            else
                Log().Warn("[Cull] iFeedMode=2: {} is not mapped on this game version, or its bytes differ (another plugin patched it)", what);
            return false;
        }
    }
    if (!MakeFakeBuffers()) {
        Log().Warn("[Cull] iFeedMode=2: Umbra's occlusion buffer constructor did not leave an invalid buffer");
        return false;
    }
    bool all = Hook(Addr::PrevisDoQuery, reinterpret_cast<const void*>(&DoQueryThunk), &s.origDoQuery, chain);
    all = all && Hook(Addr::PrevisUpdateIdMap, reinterpret_cast<const void*>(&IdMapThunk), &s.origIdMap, chain);
    all = all && Hook(Addr::UmbraTestAabb, reinterpret_cast<const void*>(&TestAabbThunk), &s.origTestAabb, chain);
    all = all && Hook(Addr::PrevisLaunchQuery, reinterpret_cast<const void*>(&LaunchThunk), &s.origLaunch, chain);
    if (!all) return false;
    // The visibility callbacks: their map tells the landscape's rows (without it exteriors keep Umbra); the entry hook only counts what each frame marks visible.
    s.callbackLock = const_cast<std::byte*>(RipTarget(Addr::PrevisCallCallbacks, layout::kCallbackLockOperand, layout::kCallbackLockEnd));
    s.callbackMap = RipTarget(Addr::PrevisCallbackMapSite, 3, 7);
    const auto* trackedEntries = RipTarget(Addr::PrevisTrackedSite, 3, 7);
    if (!s.callbackLock || !s.callbackMap) {
        s.callbackLock = nullptr;
        s.callbackMap = nullptr;
        Log().Warn("[Cull] iFeedMode=2: BSPreCulledObjects' visibility callbacks are not mapped on this game version: no landscape row is known, exteriors keep Umbra");
    } else {
        s.trackedIds = trackedEntries ? trackedEntries - layout::kScatterEntries : nullptr;
        if (!s.trackedIds || !Hook(Addr::PrevisCallCallbacks, reinterpret_cast<const void*>(&CallbacksThunk), &s.origCallbacks, chain)) {
            s.trackedIds = nullptr;
            Log().Warn("[Cull] iFeedMode=2: no count of the ids each frame marks visible (cull.feed.trackedIds*)");
        }
    }
    return true;
}

// ---- iSeatHook=1: the gated seat ------------------------------------------------------------------------------------------------------------
// One hook, on AddP1FadeNode, behind a key gate: the stub compares the group's camera (+0x160) with the frame's main camera and sends everything else straight on to the engine,
// so shadow cascades, reflections and every frame the culler sits out pay two loads and a compare a call. AddP1 itself is not hooked (FadeNodeThunk adds an opened node's meshes).
// While the culler has nothing to do for kSeatRestFrames frames in a row, the safe point swaps the entry's first eight bytes back to the engine's, and the hook costs nothing.
bool InstallGatedSeat() {
    auto& s = S();
    s.addP1 = engine::AddressOk(Addr::CullAddP1) ? engine::AddressOf(Addr::CullAddP1) : 0;
    s.geomUpdate = FunctionAt<GeomUpdateFn>(Addr::CullFadeGeomUpdate);
    const auto* entry = FindAddress(engine::CurrentContext().runtime, Addr::CullAddP1FadeNode);
    if (!s.addP1 || !s.geomUpdate || !entry || !entry->rva || !engine::AddressOk(Addr::CullAddP1FadeNode)) {
        Log().Warn("[Cull] iSeatHook=1: AddP1, AtomicUpdateGeomArray or AddP1FadeNode is not mapped on this game version");
        return false;
    }
    if (!s.seatGate.Ready() && !s.seatGate.Build(static_cast<std::uint32_t>(layout::kGroupCamera), reinterpret_cast<const void*>(&FadeNodeThunk))) {
        Log().Warn("[Cull] iSeatHook=1: no memory for the seat's gate");
        return false;
    }
    const auto at = engine::AddressOf(Addr::CullAddP1FadeNode);
    const bool captured = s.seatSwitch.CaptureOriginal(at);
    const auto result = HookEntry(at, std::span<const std::uint8_t>(entry->bytes.data(), entry->length), s.seatGate.Entry(), s.settings.chainHooks, s.seatGate.OriginalSlot());
    if (!result) {
        Stats().Refuse(Refusal::HookNotChainable);
        Log().Warn("[Cull] {}: hook refused: {}", Name(Addr::CullAddP1FadeNode), result.detail);
        return false;
    }
    s.origFade = result.original;
    s.seatGated = true;
    // Only our own Detours jump can be swapped in and out: a chained hook's jump may reach past the eight bytes.
    s.seatSwitchable = captured && result.status == HookResult::Status::Installed && s.seatSwitch.CaptureHooked();
    Log().Info("[Cull] {} {} behind the camera gate{}{}", Name(Addr::CullAddP1FadeNode), Name(result.status), result.detail.empty() ? "" : ", " + result.detail,
               s.seatSwitchable ? "; it leaves the code while the culler rests" : "; it stays in the code");
    return true;
}

// The safe point: nothing runs AddP1FadeNode here (the frame's culling jobs ended before WaitForThreads returned), so the entry can change. In while the culler worked within the
// last kSeatRestFrames frames, or asked for the seat; always in with the audit on.
void SeatSafePoint() noexcept {
    auto& s = S();
    // iSeatHook=2: gated, but never out of the game's code (to tell the switch's own effect apart in the lab).
    if (!s.seatSwitchable || s.settings.cullSeatHook == 2) return;
    // While the yield gate probes, the culler works only in its bursts: the seat goes in at the safe point before one and out two quiet frames after it, so no burst frame is
    // lost to the switch and the seat is out for the rest of the cycle.
    const bool probing = s.needs.depth && s.gate.probing && s.gate.minYield > 0.f;
    const bool burstNext = probing && s.pacer.on && s.gate.WouldTestNext();
    const std::uint32_t rest = probing ? kSeatRestFramesProbing : kSeatRestFrames;
    const bool want = s.settings.cullAudit || s.seatWanted || burstNext || s.restRun < rest;
    s.seatWanted = false;
    if (want == !s.seatOut) return;
    const auto switchBegin = Clock::now();
    const bool switched = s.seatSwitch.Set(want);
    const auto switchMicros = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - switchBegin).count());
    s.stall.switchSecond = std::max(s.stall.switchSecond, switchMicros);
    if (switchMicros > s.stall.switchShown) {
        Stats().Add(Counter::CullSeatSwitchWorstMicros, switchMicros - s.stall.switchShown);
        s.stall.switchShown = switchMicros;
    }
    if (switched) {
        s.seatOut = !want;
        Stats().Add(Counter::CullSeatSwitches);
        return;
    }
    // Someone else's bytes at the entry now: leave them, and the seat where it is.
    s.seatSwitchable = false;
    s.seatOut = !s.seatSwitch.Hooked();
    Log().Warn("[Cull] iSeatHook=1: {} holds bytes that are neither the engine's nor our hook's: the seat stays {} from now on", Name(Addr::CullAddP1FadeNode), s.seatOut ? "out" : "in");
}

// ---- sCellPolicyFile ---------------------------------------------------------------------------------------------------------------------
void LoadPolicy() {
    auto& s = S();
    const std::filesystem::path path(Wide(s.settings.cullCellPolicyFile));
    std::string text;
    {
        std::ifstream file(path, std::ios::binary);
        if (!file) {
            Log().Warn("[Cull] sCellPolicyFile: {} cannot be read: the feed runs everywhere", s.settings.cullCellPolicyFile);
            return;
        }
        text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    for (const auto& warning : s.policy.Parse(text)) Log().Warn("[Cull] sCellPolicyFile: {}", warning);
    s.previsWanted = FunctionAt<QueryFn>(Addr::PrevisQWantEnabled);
    s.previsSetWanted = FunctionAt<SetWantFn>(Addr::PrevisSetWantEnabled);
    if (!s.previsWanted || !s.previsSetWanted) {
        Log().Warn("[Cull] sCellPolicyFile: previs' switch is not mapped on this game version: the feed runs everywhere");
        return;
    }
    s.policyOn = true;
    s.settings.forcePrevisOff = false;
    Stats().SetFeatureEnabled(Feature::Cull, true);
    Log().Info("[Cull] cell policy: {} cells named, others {}; a switch waits {} frames and {} units inside the cell ({} frames anywhere), at least {} frames apart",
               s.policy.Size(), feed::CellRunName(s.policy.Default()), feed::PolicySwitch::kDwell, feed::PolicySwitch::kEdge, feed::PolicySwitch::kLongDwell,
               feed::PolicySwitch::kHold);
}

// The safe point: the camera's cell, the switch, previs on or off as the run wants it (SetWantEnabled runs the engine's visibility callbacks: only when it changes).
void PolicySafePoint() {
    auto& s = S();
    // Only with the feed in (InstallHooks may have turned it off after the policy was read).
    if (!s.fed || !engine::Load().InjectionAllowed()) return;
    auto* tables = dynamic_cast<VisTableCuller*>(s.culler);
    void* camera = s.visCamera ? *s.visCamera : nullptr;
    if (tables && camera) {
        std::uint32_t cell = 0;
        float inside = 0.f;
        tables->CameraCell(ReadEye(camera), cell, inside);
        const auto before = s.policySwitch.active;
        const bool wasStarted = s.policySwitch.started;
        // An interior keeps the game's previs unless bFeedInteriors or a line for the cell says otherwise: the feed does not cull by rooms and portals (Vault 81: twice
        // the registrations of previs off).
        auto wanted = cell ? s.policy.For(cell) : s.policy.Default();
        if (cell && !std::isfinite(inside) && wanted == feed::CellRun::Feed && !s.settings.cullFeedInteriors && !s.policy.Names(cell)) wanted = feed::CellRun::Vanilla;
        if (s.policySwitch.Step(cell, wanted, inside)) {
            Stats().Add(Counter::CullPolicySwitches);
            Log().Info("[Cull] cell policy: camera in {:08X} ({:.0f} units inside), {} -> {}", cell, std::isfinite(inside) ? inside : -1.f,
                       wasStarted ? feed::CellRunName(before) : "start", feed::CellRunName(s.policySwitch.active));
        }
    }
    auto run = s.policySwitch.started ? s.policySwitch.active : s.policy.Default();
    // Previs off with no seat to cull would only cost: the feed instead.
    if (run == feed::CellRun::Table && !s.hooked) run = feed::CellRun::Feed;
    s.policyRun.store(static_cast<std::uint8_t>(run), relaxed);
    Stats().Add(run == feed::CellRun::Vanilla ? Counter::CullPolicyFramesVanilla : run == feed::CellRun::Feed ? Counter::CullPolicyFramesFeed : Counter::CullPolicyFramesTable);
    // Previs is the policy's to switch; without a policy file it stays as the game has it.
    const bool previs = run != feed::CellRun::Table;
    if (s.policyOn && s.previsWanted() != previs) {
        s.previsSetWanted(previs);
        Stats().Add(Counter::CullPolicyPrevisCalls);
    }
}

SphereCuller& OwnSphereCuller() {
    static auto* culler = new SphereCuller;
    return *culler;
}
BoxCuller& OwnBoxCuller() {
    static auto* culler = new BoxCuller;
    return *culler;
}
// Never destroyed, as the others: its worker may be reading a file when the process ends.
VisTableCuller& OwnVisCuller() {
    static auto* culler = [] {
        const auto& settings = S().settings;
        VisTableCuller::Options options;
        options.folder = Wide(settings.cullVisTableFolder);
        options.nearExempt = static_cast<float>(settings.cullNearExempt);
        options.wipedCellsOcclude = settings.cullVisWipedCellsOcclude;
        options.plugins = [](std::string* why) { return pipeline_host::EnginePlugins(why); };
        return new VisTableCuller(std::move(options));
    }();
    return *culler;
}

}  // namespace

void RegisterCuller(int mode, ICuller* culler) noexcept {
    if (mode >= 1 && mode <= 3) S().registered[static_cast<std::size_t>(mode)] = culler;
}

void Configure(const Settings& settings, std::string_view otherCuller) {
    auto& s = S();
    s.settings = settings;
    s.mode = settings.cullMode;
    if (s.mode == 0 && !settings.forcePrevisOff) return;
    Stats().SetFeatureActivity(Feature::Cull, {Counter::CullFadeHidden, Counter::CullMeshHidden, Counter::PrevisOffCalls});
    if (s.mode != 0 && !otherCuller.empty() && settings.yieldToOtherCullers) {
        Log().Warn("[Cull] {} culls in this game: iCullMode={} stays off (bYieldToOtherCullers=1)", otherCuller, s.mode);
        s.mode = 0;
    }
    s.configured = true;
}

// sVisPrevisDumpFile: the camera positions. A file that cannot be read or holds none leaves the dump off; the compare runs as ever.
void LoadPrevisDump() {
    auto& s = S();
    std::string text;
    {
        std::ifstream file(std::filesystem::path(Wide(s.settings.cullVisPrevisDumpFile)), std::ios::binary);
        if (!file) {
            Log().Warn("[Cull] sVisPrevisDumpFile: {} cannot be read: no dump", s.settings.cullVisPrevisDumpFile);
            return;
        }
        text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    auto dump = std::make_unique<PrevisDump>();
    for (const auto& warning : dump->Parse(text)) Log().Warn("[Cull] sVisPrevisDumpFile: {}", warning);
    if (!dump->Size()) {
        Log().Warn("[Cull] sVisPrevisDumpFile: no positions in {}: no dump", s.settings.cullVisPrevisDumpFile);
        return;
    }
    Log().Info("[Cull] previs dump on: {} positions, each written once to this log when the camera comes within {:.0f} units", dump->Size(), PrevisDump::kRadius);
    s.previsDump = std::move(dump);
}

void ConfigureSizeCull(const Settings& settings, std::string_view otherSizeCuller) { sizecull::Configure(settings, otherSizeCuller); }

namespace {
void InstallCullerHooks() {
    auto& s = S();
    if (!s.configured) return;
    // iFeedMode: the table's answer through previs's own lists, so previs must stay on; it answers in place of the seat, and the shadow compare reads the lists it changes.
    s.feedMode = s.settings.cullFeedMode;
    s.shadowMinRatio = static_cast<float>(s.settings.cullFeedShadowMinRatio);
    s.feedOcclusion = s.feedMode == 2 && s.settings.cullFeedDynamicOcclusion == 1;
    if (s.feedMode == 2 && !s.settings.cullCellPolicyFile.empty()) LoadPolicy();
    if (s.feedMode != 0 && s.mode != 3) {
        Log().Warn("[Cull] iFeedMode={} works with iCullMode=3 only: no feed", s.feedMode);
        s.feedMode = 0;
    }
    if (s.feedMode != 0) {
        if (s.settings.forcePrevisOff) {
            Log().Warn("[Cull] iFeedMode={} feeds previs's lists: previs stays on, bForcePrevisOff=1 ignored", s.feedMode);
            s.settings.forcePrevisOff = false;
        }
        if (s.settings.cullVisShadowCompare) {
            Log().Warn("[Cull] iFeedMode={} changes the lists the shadow compare reads: bVisShadowCompare=1 ignored", s.feedMode);
            s.settings.cullVisShadowCompare = false;
        }
    }
    // The shadow compare is about previs's real result: previs stays on, whatever else the INI says. A compare asked of another mode has no table to compare.
    const bool shadowWanted = s.settings.cullVisShadowCompare && s.mode == 3;
    if (s.settings.cullVisShadowCompare && s.mode != 3) Log().Warn("[Cull] bVisShadowCompare=1 works with iCullMode=3 only: no compare");
    if (!s.settings.cullVisPrevisDumpFile.empty() && !shadowWanted) Log().Warn("[Cull] sVisPrevisDumpFile works with bVisShadowCompare=1 and iCullMode=3 only: no dump");
    if (shadowWanted && s.settings.forcePrevisOff) {
        Log().Warn("[Cull] bVisShadowCompare=1 keeps previs on: bForcePrevisOff=1 ignored");
        s.settings.forcePrevisOff = false;
    }
    if (!engine::SafePointInstalled()) {
        Log().Warn("[Cull] no safe point: previs off and the culler stay off");
        s.mode = 0;
        s.feedMode = 0;
        s.settings.forcePrevisOff = false;
        return;
    }
    if (s.settings.forcePrevisOff) {
        s.previsWanted = FunctionAt<QueryFn>(Addr::PrevisQWantEnabled);
        s.previsSetWanted = FunctionAt<SetWantFn>(Addr::PrevisSetWantEnabled);
        if (!s.previsWanted || !s.previsSetWanted) {
            Log().Warn("[Cull] bForcePrevisOff=1, but previs' switch is not mapped on this game version: previs stays on");
            s.settings.forcePrevisOff = false;
        } else {
            Stats().SetFeatureEnabled(Feature::Cull, true);
        }
    }
    if (s.mode == 0) return;
    if (s.mode == 1 && !s.registered[1]) s.registered[1] = &OwnSphereCuller();
    if (s.mode == 2 && !s.registered[2]) s.registered[2] = &OwnBoxCuller();
    if (s.mode == 3 && !s.registered[3] && !s.settings.cullVisTableFolder.empty()) RegisterCuller(3, &OwnVisCuller());
    s.culler = s.registered[static_cast<std::size_t>(s.mode)];
    if (!s.culler) {
        Log().Warn("[Cull] iCullMode={}: no culler registered{}; the culler stays off", s.mode, s.mode == 3 ? " (sVisTableFolder is empty)" : "");
        s.mode = 0;
        s.feedMode = 0;
        return;
    }
    s.needs = s.culler->GetNeeds();
    s.cellLookup = FunctionAt<CellLookupFn>(Addr::FormGetByNumericId);
    s.extraLookup = FunctionAt<ExtraLookupFn>(Addr::ExtraListGetExtra);
    s.visible = std::make_unique<VerdictCache>();
    // What two reads of the clock cost by themselves: taken off every timed call.
    s.tscOverhead = ~std::uint64_t{0};
    for (int i = 0; i < 256; ++i) {
        const std::uint64_t first = __rdtsc();
        s.tscOverhead = std::min(s.tscOverhead, __rdtsc() - first);
    }
    s.pacer.minFrameMs = static_cast<float>(s.settings.cullMinFrameMs);
    s.gate.minYield = static_cast<float>(s.settings.cullMinYield);
    s.gate.interval = static_cast<std::uint32_t>(s.settings.cullProbeInterval);
    s.gate.burst = static_cast<std::uint32_t>(s.settings.cullProbeBurst);
    s.history.SetLimit(static_cast<std::size_t>(s.settings.cullHistorySeconds));
    s.feedHistory.SetLimit(static_cast<std::size_t>(s.settings.cullHistorySeconds));
    if (!ResolveData()) {
        Log().Warn("[Cull] iCullMode={}: what the culler reads is not mapped on this game version; the culler stays off", s.mode);
        s.mode = 0;
        s.feedMode = 0;
        s.culler = nullptr;
        return;
    }
    if (s.feedMode != 0) {
        // The feed answers through previs's lists where previs is on. Fail closed: without every hook it needs, previs runs as before and nothing is hidden.
        if (!InstallFeed()) {
            Log().Warn("[Cull] iFeedMode={}: not all of its hooks are in: previs runs as before and the table hides nothing", s.feedMode);
            Faults().Fault(Feature::Cull, "feed hooks missing");
            s.feedMode = 0;
            return;
        }
        s.fed = true;
        Stats().SetFeatureEnabled(Feature::Cull, true);
        Stats().SetFeatureActivity(Feature::Cull, {Counter::CullFeedFramesReplaced, Counter::CullFeedFramesFiltered, Counter::CullFadeHidden});
        Log().Info("[Cull] previs feed on, iFeedMode={}: {}", s.feedMode,
                   s.feedMode == 1 ? "previs runs and the table takes the chunks it hides out of previs's list"
                                   : "where a table covers the camera its answer replaces previs's query (static ids in the frustum, dynamic objects frustum-tested, the sun's and rain's lists in range)");
        // Where previs is off (a cell without a tome) the seat culls with the table as before; where previs is on the feed answers, and the seat rests.
        if (s.settings.cullWithPrevis) {
            Log().Warn("[Cull] iFeedMode={} answers where previs is on: bCullWithPrevis=1 ignored", s.feedMode);
            s.settings.cullWithPrevis = false;
        }
    }
    if (shadowWanted) {
        // Fail closed: without previs's list there is nothing to compare, and this mode must never turn into one that hides.
        s.feedMainData = RipTarget(Addr::CullFeedMainSite, 3, 7);
        s.feedMainCount = RipTarget(Addr::CullFeedMainSite, 9, 13);
        s.feedSunData = RipTarget(Addr::CullFeedSunSite, 3, 7);
        s.feedSunCount = RipTarget(Addr::CullFeedSunSite, 9, 13);
        if (!s.feedMainData || !s.feedMainCount) {
            Log().Warn("[Cull] bVisShadowCompare=1: previs's list is not mapped on this game version: the culler stays off");
            s.mode = 0;
            s.culler = nullptr;
            return;
        }
        const bool sun = s.feedSunData && s.feedSunCount;
        s.shadow = std::make_unique<ShadowCompare>(sun, static_cast<std::size_t>(s.settings.cullHistorySeconds));
        if (!s.settings.cullVisPrevisDumpFile.empty()) LoadPrevisDump();
        // This mode hides nothing and leaves previs alone: frames seen are its activity, or a lab run would fail it as enabled but idle.
        Stats().SetFeatureActivity(Feature::Cull, {Counter::CullFrames});
        Log().Info("[Cull] shadow compare on: previs drives the frame, the table hides nothing; the sun's list {}", sun ? "is compared too" : "is not mapped");
    }
    // Function entries, every one or none (the seat without the frame hooks never runs; the frame hooks without the seat only cost time).
    bool all = false;
    if (s.settings.cullSeatHook >= 1 && InstallGatedSeat()) {
        all = true;
        if (s.settings.cullSeatHook == 2) Log().Info("[Cull] iSeatHook=2: the gated seat stays in the game's code (no switch)");
    } else {
        if (s.settings.cullSeatHook >= 1) Log().Warn("[Cull] iSeatHook=1: the gated seat could not go in; the seat hooks every fade node and mesh instead (iSeatHook=0)");
        all = Hook(Addr::CullAddP1, reinterpret_cast<const void*>(&MeshThunk), &s.origMesh, s.settings.chainHooks);
        all = all && Hook(Addr::CullAddP1FadeNode, reinterpret_cast<const void*>(&FadeThunk), &s.origFade, s.settings.chainHooks);
    }
    all = all && Hook(Addr::DrawMainAccum, reinterpret_cast<const void*>(&AccumThunk), &s.origAccum, s.settings.chainHooks);
    all = all && Hook(Addr::DrawDeferredPrePass, reinterpret_cast<const void*>(&PrePassThunk), &s.origPrePass, s.settings.chainHooks);
    if (!all) {
        // A hook that is in stays inert: live stays false, and the frame hooks are in last.
        if (s.fed) {
            Log().Warn("[Cull] not all of the seat's hooks are in: the table culls only through previs's lists");
            return;
        }
        Log().Warn("[Cull] not all hooks are in: the culler stays off");
        Faults().Fault(Feature::Cull, "culler hooks missing");
        return;
    }
    s.hooked = true;
    Stats().SetFeatureEnabled(Feature::Cull, true);
    Log().Info("[Cull] {} on: grid {}, near exempt {}, gates min frame {} ms, min yield {}, retest {}; with previs on it {}; seat {}", s.culler->Name(), s.settings.cullGridWidth,
               s.settings.cullNearExempt, s.settings.cullMinFrameMs, s.settings.cullMinYield, s.settings.cullVisibleRetest, s.settings.cullWithPrevis ? "works too" : "rests",
               s.seatGated ? (s.seatSwitchable ? "gated per fade node, out of the code while resting" : "gated per fade node, always in") : "per fade node and mesh");
}

// [SizeCull]: one AddP1 entry serves the seat and size culling. With the seat's hook on AddP1 (iSeatHook=0) MeshThunk asks size culling first; otherwise AddP1 gets a key
// gate of size culling's own (two loads and a compare for every other camera's call), and the frame hooks go in if the culler did not put them in. Fail closed: without
// every hook, or with any of what it reads unmapped, it stays off.
void InstallSizeCull() {
    auto& s = S();
    if (!sizecull::Wanted()) return;
    if (!ResolveData()) {
        Log().Warn("[SizeCull] what it reads (the cameras, the renderer's state) is not mapped on this game version: off");
        return;
    }
    const bool chain = s.settings.chainHooks;
    bool entry = false;
    if (s.origMesh) {
        s.sizeInMesh = true;
        entry = true;
        Log().Info("[SizeCull] {} through the seat's hook (iSeatHook=0)", Name(Addr::CullAddP1));
    } else {
        const auto* table = FindAddress(engine::CurrentContext().runtime, Addr::CullAddP1);
        if (!table || !table->rva || !engine::AddressOk(Addr::CullAddP1)) {
            Log().Warn("[SizeCull] {}: not mapped for this game version", Name(Addr::CullAddP1));
        } else if (!s.sizeGate.Ready() && !s.sizeGate.Build(static_cast<std::uint32_t>(layout::kGroupCamera), reinterpret_cast<const void*>(&SizeThunk))) {
            Log().Warn("[SizeCull] no memory for its gate");
        } else {
            const auto result = HookEntry(engine::AddressOf(Addr::CullAddP1), std::span<const std::uint8_t>(table->bytes.data(), table->length), s.sizeGate.Entry(), chain,
                                          s.sizeGate.OriginalSlot());
            if (result) {
                s.origSize = result.original;
                entry = true;
                Log().Info("[SizeCull] {} {} behind the camera gate{}", Name(Addr::CullAddP1), Name(result.status), result.detail.empty() ? "" : ", " + result.detail);
            } else {
                Stats().Refuse(Refusal::HookNotChainable);
                Log().Warn("[SizeCull] {}: hook refused: {}", Name(Addr::CullAddP1), result.detail);
            }
        }
    }
    bool frames = entry;
    if (frames && !s.origAccum) frames = Hook(Addr::DrawMainAccum, reinterpret_cast<const void*>(&AccumThunk), &s.origAccum, chain);
    if (frames && !s.origPrePass) frames = Hook(Addr::DrawDeferredPrePass, reinterpret_cast<const void*>(&PrePassThunk), &s.origPrePass, chain);
    if (!frames) {
        // A hook that is in stays inert: its gate's key stays kNever and sizeHooked false.
        Log().Warn("[SizeCull] not all of its hooks are in: off");
        Faults().Fault(Feature::SizeCull, "size cull hooks missing");
        return;
    }
    sizecull::Wiring wiring;
    wiring.graphicsState = s.graphicsState;
    wiring.waterRtti = s.waterRtti;
    wiring.skyRtti = s.skyRtti;
    wiring.grassRtti = RipTarget(Addr::SizeGrassRtti, 3, 7);
    // The group stage is optional: without its hook (or the grass shader's class), grass goes only as whole shapes, or not at all.
    wiring.groupStage = wiring.grassRtti && Hook(Addr::SizeGroupsCull, reinterpret_cast<const void*>(&CullGroupsThunk), &s.origCullGroups, chain);
    if (!sizecull::Arm(wiring)) return;
    s.sizeHooked = true;
}
}  // namespace

void InstallHooks() {
    InstallCullerHooks();
    InstallSizeCull();
}

void OnEvent(const EngineEvent& event) noexcept {
    auto& s = S();
    if (!s.hooked && !s.fed) return;
    // A throw here (out of memory) can leave the attached cells or a table's refusal half done: the culler is off from then on, as on every other guarded path.
    Guarded("cull event", Feature::Cull, [&] {
        if (event.kind == EventKind::CellPostAttach) {
            s.attachedCells.insert(event.formId);
            s.chunksDirty = true;
        } else if (event.kind == EventKind::CellPreDetach || event.kind == EventKind::CellPostDetach) {
            s.attachedCells.erase(event.formId);
            s.chunksDirty = true;
        } else if (s.needs.scene && (event.kind == EventKind::RefDisabled || event.kind == EventKind::RefEnabled || event.kind == EventKind::RefMoved ||
                                     event.kind == EventKind::RefRotated || event.kind == EventKind::RefChangedSpace)) {
            s.culler->OnCellChanged(event.otherFormId);
            s.chunksDirty = true;
        }
    });
}

void OnFrame() noexcept {
    auto& s = S();
    if (!s.configured) return;
    CloseMainFrame();
    struct Span {
        Clock::time_point begin;
        ~Span() { NoteMain(kSpotSafePoint, begin); }
    } span{Clock::now()};
    // As the console's tpc does (Script::TogglePreCulling), once a game runs; re-asserted at each safe point in case anything turns it back on. Not at the main menu or
    // during a load: SetWantEnabled runs every registered visibility callback, TESObjectLAND::SetFormID registers some while forms load with no 3D about, and in a running
    // game the engine's own SetTempDisabled runs the same callbacks from PlayerCharacter::UpdateCamera on the main thread. With it off Main::LaunchVisibilityQueries and
    // DrawWorld::DoUmbraQuery query nothing and BuildSceneLists walks the cell nodes.
    if (s.fed) {
        Guarded("cull feed run", Feature::Cull, [] { PolicySafePoint(); });
    } else if (s.settings.forcePrevisOff && engine::Load().InjectionAllowed() && s.previsWanted()) {
        s.previsSetWanted(false);
        Stats().Add(Counter::PrevisOffCalls);
        Log().Info("[Cull] previs off (bForcePrevisOff=1)");
    }
    if (!s.hooked && !s.fed) return;
    if (s.chunksDirty || ++s.chunkTick >= 16) {
        s.chunksDirty = false;
        s.chunkTick = 0;
        const auto begin = Clock::now();
        Guarded("cull chunk table", Feature::Cull, [] { ScanChunks(); });
        s.safePointMs += std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    }
    s.atSafePoint = true;
    if (s.fed) Guarded("cull feed", Feature::Cull, [] { FeedSafePoint(); });
    s.atSafePoint = false;
    if (s.hooked) SeatSafePoint();
}

void Reset() noexcept {
    auto& s = S();
    if (s.sizeHooked) {
        s.sizeGate.SetKey(KeyGate::kNever);
        s.sizeCamera.store(nullptr, relaxed);
        sizecull::Reset();
    }
    if (!s.configured) return;
    s.live.store(false, std::memory_order_release);
    s.seatGate.SetKey(KeyGate::kNever);
    s.frameLive = false;
    s.auditing.store(false, relaxed);
    s.exactSchedule = ExactSchedule{};
    s.exactOff = ExactSchedule::Frame::Normal;
    s.shadowChunks.clear();
    s.chunks.store(nullptr, std::memory_order_release);
    s.attachedCells.clear();
    s.cellWalks.clear();
    s.chunkFingerprint = 0;
    s.haveEpochView = false;
    // The feed: nothing answers until the next set is read and the game runs again.
    s.feedReady.store(false, std::memory_order_release);
    s.launchSkipped.store(false, std::memory_order_release);
    s.setRead = false;
    s.staticSet.Clear();
    s.callbackIds.Clear();
    s.idMapSeen = s.callbackMapSeen = State::MapSeen{};
    s.idMapUnreadable = false;  // asked once more after the load
    s.terrainState = -1;
    s.filterChunks.clear();
    s.filterIndex.Clear();
    if (s.feedOcclusion) {
        // The feed's Hi-Z of what stands still (iFeedDynamicOcclusion=1): no grid, readback or pyramid from before a load answers after it. Its ages count fed frames
        // only, so nothing else would end them. Under the helper's mutex: a job not yet begun is dropped, and one being built is for a frame number that the step
        // below leaves behind for good (FeedDepthBegin takes a pyramid only for its own frame; every slot and the grid are older than kMaxGridAge after it).
        auto& d = s.feedDepth;
        std::scoped_lock lock(d.mutex);
        d.haveGrid = false;
        d.jobPending = false;
        d.builtFrame = 0;
        d.replaced = false;
        for (auto& slot : d.slots) slot.pending = false;
        d.frame += kMaxGridAge + 2;
        s.dynamicPyramid.store(nullptr, std::memory_order_release);
    }
    if (s.culler) s.culler->Reset();
}

}  // namespace fobj::cull
