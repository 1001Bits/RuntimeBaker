// Faster Objects FO4: the cache on disk. Lessons (report 1.2, 1.13, 1.14, section 6 item 22):
// - writes go to a temp file in the same folder, flushed, then renamed over the target (readers see old or new, never
//   half; a power loss leaves no truncated file under a final name);
// - file names are content-addressed: a name is the hash of its bytes, so a name is never reused for other content
//   (Skyrim 1.0.1: the background loader read a file another bake had replaced under the same name);
// - cache keys are built from stable values only (form keys, plugin identities, source file identities, sorted rows)
//   plus the baker version, so a second launch rebakes nothing (Skyrim rebaked every launch from unstable inputs);
// - orphans are swept with a file-count check (Skyrim leaked 1,245 files);
// - cached files are checked by size and CRC before use; a cell with any missing or bad file is rebaked whole;
// - nothing is ever copied, and nothing is written under the game's Data folder (MO2 usvfs crash).
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fobj {

// Writes `bytes` to `target` through <target>.<pid>-<n>.tmp in the same folder (CREATE_NEW, write, FlushFileBuffers,
// MoveFileEx REPLACE_EXISTING|WRITE_THROUGH). Refuses targets under the game's Data folder. Never throws.
std::error_code AtomicWriteFile(const std::filesystem::path& target, std::span<const std::byte> bytes) noexcept;
std::error_code AtomicWriteFile(const std::filesystem::path& target, std::string_view text) noexcept;
std::optional<std::string> ReadWholeFile(const std::filesystem::path& path, std::size_t limit = 256u << 20) noexcept;

// "<first 32 hex of SHA-256>-<size>" + extension: the name of `bytes` in the cache.
std::string ContentName(std::span<const std::byte> bytes, std::string_view extension);
bool IsContentName(std::string_view fileName);  // the sweep only ever deletes names of this form

// Session registry of written names: refuses a second, different content under one name (would mean a hash collision
// or a bug) and remembers names that were refused (never retried this session, lesson torchfire-crash).
class ContentStore {
public:
    explicit ContentStore(std::filesystem::path folder) : folder_(std::move(folder)) {}
    struct Written {
        std::filesystem::path path;
        std::string name;
        bool reused{false};  // an identical file was already there
        std::error_code error;
    };
    Written Write(std::span<const std::byte> bytes, std::string_view extension) noexcept;
    void Refuse(std::string_view name, std::string_view reason);
    bool IsRefused(std::string_view name) const;
    std::optional<std::string> RefusalReason(std::string_view name) const;
    const std::filesystem::path& Folder() const noexcept { return folder_; }

private:
    std::filesystem::path folder_;
    mutable std::mutex lock_;
    std::unordered_map<std::string, std::uint64_t> written_;  // name -> size
    std::unordered_map<std::string, std::string> refused_;    // name -> reason
};

// Stable inputs of a cache key. Every row is typed; nothing is keyed by pointers, load order indices, sibling order,
// light lists or other values that change between launches. Rows are sorted before hashing, so insertion order does not
// matter. The baker version and the key format are always part of the key.
class CacheKeyBuilder {
public:
    explicit CacheKeyBuilder(std::string_view purpose);  // e.g. "cell-rebuild"
    // A form by its plugin (file name, lower case) and the plugin-local id (top byte(s) stripped), never the load-order id.
    CacheKeyBuilder& Form(std::string_view role, std::string_view plugin, std::uint32_t localId);
    // A plugin's identity: name, size and the header CRC or modification time the scanner read.
    CacheKeyBuilder& Plugin(std::string_view name, std::uint64_t size, std::uint64_t stamp);
    // A source file (mesh, material): path normalized (lower case, '/' separators, no leading "data/"), size and content hash.
    CacheKeyBuilder& Source(std::string_view path, std::uint64_t size, std::string_view contentHash);
    CacheKeyBuilder& Value(std::string_view name, std::int64_t value);
    CacheKeyBuilder& Value(std::string_view name, std::string_view value);
    // Positions and angles with fixed decimals (cell-relative, lesson hiz-float-precision): the same float always gives
    // the same text.
    CacheKeyBuilder& Placement(std::string_view role, double x, double y, double z, double rx, double ry, double rz, double scale);
    std::string Text() const;  // the hashed text (for the log when a key changes)
    std::string Key() const;   // 64 hex characters

    static std::string NormalizePath(std::string_view path);

private:
    std::string purpose_;
    std::vector<std::string> rows_;
};

// A cached file's expected identity (from the manifest written with it).
struct CachedFile {
    std::string name;
    std::uint64_t size{};
    std::uint32_t crc32{};
};
enum class CacheCheck : std::uint8_t { Ok, Missing, SizeMismatch, CrcMismatch, Unreadable };
std::string_view Name(CacheCheck check) noexcept;
CacheCheck VerifyCachedFile(const std::filesystem::path& folder, const CachedFile& file) noexcept;
// A cell's files: every one must pass, else the whole cell is rebaked (lesson: partial cache / power loss left cells
// unmerged in Skyrim). Returns the first failure, or Ok.
CacheCheck VerifyCellFiles(const std::filesystem::path& folder, std::span<const CachedFile> files, std::string* firstBad = nullptr) noexcept;

// Deletes content-named files in `folder` that are not in `keep`, then counts again: `after` must equal the kept files
// present (the file-count check). Leftover temp files older than the session are removed too.
struct SweepResult {
    std::uint64_t before{}, removed{}, after{}, keptPresent{}, bytesRemoved{}, tempRemoved{};
    bool countOk{false};
    std::error_code error;
};
SweepResult SweepOrphans(const std::filesystem::path& folder, const std::unordered_set<std::string>& keep) noexcept;

}  // namespace fobj
