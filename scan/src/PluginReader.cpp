// Faster Objects FO4 scanner: the streaming plugin reader.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "PluginReader.h"

#include "core/Paths.h"

#include <Windows.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <utility>

namespace fobj::scan {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t kBufferSize = 4u << 20;
constexpr u32 kMaxRecordBody = 256u << 20;  // a larger compressed record is treated as damaged

inline u32 Rd32(const u8* p) noexcept {
    u32 v;
    std::memcpy(&v, p, 4);
    return v;
}
inline u16 Rd16(const u8* p) noexcept {
    u16 v;
    std::memcpy(&v, p, 2);
    return v;
}
inline float RdF(const u8* p) noexcept {
    float v;
    std::memcpy(&v, p, 4);
    return v;
}

// A collection part's placement (x, y, z, rx, ry, rz, scale) as the stale rule compares it: positions to 1/100 unit, angles to 1/1000
// radian within (-pi, pi], the scale to 1/10000. A plugin that saves a collection again (xEdit, the Creation Kit) writes the same
// placements with float noise, an angle of 2 pi for 0 or -pi for pi, or in another order (Scrap Everything 2.5.5: all 349 of its SCOL
// overrides, which made 3,724 vanilla builds stale by base-model-edit, 28 Nov 2026): that is no edit of the collection.
std::array<std::int32_t, 7> CanonicalPlacement(const u8* p) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    constexpr std::int32_t kHalfTurn = 3142;  // pi in 1/1000 radian
    std::array<std::int32_t, 7> out{};
    for (int k = 0; k < 7; ++k) {
        const double value = RdF(p + k * std::size_t{4});
        if (!std::isfinite(value)) {
            out[static_cast<std::size_t>(k)] = std::numeric_limits<std::int32_t>::min() + k;  // never equal to a real placement
            continue;
        }
        double q;
        if (k < 3) {
            q = std::round(value * 100.0);
        } else if (k < 6) {
            q = std::round(std::remainder(value, 2.0 * kPi) * 1000.0);
            if (q <= -kHalfTurn) q = kHalfTurn;  // -pi is pi
        } else {
            q = std::round(value * 10000.0);
        }
        out[static_cast<std::size_t>(k)] = static_cast<std::int32_t>(std::clamp(q, -2.0e9, 2.0e9));
    }
    return out;
}

template <class F>
void ForEachSub(const u8* p, std::size_t n, F&& f) {
    std::size_t i = 0;
    bool hasBig = false;
    u32 big = 0;
    while (i + 6 <= n) {
        const u32 sig = Rd32(p + i);
        std::size_t size = Rd16(p + i + 4);
        i += 6;
        if (sig == FourCC("XXXX")) {
            if (i + 4 <= n) {
                big = Rd32(p + i);
                hasBig = true;
            }
            i += size;
            continue;
        }
        if (hasBig) {
            size = big;
            hasBig = false;
        }
        const std::size_t avail = i < n ? std::min(size, n - i) : 0;
        f(sig, p + i, avail);
        i += size;
    }
}

constexpr bool IsRefSig(u32 s, RefSig* out) noexcept {
    switch (s) {
        case FourCC("REFR"): *out = RefSig::REFR; return true;
        case FourCC("ACHR"): *out = RefSig::ACHR; return true;
        case FourCC("PGRE"): *out = RefSig::PGRE; return true;
        case FourCC("PMIS"): *out = RefSig::PMIS; return true;
        case FourCC("PHZD"): *out = RefSig::PHZD; return true;
        case FourCC("PARW"): *out = RefSig::PARW; return true;
        case FourCC("PBAR"): *out = RefSig::PBAR; return true;
        case FourCC("PBEA"): *out = RefSig::PBEA; return true;
        case FourCC("PCON"): *out = RefSig::PCON; return true;
        case FourCC("PFLA"): *out = RefSig::PFLA; return true;
        default: return false;
    }
}

