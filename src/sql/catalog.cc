// SPDX-License-Identifier: Apache-2.0
#include "sql/catalog.h"
#include "quixote/error.h"
#include "runtime.h"
#include <algorithm>
#include <filesystem>

namespace quixote::detail {

std::string FoldAscii(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  }
  return out;
}

DatabaseCatalog::DatabaseCatalog(std::string default_catalog, std::string default_schema)
    : default_catalog_(std::move(default_catalog)), default_schema_(std::move(default_schema)) {}

void DatabaseCatalog::Put(std::string schema, std::string name, SharedCatalogPayload payload, bool replace) {
  if (name.empty()) throw EngineError(ErrorCode::Invalid, "table or view name must be nonempty");
  if (schema.empty()) schema = default_schema_;
  Key key{FoldAscii(schema), FoldAscii(name)};
  std::optional<StoredCatalogObject> evicted;
  {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(key);
    if (it != entries_.end()) {
      if (!replace) throw EngineError(ErrorCode::Invalid, "catalog object already exists: " + name);
      evicted.emplace(std::move(it->second));
      it->second = StoredCatalogObject{default_catalog_, std::move(schema), std::move(name), std::move(payload)};
    } else {
      entries_.emplace(std::move(key),
                       StoredCatalogObject{default_catalog_, std::move(schema), std::move(name), std::move(payload)});
    }
  }
  // Destroy evicted payload outside the catalog lock.
  evicted.reset();
}

DatabaseCatalog::IngestStatus DatabaseCatalog::IngestTable(std::string schema, std::string name,
                                                           Table data, IngestMode mode) {
  if (name.empty()) throw EngineError(ErrorCode::Invalid, "target table name must be nonempty");
  if (schema.empty()) schema = default_schema_;
  Key key{FoldAscii(schema), FoldAscii(name)};
  std::optional<StoredCatalogObject> evicted;
  {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(key);
    if (mode == IngestMode::Create) {
      if (it != entries_.end()) return IngestStatus::AlreadyExists;
      entries_.emplace(std::move(key),
                       StoredCatalogObject{default_catalog_, std::move(schema), std::move(name),
                                           TableCatalogEntry{std::move(data)}});
      return IngestStatus::Ok;
    }
    if (mode == IngestMode::Replace) {
      if (it != entries_.end()) {
        evicted.emplace(std::move(it->second));
        it->second = StoredCatalogObject{default_catalog_, std::move(schema), std::move(name),
                                         TableCatalogEntry{std::move(data)}};
      } else {
        entries_.emplace(std::move(key),
                         StoredCatalogObject{default_catalog_, std::move(schema), std::move(name),
                                             TableCatalogEntry{std::move(data)}});
      }
      return IngestStatus::Ok;
    }
    // Append or CreateAppend
    if (it == entries_.end()) {
      if (mode == IngestMode::Append) return IngestStatus::NotFound;
      entries_.emplace(std::move(key),
                       StoredCatalogObject{default_catalog_, std::move(schema), std::move(name),
                                           TableCatalogEntry{std::move(data)}});
      return IngestStatus::Ok;
    }
    auto* existing = std::get_if<TableCatalogEntry>(&it->second.payload);
    if (!existing) return IngestStatus::AlreadyExists;
    const auto& lhs = existing->table.schema();
    const auto& rhs = data.schema();
    if (lhs.fields.size() != rhs.fields.size()) return IngestStatus::SchemaMismatch;
    Schema merged = lhs;
    for (size_t i = 0; i < lhs.fields.size(); ++i) {
      if (lhs.fields[i].name != rhs.fields[i].name || lhs.fields[i].type != rhs.fields[i].type)
        return IngestStatus::SchemaMismatch;
      merged.fields[i].nullable = lhs.fields[i].nullable || rhs.fields[i].nullable;
    }
    std::vector<Batch> combined;
    combined.reserve(existing->table.batches().size() + data.batches().size());
    for (const auto& b : existing->table.batches()) combined.push_back(b);
    for (const auto& b : data.batches()) combined.push_back(b);
    existing->table = Table::FromBatches(std::move(merged), std::move(combined));
    return IngestStatus::Ok;
  }
}

