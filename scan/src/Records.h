// Faster Objects FO4 scanner: the plain records kept per plugin. Everything here is trivially copyable so an extract can
// be written to and read from the scan cache without parsing (lesson: a second launch does no work). Form ids are
// plugin-local in an extract and engine ids (load-order index, or FE + light slot) once merged into the World.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace fobj::scan {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;

constexpr u32 FourCC(const char (&s)[5]) noexcept {
    return static_cast<u32>(static_cast<u8>(s[0])) | static_cast<u32>(static_cast<u8>(s[1])) << 8 |
           static_cast<u32>(static_cast<u8>(s[2])) << 16 | static_cast<u32>(static_cast<u8>(s[3])) << 24;
}

// Record flags the rules read.
inline constexpr u32 kFlagDeleted = 0x20;
inline constexpr u32 kFlagCompressed = 0x00040000;
inline constexpr u32 kFlagPartialForm = 0x4000;  // CELL: not reloaded by TESWorldSpace::LoadCell
inline constexpr u32 kFlagDisabled = 0x800;      // REFR: initially disabled
inline constexpr u32 kFlagHiddenLocalMap = 0x200;
inline constexpr u32 kFlagMarker = 0x800000;     // STAT: marker
inline constexpr u32 kFlagNoCollect = 0x400000;
inline constexpr u32 kFlagNonOccluder = 0x10;    // base: key bit 0x80000000

// The reference record signatures, in the census order.
enum class RefSig : u8 { REFR, ACHR, PGRE, PMIS, PHZD, PARW, PBAR, PBEA, PCON, PFLA, Count };

namespace refbits {
inline constexpr u16 kGroupMask = 0x3;   // 0 none, 1 persistent (group 8), 2 temporary (9), 3 visible distant (10)
inline constexpr u16 kSigShift = 2;      // RefSig, 4 bits
inline constexpr u16 kSigMask = 0xF << kSigShift;
inline constexpr u16 kHasData = 1 << 6;  // DATA with placement
inline constexpr u16 kLinked = 1 << 7;   // any XLKR
inline constexpr u16 kAttach = 1 << 8;   // XATR
inline constexpr u16 kEmit = 1 << 9;     // XEMI
inline constexpr u16 kLocRefType = 1 << 10;  // XLRT
inline constexpr u16 kScript = 1 << 11;  // VMAD
inline constexpr u16 kHasXesp = 1 << 12; // XESP present
inline constexpr u16 kBad = 1 << 13;     // the record body could not be read (zlib); its cell is unreliable
// XACT (action flags) with bit 0x04 set: a door saved open (the CK's door state test FUN_14089a7d0 reads it as ref extra flag 4;
// vanilla open doors carry 0x0D = use default | open | open by default).
inline constexpr u16 kXactOpen = 1 << 14;
}  // namespace refbits

struct RefRec {
    u32 fid, cell, base, flags;  // cell 0: not in a cell group
    u32 xesp, xmsp;              // enable parent, material swap
    float pos[3], rot[3];        // DATA; radians
    float scale;                 // XSCL, 1.0 when absent
    u16 date;                    // low word of the record's version-control info (VCI1), the date the wipe rule reads
    u16 bits;
    u16 file;
    u16 pad;
    int GroupType() const noexcept {
        const int g = bits & refbits::kGroupMask;
        return g ? g + 7 : 0;
    }
    RefSig Sig() const noexcept { return static_cast<RefSig>((bits & refbits::kSigMask) >> refbits::kSigShift); }
};
static_assert(sizeof(RefRec) == 60 && std::is_trivially_copyable_v<RefRec>);

namespace cellbits {
inline constexpr u8 kHasData = 1, kHasGrid = 2, kPersistentWorldCell = 4, kBad = 8;
}

struct CellRec {
    u32 fid, world, flags, date;  // world 0: interior group
    u32 dataFlags;
    i32 gridX, gridY;
    u32 rvis, xlcn;
    u32 xcriOff, xcriBytes;       // raw XCRI in the world's u32 arena; 0 bytes: none
    u32 xpriOff, xpriCount;       // XPRI form ids
    u32 edidOff;
    u16 pcmb, visi;               // absent reads as 0, the same as the engine's reset
    u16 file;
    u8 bits;
    u8 pad;
};
static_assert(sizeof(CellRec) == 64 && std::is_trivially_copyable_v<CellRec>);

