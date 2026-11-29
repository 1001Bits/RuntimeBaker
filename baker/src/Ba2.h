// Faster Objects baker: read-only Fallout 4 GNRL BA2 archives (zlib entries, or LZ4 frames in archives repacked for Faster File
// Copy) and the game's file priority: loose files
// under the Data root win over archives, archives are searched in load order (a later archive wins).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fobj::bake {

// Archive-style name: lower case, forward slashes, no leading slash.
std::string NormalizeArchivePath(std::string_view path);
// Paths as UTF-8 text in both directions, never through the ANSI code page (path::string() throws outside it).
std::filesystem::path PathFromUtf8(std::string_view utf8);
std::string Utf8FromPath(const std::filesystem::path& path);

// One LZ4 frame into a buffer of exactly the unpacked size. False with a reason on anything out of bounds or a short result. The
// frame's checksums are not verified: what enters a cache key is the CRC of the bytes that come out.
bool DecodeLz4Frame(std::span<const std::uint8_t> in, std::span<std::uint8_t> out, std::string* error);

// Where a source file came from, for cache invalidation: loose file or archive, size, modification time, CRC-32.
struct SourceIdentity {
    std::string path;    // archive-style name, e.g. "meshes/setdressing/x.nif"
    std::string origin;  // absolute loose file path, or the archive path
    bool loose = false;
    std::uint64_t size = 0;   // bytes as read (decompressed)
    std::int64_t mtime = 0;   // loose file or archive last write time, seconds since 1970
    std::uint32_t crc32 = 0;  // of the bytes as read
};

// Header: 'BTDX', u32 version, 'GNRL', u32 file count, u64 name-table offset (versions 1, 7 and 8 share this layout).
// Record (36 bytes): u32 name hash, 4s ext, u32 dir hash, u32 flags, u64 offset, u32 packed, u32 unpacked, u32 align.
// The data is zlib-compressed when the packed size is not zero.
class Ba2Archive {
public:
    struct Entry {
        std::uint64_t offset = 0;
        std::uint32_t packed = 0;
        std::uint32_t unpacked = 0;
    };

    Ba2Archive() = default;
    Ba2Archive(const Ba2Archive&) = delete;
    Ba2Archive& operator=(const Ba2Archive&) = delete;
    ~Ba2Archive();

    // False (with a message) when the file is missing or not a GNRL archive.
    bool Open(const std::string& path, std::string* error);
    const std::string& Path() const noexcept { return path_; }
    std::int64_t MTime() const noexcept { return mtime_; }
    const std::unordered_map<std::string, Entry>& Entries() const noexcept { return entries_; }
    bool Read(const Entry& entry, std::vector<std::uint8_t>& out, std::string* error);

private:
    std::string path_;
    std::int64_t mtime_ = 0;
    std::uint64_t size_ = 0;  // of the archive file: what a count or an entry record says must fit in it
    std::FILE* file_ = nullptr;
    std::unordered_map<std::string, Entry> entries_;
};

// Archives in load order plus an optional loose Data root, resolved with the game's priority.
class ArchiveSet {
public:
    bool Add(const std::string& path, std::string* error);
    // Indexes the loose files under <dataRoot>/meshes and <dataRoot>/materials; they win over every archive.
    void SetLooseRoot(const std::filesystem::path& dataRoot);
    // The same index from a listing the caller already made (archive-style name -> file): the runtime lists those folders once
    // per launch, and a mod manager's virtual file system can make a second walk cost seconds.
    void SetLooseFiles(std::unordered_map<std::string, std::filesystem::path> files) { loose_ = std::move(files); }
    std::size_t LooseCount() const noexcept { return loose_.size(); }
    std::size_t Size() const noexcept { return index_.size(); }
    bool Contains(std::string_view name) const;
    // Reads a file; fills the identity when given.
    bool Read(std::string_view name, std::vector<std::uint8_t>& out, std::string* error, SourceIdentity* id = nullptr);
    // The identity a Read would report, without reading: crc32 stays 0 (unknown). False when the name resolves nowhere.
    bool Peek(std::string_view name, SourceIdentity& id) const;

private:
    std::vector<std::unique_ptr<Ba2Archive>> archives_;
    std::unordered_map<std::string, std::pair<Ba2Archive*, Ba2Archive::Entry>> index_;
    std::unordered_map<std::string, std::filesystem::path> loose_;
};

}  // namespace fobj::bake
