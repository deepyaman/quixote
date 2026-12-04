// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "quixote/sql.h"

namespace quixote::detail {

std::string FoldAscii(std::string_view text);

struct ParquetSqlHooks {
  std::function<Query(const Session&, const std::vector<std::string>&)> scan;
  std::function<Schema(const Session&, const std::vector<std::string>&)> inspect;
  std::function<void(const Query&, const std::string&, std::string_view compression, bool overwrite, ExecutionOptions)> write;
};

struct TableCatalogEntry {
  Table table;
};

struct ParquetCatalogEntry {
  std::vector<std::string> paths;
  Schema schema;
};

struct ViewCatalogEntry {
  std::string sql;
  std::vector<std::string> column_aliases;
  Schema schema;
};

using SharedCatalogPayload = std::variant<TableCatalogEntry, ParquetCatalogEntry, ViewCatalogEntry>;

struct StoredCatalogObject {
  std::string catalog;
  std::string schema;
  std::string name;
  SharedCatalogPayload payload;

  CatalogObjectKind kind() const noexcept {
    return std::holds_alternative<ViewCatalogEntry>(payload) ? CatalogObjectKind::View : CatalogObjectKind::Table;
  }
  const Schema& table_schema() const noexcept {
    if (const auto* t = std::get_if<TableCatalogEntry>(&payload)) return t->table.schema();
    if (const auto* p = std::get_if<ParquetCatalogEntry>(&payload)) return p->schema;
    return std::get<ViewCatalogEntry>(payload).schema;
  }
};

// Session-independent catalog safe to share across ADBC connections on one Database.
// Never stores session-bound Query objects.
class DatabaseCatalog {
 public:
  explicit DatabaseCatalog(std::string default_catalog = "quixote", std::string default_schema = "main");

  const std::string& default_catalog() const noexcept { return default_catalog_; }
  const std::string& default_schema() const noexcept { return default_schema_; }

  void Put(std::string schema, std::string name, SharedCatalogPayload payload, bool replace = true);
  // Atomic ingest modes for ADBC bulk ingestion.
  enum class IngestMode : uint8_t { Create, Append, Replace, CreateAppend };
  enum class IngestStatus : uint8_t { Ok, NotFound, AlreadyExists, SchemaMismatch };
  IngestStatus IngestTable(std::string schema, std::string name, Table data, IngestMode mode);

  bool Drop(std::string_view schema, std::string_view name, std::optional<CatalogObjectKind> expected_kind = {});
  std::optional<StoredCatalogObject> Lookup(std::string_view schema, std::string_view name) const;
  std::vector<CatalogEntry> List() const;
  void Clear();

 private:
  using Key = std::pair<std::string, std::string>;  // (folded_schema, folded_name)
  std::string default_catalog_;
  std::string default_schema_;
  mutable std::mutex mutex_;
  std::map<Key, StoredCatalogObject> entries_;
};

// Per-session catalog container stored on SessionState.
class SessionCatalog {
 public:
  // A null shared database gives the session its own, cleared on Close().
  explicit SessionCatalog(std::shared_ptr<DatabaseCatalog> shared_database = {});
  std::shared_ptr<DatabaseCatalog> database;
  std::shared_ptr<DatabaseCatalog> temp;

  // Session-registered queries are temporary tables that hold this session alive.
  std::optional<Query> FindSessionQuery(std::string_view name) const;
  bool EraseSessionQuery(std::string_view name);
  void PutSessionQuery(std::string name, Query query);
  std::vector<std::pair<std::string, Schema>> ListSessionQueries() const;
  // Throws Invalid once the session is closed.
  void CheckOpen() const;
  // Refuses new entries and releases session-owned entries outside locks. A shared
  // database keeps its entries for other sessions.
  void Close() noexcept;

  ParquetSqlHooks GetParquetHooks();
  void SetParquetHooks(ParquetSqlHooks hooks);

 private:
  bool owns_database_;
  mutable std::mutex queries_mutex_;
  bool closed_ = false;
  std::map<std::string, std::pair<std::string, Query>> session_queries_;  // folded -> (display, Query)
  std::mutex hooks_mutex_;
  ParquetSqlHooks parquet_hooks_;
};

// Internal access for Parquet hooks, ADBC shared catalogs, and SQL planner.
struct CatalogAccess {
  static std::shared_ptr<SessionCatalog> Get(const Session& session);
  static Session MakeSession(std::shared_ptr<Runtime> runtime, uint64_t query_memory_limit,
                             std::shared_ptr<DatabaseCatalog> shared_database);
  static void SetParquetHooks(Session& session, ParquetSqlHooks hooks);
  static void RegisterParquetEntry(Session& session, std::string name, std::vector<std::string> paths,
                                   Schema schema, bool temporary = false);
  static std::vector<std::string> ExpandParquetPath(const std::string& path);
};

}  // namespace quixote::detail
