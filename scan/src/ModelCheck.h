// Faster Objects FO4 scanner: the offline check of the eligibility and key models against the XCRI the Creation Kit wrote,
// per cell set (fo4, new:<plugin>, over:<plugin>), with the same counters as the Python parity tools.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "KeyModel.h"
#include "World.h"

#include <string>

namespace fobj::scan {

// Returns the report as JSON text.
std::string RunModelCheck(const World& world, ModelSource& models);

}  // namespace fobj::scan
