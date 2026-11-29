// SPDX-License-Identifier: Apache-2.0
#include "join.h"
#include "kernels_ext.h"
#include "swiss_table.h"
#include "utf8.h"
#include "vendor/arrow/bit_util.h"
#include <algorithm>
#include <array>
#include <cstring>

namespace quixote::detail {
namespace {
bool LeftOnly(JoinType type) {
  return type == JoinType::LeftSemi || type == JoinType::LeftAnti;
}

std::size_t KeyIndex(const Schema& schema, const std::string& name) {
  auto field = std::ranges::find(schema.fields, name, &Field::name);
  if (field == schema.fields.end()) throw EngineError(ErrorCode::Invalid, "unknown join key: " + name);
  return field - schema.fields.begin();
}

// A lookup covers one SwissTable minibatch. Duplicate expansion can span
// arbitrarily many invocations without increasing the per-context workspace.
constexpr uint32_t kLookup = 1024;
constexpr uint32_t kPairs = 4096;
constexpr uint32_t missing = UINT32_MAX;
bool Valid(const Column& col, uint32_t row) {
  return !col.validity.size() || bits::GetBit(
      reinterpret_cast<const uint8_t*>(col.validity.data()), col.offset + row);
}

template<class T> T Read(const Column& col, uint32_t row) {
  T result;
  std::memcpy(&result, col.values.data() + (col.offset + row) * sizeof(T), sizeof(T));
  return result;
}
Int128 KeyValue(Type type, const Column& col, uint32_t row) {
  switch (type.id()) {
    case TypeId::Boolean: return bits::GetBit(
        reinterpret_cast<const uint8_t*>(col.values.data()), col.offset + row);
    case TypeId::Utf8: break;  // Compared directly in the retained batch.
    case TypeId::Float64: return FloatKey(Read<double>(col, row));
    case TypeId::Int32:
    case TypeId::Date32: return Read<int32_t>(col, row);
    case TypeId::Int64: return Read<int64_t>(col, row);
    case TypeId::Decimal128:
      if (col.value_width == 4) return Read<int32_t>(col, row);
      if (col.value_width == 8) return Read<int64_t>(col, row);
      return Read<Int128>(col, row);
  }
  throw EngineError(ErrorCode::Type, "unsupported join key type");
}
uint64_t Mix(uint64_t word) {
  word ^= word >> 30;
  word *= UINT64_C(0xbf58476d1ce4e5b9);
  word ^= word >> 27;
  word *= UINT64_C(0x94d049bb133111eb);
  return word ^ (word >> 31);
}

struct Lookup {
  explicit Lookup(std::pmr::memory_resource* r) : workspace(r, 64 * 1024) {}
  swiss_util::TempVectorStack workspace;
  std::array<uint32_t, kLookup> hashes, groups;
  std::array<uint8_t, kLookup> slots, valid;
  std::array<uint8_t, kLookup / 8> matches;
  std::array<uint16_t, kLookup> absent;
};

struct Row { uint32_t batch, offset, next = missing; };
struct Chain { uint32_t first, last; };
struct Pair { uint32_t left, right; };

class BuildStore {
 public:
  BuildStore(const JoinPlan& plan, std::pmr::memory_resource* r)
      : plan_(plan), batches_(r), rows_(r), chains_(r), index_(r) {}