// esp.MODEL_BASES: base objects whose references can draw.
constexpr bool IsModelBase(u32 s) noexcept {
    switch (s) {
        case FourCC("STAT"): case FourCC("SCOL"): case FourCC("MSTT"): case FourCC("FURN"): case FourCC("ACTI"):
        case FourCC("DOOR"): case FourCC("CONT"): case FourCC("LIGH"): case FourCC("TREE"): case FourCC("FLOR"):
        case FourCC("MISC"): case FourCC("TACT"): case FourCC("TERM"): case FourCC("BNDS"): case FourCC("IDLM"):
        case FourCC("MOVS"): case FourCC("ADDN"): case FourCC("WEAP"): case FourCC("ARMO"): case FourCC("ALCH"):
        case FourCC("BOOK"): case FourCC("KEYM"): case FourCC("AMMO"): case FourCC("NOTE"): case FourCC("CMPO"):
        case FourCC("INGR"): case FourCC("PKIN"): case FourCC("TXST"): case FourCC("NPC_"): case FourCC("LVLN"):
        case FourCC("LVLI"): case FourCC("HAZD"): case FourCC("EXPL"): case FourCC("GRAS"): case FourCC("SOUN"):
        case FourCC("SPGD"): case FourCC("LVLC"): case FourCC("ARTO"):
            return true;
        default:
            return false;
    }
}

constexpr bool IsInterestingTop(u32 label) noexcept {
    return label == FourCC("CELL") || label == FourCC("WRLD") || label == FourCC("LCTN") || label == FourCC("COBJ") ||
           label == FourCC("MSWP") || IsModelBase(label);
}

// Sequential reader: Need() makes n bytes contiguous at the current position, Consume() advances, Skip() seeks.
class Stream {
public:
    ~Stream() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    bool Open(const fs::path& path, std::string* error, std::size_t bufferSize = kBufferSize) {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            if (error) *error = std::format("cannot open {} (error {})", Utf8(path), GetLastError());
            return false;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle_, &size)) {
            if (error) *error = std::format("cannot size {}", Utf8(path));
            return false;
        }
        size_ = static_cast<u64>(size.QuadPart);
        buffer_.resize(bufferSize);
        return true;
    }
    u64 Size() const noexcept { return size_; }
    const u8* Need(std::size_t n) {
        if (end_ - start_ >= n) return buffer_.data() + start_;
        if (start_ > 0) {
            std::memmove(buffer_.data(), buffer_.data() + start_, end_ - start_);
            end_ -= start_;
            start_ = 0;
        }
        if (n > buffer_.size()) buffer_.resize(n);
        while (end_ < n) {
            const DWORD want = static_cast<DWORD>(buffer_.size() - end_);
            DWORD got = 0;
            if (!ReadFile(handle_, buffer_.data() + end_, want, &got, nullptr) || got == 0) return nullptr;
            end_ += got;
        }
        return buffer_.data();
    }
    void Consume(std::size_t n) noexcept { start_ += n; }
    bool Skip(u64 n) {
        const std::size_t have = end_ - start_;
        if (n <= have) {
            start_ += static_cast<std::size_t>(n);
            return true;
        }
        n -= have;
        start_ = end_ = 0;
        LARGE_INTEGER move{};
        move.QuadPart = static_cast<LONGLONG>(n);
        return SetFilePointerEx(handle_, move, nullptr, FILE_CURRENT) != FALSE;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::vector<u8> buffer_;
    std::size_t start_ = 0, end_ = 0;
    u64 size_ = 0;
};

class Inflater {
public:
    Inflater() { ok_ = inflateInit(&z_) == Z_OK; }
    ~Inflater() {
        if (ok_) inflateEnd(&z_);
    }
    // Inflates all of src into out (resized to `size`). False when the stream is bad, or ends before it has produced `size`
    // bytes: the buffer is reused, so the rest of it holds what an earlier record left there, and no caller may read that as
    // this record's data. Such a record is a bad record for every caller (its cell is not planned).
    bool All(const u8* src, std::size_t srcLen, std::size_t size, std::vector<u8>& out) {
        if (!ok_) return false;
        if (out.size() < size) out.resize(size);
        if (inflateReset(&z_) != Z_OK) return false;
        z_.next_in = const_cast<Bytef*>(src);
        z_.avail_in = static_cast<uInt>(srcLen);
        z_.next_out = out.data();
        z_.avail_out = static_cast<uInt>(size);
        const int r = inflate(&z_, Z_FINISH);
        produced_ = size - z_.avail_out;
        return r == Z_STREAM_END && produced_ == size;
    }
    // Inflates at most `limit` bytes; true when the stream was fine so far. produced() bytes are valid.
    bool Prefix(const u8* src, std::size_t srcLen, std::size_t limit, std::vector<u8>& out) {
        if (!ok_) return false;
        if (out.size() < limit) out.resize(limit);
        if (inflateReset(&z_) != Z_OK) return false;
        z_.next_in = const_cast<Bytef*>(src);
        z_.avail_in = static_cast<uInt>(srcLen);
        z_.next_out = out.data();
        z_.avail_out = static_cast<uInt>(limit);
        const int r = inflate(&z_, Z_SYNC_FLUSH);
        produced_ = limit - z_.avail_out;
        finished_ = r == Z_STREAM_END;
        return r == Z_OK || r == Z_STREAM_END || r == Z_BUF_ERROR;
    }
    std::size_t produced() const noexcept { return produced_; }
    bool finished() const noexcept { return finished_; }

private:
    z_stream z_{};
    bool ok_ = false, finished_ = false;
    std::size_t produced_ = 0;
};

