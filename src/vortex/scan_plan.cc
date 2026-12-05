// SPDX-License-Identifier: MIT
#include "vortex/scan_plan.h"

#include <algorithm>
#include <atomic>
#include <mutex>

#include "batch.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/vortex.h"
#include "runtime.h"
#include "sql/catalog.h"
#include "vortex/pushdown.h"
#include "vortex/source.h"

namespace quixote::detail::vortex {
// Opened files shared by every plan and execution built from them.
struct VortexFiles {
  std::shared_ptr<const SessionHandle> session;  // See SharedSession.
  std::vector<std::string> paths;  // Literal, normalized paths.
  std::vector<FileSource> sources;
  std::vector<uint64_t> base;  // Source ordinal of each file's first row.
  Schema schema;               // Selected fields in output order.
};

namespace {
using Files = VortexFiles;

// A unit of reading: a row range of one file, or a slice of explicit positions
// in it. Ordinals continue from `ordinal`.
struct Granule {
  std::size_t file;
  uint64_t begin, end;
  uint64_t ordinal;
  std::shared_ptr<const std::vector<uint64_t>> positions;
  std::size_t first = 0, count = 0;
  uint64_t rows() const { return positions ? count : end - begin; }
};

std::string Quoted(const std::string& path) { return "'" + path + "'"; }

std::shared_ptr<const Files> OpenFiles(const std::vector<std::string>& paths,
                                       const std::optional<std::vector<std::string>>& columns) {
  if (paths.empty()) throw EngineError(ErrorCode::Invalid, "ScanVortex requires at least one path");
  auto files = std::make_shared<Files>();
  for (const auto& path : paths) files->paths.push_back(LiteralPath(path));
  files->session = SharedSession(files->paths);
  std::vector<std::string> names;
  uint64_t ordinal = 0;
  for (const auto& path : files->paths) {
    auto source = FileSource::Open(*files->session, path);
    if (files->sources.empty()) {
      if (columns) {
        for (const auto& name : *columns) {
          if (std::find(names.begin(), names.end(), name) != names.end())
            throw EngineError(ErrorCode::Invalid, "duplicate Vortex column: " + name);
          names.push_back(name);
          files->schema.fields.push_back(source.Select(name));
        }
      } else {
        files->schema = source.schema();
        for (const auto& field : files->schema.fields) names.push_back(field.name);
      }
    } else {
      for (auto& field : files->schema.fields) {
        const auto& other = source.Select(field.name);
        if (other.type != field.type)
          throw EngineError(ErrorCode::Invalid,
                            "incompatible Vortex type for column " + field.name + " in " + Quoted(path));
        field.nullable |= other.nullable;
      }
      // Selecting all columns means every file has the same set, as for Parquet.
      if (!columns && source.columns().size() != names.size()) {
        for (const auto& column : source.columns())
          if (std::find(names.begin(), names.end(), column.name) == names.end())
            throw EngineError(ErrorCode::Invalid, "unexpected Vortex column: " + column.name + " in " + Quoted(path));
      }
    }
    if (source.rows() > UINT64_MAX - ordinal)
      throw EngineError(ErrorCode::Invalid, "multi-file Vortex row count overflow");
    files->base.push_back(ordinal);
    ordinal += source.rows();
    files->sources.push_back(std::move(source));
  }
  return files;
}

class State final : public ScanState {
 public:
  State(std::shared_ptr<const Files> files, const std::vector<Granule>& granules,
        std::shared_ptr<QueryBudget> budget, const ScanProjection& projection, std::size_t contexts,
        bool pushdown)
      : files_(std::move(files)), granules_(granules), budget_(std::move(budget)),
        resource_(std::make_shared<BudgetResource>(budget_)), filtering_(projection.filtering) {
    // Push the stage's predicates into Vortex only when all of them translate.
    if (pushdown && projection.filtering && !projection.predicates.empty()) {
      std::vector<Field> filter_fields;
      for (const auto column : projection.filters) filter_fields.push_back(files_->schema.fields[column]);
      pushed_ = TranslatePredicates(projection.predicates, filter_fields);
    }
    // Read the union of predicate and output columns once, in schema order.
    // A pushed filter is evaluated inside Vortex, so only outputs are read.
    std::vector<std::size_t> wanted(projection.outputs.begin(), projection.outputs.end());
    if (!pushed_) wanted.insert(wanted.end(), projection.filters.begin(), projection.filters.end());
    std::sort(wanted.begin(), wanted.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    for (const auto column : wanted) read_names_.push_back(files_->schema.fields[column].name);
    auto position = [&](std::size_t column) {
      return std::size_t(std::lower_bound(wanted.begin(), wanted.end(), column) - wanted.begin());
    };
    if (!pushed_)
      for (const auto column : projection.filters) filter_positions_.push_back(position(column));
    for (const auto column : projection.outputs) output_positions_.push_back(position(column));
    for (std::size_t i = 0; i < contexts; ++i) contexts_.push_back(std::make_unique<Context>());
  }

  ScanResult Next(QueryState& query, std::size_t index, uint64_t max_rows, ScanWork&) override {
    if (pushed_) return NextPushed(query, index, max_rows);
    auto& c = *contexts_[index];
    for (;;) {
      if (c.held && c.held_position < c.held->num_rows()) return Slice(c, max_rows);
      c.held.reset();
      if (!c.granule) {
        const auto next = next_granule_.fetch_add(1, std::memory_order_relaxed);
        if (next >= granules_.size()) return {ScanStatus::Finished, {}, 0};
        c.granule = granules_[next];
        c.delivered = 0;
      }
      const uint64_t granule_rows = c.granule->rows();
      if (read_names_.empty()) {
        // Row counts come from metadata; no column data is read.
        if (c.delivered == granule_rows) {
          c.granule.reset();
          continue;
        }
        const uint64_t rows = std::min(max_rows, granule_rows - c.delivered);
        const uint64_t ordinal = Ordinal(c);
        c.delivered += rows;
        c.filter.clear();
        c.output.clear();
        return {ScanStatus::Ready, {}, rows, ordinal};
      }
      Fetch fetched;
      {
        std::lock_guard lock(c.mutex);
        if (c.pending && !c.fetched) return {ScanStatus::Waiting, {}, 0};
        if (c.pending) {
          fetched = std::move(*c.fetched);
          c.fetched.reset();
          c.pending = false;
        }
      }
      if (fetched.batch) {
        // Copy into budget-charged storage and release Vortex's buffers now.
        c.held = OwnSharedBuffers(budget_, resource_.get(), std::move(*fetched.batch), true);
        c.held_position = 0;
        continue;
      }
      if (fetched.eof) {
        if (c.delivered != granule_rows)
          throw EngineError(ErrorCode::Internal, "Vortex returned " + std::to_string(c.delivered) + " of " +
              std::to_string(granule_rows) + " rows from " + Quoted(files_->sources[c.granule->file].path()));
        c.reader.reset();
        c.granule.reset();
        continue;
      }
      StartRead(query, index, c);
      return {ScanStatus::Waiting, {}, 0};
    }
  }

  std::optional<std::span<const Column>> BorrowOutput(std::size_t index, uint32_t) override {
    return std::span<const Column>(contexts_[index]->output);
  }

  // A pushed slice's output already holds only its survivors.
  ScanOutput Hydrate(std::size_t index, uint32_t, std::span<const uint32_t>) override {
    return {contexts_[index]->output, pushed_.has_value()};
  }

 private:
  struct Fetch {
    std::optional<Batch> batch;
    bool eof = false;
  };
  struct Context {
    std::optional<Granule> granule;
    uint64_t delivered = 0;  // Rows of this granule already returned.
    std::optional<RangeReader> reader;  // Used only inside this context's I/O body.
    std::optional<Batch> held;
    uint64_t held_position = 0;
    std::vector<Column> filter, output;
    std::mutex mutex;
    bool pending = false;  // A read was accepted and its result not yet consumed.
    std::optional<Fetch> fetched;
    bool filtered = false;  // Pushed: Vortex returned all of the granule's survivors.
    std::vector<uint32_t> positions;  // Pushed: 0..n-1 selection entries.
  };

  uint64_t Ordinal(const Context& c) const { return c.granule->ordinal + c.delivered; }

  // Vortex filtered the granule, so its survivors' source positions are
  // unknown. Survivors go out in order, each slice consuming as many source
  // rows as it carries survivors; after the granule's last survivor, the
  // remaining source rows are skipped. Totals, order and EOF stay exact (see
  // the compacted-output rule in src/scan.h).
  ScanResult NextPushed(QueryState& query, std::size_t index, uint64_t max_rows) {
    auto& c = *contexts_[index];
    for (;;) {
      if (c.held && c.held_position < c.held->num_rows()) {
        const uint64_t survivors = std::min(max_rows, c.held->num_rows() - c.held_position);
        if (c.delivered + survivors > c.granule->rows())
          throw EngineError(ErrorCode::Internal, "Vortex returned more filtered rows than the granule holds");
        if (c.positions.size() < survivors) {
          c.positions.resize(survivors);
          for (std::size_t i = 0; i < survivors; ++i) c.positions[i] = static_cast<uint32_t>(i);
        }
        auto result = Slice(c, survivors);
        result.columns = c.output;
        result.selection = std::span<const uint32_t>(c.positions.data(), survivors);
        return result;
      }
      c.held.reset();
      if (!c.granule) {
        const auto next = next_granule_.fetch_add(1, std::memory_order_relaxed);
        if (next >= granules_.size()) return {ScanStatus::Finished, {}, 0};
        c.granule = granules_[next];
        c.delivered = 0;
        c.filtered = false;
      }
      if (c.filtered) {
        const uint64_t remaining = c.granule->rows() - c.delivered;
        if (remaining == 0) {
          c.granule.reset();
          continue;
        }
        const uint64_t rows = std::min(max_rows, remaining);
        const uint64_t ordinal = Ordinal(c);
        c.delivered += rows;
        return {ScanStatus::Skipped, {}, rows, ordinal};
      }
      Fetch fetched;
      {
        std::lock_guard lock(c.mutex);
        if (c.pending && !c.fetched) return {ScanStatus::Waiting, {}, 0};
        if (c.pending) {
          fetched = std::move(*c.fetched);
          c.fetched.reset();
          c.pending = false;
        }
      }
      if (fetched.batch) {
        c.held = OwnSharedBuffers(budget_, resource_.get(), std::move(*fetched.batch), true);
        c.held_position = 0;
        continue;
      }
      if (fetched.eof) {
        c.reader.reset();
        c.filtered = true;
        continue;
      }
      StartRead(query, index, c);
      return {ScanStatus::Waiting, {}, 0};
    }
  }

  ScanResult Slice(Context& c, uint64_t max_rows) {
    const uint64_t rows = std::min(max_rows, c.held->num_rows() - c.held_position);
    const auto columns = Columns(*c.held);
    auto view = [&](std::size_t position) {
      Column column = columns[position];
      column.offset += c.held_position;
      return column;
    };
    c.filter.clear();
    c.output.clear();
    for (const auto position : filter_positions_) c.filter.push_back(view(position));
    for (const auto position : output_positions_) c.output.push_back(view(position));
    const uint64_t ordinal = Ordinal(c);
    c.delivered += rows;
    c.held_position += rows;
    return {ScanStatus::Ready, filtering_ ? std::span<const Column>(c.filter) : std::span<const Column>(c.output),
            rows, ordinal};
  }

  void StartRead(QueryState& query, std::size_t index, Context& c) {
    {
      std::lock_guard lock(c.mutex);
      c.pending = true;
    }
    // A failure propagates to the runtime, which keeps the first error and
    // never resumes this context.
    query.StartIO(index, [this, &query, &c] {
      if (query.IsTerminal()) return;
      Fetch result;
      if (!c.reader) {
        const auto& granule = *c.granule;
        std::optional<std::span<const uint64_t>> rows;
        if (granule.positions) rows = std::span<const uint64_t>(*granule.positions).subspan(granule.first, granule.count);
        c.reader.emplace(*files_->session, files_->sources[granule.file], read_names_, granule.begin, granule.end, rows,
                         pushed_ ? pushed_->get() : nullptr);
      }
      // Conversion storage is not charged to the budget; keep it within what remains.
      result.batch = c.reader->Next(budget_->state()->remaining.load(std::memory_order_relaxed));
      result.eof = !result.batch;
      std::lock_guard lock(c.mutex);
      c.fetched = std::move(result);
    });
  }

  std::shared_ptr<const Files> files_;
  const std::vector<Granule> granules_;
  std::shared_ptr<QueryBudget> budget_;
  std::shared_ptr<BudgetResource> resource_;
  const bool filtering_;
  std::vector<std::string> read_names_;
  std::vector<std::size_t> filter_positions_, output_positions_;
  std::vector<std::unique_ptr<Context>> contexts_;
  std::atomic<std::size_t> next_granule_{0};
  std::optional<ExpressionHandle> pushed_;
};

class Plan final : public ScanPlan {
 public:
  Plan(std::shared_ptr<const Files> files, std::vector<Granule> granules, bool pushdown = true)
      : files_(std::move(files)), granules_(std::move(granules)), pushdown_(pushdown) {}
  const Schema& schema() const override { return files_->schema; }
  std::unique_ptr<ScanState> Open(std::shared_ptr<QueryBudget> budget, const ScanProjection& projection,
                                  std::size_t contexts, std::span<const ScanKeyFilter>) const override {
    return std::make_unique<State>(files_, granules_, std::move(budget), projection, contexts, pushdown_);
  }