  void Append(Batch batch, Lookup& scratch, QueryState& query) {
    if (batch.num_rows() > missing - rows_.size() || batches_.size() >= missing)
      throw EngineError(ErrorCode::ResourceLimit, "right join input has too many rows or batches");
    const auto base = static_cast<uint32_t>(rows_.size());
    const auto which = static_cast<uint32_t>(batches_.size());
    // Imported buffers normally remain caller-owned. Retain variable-width build
    // keys inside the working budget, reusing keys produced by this query.
    std::pmr::vector<Column> owned(batches_.get_allocator().resource());
    const auto budget = query.budget();
    for (auto key : plan_.right_keys) {
      if (batch.schema().fields[key].type != Type::Utf8) continue;
      const auto& col = owned.empty() ? Columns(batch)[key] : owned[key];
      if (col.values.ChargedTo(*budget) && col.offsets.ChargedTo(*budget) &&
          col.validity.ChargedTo(*budget)) continue;
      if (owned.empty()) owned.assign(Columns(batch).begin(), Columns(batch).end());
      owned[key] = MakeStrings(budget, batch.num_rows(), [&](size_t row) { return StringAt(col, row); });
    }
    if (!owned.empty()) batch = MakeSinkBatch(budget, batch.schema(), batch.num_rows(), owned);
    batches_.push_back(batch);
    for (uint32_t row = 0; row < batch.num_rows(); ++row) rows_.push_back({which, row});
    if (plan_.type == JoinType::Cross) return;
    for (uint32_t start = 0; start < batch.num_rows(); start += kLookup) {
      if (query.IsTerminal()) return;
      const auto count = std::min<uint32_t>(kLookup, batch.num_rows() - start);
      KeyBatch keys{*this, batch, plan_.right_keys, start, base + start, &chains_};
      Find(keys, count, scratch);
      uint32_t absent = 0;
      for (uint32_t i = 0; i < count; ++i)
        if (scratch.valid[i] && !swiss_util::GetBit(scratch.matches.data(), i))
          scratch.absent[absent++] = i;
      index_.map_new_keys(absent, scratch.absent.data(), scratch.hashes.data(), scratch.groups.data(),
          &scratch.workspace, Compare, [](int n, const uint16_t* selection, void* opaque) {
            auto& keys = *static_cast<KeyBatch*>(opaque);
            for (int j = 0; j < n; ++j)
              keys.new_groups->push_back({keys.base + selection[j], missing});
          }, &keys);
      for (uint32_t i = 0; i < count; ++i) {
        if (!scratch.valid[i]) continue;
        auto& chain = chains_[scratch.groups[i]];
        const auto row = base + start + i;
        if (chain.last == missing) chain.first = row;
        else rows_[chain.last].next = row;
        chain.last = row;
      }
    }
  }

  void Probe(const Batch& batch, uint32_t start, uint32_t count, Lookup& scratch) const {
    if (plan_.type == JoinType::Cross) {
      std::fill_n(scratch.groups.begin(), count, rows_.empty() ? missing : 0u);
      return;
    }
    KeyBatch keys{*this, batch, plan_.left_keys, start};
    Find(keys, count, scratch);
    for (uint32_t i = 0; i < count; ++i)
      scratch.groups[i] = scratch.valid[i] && swiss_util::GetBit(scratch.matches.data(), i)
          ? chains_[scratch.groups[i]].first : missing;
  }

  uint32_t Next(uint32_t row) const {
    if (plan_.type == JoinType::Cross) return row + 1 < rows_.size() ? row + 1 : missing;
    return rows_[row].next;
  }

  Batch Gather(const std::shared_ptr<QueryBudget>& budget, BudgetResource& resource,
               const Schema& schema, const Batch& left, std::span<const Pair> pairs) const {
    std::pmr::vector<Column> columns(&resource);
    const auto nleft = left.schema().fields.size();
    for (std::size_t c = 0; c < schema.fields.size(); ++c) {
      const auto& field = schema.fields[c];
      if (field.type == Type::Utf8) {
        columns.push_back(MakeStrings(budget, pairs.size(), [&](std::size_t i) -> StringValue {
          const auto pair = pairs[i];
          if (c < nleft) return StringAt(Columns(left)[c], pair.left);
          if (pair.right == missing) return std::nullopt;
          const auto& row = rows_[pair.right];
          return StringAt(Columns(batches_[row.batch])[c - nleft], row.offset);
        }));
        continue;
      }
      const auto width = ValueBitWidth(field.type) / 8;
      const auto bitmap = (pairs.size() + 7) / 8;
      auto values = MutableBuffer::Allocate(budget, width ? width * pairs.size() : bitmap);
      std::memset(values.data(), 0, values.size());
      MutableBuffer valid;
      if (field.nullable) {
        valid = MutableBuffer::Allocate(budget, bitmap);
        std::memset(valid.data(), 0, bitmap);
      }
      for (std::size_t i = 0; i < pairs.size(); ++i) {
        const auto pair = pairs[i];
        if (c >= nleft && pair.right == missing) continue;
        const auto& col = c < nleft ? Columns(left)[c] :
            Columns(batches_[rows_[pair.right].batch])[c - nleft];
        const auto row = c < nleft ? pair.left : rows_[pair.right].offset;
        if (!Valid(col, row)) continue;
        const auto mask = std::byte(1u << (i % 8));
        if (field.nullable) valid.data()[i / 8] |= mask;
        if (!width) {
          if (KeyValue(field.type, col, row)) values.data()[i / 8] |= mask;
        } else if (col.value_width) {
          const auto value = KeyValue(field.type, col, row);
          std::memcpy(values.data() + i * width, &value, width);
        } else {
          std::memcpy(values.data() + i * width, col.values.data() + (col.offset + row) * width, width);
        }
      }
      columns.push_back({std::move(values).Freeze(), std::move(valid).Freeze()});
    }
    return MakeBatch(budget, schema, pairs.size(), columns);
  }

