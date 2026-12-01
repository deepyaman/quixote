// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "quixote/query.h"
#include <string_view>

namespace quixote::sql {
struct Position {
  size_t line = 1, column = 1;
};
[[noreturn]] void Fail(Position pos, std::string message);
std::string Fold(std::string_view text);
struct Window;
enum class Kind {
  Column,
  Star,
  Number,
  String,
  Boolean,
  Null,
  Date,
  Binary,
  Unary,
  Call,
  Cast,
  Case
};
struct Expression {
  Kind kind;
  std::string text;
  Position pos;
  std::vector<Expression> args;
  std::string qualifier;
  std::shared_ptr<Window> window;
  std::string_view spelling;
  size_t height = 1;
  std::string_view physical;  // Expanded stars refer to a column in the planner's FROM scope.
};
struct Order {
  Expression expr;
  bool descending, nulls_first;
};
struct Window {
  std::vector<Expression> partition;
  std::vector<Order> order;
};
struct Select;
struct Source {
  std::string name, alias;
  Position pos;
  std::shared_ptr<Select> subquery;
};
struct Join {
  Source source;
  JoinType type;
  std::optional<Expression> on;
};
struct JoinedTable {
  Source first;
  std::vector<Join> joins;
};
struct Item {
  Expression expr;
  std::string alias;
};
struct Select {
  Position pos;
  std::vector<std::pair<std::string, std::shared_ptr<Select>>> ctes;
  bool distinct = false;
  std::vector<Item> items;
  std::vector<JoinedTable> from;
  std::optional<Expression> where, having;
  std::vector<Expression> groups;
  std::vector<Order> order;
  std::optional<uint64_t> limit;
};
Select Parse(std::string_view statement);
}  // namespace quixote::sql
