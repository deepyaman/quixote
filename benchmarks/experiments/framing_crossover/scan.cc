// SPDX-License-Identifier: MIT
#include "quixote/parquet.h"
#include "batch.h"
#include "file.h"
#include "column.h"
#include "file_metadata.h"
#include "pipeline.h"
#include "query.h"
#include "quixote/error.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#if defined(__linux__)
#include <sys/uio.h>
#endif

namespace quixote::detail::parquet_scan {
namespace {
[[noreturn]] void IOError() { throw EngineError(ErrorCode::IO, std::strerror(errno)); }

bool Enabled(const char* name) {
  const auto* value = std::getenv(name);
  return value && value[0] == '1' && value[1] == '\0';
}

// Same-image experiment only; the owning reader has no environment policy.
struct Diagnostics {
  const bool frame = Enabled("QUIXOTE_FRAME_IO");
  const bool observe = Enabled("QUIXOTE_FRAME_OBSERVE");
  std::atomic<uint64_t> attempts{0}, requested{0}, available{0};
  std::atomic<uint64_t> callbacks{0}, reads{0}, read_bytes{0}, framed{0};
  ~Diagnostics() {
    if (observe) std::fprintf(stderr,
        "{\"quixote_framing\":{\"enabled\":%d,\"available_attempts\":%llu,"
        "\"available_requested\":%llu,\"available_returned\":%llu,\"io_callbacks\":%llu,"
        "\"blocking_reads\":%llu,\"blocking_returned\":%llu,\"framed_pages\":%llu}}\n",
        int(frame), static_cast<unsigned long long>(attempts.load()),
        static_cast<unsigned long long>(requested.load()),
        static_cast<unsigned long long>(available.load()),
        static_cast<unsigned long long>(callbacks.load()),
        static_cast<unsigned long long>(reads.load()),
        static_cast<unsigned long long>(read_bytes.load()),
        static_cast<unsigned long long>(framed.load()));
  }
} diagnostics;

class LocalFile final : public File {
 public:
  explicit LocalFile(const std::string& path) {
    fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd_ < 0) IOError();
    struct stat stat;
    if (::fstat(fd_, &stat) < 0) {
      const auto error = errno; ::close(fd_); errno = error; IOError();
    }
    size_ = stat.st_size;
  }
  ~LocalFile() override { ::close(fd_); }
  int64_t size() const override { return size_; }
  bool CanReadAvailable() const noexcept override {
#if defined(__linux__)
    return true;
#else
    return false;
#endif
  }
  std::size_t ReadAvailable(int64_t offset, std::span<std::byte> bytes) const override {
#if defined(__linux__)
    iovec range{bytes.data(), bytes.size()};
    const auto got = ::preadv2(fd_, &range, 1, offset, RWF_NOWAIT);
    if (got < 0) {
      if (errno == EAGAIN || errno == EINTR || errno == EOPNOTSUPP) return 0;
      IOError();
    }
    if (got == 0) throw EngineError(ErrorCode::IO, "Parquet file truncated during read");
    return static_cast<std::size_t>(got);
#else
    return 0;
#endif
  }
  void Read(int64_t offset, std::span<std::byte> bytes) const override {
    while (!bytes.empty()) {
      const auto got = ::pread(fd_, bytes.data(), bytes.size(), offset);
      if (got < 0) { if (errno == EINTR) continue; IOError(); }
      if (got == 0) throw EngineError(ErrorCode::IO, "Parquet file truncated during read");
      offset += got;
      bytes = bytes.subspan(got);
    }
  }
 private:
  int fd_;
  int64_t size_;
};

class Plan;

struct ColumnCursor {
  PageInput input;
  ColumnReader reader;
};
struct Context {
  Context(const std::shared_ptr<QueryBudget>& budget, std::pmr::memory_resource* resource)
      : decoder(budget), columns(resource), levels(resource), indices(resource), filters(resource), output(resource) {}
  ZstdDecoder decoder;
  std::pmr::vector<ColumnCursor> columns;
  std::pmr::vector<int16_t> levels;
  std::pmr::vector<uint32_t> indices;
  std::pmr::vector<Column> filters, output;
  std::size_t group = 0;
  int64_t row = 0;
  QueryState* io_query = nullptr;
  bool active = false, reading = false;
};

class State final : public ScanState {
 public:
  State(const Plan& plan, std::shared_ptr<QueryBudget> budget,
        const ScanProjection& projection, std::size_t contexts);
  ScanResult Next(QueryState&, std::size_t, uint64_t max_rows, ScanWork&) override;
  std::optional<std::span<const Column>> BorrowOutput(std::size_t, uint32_t) override;
  ScanOutput Hydrate(std::size_t, uint32_t, std::span<const uint32_t>) override;
  uint64_t ReductionWorkingBytes(uint64_t cap) const override;
 private:
  const Plan& plan_;
  std::shared_ptr<QueryBudget> budget_;
  BudgetResource resource_;
  std::pmr::vector<std::size_t> selected_, output_columns_;
  std::size_t eager_columns_;
  std::pmr::vector<Context> contexts_;
  std::atomic<std::size_t> next_group_{0};
};

class Plan final : public ScanPlan {
 public:
  Plan(std::shared_ptr<File> input, std::shared_ptr<MemoryLedger> ledger,
       const std::optional<std::vector<std::string>>& columns)
      : file(std::move(input)), metadata(ReadMetadata(*file, columns)),
        metadata_charge(std::make_unique<MetadataCharge>(std::move(ledger), metadata.footer_bytes)) {}
  const Schema& schema() const override { return metadata.schema; }
  std::unique_ptr<ScanState> Open(std::shared_ptr<QueryBudget> budget,
      const ScanProjection& projection, std::size_t contexts) const override {
    return std::make_unique<State>(*this, std::move(budget), projection, contexts);
  }
  std::shared_ptr<File> file;
  FileMetadata metadata;
  std::unique_ptr<MetadataCharge> metadata_charge;
};

State::State(const Plan& plan, std::shared_ptr<QueryBudget> budget,
    const ScanProjection& projection, std::size_t contexts)
    : plan_(plan), budget_(std::move(budget)), resource_(budget_),
      selected_(&resource_), output_columns_(&resource_), contexts_(&resource_) {
  const auto& eager = projection.filtering ? projection.filters : projection.outputs;
  selected_.assign(eager.begin(), eager.end());
  eager_columns_ = eager.size();
  for (auto c : projection.outputs) {
    const auto found = std::find(selected_.begin(), selected_.end(), c);
    output_columns_.push_back(found - selected_.begin());
    if (found == selected_.end()) selected_.push_back(c);
  }
  contexts_.reserve(contexts);
  for (std::size_t i = 0; i < contexts; ++i) contexts_.emplace_back(budget_, &resource_);
}

uint64_t State::ReductionWorkingBytes(uint64_t cap) const {
  uint64_t largest_group = 0;
  for (const auto& group : plan_.metadata.groups) {
    if (!group.rows) continue;
    WorkingBound pages(cap);
    for (auto c : selected_) {
      const auto& column = group.columns[c];
      column.Validate(group.rows, plan_.metadata.footer_start);
      if (column.codec != Codec::Uncompressed) return cap;
      // Dictionary, current page, unread window and replacement can overlap.
      pages.Add(static_cast<uint64_t>(column.length), 4);
    }
    largest_group = std::max(largest_group, pages.bytes());
  }
  WorkingBound per_context(cap);
  per_context.Add(largest_group);
  per_context.Add(selected_.size(), 3 * sizeof(ColumnCursor));
  per_context.Add(eager_columns_, 3 * sizeof(Column));
  per_context.Add(output_columns_.size(), 3 * sizeof(Column));
  constexpr uint64_t rows = 32768;
  per_context.Add(rows, 3 * (sizeof(int16_t) + sizeof(uint32_t)));
  // Filter and hydrated payloads coexist until the next Next call.
  const auto decoded = rows * sizeof(Int128) + (rows + 7) / 8;
  per_context.Add(eager_columns_, decoded);
  per_context.Add(output_columns_.size(), decoded);
  WorkingBound total(cap);
  total.Add(contexts_.size(), per_context.bytes());
  return total.bytes();
}

ScanResult State::Next(QueryState& query, std::size_t index, uint64_t max_rows,
                       ScanWork& work) {
  auto& available_bytes = work.read_bytes;
  auto& context = contexts_[index];
  context.filters.clear();
  context.output.clear();
  if (context.active && context.row == plan_.metadata.groups[context.group].rows) {
    context.columns.clear();
    context.active = false;
  }
  if (!context.active) {
    do {
      context.group = next_group_.fetch_add(1);
      if (context.group >= plan_.metadata.groups.size()) return {ScanStatus::Finished, {}, 0};
    } while (plan_.metadata.groups[context.group].rows == 0);
    const auto& group = plan_.metadata.groups[context.group];
    context.row = 0;
    context.columns.clear();
    context.columns.reserve(selected_.size());
    for (auto c : selected_) {
      const auto& column = group.columns[c];
      column.Validate(group.rows, plan_.metadata.footer_start);
      context.columns.push_back({PageInput(budget_, column.offset, column.length),
          ColumnReader(budget_, context.decoder, plan_.metadata.schema.fields[c].type,
              plan_.metadata.schema.fields[c].nullable,
              group.rows, column.codec, plan_.metadata.encodings[c])});
    }
    context.active = true;
  }
  if (context.reading) {
    for (auto& column : context.columns) column.input.CompleteRead();
    context.reading = false;
  }
  for (;;) {
    if (available_bytes <= (384U << 10) && query.ShouldYield())
      return {ScanStatus::Yield, {}, 0};
    bool pending = false, blocked = false;
    for (auto& column : context.columns) {
      if (!column.input.pending()) continue;
      if (query.IsTerminal()) return {ScanStatus::Waiting, {}, 0};
      if (available_bytes) {
        auto bytes = column.input.read_buffer();
        bytes = bytes.first(std::min(bytes.size(), available_bytes));
        available_bytes -= bytes.size();
        const auto read = plan_.file->ReadAvailable(column.input.read_offset(), bytes);
        if (diagnostics.observe) {
          diagnostics.attempts.fetch_add(1, std::memory_order_relaxed);
          diagnostics.requested.fetch_add(bytes.size(), std::memory_order_relaxed);
          diagnostics.available.fetch_add(read, std::memory_order_relaxed);
        }
        column.input.AdvanceRead(read);
        blocked |= read < bytes.size();
      }
      pending |= column.input.pending();
    }
    if (query.IsTerminal()) return {ScanStatus::Waiting, {}, 0};
    if (pending) {
      if (!blocked) return {ScanStatus::Yield, {}, 0};
      context.reading = true;
      // Accepted I/O retains the query and context through framing as well.
      context.io_query = &query;
      query.StartIO(index, [this, &context] {
        if (diagnostics.observe) diagnostics.callbacks.fetch_add(1, std::memory_order_relaxed);
        for (auto& column : context.columns) {
          while (column.input.pending()) {
            if (context.io_query->IsTerminal()) return;
            const auto bytes = column.input.read_buffer();
            plan_.file->Read(column.input.read_offset(), column.input.read_buffer());
            if (diagnostics.observe) {
              diagnostics.reads.fetch_add(1, std::memory_order_relaxed);
              diagnostics.read_bytes.fetch_add(bytes.size(), std::memory_order_relaxed);
            }
            if (!diagnostics.frame) break;
            column.input.CompleteRead();
            if (column.input.Prepare()) {
              if (diagnostics.observe) diagnostics.framed.fetch_add(1, std::memory_order_relaxed);
              break;
            }
          }
        }
      });
      return {ScanStatus::Waiting, {}, 0};
    }
    // Finish a suspended owner before another column can replace its decoder state.
    const bool resumed = context.decoder.pending();
    if (resumed) for (auto& column : context.columns) {
      if (!column.reader.decoding()) continue;
      while (!column.reader.Prepare(column.input, work.decode_bytes)) {
        if (!column.reader.decoding()) break;
        if (query.IsTerminal()) return {ScanStatus::Waiting, {}, 0};
        if (query.ShouldYield()) return {ScanStatus::Yield, {}, 0};
        work.decode_bytes = ScanWork::decode_quantum_bytes;
      }
    }
    bool ready = true;
    for (auto& column : context.columns) {
      if (resumed && column.input.pending()) { ready = false; continue; }
      while (!column.reader.Prepare(column.input, work.decode_bytes)) {
        if (!column.reader.decoding()) { ready = false; break; }
        if (query.IsTerminal()) return {ScanStatus::Waiting, {}, 0};
        if (query.ShouldYield()) return {ScanStatus::Yield, {}, 0};
        work.decode_bytes = ScanWork::decode_quantum_bytes;
      }
    }
    if (ready) break;
  }
  const auto& group = plan_.metadata.groups[context.group];
  uint64_t count = std::min<uint64_t>(max_rows, group.rows - context.row);
  auto& output = context.filters;
  output.reserve(eager_columns_);
  for (const auto& column : context.columns)
    count = std::min<uint64_t>(count, column.reader.BatchSize());
  for (std::size_t c = 0; c < eager_columns_; ++c)
    output.push_back(context.columns[c].reader.Read(count, context.levels));
  const auto ordinal = group.ordinal + context.row;
  context.row += count;
  return {ScanStatus::Ready, output, count, ordinal};
}

std::optional<std::span<const Column>> State::BorrowOutput(std::size_t index, uint32_t rows) {
  auto& context = contexts_[index];
  for (auto c : output_columns_)
    if (c >= eager_columns_ && !context.columns[c].reader.CanBorrow(rows)) return {};
  auto& output = context.output;
  output.reserve(output_columns_.size());
  for (auto c : output_columns_)
    output.push_back(c < eager_columns_ ? context.filters[c] :
        context.columns[c].reader.Read(rows, context.levels));
  return output;
}

ScanOutput State::Hydrate(std::size_t index, uint32_t rows,
                          std::span<const uint32_t> selection) {
  auto& context = contexts_[index];
  auto& output = context.output;
  output.reserve(output_columns_.size());
  bool compact = true;
  if (!selection.empty() && selection.size() < rows) {
    compact = false;
    for (auto c : output_columns_) {
      if (c >= eager_columns_ && !context.columns[c].reader.CanBorrow(rows)) { compact = true; break; }
    }
  }
  for (auto c : output_columns_) {
    if (c < eager_columns_) {
      output.push_back(!compact || selection.size() == rows ? context.filters[c] :
          GatherColumn(budget_, plan_.metadata.schema.fields[selected_[c]], context.filters[c], selection));
    } else {
      auto& reader = context.columns[c].reader;
      output.push_back(compact ? reader.ReadSelected(rows, selection, context.levels, context.indices) :
                                reader.Read(rows, context.levels));
    }
  }
  return {output, compact};
}
}  // namespace
std::shared_ptr<File> OpenFile(const std::string& path) {
  return std::make_shared<LocalFile>(path);
}
std::shared_ptr<ScanPlan> MakeScan(std::shared_ptr<File> file, std::shared_ptr<MemoryLedger> ledger,
    std::optional<std::vector<std::string>> columns) {
  return std::make_shared<Plan>(std::move(file), std::move(ledger), columns);
}
}  // namespace quixote::detail::parquet_scan

namespace quixote {
Query ScanParquet(const Session& session, const std::string& path,
    std::optional<std::vector<std::string>> columns) {
  auto ledger = detail::RuntimeAccess::Ledger(detail::RuntimeAccess::Bind(session));
  auto scan = detail::parquet_scan::MakeScan(
      detail::parquet_scan::OpenFile(path), std::move(ledger), std::move(columns));
  return detail::QueryAccess::Make(session, std::make_shared<detail::Input>(std::move(scan)));
}
}  // namespace quixote