struct GroupCtx {
    u64 end = 0;
    u32 world = 0, cell = 0;
    bool hasWorld = false, hasCell = false, block = false;
    u8 gtype = 0;  // 0, 8, 9, 10
};

u32 AddString(PluginExtract& x, std::string_view s) {
    if (s.empty()) return 0;
    const u32 off = static_cast<u32>(x.strings.size());
    x.strings.insert(x.strings.end(), s.begin(), s.end());
    x.strings.push_back('\0');
    return off;
}

// The VHGT grid's minimum: 33 x 33 signed deltas on top of a float base, in units of 8.
double VhgtMin(const u8* v) noexcept {
    double rowStart = RdF(v);
    const auto* d = reinterpret_cast<const std::int8_t*>(v + 4);
    double best = 3.4e38;
    for (int r = 0; r < 33; ++r) {
        rowStart += d[r * 33];
        double h = rowStart;
        for (int c = 0; c < 33; ++c) {
            if (c) h += d[r * 33 + c];
            best = std::min(best, h * 8.0);
        }
    }
    return best;
}

class Reader {
public:
    Reader(Stream& stream, PluginExtract& out, std::vector<RefRec>& refs) : s_(stream), x_(out), refs_(refs) {}

    bool Run(u64 startOffset, const std::atomic<bool>* cancel, std::string* error) {
        std::vector<GroupCtx> stack;
        GroupCtx root;
        root.end = s_.Size();
        stack.push_back(root);
        u64 off = startOffset;
        u32 tick = 0;
        for (;;) {
            while (stack.size() > 1 && off >= stack.back().end) {
                stack.pop_back();
            }
            if (off >= s_.Size()) break;
            if (cancel && (++tick & 0xFFFF) == 0 && cancel->load(std::memory_order_relaxed)) {
                *error = "cancelled";
                return false;
            }
            const GroupCtx& ctx = stack.back();
            if (s_.Size() - off < 24) {
                *error = std::format("truncated header at offset {}", off);
                return false;
            }
            const u8* p = s_.Need(24);
            if (!p) {
                *error = std::format("read failed at offset {}", off);
                return false;
            }
            const u32 sig = Rd32(p);
            if (sig == FourCC("GRUP")) {
                const u32 groupSize = Rd32(p + 4);
                const u32 label = Rd32(p + 8);
                const i32 groupType = static_cast<i32>(Rd32(p + 12));
                if (groupSize < 24 || off + groupSize > ctx.end) {
                    *error = std::format("group at offset {} has a bad size {}", off, groupSize);
                    return false;
                }
                s_.Consume(24);
                GroupCtx c = ctx;
                c.end = off + groupSize;
                switch (groupType) {
                    case 0:
                        c.hasWorld = c.hasCell = c.block = false;
                        c.gtype = 0;
                        break;
                    case 1:
                        c.world = label;
                        c.hasWorld = true;
                        c.block = false;
                        c.hasCell = false;
                        break;
                    case 2:
                    case 3:
                        c.hasWorld = false;
                        c.block = true;
                        break;
                    case 4:
                    case 5:
                        c.block = true;
                        break;
                    case 6:
                        c.cell = label;
                        c.hasCell = true;
                        break;
                    case 8:
                    case 9:
                    case 10:
                        c.cell = label;
                        c.hasCell = true;
                        c.gtype = static_cast<u8>(groupType);
                        break;
                    default:
                        break;
                }
                if (groupType == 0 && !IsInterestingTop(label)) {
                    if (!s_.Skip(groupSize - 24)) {
                        *error = std::format("seek failed at offset {}", off);
                        return false;
                    }
                    off += groupSize;
                    continue;
                }
                stack.push_back(c);
                off += 24;
                continue;
            }
            const u32 size = Rd32(p + 4);
            const u32 flags = Rd32(p + 8);
            const u32 fid = Rd32(p + 12);
            const u16 date = Rd16(p + 16);
            if (off + 24 + size > ctx.end) {
                *error = std::format("record at offset {} leaves its group", off);
                return false;
            }
            s_.Consume(24);
            RefSig refSig{};
            bool read = true;
            if (IsRefSig(sig, &refSig)) {
                read = HandleRef(refSig, size, flags, fid, date, ctx);
            } else if (sig == FourCC("LAND")) {
                read = HandleLand(size, flags, fid, date, ctx);
            } else if (sig == FourCC("CELL")) {
                read = HandleCell(size, flags, fid, date, ctx);
            } else if (sig == FourCC("WRLD")) {
                read = HandleWorld(size, flags, fid);
            } else if (IsModelBase(sig)) {
                read = HandleBase(sig, size, flags, fid);
            } else if (sig == FourCC("LCTN")) {
                read = HandleLctn(size, flags, fid);
            } else if (sig == FourCC("COBJ")) {
                read = HandleCobj(size, flags);
            } else if (sig == FourCC("MSWP")) {
                read = HandleMswp(size, flags, fid);
            } else {
                read = s_.Skip(size);
            }
            if (!read) {
                *error = std::format("read failed in record at offset {}", off);
                return false;
            }
            off += u64{24} + size;
        }
        return true;
    }

private:
    enum class Body { Ok, Bad, ReadFailed };

