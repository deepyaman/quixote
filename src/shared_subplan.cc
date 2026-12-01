// SPDX-License-Identifier: Apache-2.0
#include "shared_subplan.h"
#include "scan_predicate.h"
#include <algorithm>
#include <deque>
#include <numeric>
#include <unordered_map>

namespace quixote::detail {
std::shared_ptr<QueryData> QueryData::Derive(std::shared_ptr<const QueryData> parent, BindUnary bind) {
  auto plan = std::make_shared<BoundPlan>(bind(*parent->plan));
  return std::make_shared<QueryData>(parent->binding, parent->input, std::move(plan),
                                     parent, nullptr, std::move(bind));
}

Batch OwnSharedBuffers(const std::shared_ptr<QueryBudget>& budget, BudgetResource* resource, Batch batch) {
  // A projected column can still borrow an arbitrarily large caller buffer.
  // Retain only the visible rows and charge those bytes to this query.
  const auto columns = Columns(batch);
  std::pmr::vector<Column> owned(resource);
  std::pmr::vector<uint32_t> rows(resource);
  for (size_t i = 0; i < columns.size(); ++i) {
    const auto& c = columns[i];
    if (c.values.ChargedTo(*budget) && c.validity.ChargedTo(*budget) && c.offsets.ChargedTo(*budget)) continue;
    if (owned.empty()) {
      owned.assign(columns.begin(), columns.end());
      rows.resize(batch.num_rows());
      std::iota(rows.begin(), rows.end(), 0U);
    }
    owned[i] = GatherColumn(budget, batch.schema().fields[i], c, rows, true);
  }
  if (owned.empty()) return batch;
  return MakeSinkBatch(budget, batch.schema(), batch.num_rows(), owned);
}

namespace {
// A grouped build has finished its probe scan before the outer join opens
// its own probe. Keep both filters and projections intact: a payload needed
// only after grouping may contain a bad page the outer scan would skip.
std::shared_ptr<Input> ReuseGroupedProbePages(const std::shared_ptr<Input>& input) {
  const auto& outer = input->join;
  if (!outer || !outer->left.input->scan || outer->left.plan->upstream ||
      !outer->right.plan->aggregate || outer->right.plan->keys.empty()) return input;
  const auto& inner = outer->right.input->join;
  if (!inner || !inner->left.input->scan) return input;
  const auto& aggregate = *outer->right.plan;
  const bool complete_semi_probe = outer->type == JoinType::Inner && inner->type == JoinType::LeftSemi &&
      !aggregate.upstream && !inner->filter && !inner->left.plan->upstream &&
      !inner->left.plan->aggregate && !inner->left.plan->row_limit &&
      inner->left.plan->order.empty() && !outer->left.plan->aggregate &&
      !outer->left.plan->row_limit && outer->left.plan->order.empty();
  auto [writer, reader] = inner->left.input->scan->ReusePagesWith(*outer->left.input->scan,
                                                                 complete_semi_probe);
  if (!writer) return input;
  auto build = std::make_shared<JoinPlan>(*inner);
  build->left.input = std::make_shared<Input>(std::move(writer));
  auto join = std::make_shared<JoinPlan>(*outer);
  join->right.input = std::make_shared<Input>(build->schema, build);
  join->left.input = std::make_shared<Input>(std::move(reader));
  return std::make_shared<Input>(join->schema, join);
}

bool HasSharedWork(const QueryData& node) {
  if (node.input->join) return true;
  for (auto stage = node.plan.get(); stage; stage = stage->upstream.get()) {
    if (stage->window || stage->aggregate || !stage->predicates.empty() || !stage->order.empty() ||
        std::ranges::any_of(stage->values, [](const auto& e) { return e->op != Op::Column; }))
      return true;
  }
  return false;
}

// An unfused consumer needs every value. A fused aggregate may require
// computed values too, e.g. SUM(price * quantity). Do not evaluate a
// throwing expression that both branches pruned or guarded by a filter.
bool NeedsValues(const QueryData& parent, const QueryData& child) {
  if (parent.right || child.plan->aggregate || !child.plan->order.empty()) return true;
  const auto& next = *parent.plan;
  const bool reduces_rows = next.aggregate && next.predicates == child.plan->predicates;
  if (!next.row_limit && !reduces_rows && !std::ranges::all_of(child.plan->predicates,
      [](const auto& e) { return IsNonThrowingScanExpr(*e); })) return false;
  // Materializing a fused file scan can decode columns its consumers prune.
  // Even a plain column reference can fail when its Parquet page is corrupt.
  const bool reads_file = child.input->scan && !child.plan->upstream;
  return std::ranges::all_of(child.plan->values, [&](const auto& expr) {
    if (!reads_file && IsNonThrowingScanExpr(*expr)) return true;
    if (!reduces_rows) return false;
    if (std::ranges::find(next.keys, expr) != next.keys.end()) return true;
    // A fused Count can read validity without evaluating the arithmetic.
    return std::ranges::any_of(next.values, [&](const auto& value) {
      return value->left == expr && (value->op != Op::Count || IsNonThrowingScanExpr(*expr));
    });
  });
}

class SharedPlanner {
 public:
  void Visit(const QueryData& node) {
    if (!uses_.try_emplace(&node).second) {
      has_repeated_node = true;
      return;
    }
    // A streaming limit may stop its inputs before their first read, or
    // after a prefix of an unbounded stream. Keep those pipelines pull-based.
    if (node.plan->row_limit &&
        (!*node.plan->row_limit || !node.left || node.left->plan->order.empty()))
      streaming_limit = true;
    if (node.left) Visit(*node.left);
    if (node.right) Visit(*node.right);
    if (node.right && node.left->input->scan && !node.left->plan->upstream &&
        !node.left->plan->aggregate && (node.input->join->type == JoinType::Inner ||
        node.input->join->type == JoinType::LeftSemi)) {
      // A keyed probe may use a different filter in each branch. Preserve
      // access to Parquet even if the common prefix contains a projection.
      for (auto probe = node.left.get(); probe; probe = probe->left.get())
        uses_.at(probe).probe = true;
    }
    order_.push_back(&node);
  }

