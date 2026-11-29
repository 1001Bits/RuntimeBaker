// Faster Objects FO4: the cache on disk.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Cache.h"

#include "core/Hash.h"
#include "core/Paths.h"
#include "core/Version.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <format>

namespace fobj {
namespace fs = std::filesystem;

namespace {
std::error_code LastError() { return {static_cast<int>(GetLastError()), std::system_category()}; }
std::atomic<std::uint32_t> g_tempSequence{0};
constexpr DWORD kRenameRetries = 4, kRenameWaitMs = 10;  // waits of 10, 20, 40 and 80 ms
}  // namespace

std::error_code AtomicWriteFile(const fs::path& target, std::span<const std::byte> bytes) noexcept {
    try {
        const auto data = GameDataFolder();
        if (!data.empty() && IsUnder(target, data)) return std::make_error_code(std::errc::permission_denied);  // lesson usvfs-copy-crash
        if (bytes.size() > 0xFFFFFFFFull) return std::make_error_code(std::errc::file_too_large);
        auto temp = target;
        temp += std::format(L".{}-{}.tmp", GetCurrentProcessId(), g_tempSequence.fetch_add(1));
        HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return LastError();
        DWORD written = 0;
        const bool ok = (bytes.empty() || (WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
                                           written == bytes.size())) &&
                        FlushFileBuffers(file);
        const auto error = ok ? std::error_code{} : LastError();
        CloseHandle(file);
        if (!ok) {
            DeleteFileW(temp.c_str());
            return error ? error : std::make_error_code(std::errc::io_error);
        }
        // A scanner, a backup or a sync client can hold the new temp file (or a reader the target) for a moment: the rename is then refused with a sharing violation or
        // access denied. A few short waits ride that out, 150 ms in all. No caller is a game thread (the pipeline's worker, the counter snapshot's thread, the tools).
        std::error_code moveError;
        for (DWORD attempt = 0; attempt <= kRenameRetries; ++attempt) {
            if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return {};
            moveError = LastError();
            if (moveError.value() != ERROR_SHARING_VIOLATION && moveError.value() != ERROR_ACCESS_DENIED) break;
            if (attempt < kRenameRetries) Sleep(kRenameWaitMs << attempt);
        }
        DeleteFileW(temp.c_str());
        return moveError;
    } catch (...) {
        return std::make_error_code(std::errc::not_enough_memory);
    }
}

std::error_code AtomicWriteFile(const fs::path& target, std::string_view text) noexcept {
    return AtomicWriteFile(target, std::as_bytes(std::span(text.data(), text.size())));
}

std::optional<std::string> ReadWholeFile(const fs::path& path, std::size_t limit) noexcept {
    try {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return std::nullopt;
        LARGE_INTEGER size{};
        std::optional<std::string> out;
        if (GetFileSizeEx(file, &size) && static_cast<std::uint64_t>(size.QuadPart) <= limit) {
            std::string text(static_cast<std::size_t>(size.QuadPart), '\0');
            DWORD read = 0;
            if (text.empty() || (ReadFile(file, text.data(), static_cast<DWORD>(text.size()), &read, nullptr) && read == text.size()))
                out = std::move(text);
        }
        CloseHandle(file);
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

std::string ContentName(std::span<const std::byte> bytes, std::string_view extension) {
    const auto digest = HashSha256(bytes);
    return Hex(std::span(digest.data(), 16)) + std::format("-{}", bytes.size()) + std::string(extension);
}

bool IsContentName(std::string_view name) {
    if (name.size() < 34 || name[32] != '-') return false;
    for (std::size_t i = 0; i < 32; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
    std::size_t i = 33;
    if (i >= name.size() || name[i] < '0' || name[i] > '9') return false;
    while (i < name.size() && name[i] >= '0' && name[i] <= '9') ++i;
    return i == name.size() || name[i] == '.';
}

ContentStore::Written ContentStore::Write(std::span<const std::byte> bytes, std::string_view extension) noexcept {
    Written out;
    try {
        out.name = ContentName(bytes, extension);
        out.path = folder_ / Wide(out.name);
        {
            std::scoped_lock guard(lock_);
            if (refused_.contains(out.name)) {
                out.error = std::make_error_code(std::errc::operation_not_permitted);
                return out;
            }
            const auto it = written_.find(out.name);
            if (it != written_.end()) {
                if (it->second != bytes.size()) {  // same name, other content: never reuse the name (lesson section 6 item 22)
                    out.error = std::make_error_code(std::errc::file_exists);
                    return out;
                }
                out.reused = true;
                return out;
            }
        }
        // An identical file from an earlier session: same name means same hash prefix and size; verify the bytes.
        if (const auto digest = HashFile(out.path); digest && digest->size == bytes.size() && digest->sha256 == HashSha256(bytes)) {
            out.reused = true;
        } else {
            std::error_code dirError;
            fs::create_directories(folder_, dirError);
            out.error = AtomicWriteFile(out.path, bytes);
            if (out.error) return out;
        }
        std::scoped_lock guard(lock_);
        written_.emplace(out.name, bytes.size());
    } catch (...) {
        out.error = std::make_error_code(std::errc::not_enough_memory);
    }
    return out;
}

void ContentStore::Refuse(std::string_view name, std::string_view reason) {
    std::scoped_lock guard(lock_);
    refused_.emplace(std::string(name), std::string(reason));
}

bool ContentStore::IsRefused(std::string_view name) const {
    std::scoped_lock guard(lock_);
    return refused_.contains(std::string(name));
}

std::optional<std::string> ContentStore::RefusalReason(std::string_view name) const {
    std::scoped_lock guard(lock_);
    const auto it = refused_.find(std::string(name));
    if (it == refused_.end()) return std::nullopt;
    return it->second;
}

// ---- cache keys ---------------------------------------------------------------------------------------------------

CacheKeyBuilder::CacheKeyBuilder(std::string_view purpose) : purpose_(purpose) {}

std::string CacheKeyBuilder::NormalizePath(std::string_view path) {
    std::string lower = Lower(path);
    std::ranges::replace(lower, '\\', '/');
    std::string out;  // "a//b" -> "a/b"
    for (const char c : lower)
        if (!(c == '/' && !out.empty() && out.back() == '/')) out.push_back(c);
    for (bool changed = true; changed;) {
        changed = false;
        if (out.starts_with("./")) out.erase(0, 2), changed = true;
        if (out.starts_with('/')) out.erase(0, 1), changed = true;
        if (out.starts_with("data/")) out.erase(0, 5), changed = true;
    }
    return out;
}

CacheKeyBuilder& CacheKeyBuilder::Form(std::string_view role, std::string_view plugin, std::uint32_t localId) {
    rows_.push_back(std::format("F|{}|{}|{:06x}", role, Lower(plugin), localId & 0xFFFFFF));
    return *this;
}
CacheKeyBuilder& CacheKeyBuilder::Plugin(std::string_view name, std::uint64_t size, std::uint64_t stamp) {
    rows_.push_back(std::format("P|{}|{}|{:x}", Lower(name), size, stamp));
    return *this;
}
CacheKeyBuilder& CacheKeyBuilder::Source(std::string_view path, std::uint64_t size, std::string_view contentHash) {
    rows_.push_back(std::format("S|{}|{}|{}", NormalizePath(path), size, Lower(contentHash)));
    return *this;
}
CacheKeyBuilder& CacheKeyBuilder::Value(std::string_view name, std::int64_t value) {
    rows_.push_back(std::format("V|{}|{}", name, value));
    return *this;
}
CacheKeyBuilder& CacheKeyBuilder::Value(std::string_view name, std::string_view value) {
    rows_.push_back(std::format("T|{}|{}", name, value));
    return *this;
}
CacheKeyBuilder& CacheKeyBuilder::Placement(std::string_view role, double x, double y, double z, double rx, double ry, double rz,
                                            double scale) {
    // Two decimals for units, four for radians and scale; -0.00 prints as 0.00 (the same placement must give one text).
    const auto f = [](double v, int digits) {
        auto text = std::format("{:.{}f}", v, digits);
        if (text.starts_with('-') && text.find_first_not_of("-0.") == std::string::npos) text.erase(0, 1);
        return text;
    };
    rows_.push_back(std::format("X|{}|{},{},{}|{},{},{}|{}", role, f(x, 2), f(y, 2), f(z, 2), f(rx, 4), f(ry, 4), f(rz, 4), f(scale, 4)));
    return *this;
}

std::string CacheKeyBuilder::Text() const {
    auto rows = rows_;
    std::ranges::sort(rows);
    std::string text = std::format("fobj4-key|format={}|baker={}|{:08x}|{}\n", kCacheKeyFormat, kBakerVersion, 0x1AF5FCFFu, purpose_);
    for (const auto& row : rows) text += row + '\n';
    return text;
}

std::string CacheKeyBuilder::Key() const {
    const auto digest = HashSha256(Text());
    return Hex(digest);
}

// ---- verification ----------------------------------------------------------------------------------------------------

std::string_view Name(CacheCheck check) noexcept {
    switch (check) {
    case CacheCheck::Ok: return "ok";
    case CacheCheck::Missing: return "missing";
    case CacheCheck::SizeMismatch: return "size mismatch";
    case CacheCheck::CrcMismatch: return "crc mismatch";
    default: return "unreadable";
    }
}

CacheCheck VerifyCachedFile(const fs::path& folder, const CachedFile& file) noexcept {
    try {
        const auto path = folder / Wide(file.name);
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return CacheCheck::Missing;
        const std::uint64_t size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (size != file.size) return CacheCheck::SizeMismatch;
        std::uint64_t read = 0;
        const auto crc = Crc32File(path, &read);
        if (!crc || read != file.size) return CacheCheck::Unreadable;
        return *crc == file.crc32 ? CacheCheck::Ok : CacheCheck::CrcMismatch;
    } catch (...) {
        return CacheCheck::Unreadable;
    }
}

CacheCheck VerifyCellFiles(const fs::path& folder, std::span<const CachedFile> files, std::string* firstBad) noexcept {
    for (const auto& file : files) {
        const auto check = VerifyCachedFile(folder, file);
        if (check != CacheCheck::Ok) {
            if (firstBad) {
                try {
                    *firstBad = file.name;
                } catch (...) {
                }
            }
            return check;
        }
    }
    return CacheCheck::Ok;
}

// ---- orphan sweep -----------------------------------------------------------------------------------------------------

SweepResult SweepOrphans(const fs::path& folder, const std::unordered_set<std::string>& keep) noexcept {
    SweepResult result;
    try {
        std::error_code error;
        if (!fs::is_directory(folder, error)) {
            result.countOk = true;  // nothing cached yet
            return result;
        }
        const auto ownTemp = std::format(".{}-", GetCurrentProcessId());
        std::vector<std::pair<fs::path, std::uint64_t>> stale;
        std::vector<fs::path> temps;
        for (const auto& entry : fs::directory_iterator(folder, error)) {
            if (!entry.is_regular_file(error)) continue;
            const auto name = Utf8(entry.path().filename());
            if (name.ends_with(".tmp")) {
                if (name.find(ownTemp) == std::string::npos) temps.push_back(entry.path());  // a crashed session's temp file
                continue;
            }
            if (!IsContentName(name)) continue;  // never touch a file we did not name
            ++result.before;
            if (keep.contains(name)) ++result.keptPresent;
            else stale.emplace_back(entry.path(), entry.file_size(error));
        }
        if (error) {
            result.error = error;
            return result;
        }
        for (const auto& [path, size] : stale) {
            if (DeleteFileW(path.c_str())) {
                ++result.removed;
                result.bytesRemoved += size;
            }
        }
        for (const auto& path : temps)
            if (DeleteFileW(path.c_str())) ++result.tempRemoved;
        for (const auto& entry : fs::directory_iterator(folder, error))
            if (entry.is_regular_file(error) && IsContentName(Utf8(entry.path().filename()))) ++result.after;
        result.countOk = !error && result.after == result.keptPresent;  // the file-count check (lesson: the Skyrim leak)
        result.error = error;
    } catch (...) {
        result.error = std::make_error_code(std::errc::not_enough_memory);
    }
    return result;
}

}  // namespace fobj