    // Fetches the record body (inflated when compressed). The pointer is valid until the next stream call. On return the
    // stream is still at the start of the record's data; the handler calls Done(size).
    Body Load(u32 size, u32 flags, const u8*& data, std::size_t& len) {
        data = nullptr;
        len = 0;
        if (size == 0) return Body::Ok;
        const u8* raw = s_.Need(size);
        if (!raw) return Body::ReadFailed;
        if (!(flags & kFlagCompressed)) {
            data = raw;
            len = size;
            return Body::Ok;
        }
        if (size < 4) return Body::Bad;
        const u32 want = Rd32(raw);
        if (want > kMaxRecordBody) return Body::Bad;
        if (want == 0) return Body::Ok;
        if (!inflater_.All(raw + 4, size - 4, want, scratch_)) return Body::Bad;
        data = scratch_.data();
        len = want;
        return Body::Ok;
    }
    bool Done(u32 size) {
        if (size) s_.Consume(size);
        return true;
    }
    void MarkBad(u32 cell) {
        ++x_.badRecords;
        if (cell && (x_.badCells.empty() || x_.badCells.back() != cell)) x_.badCells.push_back(cell);
    }

    bool HandleRef(RefSig refSig, u32 size, u32 flags, u32 fid, u16 date, const GroupCtx& ctx) {
        RefRec r{};
        r.fid = fid;
        r.cell = ctx.hasCell ? ctx.cell : 0;
        r.flags = flags;
        r.date = date;
        r.scale = 1.0f;
        r.bits = static_cast<u16>((static_cast<u16>(refSig) << refbits::kSigShift) |
                                  (ctx.gtype >= 8 ? (ctx.gtype - 7) & refbits::kGroupMask : 0));
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) {
            r.bits |= refbits::kBad;
            MarkBad(r.cell);
        }
        if (b) {
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                switch (t) {
                    case FourCC("NAME"):
                        if (len >= 4) r.base = Rd32(v);
                        break;
                    case FourCC("DATA"):
                        if (len >= 24) {
                            std::memcpy(r.pos, v, 12);
                            std::memcpy(r.rot, v + 12, 12);
                            r.bits |= refbits::kHasData;
                        }
                        break;
                    case FourCC("XSCL"):
                        if (len >= 4) r.scale = RdF(v);
                        break;
                    case FourCC("XESP"):
                        r.bits |= refbits::kHasXesp;
                        if (len >= 4) r.xesp = Rd32(v);
                        break;
                    case FourCC("XACT"):
                        if (len >= 4 && (Rd32(v) & 0x04u)) r.bits |= refbits::kXactOpen;
                        break;
                    case FourCC("XMSP"):
                        if (len >= 4) r.xmsp = Rd32(v);
                        break;
                    case FourCC("XLKR"):
                        r.bits |= refbits::kLinked;
                        if (len >= 8) x_.links.push_back({fid, Rd32(v), Rd32(v + 4), 0});
                        break;
                    case FourCC("XATR"):
                        r.bits |= refbits::kAttach;
                        break;
                    case FourCC("XEMI"):
                        r.bits |= refbits::kEmit;
                        break;
                    case FourCC("XLRT"):
                        r.bits |= refbits::kLocRefType;
                        break;
                    case FourCC("VMAD"):
                        r.bits |= refbits::kScript;
                        break;
                    case FourCC("XPRM"):
                        if (len >= 12) {
                            PrmRec m{};
                            m.ref = fid;
                            std::memcpy(m.half, v, 12);
                            m.type = Rd32(v + len - 4);
                            x_.prm.push_back(m);
                        }
                        break;
                    case FourCC("XRMR"):
                        x_.rmr.push_back({fid, len > 2 ? static_cast<u32>(v[2]) : 0u, 0});
                        break;
                    case FourCC("XLRM"):
                        if (len >= 4) {
                            for (std::size_t i = 0; i + 4 <= len; i += 4) x_.lrm.push_back({fid, Rd32(v + i), 0});
                        }
                        break;
                    case FourCC("XPOD"):
                        if (len >= 8) x_.pod.push_back({fid, Rd32(v), Rd32(v + 4), 0});
                        break;
                    default:
                        break;
                }
            });
        }
        refs_.push_back(r);
        return Done(size);
    }

    bool HandleLand(u32 size, u32 flags, u32 fid, u16 date, const GroupCtx& ctx) {
        LandRec l{};
        l.fid = fid;
        l.cell = ctx.hasCell ? ctx.cell : 0;
        l.flags = flags;
        l.date = date;
        l.minHeight = 3.4e38;
        // The order on disk is DATA, VNML, VHGT, ...: only the head of a compressed LAND needs inflating.
        const auto parse = [&](const u8* b, std::size_t n) {
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                if (t == FourCC("DATA") && len >= 4) {
                    l.dflags = Rd32(v);
                } else if (t == FourCC("VHGT") && len >= 4 + 33 * 33) {
                    l.minHeight = VhgtMin(v);
                    l.hasHeight = 1;
                }
            });
        };
        if (size) {
            const u8* raw = s_.Need(size);
            if (!raw) return false;
            if (!(flags & kFlagCompressed)) {
                parse(raw, size);
            } else if (size < 4) {
                MarkBad(l.cell);
            } else {
                constexpr std::size_t kHead = 6 + 4 + 6 + 3267 + 6 + 1096 + 64;
                const u32 want = Rd32(raw);
                bool done = false;
                if (want > kHead && inflater_.Prefix(raw + 4, size - 4, kHead, scratch_)) {
                    parse(scratch_.data(), inflater_.produced());
                    done = l.hasHeight != 0;
                }
                if (!done) {
                    if (want <= kMaxRecordBody && (want == 0 || inflater_.All(raw + 4, size - 4, want, scratch_))) {
                        if (want) parse(scratch_.data(), want);
                    } else {
                        MarkBad(l.cell);
                    }
                }
            }
        }
        x_.lands.push_back(l);
        return Done(size);
    }

    bool HandleCell(u32 size, u32 flags, u32 fid, u16 date, const GroupCtx& ctx) {
        CellRec c{};
        c.fid = fid;
        c.world = ctx.hasWorld ? ctx.world : 0;
        c.flags = flags;
        c.date = date;
        if (ctx.hasWorld && !ctx.block) c.bits |= cellbits::kPersistentWorldCell;
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) {
            c.bits |= cellbits::kBad;
            MarkBad(fid);
        }
        if (b) {
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                switch (t) {
                    case FourCC("EDID"):
                        c.edidOff = AddString(x_, ZString(v, len));
                        break;
                    case FourCC("DATA"):
                        if (len >= 1) {
                            c.dataFlags = v[0] | (len > 1 ? static_cast<u32>(v[1]) << 8 : 0u);
                            c.bits |= cellbits::kHasData;
                        }
                        break;
                    case FourCC("XCLC"):
                        if (len >= 8) {
                            c.gridX = static_cast<i32>(Rd32(v));
                            c.gridY = static_cast<i32>(Rd32(v + 4));
                            c.bits |= cellbits::kHasGrid;
                        }
                        break;
                    case FourCC("PCMB"):
                        c.pcmb = len >= 2 ? Rd16(v) : u16{0};
                        break;
                    case FourCC("VISI"):
                        c.visi = len >= 2 ? Rd16(v) : u16{0};
                        break;
                    case FourCC("RVIS"):
                        if (len >= 4) c.rvis = Rd32(v);
                        break;
                    case FourCC("XLCN"):
                        if (len >= 4) c.xlcn = Rd32(v);
                        break;
                    case FourCC("XCRI"):
                        if (len > 0) {
                            c.xcriOff = static_cast<u32>(x_.xcri.size());
                            c.xcriBytes = static_cast<u32>(len);
                            x_.xcri.resize(x_.xcri.size() + (len + 3) / 4, 0);
                            std::memcpy(x_.xcri.data() + c.xcriOff, v, len);
                        }
                        break;
                    case FourCC("XPRI"):
                        if (len >= 4) {
                            c.xpriOff = static_cast<u32>(x_.xpri.size());
                            c.xpriCount = static_cast<u32>(len / 4);
                            x_.xpri.resize(x_.xpri.size() + c.xpriCount);
                            std::memcpy(x_.xpri.data() + c.xpriOff, v, c.xpriCount * std::size_t{4});
                        }
                        break;
                    default:
                        break;
                }
            });
        }
        x_.cells.push_back(c);
        return Done(size);
    }

    bool HandleWorld(u32 size, u32 flags, u32 fid) {
        WorldRec w{};
        w.fid = fid;
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) MarkBad(0);
        if (b) {
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                if (t == FourCC("EDID") && !w.hasEdid) {
                    w.edidOff = AddString(x_, ZString(v, len));
                    w.hasEdid = 1;
                } else if (t == FourCC("WNAM") && len >= 4) {
                    w.parent = Rd32(v);
                } else if (t == FourCC("PNAM") && len >= 1) {
                    w.pnam = len >= 2 ? Rd16(v) : v[0];
                    w.hasPnam = 1;
                } else if (t == FourCC("DNAM") && len >= 8) {
                    w.landHeight = RdF(v);
                    w.waterHeight = RdF(v + 4);
                    w.hasDnam = 1;
                } else if (t == FourCC("DATA") && len >= 1) {
                    w.dataFlags = v[0];
                }
            });
        }
        x_.worlds.push_back(w);
        return Done(size);
    }

    bool HandleBase(u32 sig, u32 size, u32 flags, u32 fid) {
        BaseRec r{};
        r.fid = fid;
        r.flags = flags;
        r.sig = sig;
        r.partsOff = static_cast<u32>(x_.parts.size());
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) MarkBad(0);
        if (b) {
            std::string_view edid, modl;
            u32 mat = 0;
            const bool isScol = sig == FourCC("SCOL");
            const bool isStat = sig == FourCC("STAT");
            std::vector<std::string> placements;
            u32 curRaw = 0;
            bool hasCur = false;
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                switch (t) {
                    case FourCC("EDID"):
                        edid = ZString(v, len);
                        break;
                    case FourCC("MODL"):
                        modl = ZString(v, len);
                        break;
                    case FourCC("MODS"):
                    case FourCC("MODC"): {
                        // Running CRC of the raw subrecords: compares material edits across files.
                        const u8 sigBytes[4] = {static_cast<u8>(t), static_cast<u8>(t >> 8), static_cast<u8>(t >> 16),
                                                static_cast<u8>(t >> 24)};
                        mat = static_cast<u32>(crc32(mat, sigBytes, 4));
                        mat = static_cast<u32>(crc32(mat, v, static_cast<uInt>(len)));
                        if (t == FourCC("MODS")) {
                            if (len >= 4) r.mods = Rd32(v);
                        } else if (len >= 4) {
                            r.modc = RdF(v);
                            r.bits |= basebits::kHasModc;
                        }
                        break;
                    }
                    case FourCC("DNAM"):
                        if (isStat && len >= 16) {
                            r.leafAmp = RdF(v + 8);
                            r.leafFreq = RdF(v + 12);
                            r.bits |= basebits::kHasLeaf;
                        }
                        break;
                    case FourCC("ONAM"):
                        if (isScol && len >= 4) {
                            curRaw = Rd32(v);
                            hasCur = true;
                            ScolPartRec part{};
                            part.base = curRaw;
                            part.placeOff = static_cast<u32>(x_.floats.size());
                            x_.parts.push_back(part);
                            ++r.partsCount;
                        }
                        break;
                    case FourCC("DATA"):
                        if (isScol && hasCur) {
                            const std::size_t count = len / 28;
                            auto& part = x_.parts.back();
                            part.placeOff = static_cast<u32>(x_.floats.size());
                            part.placeCount = static_cast<u32>(count);
                            for (std::size_t i = 0; i < count; ++i) {
                                std::string entry(reinterpret_cast<const char*>(&curRaw), 4);
                                const auto canonical = CanonicalPlacement(v + i * 28);
                                entry.append(reinterpret_cast<const char*>(canonical.data()), sizeof canonical);
                                placements.push_back(std::move(entry));
                                for (int k = 0; k < 7; ++k) x_.floats.push_back(RdF(v + i * 28 + k * std::size_t{4}));
                            }
                        }
                        break;
                    default:
                        break;
                }
            });
            std::sort(placements.begin(), placements.end());
            uLong parts = 0;
            for (const auto& e : placements) parts = crc32(parts, reinterpret_cast<const Bytef*>(e.data()), static_cast<uInt>(e.size()));
            std::string lowered = Latin1Lower(modl);
            std::replace(lowered.begin(), lowered.end(), '/', '\\');
            const uLong modelCrc = crc32(0, reinterpret_cast<const Bytef*>(lowered.data()), static_cast<uInt>(lowered.size()));
            r.geom = static_cast<u32>(modelCrc ^ parts);
            r.mat = mat;
            r.modlOff = AddString(x_, lowered);
            r.edidOff = AddString(x_, edid);
        } else {
            // The census' signature of an empty record: CRC of nothing.
            r.geom = 0;
        }
        x_.bases.push_back(r);
        return Done(size);
    }

    bool HandleLctn(u32 size, u32 flags, u32 fid) {
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) MarkBad(0);
        if (b) {
            bool found = false;
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                if (t == FourCC("EDID") && !found) {
                    x_.lctn.push_back({fid, AddString(x_, ZString(v, len))});
                    found = true;
                }
            });
        }
        return Done(size);
    }

    bool HandleCobj(u32 size, u32 flags) {
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) MarkBad(0);
        if (b) {
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                if (t == FourCC("CNAM") && len >= 4) x_.cobj.push_back(Rd32(v));
            });
        }
        return Done(size);
    }

    bool HandleMswp(u32 size, u32 flags, u32 fid) {
        MswpRec m{};
        m.fid = fid;
        m.firstSub = static_cast<u32>(x_.mswpSubs.size());
        const u8* b = nullptr;
        std::size_t n = 0;
        const Body st = Load(size, flags, b, n);
        if (st == Body::ReadFailed) return false;
        if (st == Body::Bad) MarkBad(0);
        if (b) {
            bool cur = false;
            ForEachSub(b, n, [&](u32 t, const u8* v, std::size_t len) {
                if (t == FourCC("EDID")) {
                    m.edidOff = AddString(x_, ZString(v, len));
                } else if (t == FourCC("BNAM")) {
                    MswpSub sub{};
                    sub.bOff = AddString(x_, ZString(v, len));
                    x_.mswpSubs.push_back(sub);
                    ++m.subCount;
                    cur = true;
                } else if (t == FourCC("SNAM") && cur) {
                    x_.mswpSubs.back().sOff = AddString(x_, ZString(v, len));
                } else if (t == FourCC("CNAM") && cur && len >= 4) {
                    x_.mswpSubs.back().c = RdF(v);
                    x_.mswpSubs.back().hasC = 1;
                }
            });
        }
        x_.mswp.push_back(m);
        return Done(size);
    }

    Stream& s_;
    PluginExtract& x_;
    std::vector<RefRec>& refs_;
    Inflater inflater_;
    std::vector<u8> scratch_;
};

