// SPDX-License-Identifier: MIT
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "scan.h"

namespace quixote::detail::vortex {
// Opened files, their sources and the selected schema; reusable across plans.
struct VortexFiles;
std::shared_ptr<const VortexFiles> OpenVortexFiles(const std::vector<std::string>& paths,
                                                   const std::optional<std::vector<std::string>>& columns);
// Reads exactly `positions` of a single opened file, in order (strictly
// increasing, inside the file). Output row ordinals index the position list.
std::shared_ptr<ScanPlan> MakeVortexTake(std::shared_ptr<const VortexFiles> files, std::vector<uint64_t> positions,
                                         uint64_t granule_rows = 65536);
// Ordered scan of local Vortex files. Each file is split into row-range granules
// that contexts claim in order; Quixote evaluates every predicate.
std::shared_ptr<ScanPlan> MakeVortexScan(std::vector<std::string> paths,
    std::optional<std::vector<std::string>> columns, uint64_t granule_rows = 65536);
}  // namespace quixote::detail::vortex
