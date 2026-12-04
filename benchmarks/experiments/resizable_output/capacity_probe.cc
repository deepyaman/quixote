// SPDX-License-Identifier: MIT
#include <iostream>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif
#include "memory.h"

using namespace quixote::detail;

std::size_t Capacity(void* data) {
  if (!data) return 0;
#if defined(__APPLE__)
  return malloc_size(data);
#else
  return malloc_usable_size(data);
#endif
}

int main() {
  std::cout << "rows,selected,requested_before,usable_before,requested_after,usable_after,moved\n";
  for (std::size_t rows : {256, 8192, 65536}) {
    for (std::size_t selected : {std::size_t{0}, std::size_t{1}, rows / 8,
                                 rows / 2, rows * 3 / 4, rows}) {
      auto ledger = std::make_shared<MemoryLedger>();
      auto budget = std::make_shared<QueryBudget>(ledger, rows * 8);
      auto buffer = MutableBuffer::AllocateResizable(budget, rows * 8);
      auto* before = buffer.data();
      auto usable = Capacity(before);
      buffer.Trim(selected * 8);
      std::cout << rows << ',' << selected << ',' << rows * 8 << ',' << usable
                << ',' << buffer.size() << ',' << Capacity(buffer.data()) << ','
                << (before != buffer.data()) << '\n';
    }
  }
}