bool EndsWith(std::string_view text, std::string_view tail) noexcept {
    return text.size() >= tail.size() && text.substr(text.size() - tail.size()) == tail;
}

// Reads TES4 into `h` and returns the offset after it.
bool ReadHeaderFrom(Stream& s, const fs::path& path, PluginHeader& h, u64& next, std::string* error) {
    if (s.Size() < 24) {
        if (error) *error = std::format("{} is too short to be a plugin", Utf8(path));
        return false;
    }
    const u8* p = s.Need(24);
    if (!p || Rd32(p) != FourCC("TES4")) {
        if (error) *error = std::format("{} has no TES4 record", Utf8(path));
        return false;
    }
    const u32 size = Rd32(p + 4);
    h = PluginHeader{};
    h.flags = Rd32(p + 8);
    h.formVersion = Rd16(p + 20);
    h.size = s.Size();
    if (u64{24} + size > s.Size()) {
        if (error) *error = std::format("{}: TES4 record leaves the file", Utf8(path));
        return false;
    }
    s.Consume(24);
    if (size) {
        const u8* b = s.Need(size);
        if (!b) {
            if (error) *error = std::format("{}: cannot read TES4", Utf8(path));
            return false;
        }
        ForEachSub(b, size, [&](u32 t, const u8* v, std::size_t len) {
            if (t == FourCC("HEDR") && len >= 12) {
                h.hedrVersion = RdF(v);
                h.numRecords = static_cast<i32>(Rd32(v + 4));
                h.nextId = Rd32(v + 8);
            } else if (t == FourCC("MAST")) {
                h.masters.emplace_back(ZString(v, len));
            } else if (t == FourCC("CNAM")) {
                h.author = ZString(v, len);
            }
        });
        s.Consume(size);
    }
    const std::string lower = Lower(Utf8(path.extension()));
    h.master = (h.flags & 1) != 0 || lower == ".esm" || lower == ".esl";
    h.light = (h.flags & 0x200) != 0 || lower == ".esl";
    h.localized = (h.flags & 0x80) != 0;
    next = u64{24} + size;
    return true;
}

}  // namespace

