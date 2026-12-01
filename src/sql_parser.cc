// SPDX-License-Identifier: Apache-2.0
#include "sql_parser.h"
#include "quixote/error.h"
#include <algorithm>
#include <charconv>

namespace quixote::sql {
void Fail(Position pos, std::string message) {
  throw EngineError(ErrorCode::Invalid, "SQL line " + std::to_string(pos.line) + ", column " +
                                            std::to_string(pos.column) + ": " + message);
}
std::string Fold(std::string_view text) {
  std::string out(text);
  for (auto& c : out)
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return out;
}
namespace {
enum class TokenKind { Word, Quoted, Number, String, Symbol, End };
struct Token {
  TokenKind kind;
  std::string text;
  Position pos;
  size_t start;
};
bool Digit(char c) { return c >= '0' && c <= '9'; }
bool Letter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
         static_cast<unsigned char>(c) >= 128;
}
class Lexer {
 public:
  explicit Lexer(std::string_view input) : input_(input) {}
  Token Next() {
    for (;;) {
      while (i_ < input_.size() &&
             std::string_view(" \t\n\r\f").find(Peek()) != std::string_view::npos)
        Take();
      if (Rest().starts_with("--")) {
        while (i_ < input_.size() && Peek() != '\n') Take();
      } else if (Rest().starts_with("/*")) {
        auto start = pos_;
        Take();
        Take();
        while (!Rest().starts_with("*/")) {
          if (i_ == input_.size()) Fail(start, "unterminated comment");
          Take();
        }
        Take();
        Take();
      } else
        break;
    }
    Token token{TokenKind::End, {}, pos_, i_};
    if (i_ == input_.size()) return token;
    char c = Take();
    if (c == '\'' || c == '"') {
      token.kind = c == '"' ? TokenKind::Quoted : TokenKind::String;
      while (i_ < input_.size()) {
        auto ch = Take();
        if (ch == c) {
          if (Peek() != c) return token;
          Take();
        }
        token.text += ch;
      }
      Fail(token.pos, "unterminated quoted token");
    } else if (Letter(c)) {
      token.kind = TokenKind::Word;
      while (Letter(Peek()) || Digit(Peek()) || Peek() == '$') Take();
    } else if (Digit(c) || (c == '.' && Digit(Peek()))) {
      token.kind = TokenKind::Number;
      while (Digit(Peek())) Take();
      if (c != '.' && Peek() == '.') {
        Take();
        while (Digit(Peek())) Take();
      }
      if (Peek() == 'e' || Peek() == 'E') {
        Take();
        if (Peek() == '+' || Peek() == '-') Take();
        if (!Digit(Peek())) Fail(token.pos, "expected exponent digits");
        while (Digit(Peek())) Take();
      }
    } else {
      token.kind = TokenKind::Symbol;
      if ((c == '<' && Peek() == '>') || (c == '|' && Peek() == '|') ||
          ((c == '<' || c == '>' || c == '!') && Peek() == '='))
        Take();
    }
    token.text = input_.substr(token.start, i_ - token.start);
    return token;
  }
  size_t offset() const { return i_; }

 private:
  std::string_view Rest() const { return input_.substr(i_); }
  char Peek() const { return i_ < input_.size() ? input_[i_] : 0; }
  char Take() {
    char c = input_[i_++];
    if (c == '\n') {
      ++pos_.line;
      pos_.column = 1;
    } else
      ++pos_.column;
    return c;
  }
  std::string_view input_;
  size_t i_ = 0;
  Position pos_;
};

class Parser {
 public:
  explicit Parser(std::string_view input) : input_(input), lexer_(input), t_(lexer_.Next()) {}
  Select Run() {
    auto query = Query(0);
    Eat(";");
    if (t_.kind != TokenKind::End) Fail(t_.pos, "unexpected token '" + t_.text + "'");
    return query;
  }

