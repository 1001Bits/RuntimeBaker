// Faster Objects FO4 scanner: the scan cache.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "ScanCache.h"

#include "core/Hash.h"
#include "core/Paths.h"

#include <Windows.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <map>
#include <system_error>

namespace fobj::scan {
namespace fs = std::filesystem;
namespace {

constexpr char kExtractMagic[8] = {'F', 'O', 'B', 'J', 'S', 'C', 'X', '1'};
constexpr char kResultMagic[8] = {'F', 'O', 'B', 'J', 'S', 'C', 'R', '1'};

// Sequential write through a temp file next to the target (flushed, then renamed over it), with a running CRC.
class AtomicFile {
public:
    bool Open(const fs::path& target, std::string* error) {
        target_ = target;
        std::error_code e;
        fs::create_directories(target.parent_path(), e);
        const fs::path data = GameDataFolder();
        if (!data.empty() && IsUnder(target, data)) {
            if (error) *error = "the scan cache must not live under the game's Data folder";
            return false;
        }
        static std::atomic<u32> counter{0};
        temp_ = target;
        temp_ += std::format(L".{}-{}.tmp", GetCurrentProcessId(), counter.fetch_add(1));
        handle_ = CreateFileW(temp_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            if (error) *error = std::format("cannot create {} (error {})", Utf8(temp_), GetLastError());
            return false;
        }
        buffer_.reserve(1u << 20);
        return true;
    }
    ~AtomicFile() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            DeleteFileW(temp_.c_str());
        }
    }
    void Write(const void* bytes, std::size_t size) {
        crc_ = crc32(crc_, static_cast<const Bytef*>(bytes), static_cast<uInt>(size));
        WriteRaw(bytes, size);
    }
    void WriteRaw(const void* bytes, std::size_t size) {
        if (failed_) return;
        const auto* p = static_cast<const char*>(bytes);
        if (size >= buffer_.capacity()) {
            FlushBuffer();
            while (size > 0 && !failed_) {
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size, 1u << 30));
                DWORD done = 0;
                if (!WriteFile(handle_, p, chunk, &done, nullptr) || done != chunk) failed_ = true;
                p += chunk;
                size -= chunk;
            }
            return;
        }
        if (buffer_.size() + size > buffer_.capacity()) FlushBuffer();
        buffer_.insert(buffer_.end(), p, p + size);
    }
    bool Commit(std::string* error) {
        const u32 crc = static_cast<u32>(crc_);
        WriteRaw(&crc, 4);
        FlushBuffer();
        if (failed_ || !FlushFileBuffers(handle_)) {
            if (error) *error = std::format("cannot write {}", Utf8(temp_));
            return false;
        }
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
        if (!MoveFileExW(temp_.c_str(), target_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            if (error) *error = std::format("cannot rename {} (error {})", Utf8(temp_), GetLastError());
            DeleteFileW(temp_.c_str());
            return false;
        }
        return true;
    }

private:
    void FlushBuffer() {
        if (buffer_.empty() || failed_) return;
        DWORD done = 0;
        if (!WriteFile(handle_, buffer_.data(), static_cast<DWORD>(buffer_.size()), &done, nullptr) || done != buffer_.size()) failed_ = true;
        buffer_.clear();
    }
    fs::path target_, temp_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::vector<char> buffer_;
    uLong crc_ = 0;
    bool failed_ = false;
};

// Sequential read with a small buffer (a result file is many short fields; tables go straight into their vectors).
class InFile {
public:
    ~InFile() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    bool Open(const fs::path& path) {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(handle_, &size)) return false;
        remaining_ = static_cast<u64>(size.QuadPart);
        buffer_.resize(256u << 10);
        return remaining_ >= 4;
    }
    bool Read(void* out, std::size_t size) {
        if (size + 4 > remaining_) return false;  // the last 4 bytes are the CRC
        if (!Fetch(out, size)) return false;
        crc_ = crc32(crc_, static_cast<const Bytef*>(out), static_cast<uInt>(size));
        remaining_ -= size;
        return true;
    }
    bool CheckEnd() {
        if (remaining_ != 4) return false;
        u32 stored = 0;
        return Fetch(&stored, 4) && stored == static_cast<u32>(crc_);
    }
    // Bytes still to read before the CRC: what a count from the file is checked against before anything is sized by it.
    u64 Left() const noexcept { return remaining_ >= 4 ? remaining_ - 4 : 0; }