 private:
  struct KeyBatch {
    const BuildStore& store;
    const Batch& input;
    const std::vector<std::size_t>& keys;
    uint32_t start, base = 0;
    std::pmr::vector<Chain>* new_groups = nullptr;
  };
  static void Compare(int n, const uint16_t* selection, const uint32_t* groups,
                      uint32_t* mismatches, uint16_t* out, void* opaque) {
    const auto& keys = *static_cast<KeyBatch*>(opaque);
    const auto& store = keys.store;
    *mismatches = 0;
    for (int i = 0; i < n; ++i) {
      const uint16_t lane = selection ? selection[i] : i;
      const auto& ref = store.rows_[store.chains_[groups[lane]].first];
      for (std::size_t k = 0; k < keys.keys.size(); ++k) {
        const auto c = keys.keys[k];
        const auto& a = Columns(keys.input)[c];
        const auto& b = Columns(store.batches_[ref.batch])[store.plan_.right_keys[k]];
        const auto type = keys.input.schema().fields[c].type;
        if (!Valid(a, keys.start + lane) ||
            (type == Type::Utf8 ? StringAt(a, keys.start + lane) != StringAt(b, ref.offset) :
             KeyValue(type, a, keys.start + lane) != KeyValue(type, b, ref.offset))) {
          out[(*mismatches)++] = lane;
          break;
        }
      }
    }
  }
  void Find(KeyBatch& input, uint32_t count, Lookup& s) const {
    const auto& batch = input.input;
    const auto start = input.start;
    for (uint32_t i = 0; i < count; ++i) {
      uint64_t hash = 0;
      s.valid[i] = true;
      for (auto key : input.keys) {
        const auto& col = Columns(batch)[key];
        if (!Valid(col, start + i)) { s.valid[i] = false; break; }
        const auto type = batch.schema().fields[key].type;
        const UInt128 value = type == Type::Utf8
            ? std::hash<std::string_view>{}(*StringAt(col, start + i))
            : static_cast<UInt128>(KeyValue(type, col, start + i));
        hash = Mix(hash + UINT64_C(0x9e3779b97f4a7c15) + static_cast<uint64_t>(value));
        if (type.id() == TypeId::Decimal128)
          hash = Mix(hash + static_cast<uint64_t>(value >> 64));
      }
      s.hashes[i] = static_cast<uint32_t>(hash);
    }
    index_.early_filter(count, s.hashes.data(), s.matches.data(), s.slots.data());
    index_.find(count, s.hashes.data(), s.matches.data(), s.slots.data(), s.groups.data(),
                &s.workspace, Compare, &input);
  }