struct LandRec {
    u32 fid, cell, flags, dflags;  // dflags: DATA, bit 0 = has vertex heights
    double minHeight;              // VHGT minimum in game units
    u16 date, file;
    u32 hasHeight;
};
static_assert(sizeof(LandRec) == 32 && std::is_trivially_copyable_v<LandRec>);

namespace basebits {
inline constexpr u16 kHasModc = 1, kHasLeaf = 2;
}

struct BaseRec {
    u32 fid, flags, sig;
    u32 modlOff, edidOff;  // model: lower case with backslashes
    u32 geom, mat;         // signatures the stale rule compares: model + SCOL placements, MODS + MODC
    u32 mods;              // material swap
    float modc, leafAmp, leafFreq;
    u32 partsOff, partsCount;  // ScolPartRec range (SCOL only)
    u16 file, bits;
};
static_assert(sizeof(BaseRec) == 56 && std::is_trivially_copyable_v<BaseRec>);

struct ScolPartRec {
    u32 base;
    u32 placeOff, placeCount;  // float arena, 7 floats each: pos xyz, rot xyz, scale
};

struct MswpRec {
    u32 fid, edidOff, firstSub, subCount;
    u32 file;
};

struct MswpSub {
    u32 bOff, sOff;  // BNAM, SNAM raw (Latin-1)
    float c;
    u32 hasC;
};

struct WorldRec {
    u32 fid, parent, edidOff;  // WNAM parent
    float landHeight, waterHeight;  // DNAM
    u16 pnam;   // parent-use flags; bit 0 = use parent's land data
    u16 file;
    u8 hasDnam, hasPnam, hasEdid;
    u8 dataFlags;  // DATA: 0x01 small world, 0x08 no LOD water, 0x10 no landscape, 0x40 fixed dimensions, 0x80 no grass
};

struct LctnRec {
    u32 fid, edidOff;
};

// Side tables for the few references that have these subrecords.
struct LinkRec {  // XLKR
    u32 ref, keyword, target;
    u32 file;
};
struct PrmRec {  // XPRM primitive: half extents, type
    u32 ref;
    float half[3];
    u32 type;
    u32 file;
};
struct RmrRec {  // XRMR: third byte, bit 0 = master room
    u32 ref, byte2, file;
};
struct LrmRec {  // XLRM linked room
    u32 ref, target, file;
};
struct PodRec {  // XPOD portal origin, destination
    u32 ref, a, b, file;
};

// TES4 header.
struct PluginHeader {
    u32 flags = 0;
    u32 formVersion = 0;
    float hedrVersion = 0.0f;
    i32 numRecords = 0;
    u32 nextId = 0;
    std::vector<std::string> masters;
    std::string author;
    bool master = false;     // ESM flag or .esm / .esl extension (the census rule)
    bool light = false;      // ESL flag or .esl extension
    bool localized = false;
    u64 size = 0;
};

// Identity of a plugin file: the stable values that key the cache.
struct PluginIdentity {
    std::string lowerName;
    u64 size = 0;
    std::int64_t mtime = 0;   // seconds since 1970
    u32 sampleCrc = 0;        // CRC-32 of the first and the last 64 KiB
};

// One plugin's extract. The references live in a caller-owned vector (the world's), so the largest table is never held
// twice in memory.
struct PluginExtract {
    PluginHeader header;
    std::vector<CellRec> cells;
    std::vector<LandRec> lands;
    std::vector<BaseRec> bases;
    std::vector<ScolPartRec> parts;
    std::vector<MswpRec> mswp;
    std::vector<MswpSub> mswpSubs;
    std::vector<WorldRec> worlds;
    std::vector<LctnRec> lctn;
    std::vector<u32> cobj;
    std::vector<LinkRec> links;
    std::vector<PrmRec> prm;
    std::vector<RmrRec> rmr;
    std::vector<LrmRec> lrm;
    std::vector<PodRec> pod;
    std::vector<u32> xcri;      // raw XCRI words; ref ids are mapped in place on merge
    std::vector<u32> xpri;
    std::vector<float> floats;  // SCOL placements
    std::vector<char> strings;  // NUL terminated; offset 0 is the empty string
    std::vector<u32> badCells;  // cells with an unreadable record (fail closed: never planned)
    u32 badRecords = 0;
};

}  // namespace fobj::scan
