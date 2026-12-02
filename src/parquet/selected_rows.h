// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "batch.h"
#include "runtime_filter.h"
#include <algorithm>
#include <atomic>

namespace quixote::detail::parquet_scan {
// Both phases bind the physical filter column. The second phase can reuse its
// predecessor's selected values while reading additional payloads on demand.
class SelectedRows {
 public:
  static constexpr size_t absent = SIZE_MAX;
  struct Slice {
    Slice(int64_t end, std::pmr::memory_resource* resource)
        : end(end), positions(resource), columns(resource) {}
    int64_t end;
    std::pmr::vector<int64_t> positions;
    std::pmr::vector<Column> columns;
  };
 private:
  BudgetResource resource_;
  const RuntimeFilter& filter_;
  const Field& key_;
  std::pmr::vector<const Field*> fields_;
  std::atomic<int64_t> remaining_;
 public:
  std::pmr::vector<std::pmr::vector<Slice>> groups;
  SelectedRows(const std::shared_ptr<QueryBudget>& budget, size_t count,
               const RuntimeFilter& filter, const Field& key,
               const Schema& schema, std::span<const size_t> outputs)
      : resource_(budget), filter_(filter), key_(key), fields_(&resource_),
        remaining_(std::min<uint64_t>(128U << 20, budget->state()->limit / 16)), groups(&resource_) {
    const size_t directory_bytes = CheckedSize(count, sizeof(groups.front()));
    if (directory_bytes > size_t(remaining_)) {
      remaining_ = -1;
      return;
    }
    remaining_ -= directory_bytes;
    groups.resize(count);
    for (auto c : outputs) fields_.push_back(&schema.fields[c]);
  }
  size_t Index(const Field& field) const {
    auto found = std::ranges::find_if(fields_, [&](const Field* f) { return *f == field; });
    return found == fields_.end() ? absent : size_t(found - fields_.begin());
  }
  bool Matches(const RuntimeFilter& filter, const Field& key) const {
    if (remaining_ < 0 || key != key_) return false;
    if (filter_.dense() || filter.dense()) return filter_.same_members(filter);
    // Approximate filters can admit extra rows. The outer inner join still
    // probes them. Replay only if both masks accept exactly the same inputs.
    return filter_.low == filter.low && filter_.high == filter.high &&
           filter_.bitmap() == filter.bitmap() && filter_.fold_shift() == filter.fold_shift() &&
           std::ranges::equal(filter_.words(), filter.words());
  }
  void Save(const std::shared_ptr<QueryBudget>& budget, size_t group, int64_t begin, uint32_t rows,
            std::span<const uint32_t> selection, std::span<const Column> columns) {
    if (selection.empty() || remaining_.load(std::memory_order_relaxed) < 0) return;
    size_t bytes = sizeof(Slice) + selection.size() * sizeof(int64_t) + columns.size_bytes();
    for (const auto& c : columns) bytes += c.values.size() + c.validity.size();
    if (remaining_.fetch_sub(bytes) < static_cast<int64_t>(bytes)) return;
    try {
      Slice slice(begin + rows, &resource_);
      slice.positions.reserve(selection.size());
      for (auto lane : selection) slice.positions.push_back(begin + lane);
      slice.columns.assign(columns.begin(), columns.end());
      // A full batch can borrow part of a much larger PLAIN page.
      for (auto& column : slice.columns) {
        column.values.Compact(budget);
        column.validity.Compact(budget);
      }
      groups[group].push_back(std::move(slice));
    } catch (const EngineError& e) {
      if (e.code() != ErrorCode::ResourceLimit) throw;
      remaining_ = -1;
    }
  }
};
}  // namespace quixote::detail::parquet_scan