  const JoinPlan& plan_;
  std::pmr::vector<Batch> batches_;
  std::pmr::vector<Row> rows_;
  std::pmr::vector<Chain> chains_;
  SwissTable index_;
};

struct ProbeContext {
  explicit ProbeContext(BudgetResource* r)
      : lookup(r), candidates(r), result(r), selection(r), scratch(r) {}
  Lookup lookup;
  std::pmr::vector<Pair> candidates, result;
  std::pmr::vector<uint32_t> selection;
  KernelScratch scratch;
  std::optional<Batch> left, pending;
  uint64_t ordinal = 0;
  uint32_t begin = 0, count = 0, lane = 0, next = missing;
  bool matched = false;
};

class JoinState {
 public:
  JoinState(std::shared_ptr<BudgetResource> resource, std::shared_ptr<QueryBudget> budget,
            const JoinPlan& plan, std::size_t contexts)
      : resource_(std::move(resource)), budget_(std::move(budget)), plan_(plan),
        store_(plan, resource_.get()), locals_(contexts, resource_.get()) {}

  InvokeResult Invoke(QueryState& query, std::size_t index, OutputState& left, OutputState& right,
                      OutputState& output, std::atomic<bool>& built) {
    // Only context zero mutates the build side. Publishing built releases the
    // index to all probe contexts and enables the left subtree.
    if (!built) {
      if (index) return InvokeResult::Waiting;
      std::optional<Batch> batch;
      {
        std::lock_guard lock(right.mutex);
        batch.swap(right.batch);
        if (!batch && !right.finished) return InvokeResult::Waiting;
      }
      if (batch) store_.Append(std::move(*batch), Local(0).lookup, query);
      else built = true;
      query.Wake();
      return InvokeResult::Ready;
    }
    auto& local = Local(index);
    {
      std::lock_guard lock(mutex_);
      if (local.left && (local.pending || local.lane == local.count)) {
        // This context owns the range until its turn to publish. Advancing
        // publish_ wakes it, provided it hasn't started an unrelated read.
        if (local.ordinal != publish_) return InvokeResult::OutputBlocked;
        if (local.pending) {
          std::lock_guard out(output.mutex);
          if (output.batch) return InvokeResult::OutputBlocked;
          output.batch.swap(local.pending);
          output.Notify();
        }
        if (local.lane == local.count) { local.left.reset(); ++publish_; }
        query.Wake();
        return InvokeResult::Ready;
      }
      if (!local.left) {
        if (!current_) {
          std::lock_guard in(left.mutex);
          current_.swap(left.batch);
          if (!current_) {
            if (!left.finished || publish_ != assigned_) return InvokeResult::Waiting;
            std::lock_guard out(output.mutex);
            output.finished = true;
            output.Notify();
            return InvokeResult::Finished;
          }
          position_ = 0;
          query.Wake();
        }
        local.ordinal = assigned_++;
        local.left = current_;
        local.begin = position_;
        local.count = std::min<uint32_t>(kLookup, current_->num_rows() - position_);
        position_ += local.count;
        if (position_ == current_->num_rows()) current_.reset();
        local.lane = 0;
        local.matched = false;
        local.next = missing;
      }
    }
    if (local.count && local.lane == 0 && local.next == missing) {
      store_.Probe(*local.left, local.begin, local.count, local.lookup);
      local.next = local.lookup.groups[0];
    }
    Expand(local);
    return InvokeResult::Ready;
  }

 private:
  ProbeContext& Local(std::size_t i) {
    if (!locals_[i]) locals_[i] = std::allocate_shared<ProbeContext>(
        ResourceAllocator<ProbeContext>(resource_), resource_.get());
    return *locals_[i];
  }

