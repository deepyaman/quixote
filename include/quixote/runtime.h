// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <map>
#include <string>
#include <string_view>

#include "quixote/export.h"
#include "quixote/memory.h"

namespace quixote {
class Table;
class Query;
class BatchSource;
namespace detail {
struct RuntimeState;
struct SessionState;
struct RuntimeAccess;
}
struct RuntimeOptions {
  std::size_t cpu_threads = 1;
  std::size_t io_threads = 1;
  uint64_t memory_limit = 512 * 1024 * 1024;
  std::filesystem::path spill_directory{};
  uint64_t max_spill_bytes = 0;
};

class QUIXOTE_EXPORT Runtime {
 public:
  static std::shared_ptr<Runtime> Make(RuntimeOptions options = {});
  ~Runtime();
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;
  void Close();
  MemoryStats stats() const;
 private:
  friend class Session;
  friend struct detail::RuntimeAccess;
  explicit Runtime(std::shared_ptr<detail::RuntimeState> state);
  std::shared_ptr<detail::RuntimeState> state_;
};

class QUIXOTE_EXPORT Session {
 public:
  explicit Session(std::shared_ptr<Runtime> runtime,
                   uint64_t query_memory_limit = 128 * 1024 * 1024);
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  void Cancel() noexcept;
  void Close();
  Query FromTable(Table table) const;
  Query Sql(std::string_view statement, const std::map<std::string, Query>& tables = {}) const;
  Query FromSource(std::shared_ptr<BatchSource> source) const;
 private:
  friend struct detail::RuntimeAccess;
  std::shared_ptr<Runtime> runtime_;
  std::shared_ptr<detail::SessionState> state_;
};
}  // namespace quixote
