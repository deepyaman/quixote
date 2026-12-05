// SPDX-License-Identifier: MIT
// WriteVortex runs as a query sink: the batch waiting for Vortex stays charged
// to the writing query, and at most one push or close is in flight.
#include <algorithm>
#include <atomic>
#include <numeric>
#include <mutex>
#include <optional>

#include "batch.h"
#include "kernels.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/vortex.h"
#include "sink.h"
#include "vortex/file_sink.h"
#include "vortex/publish.h"
#include "vortex/write.h"

namespace quixote::detail::vortex {
namespace {
// A scan feeding a sink can keep small decimals in private 4/8-byte storage.
// Vortex receives Arrow data, so widen those columns to decimal128 first.
Batch Publishable(const std::shared_ptr<QueryBudget>& budget, Batch batch) {
  const auto columns = Columns(batch);
  if (std::none_of(columns.begin(), columns.end(), [](const Column& c) { return c.value_width != 0; })) return batch;
  std::vector<uint32_t> rows(batch.num_rows());
  std::iota(rows.begin(), rows.end(), 0U);
  std::vector<Column> widened(columns.begin(), columns.end());
  for (std::size_t i = 0; i < widened.size(); ++i)
    if (widened[i].value_width) widened[i] = GatherColumn(budget, batch.schema().fields[i], columns[i], rows);
  return MakeBatch(budget, batch.schema(), batch.num_rows(), widened);
}

class Writer final : public QuerySink {
 public:
  Writer(const Schema& schema, const std::string& path, bool overwrite)
      : output_(path, overwrite), session_(SharedSession({})), sink_(*session_, output_.path(), schema) {}

  void Bind(std::shared_ptr<QueryBudget> budget) { budget_ = std::move(budget); }

  InvokeResult Prepare(QueryState& query, OutputState& output, std::size_t) override {
    InvokeResult result;
    {
      std::scoped_lock lock(mutex_, output.mutex);
      if (pending_) return InvokeResult::Waiting;
      if (output.batch) {
        pending_ = Publishable(budget_, std::move(*output.batch));
        output.batch.reset();
        result = InvokeResult::Ready;
      } else if (output.finished) {
        finished_ = true;
        result = InvokeResult::Finished;
      } else {
        return InvokeResult::Waiting;
      }
    }
    query.Wake();
    return result;
  }

  InvokeResult Write(QueryState& query, std::size_t index) override {
    std::lock_guard lock(mutex_);
    if (in_flight_) return InvokeResult::Waiting;
    if (pending_) {
      in_flight_ = true;
      query.StartIO(index, [this, &query, batch = std::move(*pending_)] {
        if (cancelled_) throw EngineError(ErrorCode::Cancelled, "Vortex write cancelled");
        sink_.Push(batch);
        Done(query);
      });
      pending_.reset();
      query.Wake();
      return InvokeResult::Waiting;
    }
    if (!finished_) return InvokeResult::Waiting;
    if (published_) return InvokeResult::Finished;
    in_flight_ = true;
    query.StartIO(index, [this, &query] {
      if (cancelled_) throw EngineError(ErrorCode::Cancelled, "Vortex write cancelled");
      sink_.Close();
      output_.Publish();
      {
        std::lock_guard done(mutex_);
        published_ = true;
      }
      Done(query);
    });
    return InvokeResult::Waiting;
  }

  void RequestCancel() noexcept override { cancelled_ = true; }

 private:
  void Done(QueryState& query) {
    {
      std::lock_guard lock(mutex_);
      in_flight_ = false;
    }
    query.Wake();
  }
  // Declared first so it is destroyed last: an aborted sink's file is removed.
  TemporaryPath output_;
  std::shared_ptr<const SessionHandle> session_;
  FileSink sink_;
  std::shared_ptr<QueryBudget> budget_;
  std::mutex mutex_;
  std::optional<Batch> pending_;
  bool finished_ = false, in_flight_ = false, published_ = false;
  std::atomic<bool> cancelled_{false};
};

}  // namespace

SinkExecution StartWrite(const Query& query, const std::string& path, VortexWriteOptions options,
                         ExecutionOptions execution) {
  const auto& schema = QueryAccess::OutputSchema(query);
  auto writer = std::make_shared<Writer>(schema, path, options.overwrite);
  return QueryAccess::StartSink(query, [writer](const Schema&, std::shared_ptr<QueryBudget> budget, std::size_t) {
    writer->Bind(std::move(budget));
    return writer;
  }, 1, execution);
}
}  // namespace quixote::detail::vortex

namespace quixote {
void WriteVortex(const Query& query, const std::string& path, VortexWriteOptions options, ExecutionOptions execution) {
  detail::vortex::StartWrite(query, path, options, execution).Finish();
}

QueryProfile WriteVortexWithProfile(const Query& query, const std::string& path, VortexWriteOptions options,
                                    ExecutionOptions execution) {
  execution.profile = true;
  return detail::vortex::StartWrite(query, path, options, execution).Finish().value();
}
}  // namespace quixote
