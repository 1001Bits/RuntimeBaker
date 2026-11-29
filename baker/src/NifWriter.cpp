// Faster Objects baker: Fallout 4 NIF writer.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#include "NifWriter.h"

#include <algorithm>
#include <stdexcept>

namespace fobj::bake {

std::int32_t NifBuilder::String(std::string_view s) {
    std::string key(s);
    const auto it = stringIndex_.find(key);
    if (it != stringIndex_.end()) {
        return it->second;
    }
    const auto idx = static_cast<std::int32_t>(strings_.size());
    strings_.push_back(key);
    stringIndex_.emplace(std::move(key), idx);
    return idx;
}

std::int32_t NifBuilder::AddBlock(std::string_view type) {
    auto it = std::find(types_.begin(), types_.end(), type);
    if (it == types_.end()) {
        types_.emplace_back(type);
        it = types_.end() - 1;
    }
    Block b;
    b.type = static_cast<std::uint16_t>(it - types_.begin());
    blocks_.push_back(std::move(b));
    return static_cast<std::int32_t>(blocks_.size() - 1);
}

void NifBuilder::SetBlock(std::int32_t index, std::vector<std::uint8_t> bytes) {
    Block& b = blocks_.at(static_cast<std::size_t>(index));
    b.bytes = std::move(bytes);
    b.set = true;
}

std::vector<std::uint8_t> NifBuilder::Serialize(std::int32_t root, std::string_view maxFilepath) const {
    ByteWriter w;
    constexpr std::string_view header = "Gamebryo File Format, Version 20.2.0.7\n";
    w.PutBytes(std::span(reinterpret_cast<const std::uint8_t*>(header.data()), header.size()));
    w.Put<std::uint32_t>(0x14020007);
    w.Put<std::uint8_t>(1);    // little endian
    w.Put<std::uint32_t>(12);  // user version
    w.Put(static_cast<std::uint32_t>(blocks_.size()));
    w.Put<std::uint32_t>(130);  // BS stream version (Fallout 4)
    w.PutShortString("");       // author
    w.PutShortString("");       // process script
    w.PutShortString("");       // export script
    w.PutShortString(maxFilepath);
    w.Put(static_cast<std::uint16_t>(types_.size()));
    for (const auto& t : types_) {
        w.PutSizedString(t);
    }
    for (const auto& b : blocks_) {
        if (!b.set) {
            throw std::logic_error("NIF block reserved but never written");
        }
        w.Put(b.type);
    }
    for (const auto& b : blocks_) {
        w.Put(static_cast<std::uint32_t>(b.bytes.size()));
    }
    std::uint32_t maxLen = 0;
    for (const auto& s : strings_) {
        maxLen = std::max(maxLen, static_cast<std::uint32_t>(s.size()));
    }
    w.Put(static_cast<std::uint32_t>(strings_.size()));
    w.Put(maxLen);
    for (const auto& s : strings_) {
        w.PutSizedString(s);
    }
    w.Put<std::uint32_t>(0);  // groups
    for (const auto& b : blocks_) {
        w.PutBytes(b.bytes);
    }
    w.Put<std::uint32_t>(1);
    w.Put(root);
    return std::move(w.Bytes());
}

}  // namespace fobj::bake
