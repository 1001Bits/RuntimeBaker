// Faster Objects FO4 scanner: the classification as JSON, in the Python census' cells_<model>.json shape, plus a summary.
// Copyright (c) 2026 Asciimov. SPDX-License-Identifier: MIT
#pragma once
#include "Scan.h"

#include <filesystem>
#include <string>

namespace fobj::scan {

struct ReportOptions {
    bool positionalIds = false;  // ids with the list position in the high byte, as the census prints them
    bool includeIntact = false;  // the census leaves INTACT cells out
};

std::string CellsJson(const ScanResult& result, const ReportOptions& options);
std::string SummaryJson(const ScanResult& result, double peakWorkingSetMb, double peakPrivateMb);

}  // namespace fobj::scan
