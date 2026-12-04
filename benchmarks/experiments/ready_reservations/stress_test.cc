// SPDX-License-Identifier: MIT
#include <atomic>
#include <iostream>
#include "array_fixture.h"
#include "pipeline.h"
#include "runtime.h"
#include "runtime_factory.h"
using namespace quixote;
using namespace quixote::detail;

Table Execute(const std::shared_ptr<Runtime>& runtime,const Schema& schema,
              std::vector<Batch> batches,std::vector<Expr> expressions,bool sparse,std::size_t contexts) {
  constexpr uint64_t limit=128ULL<<20;Session session(runtime,limit);
  auto plan=BindInput(schema);if(sparse)plan=BindFilter(plan,Col("keep"));
  auto bound=std::make_shared<BoundPlan>(BindSelect(plan,expressions));
  auto input=std::make_shared<Input>(Table::FromBatches(schema,std::move(batches)));
  auto output=std::make_shared<OutputState>();std::atomic<uint64_t> observed{limit};
  auto query=RuntimeAccess::Start(session,
      [body=MakePipeline(input,bound,output,true,contexts,limit).invoke,&observed](QueryState& q,std::size_t i) {
        auto result=body(q,i);auto budget=q.budget();
        {std::lock_guard lock(budget->state()->ledger->mutex);observed.store(budget->state()->reservation);}
        return result;
      },{},[output]{output->Fail();},contexts);
  std::optional<Table> result;
  {
    std::unique_lock lock(output->mutex);
    output->changed.wait(lock,[&]{return output->failed||output->table.has_value();});
    if(!output->failed){query->TransferOutput(*output->table);result=std::move(output->table);output->table.reset();}
  }
  query->FinishOutput();query->Wait();CHECK(result && observed.load()<limit);
  CHECK(runtime->stats().working_live_bytes==0 && runtime->stats().active_reserved_bytes==0);
  std::cout<<"contexts="<<contexts<<" sparse="<<sparse<<" rows="<<result->num_rows()<<" grant="<<observed.load()<<'\n';
  return std::move(*result);
}

void TypedScratch(std::size_t contexts,bool sparse) {
  const Schema schema{{{"x",Type::Int64,true,{}},{"d",Type::Decimal128(15,0),true,{}},
    {"day",Type::Date32,true,{}},{"n",Type::Decimal128(38,0),true,{}},{"keep",Type::Boolean,false,{}}},{}};
  auto runtime=MakeTestRuntime({3,1,512ULL<<20});std::vector<Batch> batches;uint64_t row=0;
  // The first two sizes force retained int64/decimal vector growth in one context;
  // short/empty batches also exercise continuation's extra chunk boundaries.
  for(uint64_t count:{32767ULL,32768ULL,0ULL,1ULL,20000ULL}) {
    std::vector<Cell> x,d,day,n,keep;
    for(uint64_t i=0;i<count;++i,++row) {
      x.push_back(row%17?Cell{7}:Cell{});d.push_back(row%23?Cell{11}:Cell{});
      day.push_back(row%5?Cell{-42}:Cell{});n.push_back({});keep.push_back(row%3==0?1:0);
    }
    batches.push_back(FixtureBatch(schema,{x,d,day,n,keep},row%8,true));
  }
  auto overflow=LitDecimal("99999999999999999999999999999999999999").Multiply(LitDecimal("2"));
  auto result=Execute(runtime,schema,std::move(batches),{
    Col("x").Add(Lit(int64_t{1})).Add(Col("x").Add(Lit(int64_t{2}))).Alias("i"),
    Col("d").Add(LitDecimal("1")).Add(Col("d").Add(LitDecimal("2"))).Alias("decimal"),
    Col("day"),Col("n").Add(overflow).Alias("masked")},sparse,contexts);
  std::vector<Cell> expected_i,expected_d,expected_day;
  for(uint64_t i=0;i<row;++i)if(!sparse||i%3==0) {
    expected_i.push_back(i%17?Cell{17}:Cell{});expected_d.push_back(i%23?Cell{25}:Cell{});
    expected_day.push_back(i%5?Cell{-42}:Cell{});
  }
  CHECK(Values(result,0)==expected_i && Values(result,1)==expected_d && Values(result,2)==expected_day);
  for(auto v:Values(result,3))CHECK(!v);
  runtime->Close();CHECK(Values(result,0)==expected_i);
}

void DecimalPayload() {
  const Schema schema{{{"d",Type::Decimal128(15,0),true,{}},{"keep",Type::Boolean,false,{}}},{}};
  auto runtime=MakeTestRuntime({1,1,512ULL<<20});
  auto result=Execute(runtime,schema,{FixtureBatch(schema,{std::vector<Cell>(262145,11),std::vector<Cell>(262145,1)},7,true)},
                      {Col("d")},true,1);
  CHECK(result.num_rows()==262145);for(auto v:Values(result))CHECK(v==11);runtime->Close();
}

void NullableBitmap() {
  const Schema schema{{{"b",Type::Boolean,true,{}},{"keep",Type::Boolean,false,{}}},{}};
  auto runtime=MakeTestRuntime({1,1,512ULL<<20});
  std::vector<Cell> bits(4194305,1);bits.front()={};bits.back()={};
  auto result=Execute(runtime,schema,{FixtureBatch(schema,{bits,std::vector<Cell>(bits.size(),1)},7,true)},
                      {Col("b")},true,1);
  auto actual=Values(result);CHECK(actual.size()==4194305);
  for(std::size_t i=0;i<actual.size();++i)CHECK(actual[i]==(i==0||i+1==actual.size()?Cell{}:Cell{1}));
  runtime->Close();
}

void WideAliases() {
  const Schema schema{{{"x",Type::Int64,false,{}}},{}};
  auto runtime=MakeTestRuntime({1,1,512ULL<<20});std::vector<Expr> columns;
  for(int i=0;i<2048;++i)columns.push_back(Col("x").Alias("c"+std::to_string(i)));
  auto result=Execute(runtime,schema,{FixtureBatch(schema,{{7}},7,true)},std::move(columns),false,1);
  CHECK(result.num_rows()==1 && result.schema().fields.size()==2048);
  for(std::size_t i=0;i<2048;++i)CHECK(Values(result,i)==(std::vector<Cell>{7}));
  runtime->Close();
}

int main() {
  try {for(auto contexts:{1U,3U})for(bool sparse:{false,true})TypedScratch(contexts,sparse);DecimalPayload();NullableBitmap();WideAliases();}
  catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