  JoinChild Build() {
    // Visit consumers first. A materialized producer reads each input once,
    // while a fused node passes all of its readers through to its inputs.
    uses_.at(order_.back()).readers = 1;
    for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
      const auto& node = **it;
      auto& use = uses_.at(&node);
      // A reduction consumes the stream in full. Reuse its result so a second
      // consumer doesn't have to retain and replay the reduction's raw input.
      use.share = use.readers > 1 && (!node.input->source || node.plan->aggregate) && !streaming_limit &&
                  !use.probe && use.needs_values && HasSharedWork(node);
      if (!use.readers || node.plan->row_limit == 0) continue;
      for (const auto* input : {node.left.get(), node.right.get()}) {
        if (!input) continue;
        auto& upstream = uses_.at(input);
        upstream.readers = std::min(2, upstream.readers + (use.share ? 1 : use.readers));
        upstream.needs_values = upstream.needs_values || NeedsValues(node, *input);
      }
    }
    for (const auto* node : order_) {
      auto& use = uses_.at(node);
      JoinChild result{node->input, node->plan};
      if (node->right) {
        auto left = uses_.at(node->left.get()).result;
        auto right = uses_.at(node->right.get()).result;
        if (left.input != node->left->input || right.input != node->right->input) {
          auto join = std::make_shared<JoinPlan>(*node->input->join);
          join->left = std::move(left);
          join->right = std::move(right);
          result.input = std::make_shared<Input>(join->schema, std::move(join));
        }
      } else if (node->left) {
        const auto& parent = uses_.at(node->left.get()).result;
        result.input = parent.input;
        if (parent.plan != node->left->plan)
          result.plan = std::make_shared<BoundPlan>(node->bind(*parent.plan));
      }
      const auto& plan = *node->plan;
      if (use.share) {
        auto shared = std::make_shared<SharedResult>();
        shared->output->internal_sink = true;
        producers.push_back({result.input, result.plan, shared});
        result = {std::make_shared<Input>(plan.schema, shared),
                  std::make_shared<BoundPlan>(BindInput(plan.schema))};
      }
      use.result = std::move(result);
    }
    return uses_.at(order_.back()).result;
  }
  bool streaming_limit = false, has_repeated_node = false;
  std::vector<SharedProducer> producers;
 private:
  struct Use {
    int readers = 0;
    bool needs_values = false, share = false, probe = false;
    JoinChild result;
  };
  std::unordered_map<const QueryData*, Use> uses_;
  std::vector<const QueryData*> order_;
};

// Readers share a prefix of sealed batches. Release the mutex during a foreign
// pull so a sibling can consume cached batches and cancellation can interrupt I/O.
class ReplaySource {
 public:
  ReplaySource(std::shared_ptr<BatchSource> source, size_t readers)
      : input(std::move(source)), cursors_(readers, 0) {}
  ~ReplaySource() { Cancel(); }