std::string_view ZString(const u8* p, std::size_t n) noexcept {
    const auto* c = reinterpret_cast<const char*>(p);
    const auto* z = static_cast<const char*>(std::memchr(c, 0, n));
    return std::string_view(c, z ? static_cast<std::size_t>(z - c) : n);
}

std::string Latin1Lower(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        const auto c = static_cast<u8>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) ch = static_cast<char>(c + 0x20);
    }
    return out;
}

std::string Latin1ToUtf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        const auto c = static_cast<u8>(ch);
        if (c < 0x80) {
            out.push_back(ch);
        } else {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::string MasterKey(std::string_view raw) {
    if (raw.empty()) return {};
    const bool utf8 = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), nullptr, 0) > 0;
    return Lower(utf8 ? std::string(raw) : Latin1ToUtf8(raw));
}

bool ReadPluginHeader(const fs::path& path, PluginHeader& out, std::string* error) noexcept {
    try {
        Stream s;
        if (!s.Open(path, error, 16u * 1024u)) return false;  // headers are short: no need to read megabytes of plugin
        u64 next = 0;
        return ReadHeaderFrom(s, path, out, next, error);
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return false;
}

std::optional<PluginIdentity> ReadPluginIdentity(const fs::path& path, std::string_view name) noexcept {
    try {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return std::nullopt;
        PluginIdentity id;
        id.lowerName = Lower(name);
        LARGE_INTEGER size{};
        FILETIME written{};
        bool ok = GetFileSizeEx(h, &size) && GetFileTime(h, nullptr, nullptr, &written);
        if (ok) {
            id.size = static_cast<u64>(size.QuadPart);
            ULARGE_INTEGER t{};
            t.LowPart = written.dwLowDateTime;
            t.HighPart = written.dwHighDateTime;
            id.mtime = static_cast<std::int64_t>(t.QuadPart / 10000000ULL) - 11644473600LL;
            constexpr DWORD kSample = 64u * 1024u;
            std::vector<u8> buf(kSample);
            uLong crc = 0;
            DWORD got = 0;
            ok = ReadFile(h, buf.data(), kSample, &got, nullptr) != FALSE;
            if (ok) crc = crc32(crc, buf.data(), got);
            if (ok && id.size > kSample) {
                LARGE_INTEGER at{};
                at.QuadPart = static_cast<LONGLONG>(id.size > 2 * u64{kSample} ? id.size - kSample : u64{kSample});
                ok = SetFilePointerEx(h, at, nullptr, FILE_BEGIN) != FALSE && ReadFile(h, buf.data(), kSample, &got, nullptr) != FALSE;
                if (ok) crc = crc32(crc, buf.data(), got);
            }
            id.sampleCrc = static_cast<u32>(crc);
        }
        CloseHandle(h);
        if (!ok) return std::nullopt;
        return id;
    } catch (...) {
        return std::nullopt;
    }
}

bool ExtractPlugin(const fs::path& path, PluginExtract& out, std::vector<RefRec>& refs, std::string* error,
                   const std::atomic<bool>* cancel) noexcept {
    try {
        Stream s;
        if (!s.Open(path, error)) return false;
        u64 next = 0;
        if (!ReadHeaderFrom(s, path, out.header, next, error)) return false;
        out.strings.push_back('\0');
        Reader reader(s, out, refs);
        std::string why;
        if (!reader.Run(next, cancel, &why)) {
            if (error) *error = std::format("{}: {}", Utf8(path.filename()), why);
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        if (error) *error = std::format("{}: {}", Utf8(path.filename()), e.what());
    } catch (...) {
        if (error) *error = std::format("{}: unknown error", Utf8(path.filename()));
    }
    return false;
}

}  // namespace fobj::scan
