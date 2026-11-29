// Faster Objects FO4: the pipeline's cache on disk.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "pipeline/BakeCache.h"

#include "Ba2.h"
#include "Json.h"
#include "core/Cache.h"
#include "core/Hash.h"
#include "core/Paths.h"
#include "inject/NifCheck.h"

#include <Windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <system_error>

namespace fobj::pipeline {
namespace fs = std::filesystem;
using bake::Json;
using bake::JsonQuote;

namespace {

constexpr std::uint32_t kSessionMagic = 0x1AF5FCFF;
// 2: tomes after the rows; 3: the asset stamp and the deferred count after `complete`; 4: `servable` after them, and each row's
// addedFrom (a settlement row's first key of its own) after previsIdsMatch; 5: each ref's material swap after its key, and its flags
// byte with swapKnown (4) and own3dInGame (8); 6: the row's previsIdsMatch byte carries needsOwnTome (2); 7: each tome's members
// (cell, plugin) after its cells; 8: each row's place after addedFrom (gridKnown byte, worldspace id, grid x, y).
constexpr std::uint32_t kSessionSchema = 8;
constexpr std::uint32_t kEntrySchema = 1;

std::int64_t FileSeconds(const fs::path& p) noexcept {
    std::error_code e;
    const auto t = fs::last_write_time(p, e);
    if (e) return 0;
    const auto sys = std::chrono::clock_cast<std::chrono::system_clock>(t);
    return std::chrono::duration_cast<std::chrono::seconds>(sys.time_since_epoch()).count();
}

// A file's size, or nothing.
std::optional<std::uint64_t> SizeOf(const fs::path& p) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &info)) return std::nullopt;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return std::nullopt;
    return (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
}

class Writer {
public:
    void U32(std::uint32_t v) { Bytes(&v, 4); }
    void U16(std::uint16_t v) { Bytes(&v, 2); }
    void U8(std::uint8_t v) { Bytes(&v, 1); }
    void U64(std::uint64_t v) { Bytes(&v, 8); }
    void I64(std::int64_t v) { Bytes(&v, 8); }
    void F32(float v) { Bytes(&v, 4); }
    void Text(std::string_view s) {
        U32(static_cast<std::uint32_t>(s.size()));
        Bytes(s.data(), s.size());
    }
    void Bytes(const void* p, std::size_t n) { out_.append(static_cast<const char*>(p), n); }
    std::string& Out() noexcept { return out_; }

private:
    std::string out_;
};

class Reader {
public:
    explicit Reader(std::string_view b) : b_(b) {}
    bool Failed() const noexcept { return failed_; }
    std::uint32_t U32() { return Pod<std::uint32_t>(); }
    std::uint16_t U16() { return Pod<std::uint16_t>(); }
    std::uint8_t U8() { return Pod<std::uint8_t>(); }
    std::uint64_t U64() { return Pod<std::uint64_t>(); }
    std::int64_t I64() { return Pod<std::int64_t>(); }
    float F32() { return Pod<float>(); }
    std::string Text() {
        const auto n = U32();
        if (failed_ || b_.size() - p_ < n) {
            failed_ = true;
            return {};
        }
        std::string s(b_.substr(p_, n));
        p_ += n;
        return s;
    }
    // A count from the file: never trusted further than the bytes that are left.
    std::size_t Count(std::size_t rowBytes) {
        const auto n = U32();
        if (failed_ || n > (b_.size() - p_) / rowBytes) {
            failed_ = true;
            return 0;
        }
        return n;
    }

private:
    template <class T>
    T Pod() {
        T v{};
        if (failed_ || b_.size() - p_ < sizeof(T)) {
            failed_ = true;
            return v;
        }
        std::memcpy(&v, b_.data() + p_, sizeof(T));
        p_ += sizeof(T);
        return v;
    }
    std::string_view b_;
    std::size_t p_{0};
    bool failed_{false};
};

void PutStamps(Writer& w, const std::vector<FileStamp>& rows) {
    w.U32(static_cast<std::uint32_t>(rows.size()));
    for (const auto& s : rows) {
        w.Text(s.path);
        w.U64(s.size);
        w.I64(s.mtime);
    }
}
std::vector<FileStamp> GetStamps(Reader& r) {
    std::vector<FileStamp> rows(r.Count(4 + 16));
    for (auto& s : rows) {
        s.path = r.Text();
        s.size = r.U64();
        s.mtime = r.I64();
    }
    return rows;
}

bool HasEntryMarker(const fs::path& folder) noexcept {
    return SizeOf(folder / Wide(kEntryMarker)).has_value();
}

std::uint64_t FolderBytes(const fs::path& folder) noexcept {
    std::uint64_t total = 0;
    std::error_code e;
    for (fs::recursive_directory_iterator it(folder, e), end; !e && it != end; it.increment(e)) {
        std::error_code e2;
        if (it->is_regular_file(e2)) total += it->file_size(e2);
    }
    return total;
}
}  // namespace

