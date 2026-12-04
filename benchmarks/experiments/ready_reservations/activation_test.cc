// SPDX-License-Identifier: MIT
#include <atomic>
#include <iostream>
#include "array_fixture.h"
#include "pipeline.h"
#include "runtime.h"
#include "runtime_factory.h"
using namespace quixote;
using namespace quixote::detail;
int main() {
  try {
    constexpr uint64_t limit=512ULL<<20;const Schema schema{{{"x",Type::Int64,true,{}},{"y",Type::Int64,true,{}}},{}};
    std::vector<Batch> batches;
    for(uint64_t first=0;first<4194304;first+=32768) {
      std::vector<Cell> x,y;
      for(uint64_t i=first;i<first+32768;++i) {
        x.push_back(i%17?Cell{int64_t(i%1024)}:Cell{});
        y.push_back(i%17!=16?Cell{int64_t(2*(i%1024)+1)}:Cell{});
      }
      batches.push_back(FixtureBatch(schema,{x,y}));
    }
    auto runtime=MakeTestRuntime({5,3,1024ULL<<20});Session session(runtime,limit);
    auto input=std::make_shared<Input>(Table::FromBatches(schema,std::move(batches)));
    auto plan=std::make_shared<BoundPlan>(BindSelect(BindFilter(BindInput(schema),Col("x").Less(Lit(int64_t{512}))),
                                                 {Col("x").Add(Col("y")).Alias("value")}));
    auto output=std::make_shared<OutputState>();std::atomic<uint64_t> grant{limit};
    auto query=RuntimeAccess::Start(session,[body=MakePipeline(input,plan,output,true,8,limit).invoke,&grant](QueryState& q,std::size_t i) {
      auto result=body(q,i);auto budget=q.budget();
      {std::lock_guard lock(budget->state()->ledger->mutex);CHECK(budget->state()->limit==limit);grant.store(budget->state()->reservation);}
      return result;
    },{},[output]{output->Fail();},8);
    std::optional<Table> result;
    {std::unique_lock lock(output->mutex);output->changed.wait(lock,[&]{return output->failed||output->table.has_value();});
      if(!output->failed){query->TransferOutput(*output->table);result=std::move(output->table);output->table.reset();}}
    query->FinishOutput();query->Wait();CHECK(result && result->num_rows()==1973790 && grant.load()<(128ULL<<20));
    int64_t total=0;for(auto value:Values(*result))if(value)total+=*value;CHECK(total==1420202500);
    runtime->Close();CHECK(runtime->stats().working_live_bytes==0 && runtime->stats().active_reserved_bytes==0);
    std::cout<<"declared="<<limit<<" grant="<<grant.load()<<" rows=1973790 sum="<<total<<" contexts=8\n";
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