 private:
  bool Is(std::string_view word) const {
    return (t_.kind == TokenKind::Word && Fold(t_.text) == word) ||
           (t_.kind == TokenKind::Symbol && t_.text == word);
  }
  Token Take() {
    auto old = std::move(t_);
    end_ = lexer_.offset();
    t_ = lexer_.Next();
    return old;
  }
  bool Eat(std::string_view word) {
    if (!Is(word)) return false;
    Take();
    return true;
  }
  void Need(std::string_view word) {
    if (!Eat(word)) Fail(t_.pos, "expected '" + std::string(word) + "'");
  }
  std::string Name() {
    if (t_.kind != TokenKind::Word && t_.kind != TokenKind::Quoted)
      Fail(t_.pos, "expected identifier");
    if (t_.text.empty()) Fail(t_.pos, "empty identifier");
    return Take().text;
  }
  std::string Alias() {
    if (Eat("as")) return Name();
    if (t_.kind == TokenKind::Quoted) return Name();
    if (t_.kind != TokenKind::Word) return {};
    for (auto word : {"from",      "where",  "group",  "having", "order",   "limit", "join",
                      "inner",     "left",   "right",  "full",   "cross",   "on",    "union",
                      "intersect", "except", "offset", "window", "qualify", "using", "natural",
                      "semi",      "anti",   "outer",  "fetch"})
      if (Is(word)) return {};
    return Name();
  }
  void Depth(size_t n) {
    if (n > 64) Fail(t_.pos, "SQL nesting limit exceeded");
  }
  Expression Finish(Expression e, size_t start) {
    for (const auto& arg : e.args) e.height = std::max(e.height, arg.height + 1);
    Depth(e.height);
    e.spelling = input_.substr(start, end_ - start);
    return e;
  }
  std::vector<Expression> List(size_t depth) {
    std::vector<Expression> items;
    do {
      items.push_back(Expr(depth));
    } while (Eat(","));
    return items;
  }
  std::vector<Order> Ordering(size_t depth) {
    Need("by");
    std::vector<Order> keys;
    do {
      Order key{Expr(depth), false, false};
      if (!Eat("asc")) key.descending = Eat("desc");
      if (Eat("nulls")) {
        key.nulls_first = Eat("first");
        if (!key.nulls_first) Need("last");
      }
      keys.push_back(std::move(key));
    } while (Eat(","));
    return keys;
  }
  Expression Atom(size_t depth) {
    Depth(depth);
    auto first = t_;
    Expression e{Kind::Column, {}, first.pos};
    if (Eat("(")) {
      e = Expr(depth + 1);
      Need(")");
    } else if (Eat("-") || Eat("+") || Eat("not")) {
      e.kind = Kind::Unary;
      e.text = Fold(first.text);
      e.args.push_back(Expr(depth + 1, e.text == "not" ? 3 : 7));
    } else if (Eat("case")) {
      e.kind = Kind::Case;
      do {
        Need("when");
        e.args.push_back(Expr(depth + 1));
        Depth(depth + e.args.size() / 2);
        Need("then");
        e.args.push_back(Expr(depth + 1));
      } while (Is("when"));
      if (Eat("else"))
        e.args.push_back(Expr(depth + 1));
      else
        e.args.push_back({Kind::Null, {}, first.pos});
      Need("end");
    } else if (Eat("*")) {
      e.kind = Kind::Star;
    } else if (Eat("null")) {
      e.kind = Kind::Null;
    } else if (Eat("true") || Eat("false")) {
      e.kind = Kind::Boolean;
      e.text = Fold(first.text);
    } else if (first.kind == TokenKind::String || first.kind == TokenKind::Number) {
      e.kind = first.kind == TokenKind::String ? Kind::String : Kind::Number;
      e.text = Take().text;
    } else {
      auto name = Name();
      if (Fold(name) == "date" && t_.kind == TokenKind::String && first.kind == TokenKind::Word) {
        e.kind = Kind::Date;
        e.text = Take().text;
      } else if (Eat(".")) {
        e.qualifier = name;
        if (Eat("*"))
          e.kind = Kind::Star;
        else
          e.text = Name();
      } else if (Eat("(")) {
        e.kind = Kind::Call;
        e.text = Fold(name);
        if (e.text == "cast") {
          e.kind = Kind::Cast;
          e.args.push_back(Expr(depth + 1));
          Need("as");
          e.text = Fold(Name());
          if (Eat("(")) {
            do {
              if (t_.kind != TokenKind::Number) Fail(t_.pos, "expected type parameter");
              auto n = Take();
              e.args.push_back({Kind::Number, n.text, n.pos});
            } while (Eat(","));
            Need(")");
          }
          Need(")");
        } else if (e.text == "extract") {
          e.text = Fold(Name());
          if (e.text != "year" && e.text != "month" && e.text != "day")
            Fail(first.pos, "invalid date part");
          Need("from");
          e.args.push_back(Expr(depth + 1));
          Need(")");
        } else if (!Eat(")")) {
          e.args = List(depth + 1);
          Need(")");
        }
        if (Eat("over")) {
          Need("(");
          e.window = std::make_shared<Window>();
          if (Eat("partition")) {
            Need("by");
            e.window->partition = List(depth + 1);
          }
          if (Eat("order")) e.window->order = Ordering(depth + 1);
          Need(")");
        } else if (e.kind == Kind::Call && e.text == "coalesce") {
          if (e.args.empty() || e.args.size() > 64) Fail(e.pos, "invalid argument count for coalesce");
          // Bare NULL operands cannot supply a value or a type. If none remain,
          // let the enclosing expression supply the NULL type during binding.
          std::erase_if(e.args, [](const auto& arg) { return arg.kind == Kind::Null; });
          if (e.args.empty()) e = {Kind::Null, {}, first.pos};
        }
      } else {
        e.text = name;
      }
    }
    return Finish(std::move(e), first.start);
  }
  int Precedence() const {
    if (Is("or")) return 1;
    if (Is("and")) return 2;
    for (auto op : {"=", "!=", "<>", "<", ">", "<=", ">=", "is", "in", "between", "like", "not"})
      if (Is(op)) return 3;
    if (Is("||") || Is("+") || Is("-")) return 4;
    if (Is("*") || Is("/")) return 5;
    return 0;
  }
  Expression Expr(size_t depth, int min = 1) {
    auto start = t_.start;
    auto left = Atom(depth);
    while (Precedence() >= min) {
      int prec = Precedence();
      bool negate = Eat("not");
      auto op = Take();
      Expression e{Kind::Binary, Fold(op.text), op.pos};
      e.args.push_back(std::move(left));
      if (negate && e.text != "between" && e.text != "in" && e.text != "like")
        Fail(op.pos, "expected BETWEEN, IN or LIKE after NOT");
      if (e.text == "is") {
        e.kind = Kind::Unary;
        e.text = Eat("not") ? "is not null" : "is null";
        Need("null");
      } else if (e.text == "in") {
        Need("(");
        do {
          e.args.push_back(Expr(depth + 1));
        } while (Eat(","));
        Need(")");
      } else if (e.text == "between") {
        e.args.push_back(Expr(depth + 1, prec + 1));
        Need("and");
        e.args.push_back(Expr(depth + 1, prec + 1));
      } else
        e.args.push_back(Expr(depth + 1, prec + 1));
      left = Finish(std::move(e), start);
      if (negate) {
        Expression inv{Kind::Unary, "not", op.pos};
        inv.args.push_back(std::move(left));
        left = Finish(std::move(inv), start);
      }
    }
    return left;
  }
  Source Relation(size_t depth) {
    Source s{{}, {}, t_.pos};
    if (Eat("(")) {
      s.subquery = std::make_shared<Select>(Query(depth + 1));
      Need(")");
    } else
      s.name = Name();
    s.alias = Alias();
    if (s.alias.empty()) s.alias = s.name;
    return s;
  }
  JoinedTable ParseJoinedTable(size_t depth, size_t& count) {
    JoinedTable table{Relation(depth), {}};
    for (;;) {
      JoinType type = JoinType::Inner;
      if (Eat("cross"))
        type = JoinType::Cross;
      else if (Eat("left")) {
        if (Eat("semi"))
          type = JoinType::LeftSemi;
        else if (Eat("anti"))
          type = JoinType::LeftAnti;
        else {
          Eat("outer");
          type = JoinType::Left;
        }
      } else if (Eat("right")) {
        Eat("outer");
        type = JoinType::Right;
      } else if (Eat("full")) {
        Eat("outer");
        type = JoinType::Full;
      } else if (!Eat("inner") && !Is("join"))
        break;
      Need("join");
      Join j{Relation(depth), type, {}};
      if (type != JoinType::Cross) {
        Need("on");
        j.on = Expr(depth);
      }
      table.joins.push_back(std::move(j));
      Depth(++count);
    }
    return table;
  }
  Select Query(size_t depth) {
    Depth(depth);
    Select q{t_.pos};
    if (Eat("with")) {
      do {
        auto name = Name();
        Need("as");
        Need("(");
        q.ctes.emplace_back(name, std::make_shared<Select>(Query(depth + 1)));
        Need(")");
      } while (Eat(","));
    }
    Need("select");
    q.distinct = Eat("distinct");
    do {
      q.items.push_back({Expr(depth), Alias()});
    } while (Eat(","));
    if (Eat("from")) {
      size_t count = 0;
      q.from.push_back(ParseJoinedTable(depth, count));
      while (Eat(",")) {
        Depth(++count);
        q.from.push_back(ParseJoinedTable(depth, count));
      }
    }
    if (Eat("where")) q.where = Expr(depth);
    if (Eat("group")) {
      Need("by");
      q.groups = List(depth);
    }
    if (Eat("having")) q.having = Expr(depth);
    if (Eat("order")) q.order = Ordering(depth);
    if (Eat("limit")) {
      uint64_t count;
      auto n = Take();
      auto [end, ec] = std::from_chars(n.text.data(), n.text.data() + n.text.size(), count);
      if (n.kind != TokenKind::Number || ec != std::errc{} || end != n.text.data() + n.text.size())
        Fail(n.pos, "expected unsigned integer LIMIT");
      q.limit = count;
    }
    return q;
  }
  std::string_view input_;
  Lexer lexer_;
  Token t_;
  size_t end_ = 0;
};
}  // namespace
Select Parse(std::string_view statement) { return Parser(statement).Run(); }
}  // namespace quixote::sql
