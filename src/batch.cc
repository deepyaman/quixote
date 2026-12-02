// SPDX-License-Identifier: Apache-2.0
#include "batch.h"
#include "table_input.h"
#include "utf8.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <utility>

#include "quixote/error.h"

namespace quixote {
Type Type::Decimal128(int precision, int scale) {
  if (precision < 1 || precision > 38 || scale < 0 || scale > precision)
    throw EngineError(ErrorCode::Invalid, "decimal requires 1 <= precision <= 38 and 0 <= scale <= precision");
  return Type(TypeId::Decimal128, precision, scale);
}
}

namespace quixote::detail {
std::size_t ValueBitWidth(Type type) {
  switch (type.id()) {
    case TypeId::UInt64:
    case TypeId::Float64:
    case TypeId::kDate64:
    case TypeId::Timestamp:
    case TypeId::Int64: return 64;
    case TypeId::Int8: case TypeId::UInt8: return 8;
    case TypeId::Int16: case TypeId::UInt16: return 16;
    case TypeId::Boolean: return 1;
    case TypeId::UInt32:
    case TypeId::Float32:
    case TypeId::Int32:
    case TypeId::Date32: return 32;
    case TypeId::Decimal128: return 128;
  }
  throw EngineError(ErrorCode::Type, "unsupported column type");
}
namespace {
uint64_t Add(uint64_t a, uint64_t b) {
  if (b > std::numeric_limits<uint64_t>::max() - a) {
    throw EngineError(ErrorCode::ResourceLimit, "batch size overflow");
  }
  return a + b;
}

uint64_t MetadataBytes(const Metadata& metadata) {
  uint64_t size = CheckedSize(metadata.size(), sizeof(Metadata::value_type));
  for (const auto& [key, value] : metadata) size = Add(Add(size, key.size()), value.size());
  return size;
}

uint64_t SchemaBytes(const Schema& schema) {
  auto size = CheckedSize(schema.fields.size(), sizeof(Field));
  size = Add(size, MetadataBytes(schema.metadata));
  for (const auto& field : schema.fields) {
    size = Add(Add(size, field.name.size()), MetadataBytes(field.metadata));
  }
  return size;
}

void ValidateColumn(const Field& field, uint64_t rows, const Column& column, bool sink) {
  if (column.value_width && (!sink || field.type.id() != TypeId::Decimal128 ||
      field.type.precision() > 18 || (column.value_width != 4 && column.value_width != 8)))
    throw EngineError(ErrorCode::Internal, "private decimal storage cannot be published");
  auto end = Add(column.offset, rows);
  if (end > std::numeric_limits<std::size_t>::max()) {
    throw EngineError(ErrorCode::ResourceLimit, "column size exceeds address space");
  }
  auto bitmap_size = end / 8 + (end % 8 != 0);
  std::size_t bytes;
  switch (field.type.id()) {
    case TypeId::UInt64:
    case TypeId::Float64:
    case TypeId::kDate64:
    case TypeId::Timestamp:
    case TypeId::Int64: bytes = CheckedSize(static_cast<std::size_t>(end), 8); break;
    case TypeId::UInt32:
    case TypeId::Float32:
    case TypeId::Int32:
    case TypeId::Date32: bytes = CheckedSize(static_cast<std::size_t>(end), 4); break;
    case TypeId::Decimal128: bytes = CheckedSize(static_cast<std::size_t>(end), column.value_width ? column.value_width : 16); break;
    case TypeId::kLargeUtf8:
    case TypeId::kLargeBinary:
    case TypeId::Binary:
    case TypeId::Utf8: {
      bytes = 0;
      if (column.offset_width != field.type.offset_width())
        throw EngineError(ErrorCode::Invalid, "column offset width differs from schema");
      if (!rows && !end && !column.offsets.size()) break;
      if (column.offsets.size() < CheckedSize(Add(end, 1), column.offset_width))
        throw EngineError(ErrorCode::Invalid, "truncated UTF-8 offsets");
      auto previous = StringOffset(column, column.offset);
      if (previous < 0) throw EngineError(ErrorCode::Invalid, "negative UTF-8 offset");
      for (auto i = column.offset; i < end; ++i) {
        auto next = StringOffset(column, i+1);
        if (next < previous) throw EngineError(ErrorCode::Invalid, "descending UTF-8 offsets");
        previous = next;
      }
      bytes = previous;
      break;
    }
    case TypeId::Int8: case TypeId::UInt8: bytes = end; break;
    case TypeId::Int16: case TypeId::UInt16: bytes = CheckedSize(end, 2); break;
    case TypeId::Boolean: bytes = bitmap_size; break;
    default: throw EngineError(ErrorCode::Type, "unsupported column type");
  }
  if (column.values.size() < bytes ||
      (column.validity.size() != 0 && column.validity.size() < bitmap_size)) {
    throw EngineError(ErrorCode::Invalid, "column buffers are shorter than their row range");
  }
  if (!field.nullable && column.validity.size() != 0) {
    for (uint64_t row = column.offset; row < end; ++row) {
      auto byte = std::to_integer<unsigned>(column.validity.data()[row / 8]);
      if ((byte & (1U << (row % 8))) == 0) {
        throw EngineError(ErrorCode::Invalid, "non-nullable field contains nulls");
      }
    }
  }
}
}  // namespace

struct BatchData {
  BatchData(const std::shared_ptr<QueryBudget>& budget, const Schema& schema,
            uint64_t rows, std::span<const Column> source)
      : resource(std::make_shared<BudgetResource>(budget)),
        metadata(budget->state()->ledger, Add(sizeof(BatchData), SchemaBytes(schema))),
        schema(schema), rows(rows), columns(source.begin(), source.end(), resource.get()) {}
  // The resource must outlive its PMR vector and all owned column handles.
  std::shared_ptr<BudgetResource> resource;
  MetadataCharge metadata;
  Schema schema;
  uint64_t rows;
  std::pmr::vector<Column> columns;
};

struct BatchAccess {
  static Batch Make(std::shared_ptr<const BatchData> data) { return Batch(std::move(data)); }
  static const BatchData& Get(const Batch& batch) { return *batch.data_; }
};

struct TableData {
  TableData(std::shared_ptr<BudgetResource> resource, Schema schema,
            std::pmr::vector<Batch> batches, uint64_t rows)
      : resource(std::move(resource)), schema(std::move(schema)),
        batches(std::move(batches)), rows(rows) {
    if (this->resource) metadata.emplace(this->resource->ledger(),
                                         Add(sizeof(TableData), SchemaBytes(this->schema)));
  }
  mutable std::shared_ptr<const QueryProfile> profile;
  // The resource outlives the collected descriptor vector, including after handoff.
  std::shared_ptr<BudgetResource> resource;
  Schema schema;
  std::pmr::vector<Batch> batches;
  uint64_t rows;
  std::optional<MetadataCharge> metadata;
};

struct TableAccess {
  static Table Make(std::shared_ptr<const TableData> data) { return Table(std::move(data)); }
  static const TableData& Get(const Table& table) { return *table.data_; }
};

void AttachProfile(Table& result, std::shared_ptr<const QueryProfile> profile) {
  // The collecting sink has drained and has exclusive access until handoff.
  TableAccess::Get(result).profile = std::move(profile);
}

Table MakeTable(Schema schema, std::shared_ptr<BudgetResource> resource,
                std::pmr::vector<Batch> batches) {
  uint64_t rows = 0;
  for (const auto& batch : batches) {
    if (schema != batch.schema()) throw EngineError(ErrorCode::Type, "batch schema differs from table");
    rows = Add(rows, batch.num_rows());
  }
  return TableAccess::Make(std::make_shared<TableData>(std::move(resource), std::move(schema),
                                                     std::move(batches), rows));
}

void ExportTableBuffers(const Table& table) {
  const auto& data = TableAccess::Get(table);
  for (const auto& batch : data.batches) ExportBatch(batch);
  if (data.resource) data.resource->Export();
}

namespace {
Batch MakeBatchImpl(const std::shared_ptr<QueryBudget>& budget, const Schema& schema,
                    uint64_t rows, std::span<const Column> columns, bool sink) {
  if (columns.size() != schema.fields.size()) {
    throw EngineError(ErrorCode::Invalid, "column count differs from schema");
  }
  for (std::size_t i = 0; i < columns.size(); ++i) ValidateColumn(schema.fields[i], rows, columns[i], sink);
  return BatchAccess::Make(std::make_shared<BatchData>(budget, schema, rows, columns));
}
}
Batch MakeBatch(const std::shared_ptr<QueryBudget>& budget, const Schema& schema,
                uint64_t rows, std::span<const Column> columns) {
  return MakeBatchImpl(budget, schema, rows, columns, false);
}
Batch MakeSinkBatch(const std::shared_ptr<QueryBudget>& budget, const Schema& schema,
                    uint64_t rows, std::span<const Column> columns) {
  return MakeBatchImpl(budget, schema, rows, columns, true);
}

std::span<const Column> Columns(const Batch& batch) { return BatchAccess::Get(batch).columns; }
void RequireCanonicalBatch(const Batch& batch) {
  for (const auto& column : Columns(batch))
    if (column.value_width)
      throw EngineError(ErrorCode::Internal, "private decimal storage cannot be published");
}

TableInputLease::TableInputLease(std::shared_ptr<MemoryLedger> ledger, Table input,
                                BudgetResource* scratch)
    : ledger_(std::move(ledger)), table_(std::move(input)) {
  if (!ledger_ || !scratch) throw EngineError(ErrorCode::Invalid, "input lease requires a ledger and allocator");
  std::pmr::vector<std::pair<const void*, std::size_t>> owners(scratch);
  owners.reserve(CheckedSize(table_.schema().fields.size(), 2));
  for (const auto& batch : table_.batches()) {
    owners.clear();
    for (const auto& column : Columns(batch)) {
      for (const auto* buffer : {&column.values, &column.validity, &column.offsets}) {
        const auto owner = buffer->ForeignOwner(ledger_.get());
        if (owner.first) owners.push_back(owner);
      }
    }
    std::sort(owners.begin(), owners.end(), [](const auto& a, const auto& b) {
      return std::less<const void*>{}(a.first, b.first);
    });
    const void* previous = nullptr;
    for (const auto& [owner, bytes] : owners) {
      if (owner != previous) imported_ = Add(imported_, bytes);
      previous = owner;
    }
  }
  std::lock_guard lock(ledger_->mutex);
  auto& imported = ledger_->counters.imported_logical_bytes;
  imported = Add(imported, imported_);
}

TableInputLease::~TableInputLease() {
  std::lock_guard lock(ledger_->mutex);
  ledger_->counters.imported_logical_bytes -= imported_;
}

Batch ImportBatch(const std::shared_ptr<QueryBudget>& budget, BudgetResource* scratch,
                  const Batch& input) {
  RequireCanonicalBatch(input);
  std::pmr::unordered_map<const void*, Buffer> owners(scratch);
  std::pmr::vector<Column> columns(scratch);
  columns.reserve(Columns(input).size());
  for (const auto& column : Columns(input)) {
    columns.push_back({column.values.ImportInto(budget->state()->ledger, owners),
                       column.validity.ImportInto(budget->state()->ledger, owners), column.offset, 0,
                       column.offsets.ImportInto(budget->state()->ledger, owners), column.offset_width});
  }
  return MakeBatch(budget, input.schema(), input.num_rows(), columns);
}

void ExportBatch(const Batch& batch) {
  RequireCanonicalBatch(batch);
  const auto& data = BatchAccess::Get(batch);
  for (const auto& column : data.columns) {
    column.values.Export();
    column.validity.Export();
    column.offsets.Export();
  }
  data.resource->Export();
}

}  // namespace quixote::detail

namespace quixote {

Batch::Batch(std::shared_ptr<const detail::BatchData> data) : data_(std::move(data)) {}
uint64_t Batch::num_rows() const noexcept { return data_->rows; }
const Schema& Batch::schema() const noexcept { return data_->schema; }

Table::Table(std::shared_ptr<const detail::TableData> data) : data_(std::move(data)) {}

Table Table::FromBatches(Schema schema, std::vector<Batch> batches) {
  return detail::MakeTable(std::move(schema), {},
      std::pmr::vector<Batch>(batches.begin(), batches.end(), std::pmr::new_delete_resource()));
}

std::optional<QueryProfile> Table::profile() const {
  if (data_->profile) return *data_->profile;
  return {};
}
uint64_t Table::num_rows() const noexcept { return data_->rows; }
const Schema& Table::schema() const noexcept { return data_->schema; }
std::span<const Batch> Table::batches() const noexcept { return data_->batches; }

}  // namespace quixote