  void Expand(ProbeContext& p) {
    auto& candidates = p.candidates;
    candidates.clear();
    p.result.clear();
    const auto first = p.lane;
    // The cursor advances over at most one minibatch of left rows and kPairs
    // matching build rows. Resume a long duplicate chain at its saved link.
    while (p.lane < p.count && candidates.size() < kPairs) {
      if (p.next != missing) {
        candidates.push_back({p.begin + p.lane, p.next});
        p.next = LeftOnly(plan_.type) && !plan_.filter ? missing : store_.Next(p.next);
      }
      if (p.next == missing) {
        ++p.lane;
        if (p.lane < p.count) p.next = p.lookup.groups[p.lane];
      }
    }
    std::span<const uint32_t> selected;
    if (plan_.filter && !candidates.empty()) {
      auto batch = store_.Gather(budget_, *resource_, plan_.combined, *p.left, candidates);
      selected = SelectRows(p.scratch, *plan_.filter, Columns(batch), 0, candidates.size(), p.selection);
    }
    std::size_t i = 0, selected_at = 0;
    for (auto lane = first; lane < p.count && lane <= p.lane; ++lane) {
      const auto row = p.begin + lane;
      while (i < candidates.size() && candidates[i].left == row) {
        if (!plan_.filter || (selected_at < selected.size() && selected[selected_at] == i)) {
          ++selected_at;
          p.matched = true;
          if (!LeftOnly(plan_.type)) p.result.push_back(candidates[i]);
        }
        ++i;
      }
      if (lane == p.lane) {
        if (!p.matched || !LeftOnly(plan_.type)) break;
        // A match settles a semi/anti row even if its chain continues.
        ++p.lane;
        if (p.lane < p.count) p.next = p.lookup.groups[p.lane];
      }
      if ((p.matched && plan_.type == JoinType::LeftSemi) ||
          (!p.matched && (plan_.type == JoinType::Left || plan_.type == JoinType::LeftAnti)))
        p.result.push_back({row, missing});
      p.matched = false;
    }
    if (!p.result.empty()) p.pending = store_.Gather(budget_, *resource_, plan_.schema, *p.left, p.result);
  }

  std::shared_ptr<BudgetResource> resource_;
  std::shared_ptr<QueryBudget> budget_;
  const JoinPlan& plan_;
  BuildStore store_;
  std::pmr::vector<std::shared_ptr<ProbeContext>> locals_;
  std::mutex mutex_;
  std::optional<Batch> current_;
  uint32_t position_ = 0;
  uint64_t assigned_ = 0, publish_ = 0;
};
}  // namespace

std::shared_ptr<const JoinPlan> BindJoin(JoinChild left, JoinChild right,
    const std::vector<std::string>& left_keys, const std::vector<std::string>& right_keys,
    JoinType type, const std::optional<Expr>& filter, const std::string& suffix) {
  if (type > JoinType::Cross || left_keys.size() != right_keys.size() ||
      left_keys.empty() != (type == JoinType::Cross))
    throw EngineError(ErrorCode::Invalid, "join type and key counts are incompatible");
  auto plan = std::make_shared<JoinPlan>(std::move(left), std::move(right), type);
  const auto& a = plan->left.plan->schema;
  const auto& b = plan->right.plan->schema;
  for (std::size_t i = 0; i < left_keys.size(); ++i) {
    auto x = KeyIndex(a, left_keys[i]), y = KeyIndex(b, right_keys[i]);
    if (a.fields[x].type != b.fields[y].type)
      throw EngineError(ErrorCode::Invalid, "join key types must match");
    plan->left_keys.push_back(x);
    plan->right_keys.push_back(y);
  }
  if (LeftOnly(type) && !filter) {
    plan->schema = a;
    return plan;
  }
  plan->combined = a;
  for (auto field : b.fields) {
    if (std::ranges::find(a.fields, field.name, &Field::name) != a.fields.end()) field.name += suffix;
    if (type == JoinType::Left) field.nullable = true;
    plan->combined.fields.push_back(std::move(field));
  }
  auto combined = BindInput(plan->combined);
  if (filter) plan->filter = BindFilter(combined, *filter);
  plan->schema = LeftOnly(type) ? a : plan->combined;
  return plan;
}

Invocation MakeJoinPipeline(std::shared_ptr<const JoinPlan> plan, std::shared_ptr<OutputState> left,
    std::shared_ptr<OutputState> right, std::shared_ptr<OutputState> output,
    std::shared_ptr<std::atomic<bool>> built, std::size_t contexts) {
  struct Lazy { std::once_flag init; std::shared_ptr<JoinState> state; };
  return [=, lazy = std::make_shared<Lazy>()](QueryState& query, std::size_t index) {
    std::call_once(lazy->init, [&] {
      auto r = std::make_shared<BudgetResource>(query.budget());
      lazy->state = std::allocate_shared<JoinState>(ResourceAllocator<JoinState>(r),
          r, query.budget(), *plan, contexts);
    });
    return lazy->state->Invoke(query, index, *left, *right, *output, *built);
  };
}
}  // namespace quixote::detail
