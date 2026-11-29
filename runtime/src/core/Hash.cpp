// Faster Objects FO4: hashes.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "core/Hash.h"

#include <Windows.h>
#include <bcrypt.h>

#include <vector>

namespace fobj {

Sha256Builder::Sha256Builder() noexcept {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        return;
    }
    algorithm_ = algorithm;
    hash_ = hash;
}

Sha256Builder::~Sha256Builder() {
    if (hash_) BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_));
    if (algorithm_) BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(algorithm_), 0);
}

void Sha256Builder::Add(std::span<const std::byte> bytes) noexcept {
    if (!hash_) return;
    while (!bytes.empty()) {  // BCryptHashData takes a ULONG length
        const auto chunk = static_cast<ULONG>(std::min<std::size_t>(bytes.size(), 1u << 30));
        BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_), reinterpret_cast<PUCHAR>(const_cast<std::byte*>(bytes.data())), chunk, 0);
        bytes = bytes.subspan(chunk);
    }
}

Sha256 Sha256Builder::Finish() noexcept {
    Sha256 out{};
    if (hash_) BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_), out.data(), static_cast<ULONG>(out.size()), 0);
    return out;
}

Sha256 HashSha256(std::span<const std::byte> bytes) noexcept {
    Sha256Builder builder;
    builder.Add(bytes);
    return builder.Finish();
}

Sha256 HashSha256(std::string_view text) noexcept { return HashSha256(std::as_bytes(std::span(text.data(), text.size()))); }

namespace {
template <class Visit>
bool ReadFileChunks(const std::filesystem::path& path, Visit&& visit) noexcept {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::vector<std::byte> buffer;
    bool ok = true;
    try {
        buffer.resize(1 << 20);
        for (;;) {
            DWORD read = 0;
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
                ok = false;
                break;
            }
            if (read == 0) break;
            visit(std::span<const std::byte>(buffer.data(), read));
        }
    } catch (...) {
        ok = false;
    }
    CloseHandle(file);
    return ok;
}

constexpr std::array<std::uint32_t, 256> kCrcTable = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    return table;
}();
}  // namespace

std::optional<FileDigest> HashFile(const std::filesystem::path& path) noexcept {
    Sha256Builder builder;
    if (!builder.Valid()) return std::nullopt;
    FileDigest digest;
    if (!ReadFileChunks(path, [&](std::span<const std::byte> chunk) {
            builder.Add(chunk);
            digest.size += chunk.size();
        }))
        return std::nullopt;
    digest.sha256 = builder.Finish();
    return digest;
}

std::uint32_t Crc32(std::span<const std::byte> bytes, std::uint32_t seed) noexcept {
    std::uint32_t c = ~seed;
    for (const auto b : bytes) c = kCrcTable[(c ^ static_cast<std::uint8_t>(b)) & 0xFF] ^ (c >> 8);
    return ~c;
}

std::optional<std::uint32_t> Crc32File(const std::filesystem::path& path, std::uint64_t* size) noexcept {
    std::uint32_t crc = 0;
    std::uint64_t total = 0;
    if (!ReadFileChunks(path, [&](std::span<const std::byte> chunk) {
            crc = Crc32(chunk, crc);
            total += chunk.size();
        }))
        return std::nullopt;
    if (size) *size = total;
    return crc;
}

std::string Hex(std::span<const std::uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto b : bytes) {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 15]);
    }
    return out;
}

}  // namespace fobj