  std::optional<Batch> Next(size_t reader) {
    std::unique_lock lock(mutex_);
    auto& cursor = cursors_[reader];
    auto cached = [&] { return cache_ && cursor - first_ < cache_->batches.size(); };
    ready_.wait(lock, [&] { return cursor == stopped || !pulling_ || cached(); });
    if (cursor == stopped) return {};
    if (!cached()) {
      if (!error_ && !eof_) Pull(lock);
      if (error_) std::rethrow_exception(error_);
      if (cursor == stopped) return {};
      if (eof_) {
        cursor = stopped;
        EvictConsumed();
        return {};
      }
    }
    auto batch = cache_->batches[cursor - first_];
    if (cursor++ == first_) EvictConsumed();
    return batch;
  }

  void StopReader(size_t reader) noexcept {
    {
      std::lock_guard lock(mutex_);
      if (cursors_[reader] == stopped) return;
      cursors_[reader] = stopped;
      ready_.notify_all();
      if (!EvictConsumed()) return;
    }
    Cancel();
  }
  void Cancel() noexcept {
    {
      std::lock_guard lock(mutex_);
      if (cancelled_) return;
      cancelled_ = true;
      std::ranges::fill(cursors_, stopped);
      EvictConsumed();
      ready_.notify_all();
      if (!claimed_ || eof_) return;
    }
    input.source->RequestCancel();
  }
  Input input;
  std::shared_ptr<QueryBudget> budget;
 private:
  struct Cache {
    explicit Cache(const std::shared_ptr<QueryBudget>& budget) : resource(budget), batches(&resource) {}
    BudgetResource resource;
    std::pmr::deque<Batch> batches;
  };
  void Pull(std::unique_lock<std::mutex>& lock) {
    try {
      if (!claimed_) {
        cache_.emplace(budget);
        claimed_ = input.ClaimSource();
        if (!claimed_) throw EngineError(ErrorCode::Invalid, "stream input has already been executed");
      }
      pulling_ = true;
      lock.unlock();
      auto next = input.source->Next();
      if (next) {
        if (next->schema() != input.schema) throw EngineError(ErrorCode::Type, "source batch schema changed");
        auto imported = ImportBatch(budget, &cache_->resource, *next);
        next = OwnSharedBuffers(budget, &cache_->resource, std::move(imported));
      }
      lock.lock();
      if (!next) eof_ = true;
      else if (!cancelled_) cache_->batches.push_back(*next);
    } catch (...) {
      if (!lock.owns_lock()) lock.lock();
      error_ = std::current_exception();
    }
    pulling_ = false;
    ready_.notify_all();
  }
  // Under the mutex. Unstarted readers pin batch zero. Stopped readers
  // sort after every live cursor and no longer pin any batches.
  bool EvictConsumed() noexcept {
    const size_t oldest = std::ranges::min(cursors_);
    while (cache_ && !cache_->batches.empty() && first_ < oldest) {
      cache_->batches.pop_front();
      ++first_;
    }
    return oldest == stopped;
  }
  static constexpr size_t stopped = SIZE_MAX;
  std::optional<Cache> cache_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::vector<size_t> cursors_;
  size_t first_ = 0;
  bool claimed_ = false, cancelled_ = false, pulling_ = false, eof_ = false;
  std::exception_ptr error_;
};

class ReplayReader final : public BatchSource {
 public:
  ReplayReader(std::shared_ptr<ReplaySource> source, size_t reader)
      : source_(std::move(source)), reader_(reader) {}
  ~ReplayReader() override { RequestCancel(); }
  const Schema& schema() const override { return source_->input.schema; }
  std::optional<Batch> Next() override { return source_->Next(reader_); }
  void RequestCancel() noexcept override { source_->StopReader(reader_); }
 private:
  std::shared_ptr<ReplaySource> source_;
  size_t reader_;
};

// Keep one physical Input per occurrence of a stream. A shared JoinPlan can
// appear more than once, with different readers at its leaves each time.
using StreamScans = std::unordered_map<BatchSource*, std::vector<std::shared_ptr<Input>>>;
std::shared_ptr<Input> CollectStreams(const std::shared_ptr<Input>& input, StreamScans& scans) {
  if (input->source) {
    auto scan = std::make_shared<Input>(input->source);
    scans[input->source.get()].push_back(scan);
    return scan;
  }
  if (!input->join) return input;
  const auto& join = *input->join;
  auto left = CollectStreams(join.left.input, scans);
  auto right = CollectStreams(join.right.input, scans);
  if (left == join.left.input && right == join.right.input) return input;
  auto copy = std::make_shared<JoinPlan>(join);
  copy->left.input = std::move(left);
  copy->right.input = std::move(right);
  return std::make_shared<Input>(input->schema, std::move(copy));
}
}  // namespace