private:
    bool Fetch(void* out, std::size_t size) {
        auto* p = static_cast<char*>(out);
        std::size_t left = size;
        const std::size_t have = std::min(end_ - start_, left);
        if (have) {
            std::memcpy(p, buffer_.data() + start_, have);
            start_ += have;
            p += have;
            left -= have;
        }
        if (left >= buffer_.size()) {
            while (left > 0) {
                const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(left, 1u << 30));
                DWORD got = 0;
                if (!ReadFile(handle_, p, chunk, &got, nullptr) || got != chunk) return false;
                p += chunk;
                left -= chunk;
            }
        } else if (left) {
            DWORD got = 0;
            if (!ReadFile(handle_, buffer_.data(), static_cast<DWORD>(buffer_.size()), &got, nullptr) || got < left) return false;
            std::memcpy(p, buffer_.data(), left);
            start_ = left;
            end_ = got;
        }
        return true;
    }
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::vector<char> buffer_;
    std::size_t start_ = 0, end_ = 0;
    u64 remaining_ = 0;
    uLong crc_ = 0;
};

template <class File>
void PutU32(File& f, u32 v) {
    f.Write(&v, 4);
}
template <class File>
void PutU64(File& f, u64 v) {
    f.Write(&v, 8);
}
template <class File>
void PutStr(File& f, std::string_view s) {
    PutU32(f, static_cast<u32>(s.size()));
    if (!s.empty()) f.Write(s.data(), s.size());
}
template <class File, class T>
void PutVec(File& f, const T* data, std::size_t count) {
    PutU32(f, static_cast<u32>(sizeof(T)));
    PutU64(f, count);
    if (count) f.Write(data, count * sizeof(T));
}

bool GetU32(InFile& f, u32& v) { return f.Read(&v, 4); }
bool GetU64(InFile& f, u64& v) { return f.Read(&v, 8); }
bool GetStr(InFile& f, std::string& s) {
    u32 n = 0;
    if (!GetU32(f, n) || n > (64u << 20)) return false;
    s.resize(n);
    return n == 0 || f.Read(s.data(), n);
}
template <class T>
bool GetVec(InFile& f, std::vector<T>& v) {
    u32 elem = 0;
    u64 count = 0;
    if (!GetU32(f, elem) || elem != sizeof(T) || !GetU64(f, count) || count > f.Left() / sizeof(T)) return false;  // the rows must be in the file
    v.resize(static_cast<std::size_t>(count));
    return count == 0 || f.Read(v.data(), static_cast<std::size_t>(count) * sizeof(T));
}
template <class T>
bool AppendVec(InFile& f, std::vector<T>& v) {
    u32 elem = 0;
    u64 count = 0;
    if (!GetU32(f, elem) || elem != sizeof(T) || !GetU64(f, count) || count > f.Left() / sizeof(T)) return false;  // the rows must be in the file
    const std::size_t start = v.size();
    v.resize(start + static_cast<std::size_t>(count));
    return count == 0 || f.Read(v.data() + start, static_cast<std::size_t>(count) * sizeof(T));
}

