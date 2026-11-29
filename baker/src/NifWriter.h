// Faster Objects baker: Fallout 4 NIF writer (20.2.0.7, user 12, BS stream 130): byte writer, string table, block list.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace fobj::bake {

class ByteWriter {
public:
    template <class T>
    void Put(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
        bytes_.insert(bytes_.end(), p, p + sizeof(T));
    }
    void PutBytes(std::span<const std::uint8_t> b) { bytes_.insert(bytes_.end(), b.begin(), b.end()); }
    void PutSizedString(std::string_view s) {
        Put(static_cast<std::uint32_t>(s.size()));
        bytes_.insert(bytes_.end(), s.begin(), s.end());
    }
    void PutShortString(std::string_view s) {  // u8 length including the NUL, bytes, NUL
        Put(static_cast<std::uint8_t>(s.size() + 1));
        bytes_.insert(bytes_.end(), s.begin(), s.end());
        bytes_.push_back(0);
    }
    template <class T>
    void PatchAt(std::size_t offset, const T& v) {
        std::memcpy(bytes_.data() + offset, &v, sizeof(T));
    }
    std::size_t Size() const noexcept { return bytes_.size(); }
    std::vector<std::uint8_t>& Bytes() noexcept { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
};

class NifBuilder {
public:
    // Index of s in the string table (added on first use; exact byte match).
    std::int32_t String(std::string_view s);
    // Reserves a block of the given type; returns its index.
    std::int32_t AddBlock(std::string_view type);
    void SetBlock(std::int32_t index, std::vector<std::uint8_t> bytes);
    std::size_t BlockCount() const noexcept { return blocks_.size(); }
    // Serialises header, blocks and footer (one root).
    std::vector<std::uint8_t> Serialize(std::int32_t root, std::string_view maxFilepath = {}) const;

private:
    struct Block {
        std::uint16_t type = 0;
        std::vector<std::uint8_t> bytes;
        bool set = false;
    };
    std::vector<std::string> types_;
    std::vector<std::string> strings_;
    std::unordered_map<std::string, std::int32_t> stringIndex_;
    std::vector<Block> blocks_;
};

}  // namespace fobj::bake