fs::path CachePaths::EntryFolder(std::string_view folder) const { return Entries() / Wide(folder); }
fs::path CachePaths::TomeFolder(std::string_view folder) const { return Tomes() / Wide(folder); }
fs::path CachePaths::IndexFile(std::string_view planKey) const { return Index() / Wide(std::format("{}.json", planKey)); }
fs::path CachePaths::SessionFile(std::string_view sessionKey) const { return Sessions() / Wide(std::format("{}.bin", sessionKey)); }

std::uint32_t Entry::Unscaled() const noexcept {
    std::uint32_t n = 0;
    for (const auto& s : scaled)
        if (!s.hit) ++n;
    return n;
}

std::string EntryToJson(const Entry& e) {
    std::string out = std::format("{{\"format\":\"fobj-pipeline-entry\",\"version\":{},\"plan\":\"{}\",\"folder\":{},\"refused\":{},\n\"files\":[", kEntrySchema, e.planKey,
                                  JsonQuote(e.folder), JsonQuote(e.refused));
    bool first = true;
    for (const auto& f : e.files) {
        out += std::format("{}{{\"disk\":{},\"key\":{},\"physics\":{},\"size\":{},\"crc\":\"{:08X}\"}}", first ? "\n" : ",\n", JsonQuote(f.disk), f.keyIndex, f.physics, f.size, f.crc);
        first = false;
    }
    out += "],\n\"sources\":[";
    first = true;
    for (const auto& s : e.sources) {
        out += std::format("{}{{\"path\":{},\"origin\":{},\"loose\":{},\"size\":{},\"mtime\":{},\"crc\":\"{:08X}\"}}", first ? "\n" : ",\n", JsonQuote(s.path), JsonQuote(s.origin), s.loose,
                           s.size, s.mtime, s.crc);
        first = false;
    }
    out += "],\n\"scaled\":[";
    first = true;
    for (const auto& s : e.scaled) {
        out += std::format("{}{{\"key\":{},\"hit\":{},\"size\":{}}}", first ? "\n" : ",\n", JsonQuote(s.key), s.hit, s.size);
        first = false;
    }
    out += "]}\n";
    return out;
}

bool EntryFromJson(std::string_view text, Entry& out, std::string* why) noexcept {
    try {
        const auto doc = Json::Parse(text);
        if (doc.StringOr("format", "") != "fobj-pipeline-entry" || static_cast<std::uint32_t>(doc.NumberOr("version", 0)) != kEntrySchema) {
            if (why) *why = "another entry format";
            return false;
        }
        Entry e;
        e.planKey = doc.At("plan").AsString();
        e.folder = doc.At("folder").AsString();
        e.refused = doc.At("refused").AsString();
        for (const auto& row : doc.At("files").AsArray()) {
            EntryFile f;
            f.disk = row.At("disk").AsString();
            f.keyIndex = static_cast<std::uint32_t>(row.At("key").AsNumber());
            f.physics = row.At("physics").AsBool();
            f.size = static_cast<std::uint64_t>(row.At("size").AsNumber());
            f.crc = bake::ParseHex32(row.At("crc").AsString());
            e.files.push_back(std::move(f));
        }
        for (const auto& row : doc.At("sources").AsArray()) {
            EntrySource s;
            s.path = row.At("path").AsString();
            s.origin = row.At("origin").AsString();
            s.loose = row.At("loose").AsBool();
            s.size = static_cast<std::uint64_t>(row.At("size").AsNumber());
            s.mtime = static_cast<std::int64_t>(row.At("mtime").AsNumber());
            s.crc = bake::ParseHex32(row.At("crc").AsString());
            e.sources.push_back(std::move(s));
        }
        for (const auto& row : doc.At("scaled").AsArray()) {
            EntryScaled s;
            s.key = row.At("key").AsString();
            s.hit = row.At("hit").AsBool();
            s.size = static_cast<std::uint64_t>(row.At("size").AsNumber());
            e.scaled.push_back(std::move(s));
        }
        out = std::move(e);
        return true;
    } catch (const std::exception& error) {
        if (why) *why = error.what();
    } catch (...) {
        if (why) *why = "unknown error";
    }
    return false;
}

bool ReadEntryFor(const CachePaths& paths, std::string_view planKey, Entry& out, std::string* why) noexcept {
    try {
        const auto indexText = ReadWholeFile(paths.IndexFile(planKey), 64u << 20);
        if (!indexText) {
            if (why) *why = "no index row";
            return false;
        }
        const auto index = Json::Parse(*indexText);
        if (const auto* refused = index.Get("refused"); refused && !refused->AsString().empty()) {
            if (!EntryFromJson(*indexText, out, why)) return false;
        } else {
            const auto folder = index.At("folder").AsString();
            const auto entryText = ReadWholeFile(paths.EntryFolder(folder) / Wide(kEntryMarker), 64u << 20);
            if (!entryText) {
                if (why) *why = std::format("folder {} has no marker", folder);
                return false;
            }
            if (!EntryFromJson(*entryText, out, why)) return false;
            if (out.folder != folder) {
                if (why) *why = std::format("folder {} holds the marker of {}", folder, out.folder);
                return false;
            }
        }
        if (out.planKey != planKey) {
            if (why) *why = "the row belongs to another plan key";
            return false;
        }
        return true;
    } catch (const std::exception& error) {
        if (why) *why = error.what();
    } catch (...) {
        if (why) *why = "unknown error";
    }
    return false;
}

