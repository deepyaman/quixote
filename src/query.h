// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "quixote/query.h"
#include "sink.h"

namespace quixote::detail {
struct Input;
enum class SetKind;
// Private completion handle: Python polls the same collecting sink used by C++.
class Collection {
 public:
  ~Collection();
  Collection(Collection&&) noexcept;
  Collection& operator=(Collection&&) noexcept;
  bool WaitFor(std::chrono::milliseconds duration);
  Table Finish();
  void Close();
 private:
  friend struct QueryAccess;
  explicit Collection(std::unique_ptr<StreamData> data);
  std::unique_ptr<StreamData> data_;
};
using ProfileCompletion = std::atomic<std::shared_ptr<const QueryProfile>>;
struct QueryAccess {
  static std::shared_ptr<ProfileCompletion> Completion(const ResultStream&);
  static Query SetOperation(const Query& left, const Query& right, SetKind);
  static Query Make(const Session&, std::shared_ptr<Input>);
  static Collection StartCollect(const Query&, ExecutionOptions = {});
  static const Schema& OutputSchema(const Query&);
  static SinkExecution StartSink(const Query&, SinkFactory, std::size_t preparations, ExecutionOptions = {},
                                 SinkOverlap overlap = {});
};
}  // namespace quixote::detail
