// SPDX-License-Identifier: Apache-2.0
#include "shared_subplan.h"
#include "scan_predicate.h"
#include <algorithm>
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

uint64_t InputRowsNeeded(const QueryData& node, uint64_t output_rows) {
  if (node.right || !node.left) return UINT64_MAX;
  if (node.plan->row_limit) return std::min(output_rows, *node.plan->row_limit);
  if (output_rows == UINT64_MAX) return UINT64_MAX;
  // Bind just this operator to its parent's output schema. The fused plan
  // can contain a copy of the parent's filter, sort or reduction as well.
  const auto local = node.bind(BindInput(node.left->plan->schema));
  for (auto stage = &local; stage; stage = stage->upstream.get()) {
    if (!stage->predicates.empty() || stage->aggregate || !stage->order.empty() || stage->window)
      return UINT64_MAX;
  }
  return output_rows;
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
    uses_.at(order_.back()).rows_needed = UINT64_MAX;
    for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
      const auto& node = **it;
      auto& use = uses_.at(&node);
      // A stream admits only one reader. Replay its common projection when safe,
      // or the source itself when consumers have pruned different expressions.
      const bool replay_stream = node.input->source && (!node.left || use.needs_values);
      const bool reuse_work = !streaming_limit && !use.probe && use.needs_values && HasSharedWork(node);
      use.share = use.readers > 1 && (replay_stream || reuse_work);
      if (!use.readers || node.plan->row_limit == 0) continue;
      // Projections preserve row counts. If every reader stops after a prefix,
      // replay only the largest requested prefix, even for an unbounded stream.
      const auto input_rows = InputRowsNeeded(node, use.rows_needed);
      for (const auto* input : {node.left.get(), node.right.get()}) {
        if (!input) continue;
        auto& upstream = uses_.at(input);
        upstream.rows_needed = std::max(upstream.rows_needed, input_rows);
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
        if (use.rows_needed < plan.row_limit.value_or(UINT64_MAX))
          result.plan = std::make_shared<BoundPlan>(BindLimit(*result.plan, use.rows_needed));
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
    uint64_t rows_needed = 0;
    bool needs_values = false, share = false, probe = false;
    JoinChild result;
  };
  std::unordered_map<const QueryData*, Use> uses_;
  std::vector<const QueryData*> order_;
};
}  // namespace

PreparedPipeline PrepareQuery(const QueryData& data, std::shared_ptr<OutputState> output,
                              bool collect, size_t contexts, uint64_t limit) {
  if (data.input->join) {
    SharedPlanner planner;
    planner.Visit(data);
    if (planner.has_repeated_node) {
      auto root = planner.Build();
      if (!planner.producers.empty())
        return MakePipeline(ReuseGroupedProbePages(root.input), root.plan, std::move(output), collect, contexts, limit,
                            planner.producers);
    }
  }
  return MakePipeline(ReuseGroupedProbePages(data.input), data.plan, std::move(output), collect, contexts, limit);
}
}  // namespace quixote::detail
