// SPDX-License-Identifier: MIT
#include <iostream>
#include <memory_resource>
#include <vector>
#include "memory.h"
#include "array_fixture.h"
#include "quixote/error.h"
using namespace quixote;
using namespace quixote::detail;
int main() {
  try {
    auto ledger=std::make_shared<MemoryLedger>();
    {
      auto budget=std::make_shared<QueryBudget>(ledger,128);
      auto writable=MutableBuffer::Allocate(budget,32);writable.data()[0]=std::byte{42};
      auto first=std::move(writable).Freeze();CHECK(budget->RestrictRemaining(32));
      CHECK(ledger->stats().active_reserved_bytes==64 && budget->state()->limit==128);
      auto second=MutableBuffer::Allocate(budget,16);second.data()[0]=std::byte{24};
      CHECK(!budget->RestrictRemaining(128) && budget->state()->reservation==64);
      BudgetResource resource(budget);std::pmr::vector<uint8_t> actual(&resource);
      bool bound=false,ceiling=false;
      try {actual.resize(17);} catch(const EngineError& e){bound=e.code()==ErrorCode::Internal;}
      try {actual.resize(81);} catch(const EngineError& e){ceiling=e.code()==ErrorCode::ResourceLimit;}
      CHECK(bound && ceiling && budget->state()->used==48 && actual.empty());
      first.Export();CHECK(ledger->stats().working_live_bytes==16 && ledger->stats().held_bytes==32);
      budget->Close();CHECK(ledger->stats().active_reserved_bytes==0);
      auto last=std::move(second).Freeze();last.Export();
      CHECK(ledger->stats().working_live_bytes==0 && ledger->stats().held_bytes==48);
      CHECK(first.data()[0]==std::byte{42} && last.data()[0]==std::byte{24});
      bool closed=false;
      try {actual.resize(1);} catch(const EngineError& e){closed=e.code()==ErrorCode::Invalid;}
      CHECK(closed);
      std::cout<<"budget_state="<<sizeof(BudgetState)<<" limit="<<budget->state()->limit
               <<" reservation="<<budget->state()->reservation<<" real_pmr_errors=Internal,ResourceLimit,Invalid\n";
    }
    {
      auto budget = std::make_shared<QueryBudget>(ledger, 128);
      WorkingBound bound(128);
      bound.Add(7, 8);
      bound.Add(UINT64_MAX, 16);
      bound.Add(UINT64_MAX, 0);
      budget->RestrictRemaining(bound.bytes());
      BudgetResource resource(budget);
      std::pmr::vector<uint8_t> payload(&resource);
      payload.resize(128, 42);
      CHECK(payload.front() == 42 && payload.back() == 42);
      budget->Close();
    }
    const auto stats=ledger->stats();
    CHECK(stats.active_reserved_bytes==0 && stats.working_live_bytes==0 && stats.held_bytes==0 && stats.metadata_logical_bytes==0);
  } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