std::string SafeStem(std::string_view lowerName) {
    std::string out;
    for (const char c : lowerName) {
        out.push_back((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' ? c : '_');
    }
    if (out.size() > 80) out.resize(80);
    return out;
}

}  // namespace

fs::path ExtractPath(const fs::path& folder, const PluginIdentity& id) {
    // The stem is for people; the identity decides.
    const std::string identity = std::format("{}|{}|{}|{:08x}|{}|{}", id.lowerName, id.size, id.mtime, id.sampleCrc, kExtractSchema, kRuleVersion);
    const std::string hash = Hex(HashSha256(std::string_view(identity))).substr(0, 24);
    return folder / Wide(std::format("{}-{}.fsx", SafeStem(id.lowerName), hash));
}

fs::path ResultPath(const fs::path& folder, const std::string& key) {
    return folder / Wide(std::format("result-{}.fsr", key.substr(0, 24)));
}

bool SaveExtract(const fs::path& file, const PluginIdentity& id, const PluginExtract& x, std::span<const RefRec> refs, std::string* error) noexcept {
    try {
        AtomicFile f;
        if (!f.Open(file, error)) return false;
        f.Write(kExtractMagic, 8);
        PutU32(f, kExtractSchema);
        PutStr(f, id.lowerName);
        PutU64(f, id.size);
        PutU64(f, static_cast<u64>(id.mtime));
        PutU32(f, id.sampleCrc);
        const PluginHeader& h = x.header;
        PutU32(f, h.flags);
        PutU32(f, h.formVersion);
        f.Write(&h.hedrVersion, 4);
        PutU32(f, static_cast<u32>(h.numRecords));
        PutU32(f, h.nextId);
        PutU32(f, static_cast<u32>(h.masters.size()));
        for (const auto& m : h.masters) PutStr(f, m);
        PutStr(f, h.author);
        PutU32(f, (h.master ? 1u : 0u) | (h.light ? 2u : 0u) | (h.localized ? 4u : 0u));
        PutU64(f, h.size);
        PutU32(f, x.badRecords);
        PutVec(f, refs.data(), refs.size());
        PutVec(f, x.cells.data(), x.cells.size());
        PutVec(f, x.lands.data(), x.lands.size());
        PutVec(f, x.bases.data(), x.bases.size());
        PutVec(f, x.parts.data(), x.parts.size());
        PutVec(f, x.mswp.data(), x.mswp.size());
        PutVec(f, x.mswpSubs.data(), x.mswpSubs.size());
        PutVec(f, x.worlds.data(), x.worlds.size());
        PutVec(f, x.lctn.data(), x.lctn.size());
        PutVec(f, x.cobj.data(), x.cobj.size());
        PutVec(f, x.links.data(), x.links.size());
        PutVec(f, x.prm.data(), x.prm.size());
        PutVec(f, x.rmr.data(), x.rmr.size());
        PutVec(f, x.lrm.data(), x.lrm.size());
        PutVec(f, x.pod.data(), x.pod.size());
        PutVec(f, x.xcri.data(), x.xcri.size());
        PutVec(f, x.xpri.data(), x.xpri.size());
        PutVec(f, x.floats.data(), x.floats.size());
        PutVec(f, x.strings.data(), x.strings.size());
        PutVec(f, x.badCells.data(), x.badCells.size());
        return f.Commit(error);
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return false;
}

bool LoadExtract(const fs::path& file, const PluginIdentity& id, PluginExtract& x, std::vector<RefRec>& refs, std::string* why) noexcept {
    const std::size_t refStart = refs.size();
    const auto fail = [&](const char* reason) {
        if (why) *why = reason;
        refs.resize(refStart);
        x = PluginExtract{};
        return false;
    };
    try {
        InFile f;
        if (!f.Open(file)) return fail("no extract");
        char magic[8] = {};
        u32 schema = 0, sampleCrc = 0, u = 0, masters = 0, flags = 0;
        u64 size = 0, mtime = 0;
        std::string name;
        if (!f.Read(magic, 8) || std::memcmp(magic, kExtractMagic, 8) != 0) return fail("not an extract");
        if (!GetU32(f, schema) || schema != kExtractSchema) return fail("older schema");
        if (!GetStr(f, name) || !GetU64(f, size) || !GetU64(f, mtime) || !GetU32(f, sampleCrc)) return fail("short header");
        if (name != id.lowerName || size != id.size || static_cast<std::int64_t>(mtime) != id.mtime || sampleCrc != id.sampleCrc) return fail("another plugin version");
        PluginHeader& h = x.header;
        if (!GetU32(f, h.flags) || !GetU32(f, h.formVersion) || !f.Read(&h.hedrVersion, 4) || !GetU32(f, u)) return fail("short header");
        h.numRecords = static_cast<i32>(u);
        if (!GetU32(f, h.nextId) || !GetU32(f, masters) || masters > 4096) return fail("short header");
        h.masters.resize(masters);
        for (auto& m : h.masters) {
            if (!GetStr(f, m)) return fail("short header");
        }
        if (!GetStr(f, h.author) || !GetU32(f, flags) || !GetU64(f, h.size) || !GetU32(f, x.badRecords)) return fail("short header");
        h.master = (flags & 1) != 0;
        h.light = (flags & 2) != 0;
        h.localized = (flags & 4) != 0;
        const bool ok = AppendVec(f, refs) && GetVec(f, x.cells) && GetVec(f, x.lands) && GetVec(f, x.bases) && GetVec(f, x.parts) && GetVec(f, x.mswp) &&
                        GetVec(f, x.mswpSubs) && GetVec(f, x.worlds) && GetVec(f, x.lctn) && GetVec(f, x.cobj) && GetVec(f, x.links) && GetVec(f, x.prm) &&
                        GetVec(f, x.rmr) && GetVec(f, x.lrm) && GetVec(f, x.pod) && GetVec(f, x.xcri) && GetVec(f, x.xpri) && GetVec(f, x.floats) &&
                        GetVec(f, x.strings) && GetVec(f, x.badCells);
        if (!ok) return fail("short or damaged tables");
        if (!f.CheckEnd()) return fail("CRC mismatch");
        return true;
    } catch (const std::exception&) {
        return fail("out of memory or read error");
    } catch (...) {
        return fail("unknown error");
    }
}

void RemoveOtherExtracts(const fs::path& folder, const fs::path& keep, const PluginIdentity& id) noexcept {
    try {
        const std::wstring prefix = Wide(SafeStem(id.lowerName) + "-");
        std::error_code e;
        for (fs::directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
            const std::wstring name = it->path().filename().native();
            if (name.rfind(prefix, 0) == 0 && it->path().extension() == L".fsx" && it->path() != keep) {
                // Only 24 hex digits after the stem: never another plugin whose stem starts the same.
                if (name.size() == prefix.size() + 24 + 4) {
                    std::error_code e2;
                    fs::remove(it->path(), e2);
                }
            }
        }
    } catch (...) {
    }
}

void SweepResults(const fs::path& folder, std::size_t keep) noexcept {
    try {
        std::vector<std::pair<fs::file_time_type, fs::path>> files;
        std::error_code e;
        for (fs::directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
            const std::wstring name = it->path().filename().native();
            if (name.rfind(L"result-", 0) == 0 && it->path().extension() == L".fsr") {
                std::error_code e2;
                files.emplace_back(fs::last_write_time(it->path(), e2), it->path());
            }
        }
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (std::size_t i = keep; i < files.size(); ++i) {
            std::error_code e2;
            fs::remove(files[i].second, e2);
        }
    } catch (...) {
    }
}

// ---- the result file ------------------------------------------------------------------------------------------------

namespace {

template <class T>
void PutPods(AtomicFile& f, const std::vector<T>& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    PutVec(f, v.data(), v.size());
}

void PutReport(AtomicFile& f, const CellReport& r) {
    PutU32(f, r.cell);
    PutU32(f, static_cast<u32>(r.cls));
    PutU32(f, (r.interior ? 1u : 0u) | (r.hasGrid ? 2u : 0u) | (r.vanillaOrigin ? 4u : 0u) | (r.unguarded ? 8u : 0u) | (r.previsOffByCopy ? 16u : 0u) |
                  (r.unreliable ? 32u : 0u) | (r.previsLost ? 64u : 0u) | (r.overwrite ? 128u : 0u));
    PutU32(f, static_cast<u32>(r.gridX));
    PutU32(f, static_cast<u32>(r.gridY));
    PutU32(f, r.world);
    PutStr(f, r.edid);
    PutStr(f, r.region);
    PutStr(f, r.location);
    PutU32(f, r.origin);
    PutU32(f, r.winner);
    PutPods(f, r.overriddenBy);
    PutPods(f, r.partialOverrides);
    PutPods(f, r.undoneWipes);
    PutU32(f, r.undoneCount);
    PutU32(f, r.finalPcmb);
    PutU32(f, r.finalVisi);
    PutU32(f, r.visi);
    PutU32(f, r.pcmb);
    PutU32(f, r.guardianBlocked);
    PutU32(f, r.rules);
    PutPods(f, r.by);
    f.Write(r.eventCounts.data(), sizeof(u32) * r.eventCounts.size());
    PutU32(f, r.refs3d);
    PutU32(f, r.meshesLost);
    PutPods(f, r.events);
    PutU32(f, static_cast<u32>(r.lostFile));
    PutU32(f, r.combinedRefs);
    PutU32(f, r.meshes);
    PutU32(f, static_cast<u32>(r.xcriFile));
    PutU32(f, static_cast<u32>(r.builtBy));
    PutU32(f, static_cast<u32>(r.staleKinds.size()));
    for (const auto& [kind, n] : r.staleKinds) {
        PutU32(f, static_cast<u32>(kind));
        PutU32(f, n);
    }
    PutU32(f, r.staleRefs);
    PutU32(f, r.orphanRefs);
    PutPods(f, r.staleBy);
    PutPods(f, r.staleExamples);
    PutPods(f, r.added);
    PutU32(f, r.addedTotal);
    PutPods(f, r.addedBy);
    if (r.overwrite) f.Write(&*r.overwrite, sizeof(OverwriteInfo));
    PutU32(f, r.eligibleRefs);
    PutPods(f, r.eligibleBy);
}

bool GetReport(InFile& f, CellReport& r) {
    u32 v = 0, bits = 0;
    bool ok = GetU32(f, r.cell) && GetU32(f, v);
    r.cls = static_cast<CellClass>(v);
    ok = ok && GetU32(f, bits);
    r.interior = bits & 1;
    r.hasGrid = bits & 2;
    r.vanillaOrigin = bits & 4;
    r.unguarded = bits & 8;
    r.previsOffByCopy = bits & 16;
    r.unreliable = bits & 32;
    r.previsLost = bits & 64;
    ok = ok && GetU32(f, v);
    r.gridX = static_cast<i32>(v);
    ok = ok && GetU32(f, v);
    r.gridY = static_cast<i32>(v);
    ok = ok && GetU32(f, r.world) && GetStr(f, r.edid) && GetStr(f, r.region) && GetStr(f, r.location);
    ok = ok && GetU32(f, v);
    r.origin = static_cast<u16>(v);
    ok = ok && GetU32(f, v);
    r.winner = static_cast<u16>(v);
    ok = ok && GetVec(f, r.overriddenBy) && GetVec(f, r.partialOverrides) && GetVec(f, r.undoneWipes) && GetU32(f, r.undoneCount);
    ok = ok && GetU32(f, v);
    r.finalPcmb = static_cast<u16>(v);
    ok = ok && GetU32(f, v);
    r.finalVisi = static_cast<u16>(v);
    ok = ok && GetU32(f, v);
    r.visi = static_cast<u16>(v);
    ok = ok && GetU32(f, v);
    r.pcmb = static_cast<u16>(v);
    ok = ok && GetU32(f, r.guardianBlocked) && GetU32(f, v);
    r.rules = static_cast<u8>(v);
    ok = ok && GetVec(f, r.by) && f.Read(r.eventCounts.data(), sizeof(u32) * r.eventCounts.size()) && GetU32(f, r.refs3d) && GetU32(f, r.meshesLost) && GetVec(f, r.events);
    ok = ok && GetU32(f, v);
    r.lostFile = static_cast<i32>(v);
    ok = ok && GetU32(f, r.combinedRefs) && GetU32(f, r.meshes) && GetU32(f, v);
    r.xcriFile = static_cast<i32>(v);
    ok = ok && GetU32(f, v);
    r.builtBy = static_cast<i32>(v);
    u32 kinds = 0;
    ok = ok && GetU32(f, kinds) && kinds <= static_cast<u32>(StaleKind::Count);
    if (!ok) return false;
    r.staleKinds.resize(kinds);
    for (auto& [kind, n] : r.staleKinds) {
        if (!GetU32(f, v) || !GetU32(f, n)) return false;
        kind = static_cast<StaleKind>(v);
    }
    ok = GetU32(f, r.staleRefs) && GetU32(f, r.orphanRefs) && GetVec(f, r.staleBy) && GetVec(f, r.staleExamples) && GetVec(f, r.added) && GetU32(f, r.addedTotal) &&
         GetVec(f, r.addedBy);
    if (!ok) return false;
    if (bits & 128) {
        OverwriteInfo o;
        if (!f.Read(&o, sizeof o)) return false;
        r.overwrite = o;
    }
    return GetU32(f, r.eligibleRefs) && GetVec(f, r.eligibleBy);
}

}  // namespace

bool SaveResult(const fs::path& file, const ScanResult& res, std::string* error) noexcept {
    try {
        AtomicFile f;
        if (!f.Open(file, error)) return false;
        f.Write(kResultMagic, 8);
        PutU32(f, kResultSchema);
        PutStr(f, res.key);
        PutU32(f, static_cast<u32>(res.warnings.size()));
        for (const auto& w : res.warnings) PutStr(f, w);
        PutU32(f, static_cast<u32>(res.plugins.size()));
        for (const auto& p : res.plugins) {
            PutStr(f, p.name);
            PutStr(f, p.lower);
            const std::string path = Utf8(std::wstring_view(p.path));
            PutStr(f, path);
            PutU64(f, p.size);
            PutU64(f, static_cast<u64>(p.mtime));
            PutU32(f, p.sampleCrc);
            PutU32(f, (p.master ? 1u : 0u) | (p.light ? 2u : 0u) | (p.vanilla ? 4u : 0u));
            PutU32(f, p.formVersion);
            f.Write(&p.hedrVersion, 4);
            PutU32(f, p.badRecords);
        }
        f.Write(res.totals.data(), sizeof(u32) * res.totals.size());
        PutU64(f, res.refs3d);
        PutU32(f, res.badRecords);
        PutU32(f, static_cast<u32>(res.cells.size()));
        for (const CellReport& r : res.cells) PutReport(f, r);
        return f.Commit(error);
    } catch (const std::exception& e) {
        if (error) *error = e.what();
    } catch (...) {
        if (error) *error = "unknown error";
    }
    return false;
}

bool LoadResult(const fs::path& file, const std::string& key, ScanResult& res, std::string* why) noexcept {
    const auto fail = [&](const char* reason) {
        if (why) *why = reason;
        return false;
    };
    try {
        InFile f;
        if (!f.Open(file)) return fail("no result file");
        char magic[8] = {};
        u32 schema = 0, n = 0;
        if (!f.Read(magic, 8) || std::memcmp(magic, kResultMagic, 8) != 0) return fail("not a result file");
        if (!GetU32(f, schema) || schema != kResultSchema) return fail("older schema");
        ScanResult out;
        if (!GetStr(f, out.key) || out.key != key) return fail("another load order");
        if (!GetU32(f, n) || n > 1000000 || n > f.Left() / 4) return fail("damaged");  // a warning is at least its length field
        out.warnings.resize(n);
        for (auto& w : out.warnings) {
            if (!GetStr(f, w)) return fail("damaged");
        }
        if (!GetU32(f, n) || n > 65535) return fail("damaged");
        out.plugins.resize(n);
        for (auto& p : out.plugins) {
            std::string path;
            u32 bits = 0;
            u64 mtime = 0;
            if (!GetStr(f, p.name) || !GetStr(f, p.lower) || !GetStr(f, path) || !GetU64(f, p.size) || !GetU64(f, mtime) || !GetU32(f, p.sampleCrc) || !GetU32(f, bits) ||
                !GetU32(f, p.formVersion) || !f.Read(&p.hedrVersion, 4) || !GetU32(f, p.badRecords)) {
                return fail("damaged");
            }
            p.path = Wide(path);
            p.mtime = static_cast<std::int64_t>(mtime);
            p.master = bits & 1;
            p.light = bits & 2;
            p.vanilla = bits & 4;
        }
        // A cell report is over 200 bytes in the file: a count the remaining bytes cannot hold sizes nothing.
        if (!f.Read(out.totals.data(), sizeof(u32) * out.totals.size()) || !GetU64(f, out.refs3d) || !GetU32(f, out.badRecords) || !GetU32(f, n) || n > 10000000 || n > f.Left() / 64) return fail("damaged");
        out.cells.resize(n);
        for (auto& r : out.cells) {
            if (!GetReport(f, r)) return fail("damaged");
        }
        if (!f.CheckEnd()) return fail("CRC mismatch");
        res = std::move(out);
        return true;
    } catch (const std::exception&) {
        return fail("out of memory or read error");
    } catch (...) {
        return fail("unknown error");
    }
}

}  // namespace fobj::scan
