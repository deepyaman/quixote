// SPDX-License-Identifier: Apache-2.0
#include "group_index.h"
#include "memory.h"

namespace quixote::detail {
void GroupIndex::Grow(std::span<const uint64_t> hashes) {
  auto capacity = control_.empty() ? 32 : CheckedSize(control_.size(), 2);
  while (hashes.size() > capacity / 2) capacity = CheckedSize(capacity, 2);
  auto* resource = control_.get_allocator().resource();
  std::pmr::vector<uint8_t> control(capacity, 0x80, resource);
  std::pmr::vector<uint32_t> slots(capacity, resource);
  for (std::size_t id = 0; id < hashes.size(); ++id) {
    auto base = Start(hashes[id], capacity);
    const auto lane = hashes[id] & 15;
    while (true) {
      const auto home = base + lane;
      if (!slots[home]) {
        slots[home] = static_cast<uint32_t>(id + 1);
        control[home] = Tag(hashes[id]);
        break;
      }
      const auto mask = MatchGroupControl(control.data() + base, Tag(hashes[id]));
      if (mask.empty) {
        const auto slot = base + EmptyLane(mask.empty, lane);
        slots[slot] = static_cast<uint32_t>(id + 1);
        control[slot] = Tag(hashes[id]);
        break;
      }
      base = (base + 16) & (capacity - 1);
    }
  }
  control_.swap(control);
  slots_.swap(slots);
}

void GroupIndex::Reset() {
  auto* resource = control_.get_allocator().resource();
  std::pmr::vector<uint8_t>(resource).swap(control_);
  std::pmr::vector<uint32_t>(resource).swap(slots_);
}
}  // namespace quixote::detail