 private:
  std::shared_ptr<const Files> files_;
  std::vector<Granule> granules_;
  bool pushdown_;
};
}  // namespace

std::shared_ptr<const VortexFiles> OpenVortexFiles(const std::vector<std::string>& paths,
                                                   const std::optional<std::vector<std::string>>& columns) {
  return OpenFiles(paths, columns);
}

std::shared_ptr<ScanPlan> MakeVortexScan(std::vector<std::string> paths, std::optional<std::vector<std::string>> columns,
                                         uint64_t granule_rows, bool pushdown) {
  if (granule_rows == 0) throw EngineError(ErrorCode::Internal, "Vortex granule size must be positive");
  auto files = OpenFiles(paths, columns);
  std::vector<Granule> granules;
  for (std::size_t f = 0; f < files->sources.size(); ++f) {
    const uint64_t rows = files->sources[f].rows();
    for (uint64_t begin = 0; begin < rows; begin += std::min(granule_rows, rows - begin)) {
      const uint64_t end = begin + std::min(granule_rows, rows - begin);
      granules.push_back({f, begin, end, files->base[f] + begin});
    }
  }
  return std::make_shared<Plan>(std::move(files), std::move(granules), pushdown);
}

std::shared_ptr<ScanPlan> MakeVortexTake(std::shared_ptr<const VortexFiles> files, std::vector<uint64_t> positions,
                                         uint64_t granule_rows) {
  if (granule_rows == 0) throw EngineError(ErrorCode::Internal, "Vortex granule size must be positive");
  if (files->sources.size() != 1) throw EngineError(ErrorCode::Invalid, "a Vortex take reads exactly one file");
  const uint64_t rows = files->sources[0].rows();
  for (std::size_t i = 0; i < positions.size(); ++i) {
    if (i && positions[i] <= positions[i - 1])
      throw EngineError(ErrorCode::Invalid, "Vortex row positions must be strictly increasing");
    if (positions[i] >= rows)
      throw EngineError(ErrorCode::Invalid, "Vortex row position " + std::to_string(positions[i]) +
                                                " is outside the file's rows");
  }
  auto shared = std::make_shared<const std::vector<uint64_t>>(std::move(positions));
  std::vector<Granule> granules;
  for (std::size_t first = 0; first < shared->size(); first += granule_rows) {
    const std::size_t count = std::min<std::size_t>(granule_rows, shared->size() - first);
    granules.push_back({0, 0, rows, first, shared, first, count});
  }
  return std::make_shared<Plan>(std::move(files), std::move(granules));
}
}  // namespace quixote::detail::vortex

namespace quixote {
Query ScanVortex(const Session& session, const std::string& path, std::optional<std::vector<std::string>> columns) {
  return ScanVortex(session, std::vector<std::string>{path}, std::move(columns));
}

Query ScanVortex(const Session& session, const std::vector<std::string>& paths,
                 std::optional<std::vector<std::string>> columns) {
  (void)detail::RuntimeAccess::Bind(session);
  auto scan = detail::vortex::MakeVortexScan(paths, std::move(columns));
  return detail::QueryAccess::Make(session, std::make_shared<detail::Input>(std::move(scan)));
}

void EnableVortexSql(Session& session) {
  detail::FileFormatSqlHooks hooks;
  hooks.scan = [](const Session& s, const std::vector<std::string>& paths) { return ScanVortex(s, paths); };
  hooks.inspect = [](const Session& s, const std::vector<std::string>& paths) {
    return ScanVortex(s, paths).schema();
  };
  hooks.write = [](const Query& query, const std::string& path, std::string_view compression, bool overwrite,
                   ExecutionOptions options) {
    if (!compression.empty())
      throw EngineError(ErrorCode::Invalid, "Vortex files do not take a COPY compression option");
    WriteVortex(query, path, {.overwrite = overwrite}, options);
  };
  detail::CatalogAccess::SetFormatHooks(session, "vortex", std::move(hooks));
}

void RegisterVortex(Session& session, std::string name, const std::string& path) {
  RegisterVortex(session, std::move(name), detail::CatalogAccess::ExpandFilePath(path, "vortex"));
}

void RegisterVortex(Session& session, std::string name, const std::vector<std::string>& paths) {
  if (paths.empty()) throw EngineError(ErrorCode::Invalid, "RegisterVortex requires at least one path");
  EnableVortexSql(session);
  auto schema = ScanVortex(session, paths).schema();
  detail::CatalogAccess::RegisterFileEntry(session, "vortex", std::move(name), paths, std::move(schema), false);
}
}  // namespace quixote
