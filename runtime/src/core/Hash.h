// Faster Objects FO4: SHA-256 (Windows CNG), CRC-32 and hex text.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace fobj {

using Sha256 = std::array<std::uint8_t, 32>;

// Incremental SHA-256. Valid() is false when CNG is unavailable; Finish() then returns all zero bytes.
class Sha256Builder {
public:
    Sha256Builder() noexcept;
    ~Sha256Builder();
    Sha256Builder(const Sha256Builder&) = delete;
    Sha256Builder& operator=(const Sha256Builder&) = delete;
    bool Valid() const noexcept { return hash_ != nullptr; }
    void Add(std::span<const std::byte> bytes) noexcept;
    void Add(std::string_view text) noexcept { Add(std::as_bytes(std::span(text.data(), text.size()))); }
    Sha256 Finish() noexcept;

private:
    void* algorithm_{nullptr};
    void* hash_{nullptr};
};

Sha256 HashSha256(std::span<const std::byte> bytes) noexcept;
Sha256 HashSha256(std::string_view text) noexcept;
// A whole file through a wide path, with its size; nothing when it cannot be read.
struct FileDigest {
    std::uint64_t size{};
    Sha256 sha256{};
};
std::optional<FileDigest> HashFile(const std::filesystem::path& path) noexcept;

std::uint32_t Crc32(std::span<const std::byte> bytes, std::uint32_t seed = 0) noexcept;
std::optional<std::uint32_t> Crc32File(const std::filesystem::path& path, std::uint64_t* size = nullptr) noexcept;

std::string Hex(std::span<const std::uint8_t> bytes);

}  // namespace fobj
