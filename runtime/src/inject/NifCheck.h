// Faster Objects FO4: the check every baked _OC.nif passes before the engine may load it (lesson torchfire-crash: stray
// blocks crashed the engine NIF loader; checklist 5: a block whitelist on every baked file, twice, and a refused file is
// never retried). The baker's strict check (baker/src/Baker.cpp StrictCheckOcNif) walks every block when it bakes; this is
// the second pass at load: the same whitelist, the header and footer in bounds, one node root, nothing after the footer, and
// the shader rules the engine dereferences on (lesson m3-ultrafixbaked crash: environment map flag on a type 0 shader): a
// lighting shader's type must be the material class its flags select and its block that class's size, it has no technique a
// static chunk cannot have, and a texture set holds exactly 10 names (the engine stores them in 10 slots without a check).
// Pure: bytes in, verdict out, no engine and no file access.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace fobj::inject {

struct NifCheckResult {
    bool ok{false};
    std::string detail;  // why not; empty when ok
    std::uint32_t blocks{0};
};

// Fallout 4 NIF 20.2.0.7, user 12, BS stream 130 only. Never throws.
NifCheckResult CheckOcNif(std::span<const std::byte> bytes) noexcept;

// The whitelist (kOcBlockWhitelist in baker/src/Baker.cpp).
std::span<const std::string_view> OcBlockWhitelist() noexcept;

}  // namespace fobj::inject