bool DatabaseCatalog::Drop(std::string_view schema, std::string_view name,
                           std::optional<CatalogObjectKind> expected_kind) {
  Key key{FoldAscii(schema.empty() ? std::string_view(default_schema_) : schema), FoldAscii(name)};
  std::optional<StoredCatalogObject> removed;
  {
    std::lock_guard lock(mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    if (expected_kind && it->second.kind() != *expected_kind) {
      throw EngineError(ErrorCode::Invalid,
          std::string("catalog object ") + std::string(name) + " is not a " +
          (*expected_kind == CatalogObjectKind::View ? "view" : "table"));
    }
    removed.emplace(std::move(it->second));
    entries_.erase(it);
  }
  return true;
}

std::optional<StoredCatalogObject> DatabaseCatalog::Lookup(std::string_view schema, std::string_view name) const {
  Key key{FoldAscii(schema.empty() ? std::string_view(default_schema_) : schema), FoldAscii(name)};
  std::lock_guard lock(mutex_);
  auto it = entries_.find(key);
  if (it == entries_.end()) return std::nullopt;
  return it->second;
}

std::vector<CatalogEntry> DatabaseCatalog::List() const {
  std::vector<CatalogEntry> out;
  std::lock_guard lock(mutex_);
  out.reserve(entries_.size());
  for (const auto& [_, obj] : entries_) {
    out.push_back({obj.catalog, obj.schema, obj.name, obj.kind(), obj.table_schema()});
  }
  return out;
}

void DatabaseCatalog::Clear() {
  std::map<Key, StoredCatalogObject> old;
  {
    std::lock_guard lock(mutex_);
    old.swap(entries_);
  }
}

SessionCatalog::SessionCatalog(std::shared_ptr<DatabaseCatalog> shared_database)
    : database(std::move(shared_database)),
      temp(std::make_shared<DatabaseCatalog>("quixote", "temp")),
      owns_database_(!database) {
  if (owns_database_) database = std::make_shared<DatabaseCatalog>("quixote", "main");
}

std::optional<Query> SessionCatalog::FindSessionQuery(std::string_view name) const {
  std::lock_guard lock(queries_mutex_);
  auto it = session_queries_.find(FoldAscii(name));
  if (it == session_queries_.end()) return std::nullopt;
  return it->second.second;
}

bool SessionCatalog::EraseSessionQuery(std::string_view name) {
  std::optional<Query> removed;
  {
    std::lock_guard lock(queries_mutex_);
    auto it = session_queries_.find(FoldAscii(name));
    if (it == session_queries_.end()) return false;
    removed.emplace(std::move(it->second.second));
    session_queries_.erase(it);
  }
  return true;
}

void SessionCatalog::PutSessionQuery(std::string name, Query query) {
  std::optional<Query> replaced;
  {
    std::lock_guard lock(queries_mutex_);
    if (closed_) throw EngineError(ErrorCode::Invalid, "session is closed");
    auto key = FoldAscii(name);
    auto it = session_queries_.find(key);
    if (it != session_queries_.end()) {
      replaced.emplace(std::move(it->second.second));
      it->second = {std::move(name), std::move(query)};
    } else {
      session_queries_.emplace(std::move(key), std::pair<std::string, Query>{std::move(name), std::move(query)});
    }
  }
}

std::vector<std::pair<std::string, Schema>> SessionCatalog::ListSessionQueries() const {
  std::vector<std::pair<std::string, Schema>> out;
  std::lock_guard lock(queries_mutex_);
  for (const auto& [_, entry] : session_queries_) out.emplace_back(entry.first, entry.second.schema());
  return out;
}

void SessionCatalog::CheckOpen() const {
  std::lock_guard lock(queries_mutex_);
  if (closed_) throw EngineError(ErrorCode::Invalid, "session is closed");
}

void SessionCatalog::Close() noexcept {
  std::map<std::string, std::pair<std::string, Query>> old;
  {
    std::lock_guard lock(queries_mutex_);
    closed_ = true;
    old.swap(session_queries_);
  }
  try {
    old.clear();
    temp->Clear();
    if (owns_database_) database->Clear();
  } catch (...) {}
}

ParquetSqlHooks SessionCatalog::GetParquetHooks() {
  std::lock_guard lock(hooks_mutex_);
  return parquet_hooks_;
}

void SessionCatalog::SetParquetHooks(ParquetSqlHooks hooks) {
  std::lock_guard lock(hooks_mutex_);
  parquet_hooks_ = std::move(hooks);
}

std::vector<std::string> CatalogAccess::ExpandParquetPath(const std::string& path) {
  std::error_code ec;
  const std::filesystem::path p(path);
  if (std::filesystem::is_directory(p, ec)) {
    std::vector<std::string> files;
    for (const auto& entry : std::filesystem::directory_iterator(p, ec)) {
      if (ec) throw EngineError(ErrorCode::IO, "failed to read Parquet directory: " + path);
      if (entry.is_regular_file(ec) && entry.path().extension() == ".parquet")
        files.push_back(entry.path().string());
    }
    if (files.empty())
      throw EngineError(ErrorCode::Invalid, "Parquet directory contains no .parquet files: " + path);
    std::sort(files.begin(), files.end());
    return files;
  }
  return {path};
}

}  // namespace quixote::detail