std::error_code WriteIndexRow(const CachePaths& paths, const Entry& entry) noexcept {
    try {
        std::error_code e;
        fs::create_directories(paths.Index(), e);
        const std::string text = entry.refused.empty() ? std::format("{{\"folder\":{}}}\n", JsonQuote(entry.folder)) : EntryToJson(entry);
        return AtomicWriteFile(paths.IndexFile(entry.planKey), std::string_view(text));
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

bool VerifyEntryFiles(const CachePaths& paths, const Entry& entry, bool full, std::string* why) noexcept {
    try {
        const auto folder = paths.EntryFolder(entry.folder);
        for (const auto& f : entry.files) {
            const auto path = folder / Wide(f.disk);
            const auto size = SizeOf(path);
            if (!size) {
                if (why) *why = std::format("{} is gone", f.disk);
                return false;
            }
            if (*size != f.size) {
                if (why) *why = std::format("{} is {} bytes instead of {}", f.disk, *size, f.size);
                return false;
            }
            if (!full) continue;
            const auto bytes = ReadWholeFile(path, 512u << 20);
            if (!bytes) {
                if (why) *why = std::format("{} cannot be read", f.disk);
                return false;
            }
            const auto span = std::as_bytes(std::span(bytes->data(), bytes->size()));
            if (Crc32(span) != f.crc) {
                if (why) *why = std::format("{} has another CRC", f.disk);
                return false;
            }
            const auto check = inject::CheckOcNif(span);
            if (!check.ok) {
                if (why) *why = std::format("{}: {}", f.disk, check.detail);
                return false;
            }
        }
        return true;
    } catch (const std::exception& error) {
        if (why) *why = error.what();
    } catch (...) {
        if (why) *why = "unknown error";
    }
    return false;
}

namespace {
bool ScaledUnchanged(const CachePaths& paths, const Entry& entry, std::string* why) {
    const auto folder = paths.Scaled();
    for (const auto& s : entry.scaled) {
        const auto size = SizeOf(folder / Wide(s.key + ".bin"));
        if (s.hit ? (!size || *size != s.size) : size.has_value()) {
            if (why) *why = std::format("scaled collision {} {}", s.key, size ? "appeared or changed" : "is gone");
            return false;
        }
    }
    return true;
}
}  // namespace

bool SourcesUnchangedQuick(const CachePaths& paths, const Entry& entry, const fs::path& dataRoot, std::string* why) noexcept {
    try {
        for (const auto& s : entry.sources) {
            const auto path = dataRoot.empty() ? fs::path{} : dataRoot / bake::PathFromUtf8(s.path);
            const auto size = path.empty() ? std::optional<std::uint64_t>{} : SizeOf(path);
            if (s.loose) {
                if (!size || *size != s.size || FileSeconds(path) != s.mtime) {
                    if (why) *why = std::format("loose source {} changed", s.path);
                    return false;
                }
            } else if (size) {
                if (why) *why = std::format("{} now has a loose file", s.path);
                return false;
            }
        }
        return ScaledUnchanged(paths, entry, why);
    } catch (const std::exception& error) {
        if (why) *why = error.what();
    } catch (...) {
        if (why) *why = "unknown error";
    }
    return false;
}

bool SourcesUnchangedQuick(const CachePaths& paths, const Entry& entry, const LooseLookup& loose, std::string* why) noexcept {
    try {
        for (const auto& s : entry.sources) {
            const auto now = loose(s.path);
            if (s.loose) {
                if (!now || now->size != s.size || now->mtime != s.mtime) {
                    if (why) *why = std::format("loose source {} changed", s.path);
                    return false;
                }
            } else if (now) {
                if (why) *why = std::format("{} now has a loose file", s.path);
                return false;
            }
        }
        return ScaledUnchanged(paths, entry, why);
    } catch (const std::exception& error) {
        if (why) *why = error.what();
    } catch (...) {
        if (why) *why = "unknown error";
    }
    return false;
}

bool SourcesUnchanged(const CachePaths& paths, const Entry& entry, bake::ArchiveSet& archives, Entry* updated, std::string* why) {
    if (updated) *updated = entry;
    for (std::size_t i = 0; i < entry.sources.size(); ++i) {
        const auto& s = entry.sources[i];
        bake::SourceIdentity now;
        const bool found = archives.Peek(s.path, now);
        if (s.origin.empty()) {
            if (found) {
                if (why) *why = std::format("{} did not exist and now does", s.path);
                return false;
            }
            continue;
        }
        if (!found) {
            if (why) *why = std::format("{} is gone", s.path);
            return false;
        }
        if (now.origin == s.origin && now.mtime == s.mtime && now.size == s.size) continue;
        // It moved (another archive, a loose copy): only a change when the bytes differ.
        std::vector<std::uint8_t> bytes;
        std::string readWhy;
        if (now.size != s.size || !archives.Read(s.path, bytes, &readWhy, &now) || now.crc32 != s.crc) {
            if (why) *why = std::format("{} changed", s.path);
            return false;
        }
        if (updated) {
            auto& row = updated->sources[i];
            row.origin = now.origin;
            row.loose = now.loose;
            row.mtime = now.mtime;
        }
    }
    return ScaledUnchanged(paths, entry, why);
}

std::vector<FileStamp> StampFiles(const std::vector<std::string>& utf8Paths) noexcept {
    std::vector<FileStamp> out;
    try {
        out.reserve(utf8Paths.size());
        for (const auto& text : utf8Paths) {
            const auto path = bake::PathFromUtf8(text);
            FileStamp s;
            s.path = text;
            s.size = SizeOf(path).value_or(0);
            s.mtime = FileSeconds(path);
            out.push_back(std::move(s));
        }
    } catch (...) {
    }
    return out;
}

bool VerifyTome(const CachePaths& paths, const inject::VisPlan& tome, bool full, std::string* why) noexcept {
    try {
        const auto folder = paths.TomeFolder(tome.folder);
        const auto marker = ReadWholeFile(folder / Wide(kTomeMarker), 1u << 20);
        if (!marker) {
            if (why) *why = "no tome marker";
            return false;
        }
        const auto doc = Json::Parse(*marker);
        if (doc.At("disk").AsString() != tome.disk || static_cast<std::uint64_t>(doc.At("size").AsNumber()) != tome.size ||
            doc.At("crc").AsString() != std::format("{:08X}", tome.crc)) {
            if (why) *why = "the tome marker names another file";
            return false;
        }
        const auto size = SizeOf(folder / Wide(tome.disk));
        if (!size || *size != tome.size) {
            if (why) *why = "the tome file is missing or has another size";
            return false;
        }
        if (full) {
            const auto bytes = ReadWholeFile(folder / Wide(tome.disk), 256u << 20);
            if (!bytes || Crc32(std::as_bytes(std::span(bytes->data(), bytes->size()))) != tome.crc) {
                if (why) *why = "the tome file's CRC differs";
                return false;
            }
        }
        return true;
    } catch (const std::exception& error) {
        if (why) *why = std::format("the tome marker cannot be read: {}", error.what());
    } catch (...) {
        if (why) *why = "the tome marker cannot be read";
    }
    return false;
}

bool LoadTome(const CachePaths& paths, inject::VisPlan& tome, bool full, std::string* why) noexcept {
    try {
        const auto marker = ReadWholeFile(paths.TomeFolder(tome.folder) / Wide(kTomeMarker), 1u << 20);
        if (!marker) {
            if (why) *why = "no tome marker";
            return false;
        }
        const auto doc = Json::Parse(*marker);
        tome.size = static_cast<std::uint64_t>(doc.At("size").AsNumber());
        tome.crc = bake::ParseHex32(doc.At("crc").AsString());
    } catch (const std::exception& error) {
        if (why) *why = std::format("the tome marker cannot be read: {}", error.what());
        return false;
    } catch (...) {
        if (why) *why = "the tome marker cannot be read";
        return false;
    }
    return VerifyTome(paths, tome, full, why);
}

std::error_code WriteTome(const CachePaths& paths, const inject::VisPlan& tome, std::span<const std::uint8_t> bytes) noexcept {
    try {
        const auto folder = paths.TomeFolder(tome.folder);
        std::error_code e;
        fs::create_directories(folder, e);
        if (e) return e;
        if (const auto error = AtomicWriteFile(folder / Wide(tome.disk), std::as_bytes(bytes))) return error;
        const auto marker = std::format("{{\"root\":\"{:08X}\",\"plugin\":{},\"disk\":{},\"size\":{},\"crc\":\"{:08X}\"}}\n", tome.root, JsonQuote(tome.plugin),
                                        JsonQuote(tome.disk), tome.size, tome.crc);
        return AtomicWriteFile(folder / Wide(kTomeMarker), std::string_view(marker));
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

std::error_code SaveSession(const CachePaths& paths, const Session& session) noexcept {
    try {
        std::error_code e;
        fs::create_directories(paths.Sessions(), e);
        Writer w;
        w.U32(kSessionMagic);
        w.U32(kSessionSchema);
        w.Text(session.key);
        w.Text(session.scanKey);
        w.Text(session.loadOrderStamp);
        w.U8(session.complete ? 1 : 0);
        w.Text(session.assetStamp);
        w.U32(session.deferred);
        w.U8(session.servable ? 1 : 0);
        PutStamps(w, session.archives);
        PutStamps(w, session.plugins);
        w.U32(static_cast<std::uint32_t>(session.rows.size()));
        for (const auto& row : session.rows) {
            const auto& p = row.plan;
            w.U32(p.cell);
            w.U8(static_cast<std::uint8_t>(p.cls));
            w.U8(static_cast<std::uint8_t>(row.repair));
            w.U8(static_cast<std::uint8_t>(row.recipe));
            w.U8(row.refused ? 1 : 0);
            w.Text(row.reason);
            w.Text(row.planKey);
            w.Text(p.plugin);
            w.Text(p.folder);
            w.U16(p.precombineDate);
            w.U16(p.visCalcDate);
            w.U8(static_cast<std::uint8_t>((p.previsIdsMatch ? 1 : 0) | (p.needsOwnTome ? 2 : 0)));
            w.U32(p.addedFrom);
            w.U8(p.gridKnown ? 1 : 0);
            w.U32(p.worldId);
            w.U32(static_cast<std::uint32_t>(p.gridX));
            w.U32(static_cast<std::uint32_t>(p.gridY));
            w.U32(static_cast<std::uint32_t>(p.keys.size()));
            for (const auto key : p.keys) w.U32(key);
            w.U32(static_cast<std::uint32_t>(p.refs.size()));
            for (const auto& ref : p.refs) {
                w.U32(ref.form);
                w.U32(ref.key);
                w.U32(ref.materialSwap);
                w.U8(static_cast<std::uint8_t>((ref.keep3d ? 1 : 0) | (ref.hasPlacement ? 2 : 0) | (ref.swapKnown ? 4 : 0) | (ref.own3dInGame ? 8 : 0)));
                for (const float v : ref.position) w.F32(v);
                for (const float v : ref.rotation) w.F32(v);
            }
            w.U32(static_cast<std::uint32_t>(p.files.size()));
            for (const auto& file : p.files) {
                w.Text(file.name);
                w.Text(file.disk);
                w.U32(file.key);
                w.U8(file.physics ? 1 : 0);
                w.U64(file.size);
            }
        }
        w.U32(static_cast<std::uint32_t>(session.tomes.size()));
        for (const auto& t : session.tomes) {
            w.U32(t.root);
            w.Text(t.plugin);
            w.Text(t.folder);
            w.Text(t.disk);
            w.U64(t.size);
            w.U32(t.crc);
            w.U32(static_cast<std::uint32_t>(t.cells.size()));
            for (const auto cell : t.cells) w.U32(cell);
            w.U32(static_cast<std::uint32_t>(t.members.size()));
            for (const auto& m : t.members) {
                w.U32(m.cell);
                w.Text(m.plugin);
            }
        }
        const auto crc = Crc32(std::as_bytes(std::span(w.Out().data(), w.Out().size())));
        w.U32(crc);
        return AtomicWriteFile(paths.SessionFile(session.key), std::string_view(w.Out()));
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

bool LoadSession(const fs::path& file, Session& out, std::string* why) noexcept {
    try {
        const auto text = ReadWholeFile(file, 1024u << 20);
        if (!text) {
            if (why) *why = "no session file";
            return false;
        }
        if (text->size() < 12) {
            if (why) *why = "truncated session file";
            return false;
        }
        std::uint32_t stored = 0;
        std::memcpy(&stored, text->data() + text->size() - 4, 4);
        if (Crc32(std::as_bytes(std::span(text->data(), text->size() - 4))) != stored) {
            if (why) *why = "session file CRC differs";
            return false;
        }
        Reader r(std::string_view(*text).substr(0, text->size() - 4));
        if (r.U32() != kSessionMagic || r.U32() != kSessionSchema) {
            if (why) *why = "another session format";
            return false;
        }
        Session s;
        s.key = r.Text();
        s.scanKey = r.Text();
        s.loadOrderStamp = r.Text();
        s.complete = r.U8() != 0;
        s.assetStamp = r.Text();
        s.deferred = r.U32();
        s.servable = r.U8() != 0;
        s.archives = GetStamps(r);
        s.plugins = GetStamps(r);
        s.rows.resize(r.Count(40));
        for (auto& row : s.rows) {
            auto& p = row.plan;
            p.cell = r.U32();
            p.cls = static_cast<inject::CellClass>(r.U8());
            row.repair = static_cast<RepairClass>(r.U8());
            row.recipe = static_cast<Recipe>(r.U8());
            row.refused = r.U8() != 0;
            row.reason = r.Text();
            row.planKey = r.Text();
            p.plugin = r.Text();
            p.folder = r.Text();
            p.precombineDate = r.U16();
            p.visCalcDate = r.U16();
            const auto previs = r.U8();
            p.previsIdsMatch = (previs & 1) != 0;
            p.needsOwnTome = (previs & 2) != 0;
            p.addedFrom = r.U32();
            p.gridKnown = r.U8() != 0;
            p.worldId = r.U32();
            p.gridX = static_cast<std::int32_t>(r.U32());
            p.gridY = static_cast<std::int32_t>(r.U32());
            p.keys.resize(r.Count(4));
            for (auto& key : p.keys) key = r.U32();
            p.refs.resize(r.Count(37));
            for (auto& ref : p.refs) {
                ref.form = r.U32();
                ref.key = r.U32();
                ref.materialSwap = r.U32();
                const auto flags = r.U8();
                ref.keep3d = (flags & 1) != 0;
                ref.hasPlacement = (flags & 2) != 0;
                ref.swapKnown = (flags & 4) != 0;
                ref.own3dInGame = (flags & 8) != 0;
                for (float& v : ref.position) v = r.F32();
                for (float& v : ref.rotation) v = r.F32();
            }
            p.files.resize(r.Count(21));
            for (auto& f : p.files) {
                f.name = r.Text();
                f.disk = r.Text();
                f.key = r.U32();
                f.physics = r.U8() != 0;
                f.size = r.U64();
            }
            if (r.Failed()) break;
        }
        if (!r.Failed()) {
            s.tomes.resize(r.Count(36));
            for (auto& t : s.tomes) {
                t.root = r.U32();
                t.plugin = r.Text();
                t.folder = r.Text();
                t.disk = r.Text();
                t.size = r.U64();
                t.crc = r.U32();
                t.cells.resize(r.Count(4));
                for (auto& cell : t.cells) cell = r.U32();
                t.members.resize(r.Count(8));
                for (auto& m : t.members) {
                    m.cell = r.U32();
                    m.plugin = r.Text();
                }
                if (r.Failed()) break;
            }
        }
        if (r.Failed()) {
            if (why) *why = "the session file ends early";
            return false;
        }
        out = std::move(s);
        return true;
    } catch (const std::exception& error) {
        if (why) *why = error.what();
    } catch (...) {
        if (why) *why = "unknown error";
    }
    return false;
}

std::string LoadOrderStamp(const fs::path& pluginsTxt, const fs::path& cccFile) noexcept {
    try {
        std::string all = ReadWholeFile(pluginsTxt, 16u << 20).value_or(std::string{});
        all += '\n';
        if (!cccFile.empty()) all += ReadWholeFile(cccFile, 1u << 20).value_or(std::string{});
        const auto digest = HashSha256(std::string_view(all));
        return Hex(digest);
    } catch (...) {
        return {};
    }
}

EntrySweep SweepEntries(const CachePaths& paths, std::size_t keepSessions, const std::unordered_set<std::string>& extraKeep) noexcept {
    EntrySweep out;
    try {
        std::error_code e;
        // The newest sessions decide what stays; the rest of the sessions go first.
        std::vector<std::pair<fs::file_time_type, fs::path>> sessions;
        for (fs::directory_iterator it(paths.Sessions(), e), end; !e && it != end; it.increment(e)) {
            std::error_code e2;
            if (it->is_regular_file(e2) && it->path().extension() == L".bin") sessions.emplace_back(it->last_write_time(e2), it->path());
        }
        std::sort(sessions.begin(), sessions.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::unordered_set<std::string> keep = extraKeep;
        std::unordered_set<std::string> keepTomes;
        for (std::size_t i = 0; i < sessions.size(); ++i) {
            if (i >= keepSessions) {
                if (DeleteFileW(sessions[i].second.c_str())) ++out.sessionsRemoved;
                continue;
            }
            Session s;
            std::string why;
            if (!LoadSession(sessions[i].second, s, &why)) {
                if (DeleteFileW(sessions[i].second.c_str())) ++out.sessionsRemoved;
                continue;
            }
            for (const auto& row : s.rows)
                if (!row.plan.folder.empty()) keep.insert(Lower(row.plan.folder));
            for (const auto& tome : s.tomes) keepTomes.insert(Lower(tome.folder));
        }
        // Tome folders: only ours (the marker); a folder without one is a write that never finished.
        {
            std::error_code et;
            std::vector<fs::path> staleTomes;
            for (fs::directory_iterator it(paths.Tomes(), et), end; !et && it != end; it.increment(et)) {
                std::error_code e2;
                if (!it->is_directory(e2)) continue;
                const bool marked = SizeOf(it->path() / Wide(kTomeMarker)).has_value();
                const auto name = Lower(Utf8(it->path().filename()));
                if (marked) ++out.tomesBefore;
                if (marked && keepTomes.contains(name)) ++out.tomesKept;
                else if (marked || name.find(std::format("-{}-", GetCurrentProcessId())) == std::string::npos) staleTomes.push_back(it->path());
            }
            for (const auto& folder : staleTomes) {
                const bool marked = SizeOf(folder / Wide(kTomeMarker)).has_value();
                const auto bytes = FolderBytes(folder);
                std::error_code e2;
                fs::remove_all(folder, e2);
                if (e2) continue;
                if (marked) ++out.tomesRemoved;
                else ++out.tempRemoved;
                out.bytesRemoved += bytes;
            }
            et.clear();
            for (fs::directory_iterator it(paths.Tomes(), et), end; !et && it != end; it.increment(et)) {
                std::error_code e2;
                if (it->is_directory(e2) && SizeOf(it->path() / Wide(kTomeMarker)).has_value()) ++out.tomesAfter;
            }
        }
        // Entry folders: only ours (the marker), never a folder someone staged by hand for a lab.
        e.clear();
        std::vector<fs::path> stale;
        for (fs::directory_iterator it(paths.Entries(), e), end; !e && it != end; it.increment(e)) {
            std::error_code e2;
            if (!it->is_directory(e2) || !HasEntryMarker(it->path())) continue;
            ++out.before;
            if (keep.contains(Lower(Utf8(it->path().filename())))) ++out.kept;
            else stale.push_back(it->path());
        }
        for (const auto& folder : stale) {
            const auto bytes = FolderBytes(folder);
            std::error_code e2;
            fs::remove_all(folder, e2);
            if (!e2) {
                ++out.removed;
                out.bytesRemoved += bytes;
            } else {
                out.error = std::format("cannot remove {}: {}", Utf8(folder.filename()), e2.message());
            }
        }
        // Index rows that point at nothing. Refusal rows stay: they are what stops a retry.
        e.clear();
        std::vector<fs::path> rows;
        for (fs::directory_iterator it(paths.Index(), e), end; !e && it != end; it.increment(e)) rows.push_back(it->path());
        for (const auto& row : rows) {
            const auto text = ReadWholeFile(row, 64u << 20);
            if (!text) continue;
            bool drop = false;
            try {
                const auto doc = Json::Parse(*text);
                if (const auto* refused = doc.Get("refused"); !refused || refused->AsString().empty()) {
                    drop = !HasEntryMarker(paths.EntryFolder(doc.At("folder").AsString()));
                }
            } catch (...) {
                drop = true;
            }
            if (drop && DeleteFileW(row.c_str())) ++out.indexRemoved;
        }
        // Leftovers of crashed processes: their bake folders and plan spills. Our own process's are in use.
        const auto own = std::format(L"-{}-", GetCurrentProcessId());
        e.clear();
        std::vector<fs::path> temps;
        for (fs::directory_iterator it(paths.Work(), e), end; !e && it != end; it.increment(e)) {
            const auto name = it->path().filename().native();
            if ((name.starts_with(L"baking-") || name.starts_with(L"spill-")) && name.find(own) == std::wstring::npos) temps.push_back(it->path());
        }
        for (const auto& temp : temps) {
            std::error_code e2;
            fs::remove_all(temp, e2);
            if (!e2) ++out.tempRemoved;
        }
        // The file-count check.
        e.clear();
        std::uint64_t after = 0;
        for (fs::directory_iterator it(paths.Entries(), e), end; !e && it != end; it.increment(e)) {
            std::error_code e2;
            if (it->is_directory(e2) && HasEntryMarker(it->path())) ++after;
        }
        out.after = after;
        out.countOk = out.after == out.kept && out.tomesAfter == out.tomesKept && out.error.empty();
    } catch (const std::exception& error) {
        out.error = error.what();
    } catch (...) {
        out.error = "unknown error";
    }
    return out;
}

// ---- scaled collision requests ------------------------------------------------------------------------------------------------
namespace {
constexpr std::uint32_t kScaledWantMagic = 0xE3839EA9;
constexpr std::uint32_t kScaledWantSchema = 1;
fs::path ScaledBin(const CachePaths& paths, std::string_view key) { return paths.Scaled() / Wide(std::format("{}.bin", key)); }
fs::path ScaledReq(const CachePaths& paths, std::string_view key) { return paths.ScaledWanted() / Wide(std::format("{}.req", key)); }
fs::path ScaledRefusal(const CachePaths& paths, std::string_view key) { return paths.ScaledWanted() / Wide(std::format("{}.refused", key)); }
// A key names a file: the census format (hex, digits, '_') and nothing that leaves the folder.
bool SafeScaledKey(std::string_view key) noexcept {
    if (key.empty() || key.size() > 120) return false;
    return std::all_of(key.begin(), key.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-'; });
}
}  // namespace

std::vector<std::uint8_t> ScaledWantBytes(const ScaledWant& want) {
    // magic, schema, scale, then-scale, key length, key, source size, source, CRC of everything before it
    std::vector<std::uint8_t> out;
    const auto put = [&](const void* p, std::size_t n) { out.insert(out.end(), static_cast<const std::uint8_t*>(p), static_cast<const std::uint8_t*>(p) + n); };
    const auto keyLength = static_cast<std::uint32_t>(want.key.size()), size = static_cast<std::uint32_t>(want.source.size());
    put(&kScaledWantMagic, 4);
    put(&kScaledWantSchema, 4);
    put(&want.scale, 4);
    put(&want.thenScale, 4);
    put(&keyLength, 4);
    put(want.key.data(), want.key.size());
    put(&size, 4);
    put(want.source.data(), want.source.size());
    const auto crc = Crc32(std::as_bytes(std::span(out.data(), out.size())));
    put(&crc, 4);
    return out;
}

bool ParseScaledWant(std::span<const std::uint8_t> bytes, ScaledWant& out, std::string* why) noexcept {
    try {
        std::size_t at = 0;
        const auto take = [&](void* p, std::size_t n) {
            if (at + n > bytes.size()) return false;
            std::memcpy(p, bytes.data() + at, n);
            at += n;
            return true;
        };
        std::uint32_t magic = 0, schema = 0, keyLength = 0, size = 0, crc = 0;
        ScaledWant w;
        if (!take(&magic, 4) || !take(&schema, 4) || magic != kScaledWantMagic || schema != kScaledWantSchema) {
            if (why) *why = "not a scaled collision request of this version";
            return false;
        }
        if (!take(&w.scale, 4) || !take(&w.thenScale, 4) || !take(&keyLength, 4) || keyLength > 120 || at + keyLength > bytes.size()) {
            if (why) *why = "the request is cut short";
            return false;
        }
        w.key.assign(reinterpret_cast<const char*>(bytes.data() + at), keyLength);
        at += keyLength;
        if (!take(&size, 4) || at + size + 4 != bytes.size()) {
            if (why) *why = "the request's size does not match";
            return false;
        }
        w.source.assign(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += size;
        std::memcpy(&crc, bytes.data() + at, 4);
        if (Crc32(std::as_bytes(bytes.first(at))) != crc) {
            if (why) *why = "the request's CRC does not match";
            return false;
        }
        if (!std::isfinite(w.scale) || !std::isfinite(w.thenScale) || w.scale <= 0.0f || w.thenScale <= 0.0f || w.source.size() < 16) {
            if (why) *why = "the request's values are implausible";
            return false;
        }
        out = std::move(w);
        return true;
    } catch (...) {
        if (why) *why = "the request could not be read";
    }
    return false;
}

ScaledState ScaledStateOf(const CachePaths& paths, std::string_view key) noexcept {
    try {
        if (!SafeScaledKey(key)) return ScaledState::Unknown;
        if (SizeOf(ScaledBin(paths, key))) return ScaledState::Have;
        if (SizeOf(ScaledRefusal(paths, key))) return ScaledState::Refused;
        if (SizeOf(ScaledReq(paths, key))) return ScaledState::Wanted;
    } catch (...) {
    }
    return ScaledState::Unknown;
}

std::error_code WriteScaledWant(const CachePaths& paths, const ScaledWant& want) noexcept {
    try {
        if (!SafeScaledKey(want.key)) return std::make_error_code(std::errc::invalid_argument);
        if (ScaledStateOf(paths, want.key) != ScaledState::Unknown) return {};
        std::error_code e;
        fs::create_directories(paths.ScaledWanted(), e);
        if (e) return e;
        const auto bytes = ScaledWantBytes(want);
        return AtomicWriteFile(ScaledReq(paths, want.key), std::as_bytes(std::span(bytes.data(), bytes.size())));
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

bool ReadScaledWant(const CachePaths& paths, std::string_view key, ScaledWant& out, std::string* why) noexcept {
    try {
        if (!SafeScaledKey(key)) {
            if (why) *why = "not a scaled collision key";
            return false;
        }
        const auto text = ReadWholeFile(ScaledReq(paths, key), 80u << 20);
        if (!text) {
            if (why) *why = "no request on record";
            return false;
        }
        if (!ParseScaledWant(std::span(reinterpret_cast<const std::uint8_t*>(text->data()), text->size()), out, why)) return false;
        if (out.key != key) {
            if (why) *why = "the request names another key";
            return false;
        }
        return true;
    } catch (...) {
        if (why) *why = "the request could not be read";
    }
    return false;
}

std::error_code StoreScaled(const CachePaths& paths, std::string_view key, std::span<const std::uint8_t> bytes) noexcept {
    try {
        if (!SafeScaledKey(key)) return std::make_error_code(std::errc::invalid_argument);
        std::error_code e;
        fs::create_directories(paths.Scaled(), e);
        if (e) return e;
        if (const auto error = AtomicWriteFile(ScaledBin(paths, key), std::as_bytes(bytes))) return error;
        fs::remove(ScaledReq(paths, key), e);
        return {};
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

void DropScaledWant(const CachePaths& paths, std::string_view key) noexcept {
    try {
        if (!SafeScaledKey(key)) return;
        std::error_code e;
        fs::remove(ScaledReq(paths, key), e);
    } catch (...) {
    }
}

std::error_code RefuseScaled(const CachePaths& paths, std::string_view key, std::string_view why) noexcept {
    try {
        if (!SafeScaledKey(key)) return std::make_error_code(std::errc::invalid_argument);
        std::error_code e;
        fs::create_directories(paths.ScaledWanted(), e);
        if (e) return e;
        if (const auto error = AtomicWriteFile(ScaledRefusal(paths, key), std::string_view(std::format("{}\n", why)))) return error;
        fs::remove(ScaledReq(paths, key), e);
        return {};
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

}  // namespace fobj::pipeline
