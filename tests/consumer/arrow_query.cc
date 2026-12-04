// SPDX-License-Identifier: MIT
#include <arrow/api.h>
#include <chrono>
#include <quixote/arrow.h>
#include "check.h"
#include "runtime_factory.h"


// Exercise the typed API through the installed official-Arrow adapter.
void TypedComposition() {
  arrow::Int64Builder x;
  CHECK(x.AppendValues({1, 2, 3, 4}).ok());
  CHECK(x.AppendNull().ok()); CHECK(x.Append(6).ok());
  arrow::BooleanBuilder enabled;
  CHECK(enabled.Append(true).ok()); CHECK(enabled.Append(false).ok());
  CHECK(enabled.AppendNull().ok()); CHECK(enabled.Append(true).ok());
  CHECK(enabled.Append(true).ok()); CHECK(enabled.Append(false).ok());
  arrow::Date32Builder day;
  CHECK(day.AppendValues({0, 1}).ok()); CHECK(day.AppendNull().ok());
  CHECK(day.AppendValues({3, 4, 5}).ok());
  arrow::Decimal128Builder amount(arrow::decimal128(12, 2));
  CHECK(amount.Append(arrow::Decimal128(100)).ok());
  CHECK(amount.Append(arrow::Decimal128(900)).ok()); CHECK(amount.AppendNull().ok());
  CHECK(amount.Append(arrow::Decimal128(200)).ok());
  CHECK(amount.Append(arrow::Decimal128(300)).ok());
  CHECK(amount.Append(arrow::Decimal128(400)).ok());
  auto schema = arrow::schema({arrow::field("x", arrow::int64()),
      arrow::field("enabled", arrow::boolean()), arrow::field("day", arrow::date32()),
      arrow::field("amount", arrow::decimal128(12, 2))});
  auto input = arrow::RecordBatch::Make(schema, 6, {x.Finish().ValueOrDie(),
      enabled.Finish().ValueOrDie(), day.Finish().ValueOrDie(), amount.Finish().ValueOrDie()});
  auto sliced = input->Slice(1, 4);
  auto batch = quixote::FromArrow(sliced);
  CHECK(quixote::ToArrow(batch)->Equals(*sliced));
  std::shared_ptr<arrow::RecordBatch> retained;
  {
    auto runtime = MakeConsumerRuntime({2, 1, 4 << 20});
    quixote::Session session(runtime, 1 << 20);
    auto query = session.FromTable(quixote::Table::FromBatches(batch.schema(), {batch}))
        .Filter(quixote::Col("enabled").Equal(quixote::Lit(true)))
        .Filter(quixote::Col("day").LessEqual(
            quixote::Lit(std::chrono::sys_days{std::chrono::days{4}})))
        .Select({quixote::Col("amount").Multiply(quixote::LitDecimal("2.0")).Sum().Alias("total"),
                 quixote::CountRows().Alias("rows"), quixote::Col("x").Count().Alias("nonnull")})
        .Filter(quixote::Col("total").Equal(quixote::LitDecimal("10.000")))
        .Select({quixote::Col("total"),
                 quixote::Col("rows").Subtract(quixote::Lit(int64_t{1})).Alias("remainder"),
                 quixote::Col("nonnull")}).Limit(1);
    auto result = query.Collect();
    CHECK(result.batches().size() == 1);
    retained = quixote::ToArrow(result.batches()[0]);
    input.reset(); sliced.reset();
    session.Close(); runtime->Close();
  }
  CHECK(retained->ValidateFull().ok() && retained->num_rows() == 1);
  CHECK(retained->schema()->field(0)->type()->Equals(arrow::decimal128(38, 3)));
  auto total = std::static_pointer_cast<arrow::Decimal128Array>(retained->column(0));
  CHECK(total->FormatValue(0) == "10.000");
  CHECK(std::static_pointer_cast<arrow::Int64Array>(retained->column(1))->Value(0) == 1);
  CHECK(std::static_pointer_cast<arrow::Int64Array>(retained->column(2))->Value(0) == 1);
}

int main() {
  arrow::Int64Builder builder;
  CHECK(builder.Append(2).ok()); CHECK(builder.AppendNull().ok()); CHECK(builder.Append(7).ok());
  auto array = builder.Finish().ValueOrDie();
  auto input = arrow::RecordBatch::Make(arrow::schema({arrow::field("x", arrow::int64())}), 3, {array});
  std::shared_ptr<arrow::RecordBatch> retained;
  {
    auto runtime = MakeConsumerRuntime({1, 1, 65536});
    quixote::Session session(runtime, 32768);
    auto batch = quixote::FromArrow(input);
    auto query = session.FromTable(quixote::Table::FromBatches(batch.schema(), {batch}))
        .Select({quixote::Col("x").Add(quixote::Lit(int64_t{1})).Alias("value")});
    auto reader = quixote::ToArrow(query.Stream());
    CHECK(reader->ReadNext(&retained).ok() && retained);
    CHECK(reader->Close().ok());
    runtime->Close();
  }
  CHECK(retained->schema()->field(0)->name() == "value");
  auto values = std::static_pointer_cast<arrow::Int64Array>(retained->column(0));
  CHECK(values->length() == 3 && values->Value(0) == 3 && values->IsNull(1) && values->Value(2) == 8);
  TypedComposition();
}