bool IsReplayReader(const BatchSource* source) { return dynamic_cast<const ReplayReader*>(source) != nullptr; }

PreparedPipeline PrepareQuery(const QueryData& data, std::shared_ptr<OutputState> output,
                              bool collect, size_t contexts, uint64_t limit) {
  if (!data.input->join) return MakePipeline(data.input, data.plan, std::move(output), collect, contexts, limit);

  SharedPlanner planner;
  planner.Visit(data);
  auto root = planner.has_repeated_node ? planner.Build() : JoinChild{data.input, data.plan};
  StreamScans scans;
  root.input = CollectStreams(root.input, scans);
  for (auto& producer : planner.producers) producer.input = CollectStreams(producer.input, scans);

  std::vector<std::shared_ptr<ReplaySource>> sources;
  for (const auto& [_, readers] : scans) {
    if (readers.size() < 2) continue;
    auto state = std::make_shared<ReplaySource>(readers.front()->source, readers.size());
    for (size_t i = 0; i < readers.size(); ++i)
      readers[i]->source = std::make_shared<ReplayReader>(state, i);
    sources.push_back(std::move(state));
  }
  auto pipeline = MakePipeline(ReuseGroupedProbePages(root.input), root.plan, std::move(output),
                               collect, contexts, limit, planner.producers);
  if (sources.empty()) return pipeline;
  auto init = std::make_shared<std::once_flag>();
  pipeline.invoke = [invoke = std::move(pipeline.invoke), sources, init](QueryState& query, size_t index) {
    std::call_once(*init, [&] {
      for (const auto& source : sources) source->budget = query.budget();
    });
    return invoke(query, index);
  };
  pipeline.cancel_sources = [cancel = std::move(pipeline.cancel_sources), sources = std::move(sources)] {
    for (const auto& source : sources) source->Cancel();
    cancel();
  };
  return pipeline;
}
}  // namespace quixote::detail
