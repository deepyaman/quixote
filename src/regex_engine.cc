// SPDX-License-Identifier: Apache-2.0
#include "regex_engine.h"
#include "quixote/error.h"
#include <algorithm>

namespace quixote::detail {
namespace {
constexpr int end_rune = 0x110000;
constexpr size_t missing = std::string_view::npos;
constexpr int max_program = 4096, max_repeat = 1000, max_depth = 64;

[[noreturn]] void Invalid(std::string_view reason) {
  throw EngineError(ErrorCode::Invalid, "invalid regular expression: " + std::string(reason));
}

struct Rune { int value; size_t width; };
Rune Decode(std::string_view s, size_t pos) {
  if (pos == s.size()) return {end_rune, 0};
  const auto c = static_cast<unsigned char>(s[pos]);
  if (c < 128) return {c, 1};
  const unsigned n = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
  int value = c & (0x7f >> n);
  if (c < 0xc2 || c > 0xf4 || n > s.size() - pos) return {-1, 1};
  for (unsigned i = 1; i < n; ++i) {
    const auto byte = static_cast<unsigned char>(s[pos + i]);
    if ((byte & 0xc0) != 0x80) return {-1, 1};
    value = (value << 6) | (byte & 63);
  }
  if ((n == 3 && value < 0x800) || (n == 4 && value < 0x10000) ||
      (value >= 0xd800 && value <= 0xdfff) || value >= end_rune) return {-1, 1};
  return {value, n};
}

struct Range { int lo, hi; };
using Ranges = std::vector<Range>;
void Normalize(Ranges& ranges) {
  std::ranges::sort(ranges, {}, &Range::lo);
  size_t kept = 0;
  for (auto r : ranges) {
    if (kept && r.lo <= ranges[kept-1].hi + 1)
      ranges[kept-1].hi = std::max(ranges[kept-1].hi, r.hi);
    else ranges[kept++] = r;
  }
  ranges.resize(kept);
}
bool Contains(const Ranges& ranges, int c) {
  auto it = std::ranges::lower_bound(ranges, c, {}, &Range::hi);
  return it != ranges.end() && c >= it->lo;
}
Ranges Complement(const Ranges& ranges) {
  Ranges result;
  int start = 0;
  for (auto [lo, hi] : ranges) {
    if (lo > start) result.push_back({start, lo-1});
    start = hi + 1;
  }
  if (start < end_rune) result.push_back({start, end_rune-1});
  return result;
}
void Fold(Ranges& set) {
  static constexpr struct { int first, last, step, delta; } folds[] = {
#include "regex_casefold.inc"
  };
  // Close the set over simple folds, including classes with three or four members.
  for (bool inverse : {false, true}) {
    Ranges added;
    for (auto [first, last, step, delta] : folds) {
      for (int c = first; c <= last; c += step) {
        const int from = inverse ? c+delta : c, to = inverse ? c : c+delta;
        if (Contains(set, from)) added.push_back({to, to});
      }
    }
    set.insert(set.end(), added.begin(), added.end());
    Normalize(set);
  }
}

enum class Code { Consume, Split, Save, Begin, End, Accept };
struct Inst { Code code; int out, arg; };
struct Piece { int group; std::string literal; };
enum class Kind { Symbol, Begin, End, Seq, Alt, Group, Repeat };
struct Node {
  Kind kind;
  int arg = 0, min = 0, max = 0;
  bool lazy = false, nullable = false;
  std::vector<int> children;
};
struct Flags { bool fold = false, dotall = false, multiline = false; };
}

struct RegexProgram {
  int start = 0;
  std::optional<unsigned char> first_byte;
  std::vector<Inst> code;
  std::vector<Ranges> symbols;
  std::vector<Piece> rewrite;
  std::vector<std::vector<int>> epsilon_parents;
};

namespace {
class Compiler {
 public:
  Compiler(std::string_view pattern, RegexProgram& program) : s_(pattern), program_(program) {}
  void Run(std::optional<std::string_view> replacement) {
    if (s_.size() > 16384) Invalid("pattern exceeds 16384 bytes");
    Flags flags;
    int root = Alternation(flags, 0);
    if (!s_.empty()) Invalid("unexpected closing parenthesis");
    int accept = Emit(Code::Accept, -1);
    program_.start = Compile(root, accept);
    int pc = program_.start;
    while (program_.code[pc].code == Code::Save || program_.code[pc].code == Code::Begin)
      pc = program_.code[pc].out;
    auto inst = program_.code[pc];
    if (inst.code == Code::Consume) {
      const auto& ranges = program_.symbols[inst.arg];
      if (ranges.size() == 1 && ranges[0].lo == ranges[0].hi) {
        const auto c = ranges[0].lo;
        program_.first_byte = c < 128 ? c : c < 0x800 ? 0xc0 | (c >> 6) :
                              c < 0x10000 ? 0xe0 | (c >> 12) : 0xf0 | (c >> 18);
      }
    }
    if (replacement) {
      Rewrite(*replacement);
      program_.epsilon_parents.resize(program_.code.size());
      for (int i = 0; i < static_cast<int>(program_.code.size()); ++i) {
        auto [op, out, arg] = program_.code[i];
        if (op == Code::Consume || op == Code::Accept) continue;
        program_.epsilon_parents[out].push_back(i);
        if (op == Code::Split) program_.epsilon_parents[arg].push_back(i);
      }
    }
  }
 private:
  bool Eat(char c) {
    if (!s_.starts_with(c)) return false;
    s_.remove_prefix(1);
    return true;
  }
  int TakeRune() {
    auto [c, n] = Decode(s_, 0);
    if (c == end_rune) Invalid("unexpected end of pattern");
    if (c < 0) Invalid("invalid UTF-8 character");
    s_.remove_prefix(n);
    return c;
  }
  int Add(Node node) {
    if (nodes_.size() == max_program) Invalid("pattern is too large");
    nodes_.push_back(std::move(node));
    return static_cast<int>(nodes_.size()-1);
  }
  int Sequence(Flags& flags, int depth) {
    Node seq{Kind::Seq};
    seq.nullable = true;
    while (!s_.empty() && s_.front() != ')' && s_.front() != '|') {
      int child = Atom(flags, depth);
      if (child < 0) continue;  // An unscoped flag changes the following atoms.
      child = Quantify(child);
      seq.children.push_back(child);
      seq.nullable &= nodes_[child].nullable;
    }
    return seq.children.size() == 1 ? seq.children.front() : Add(std::move(seq));
  }
  int Alternation(Flags& flags, int depth) {
    Node alt{Kind::Alt};
    do {
      auto child = Sequence(flags, depth);
      alt.children.push_back(child);
      alt.nullable |= nodes_[child].nullable;
    } while (Eat('|'));
    return alt.children.size() == 1 ? alt.children.front() : Add(std::move(alt));
  }
  static bool Digit(char c) { return c >= '0' && c <= '9'; }
  int Number() {
    if (s_.empty() || !Digit(s_.front())) Invalid("expected a repeat count");
    int n = 0;
    do {
      n = 10*n + s_.front()-'0';
      if (n > max_repeat) Invalid("repeat count exceeds 1000");
      s_.remove_prefix(1);
    } while (!s_.empty() && Digit(s_.front()));
    return n;
  }
  int Quantify(int child) {
    Node repeat{Kind::Repeat};
    if (Eat('*')) repeat.max = -1;
    else if (Eat('+')) { repeat.min = 1; repeat.max = -1; }
    else if (Eat('?')) repeat.max = 1;
    else if (Eat('{')) {
      repeat.min = Number();
      repeat.max = repeat.min;
      if (Eat(',')) repeat.max = s_.starts_with('}') ? -1 : Number();
      if (!Eat('}') || (repeat.max >= 0 && repeat.max < repeat.min)) Invalid("invalid repeat range");
    } else return child;
    repeat.lazy = Eat('?');
    repeat.nullable = !repeat.min || nodes_[child].nullable;
    repeat.children.push_back(child);
    return Add(std::move(repeat));
  }
  int Symbol(Ranges set) {
    program_.symbols.push_back(std::move(set));
    return Add({Kind::Symbol, static_cast<int>(program_.symbols.size()-1)});
  }
  // A shorthand can denote several ranges and cannot be a range endpoint.
  Ranges ClassAtom(bool fold, int& literal) {
    literal = -1;
    if (!Eat('\\')) literal = TakeRune();
    else {
      int c = TakeRune();
      Ranges ranges;
      switch (c) {
        case 'd': case 'D': ranges = {{'0','9'}}; break;
        case 's': case 'S': ranges = {{9,10},{12,13},{32,32}}; break;
        case 'w': case 'W': ranges = {{'0','9'},{'A','Z'},{'_','_'},{'a','z'}}; break;
        case 'n': literal = '\n'; break;
        case 'r': literal = '\r'; break;
        case 't': literal = '\t'; break;
        case 'f': literal = '\f'; break;
        case 'a': literal = '\a'; break;
        case 'v': literal = '\v'; break;
        default:
          if (c >= '0' && c <= '9') Invalid("pattern backreferences are unsupported");
          if (c >= 128 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
            Invalid("unsupported escape");
          literal = c;
      }
      if (literal < 0) {
        if (fold) Fold(ranges);
        return c < 'a' ? Complement(ranges) : ranges;
      }
    }
    return {{literal,literal}};
  }
  int CharacterClass(bool fold) {
    bool negated = Eat('^');
    Ranges ranges;
    do {
      if (s_.starts_with("[:")) Invalid("POSIX character classes are unsupported");
      int first, last;
      auto part = ClassAtom(fold, first);
      if (first >= 0 && s_.starts_with('-') && !s_.starts_with("-]")) {
        s_.remove_prefix(1);
        ClassAtom(fold, last);
        if (last < first) Invalid("invalid character class range");
        part = {{first,last}};
      }
      ranges.insert(ranges.end(), part.begin(), part.end());
    } while (!Eat(']'));
    Normalize(ranges);
    if (fold) Fold(ranges);
    return Symbol(negated ? Complement(ranges) : std::move(ranges));
  }
  int Atom(Flags& flags, int depth) {
    if (Eat('(')) {
      if (depth >= max_depth) Invalid("nesting exceeds 64 groups");
      auto nested = flags;
      int group = 0;
      if (Eat('?')) {
        bool changed = false;
        while (!s_.empty()) {
          if (Eat('i')) nested.fold = true;
          else if (Eat('s')) nested.dotall = true;
          else if (Eat('m')) nested.multiline = true;
          else break;
          changed = true;
        }
        if (changed && Eat(')')) { flags = nested; return -1; }
        if (!Eat(':')) Invalid("unsupported group, flag or lookaround");
      } else group = ++groups_;
      auto child = Alternation(nested, depth+1);
      if (!Eat(')')) Invalid("unclosed group");
      if (!group || group > 9) return child;
      return Add({Kind::Group, group, 0, 0, false, nodes_[child].nullable, {child}});
    }
    if (Eat('^')) return Add({Kind::Begin, flags.multiline, 0, 0, false, true});
    if (Eat('$')) return Add({Kind::End, flags.multiline, 0, 0, false, true});
    if (Eat('.')) return Symbol(flags.dotall ? Ranges{{0,end_rune-1}} : Ranges{{0,9},{11,end_rune-1}});
    if (Eat('[')) return CharacterClass(flags.fold);
    if (std::string_view("*+?{").find(s_.front()) != missing) Invalid("nothing to repeat");
    int c;
    auto set = ClassAtom(flags.fold, c);
    if (c >= 0 && flags.fold) Fold(set);
    return Symbol(std::move(set));
  }
  int Emit(Code op, int out, int arg = 0) {
    auto& code = program_.code;
    if (code.size() == max_program) Invalid("pattern is too complex. Try a shorter pattern or smaller repeat counts");
    code.push_back({op, out, arg});
    return static_cast<int>(code.size()-1);
  }
  int Split(int take, int skip, bool lazy) {
    return lazy ? Emit(Code::Split, skip, take) : Emit(Code::Split, take, skip);
  }
  int Compile(int id, int next) {
    // Also charge visits that emit nothing, e.g. nested counted empty groups.
    if (++visits_ > 8*max_program) Invalid("repeat counts make the pattern too large");
    const auto& n = nodes_[id];
    switch (n.kind) {
      case Kind::Symbol: return Emit(Code::Consume, next, n.arg);
      case Kind::Begin: return Emit(Code::Begin, next, n.arg);
      case Kind::End: return Emit(Code::End, next, n.arg);
      case Kind::Seq:
        for (auto it = n.children.rbegin(); it != n.children.rend(); ++it) next = Compile(*it, next);
        return next;
      case Kind::Alt: {
        auto it = n.children.rbegin();
        int branch = Compile(*it++, next);
        while (it != n.children.rend()) branch = Split(Compile(*it++, next), branch, false);
        return branch;
      }
      case Kind::Group:
        return Emit(Code::Save, Compile(n.children[0], Emit(Code::Save, next, 2*n.arg+1)), 2*n.arg);
      case Kind::Repeat: {
        const int child = n.children[0];
        int required = n.min;
        if (n.max < 0) {
          const int loop = Split(-1, next, n.lazy);
          const int body = Compile(child, loop);
          (n.lazy ? program_.code[loop].arg : program_.code[loop].out) = body;
          if (required) { --required; next = body; }
          // A nullable star is (x+)? so a preferred empty iteration can save captures.
          else next = nodes_[child].nullable ? Split(body, next, n.lazy) : loop;
        } else {
          const int end = next;
          for (int i = n.min; i < n.max; ++i) next = Split(Compile(child, next), end, n.lazy);
        }
        while (required--) next = Compile(child, next);
        return next;
      }
    }
    Invalid("could not process this pattern");
  }
  void Rewrite(std::string_view text) {
    auto& pieces = program_.rewrite;
    std::string literal;
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] != '\\') { literal += text[i]; continue; }
      if (++i == text.size()) Invalid("trailing backslash in replacement");
      char c = text[i];
      if (c == '\\') { literal += c; continue; }
      if (!Digit(c)) Invalid("in a replacement, follow a backslash with a digit or another backslash");
      if (c-'0' > groups_) Invalid("replacement refers to a group that does not exist");
      if (!literal.empty()) { pieces.push_back({-1, std::move(literal)}); literal.clear(); }
      pieces.push_back({c-'0', {}});
    }
    if (!literal.empty()) pieces.push_back({-1, std::move(literal)});
  }

  std::string_view s_;
  RegexProgram& program_;
  std::vector<Node> nodes_;
  int groups_ = 0, visits_ = 0;
};

bool AtAnchor(Inst inst, std::string_view text, size_t pos) {
  if (inst.code == Code::Begin) return pos == 0 || (inst.arg && text[pos-1] == '\n');
  if (inst.code == Code::End) return pos == text.size() || (inst.arg && text[pos] == '\n');
  return true;
}
std::string_view Capture(std::string_view text, const std::array<size_t,20>& slots, int group) {
  auto lo = slots[2*group], hi = slots[2*group+1];
  return lo == missing || hi == missing ? std::string_view{} : text.substr(lo, hi-lo);
}
constexpr size_t stride = 128;
}

std::shared_ptr<const RegexProgram> CompileRegex(std::string_view pattern,
                                                 std::optional<std::string_view> replacement) {
  auto program = std::make_shared<RegexProgram>();
  Compiler(pattern, *program).Run(replacement);
  return program;
}

RegexMatcher::RegexMatcher(const RegexProgram& program, std::pmr::memory_resource* r)
    : program_(program), current_(r), next_(r), pending_(r), seen_(program.code.size(), 0, r),
      checkpoints_(r), resource_(r) {}

// Ordered epsilon closure. The first path to an instruction at this position
// wins, including its captures. Save and Split never recurse on the C++ stack.
void RegexMatcher::Add(Queue& queue, Thread t, std::string_view text, size_t pos) {
  pending_.push_back(t);
  while (!pending_.empty()) {
    t = pending_.back();
    pending_.pop_back();
    while (seen_[t.pc] != generation_) {
      seen_[t.pc] = generation_;
      auto inst = program_.code[t.pc];
      if (inst.code == Code::Consume || inst.code == Code::Accept) {
        queue.push_back(t);
        break;
      }
      if (inst.code == Code::Split) {
        t.pc = inst.arg;
        pending_.push_back(t);
      } else if (inst.code == Code::Save) t.slots[inst.arg] = pos;
      else if (!AtAnchor(inst, text, pos)) break;
      t.pc = inst.out;
    }
  }
}

bool RegexMatcher::Find(std::string_view text, size_t pos, bool existence_only) {
  current_.clear();
  ++generation_;
  bool found = false;
  Thread initial{program_.start, {}};
  initial.slots.fill(missing);
  for (;;) {
    if (!found) {
      if (current_.empty() && program_.first_byte) {
        // A failed anchor may have visited instructions at the old position.
        // The literal scan can jump to a different line where that anchor holds.
        ++generation_;
        pos = text.find(static_cast<char>(*program_.first_byte), pos);
        if (pos == missing) { scanned_ = text.size(); return false; }
      }
      initial.slots[0] = pos;
      Add(current_, initial, text, pos);
    }
    auto [c, width] = Decode(text, pos);
    const uint64_t* viable = nullptr;
    if (!checkpoints_.empty() && pos/stride != (pos+width)/stride)
      viable = checkpoints_.data() + (pos/stride)*((seen_.size()+63)/64);
    next_.clear();
    ++generation_;
    for (const auto& thread : current_) {
      auto inst = program_.code[thread.pc];
      if (inst.code == Code::Accept) {
        match_ = thread.slots;
        match_[1] = pos;
        found = true;
        if (existence_only) return true;
        break;  // Higher-priority consuming threads can still supersede this match.
      }
      if (viable && !(viable[thread.pc/64] & (uint64_t{1} << (thread.pc%64)))) continue;
      if (width && Contains(program_.symbols[inst.arg], c)) {
        auto advanced = thread;
        advanced.pc = inst.out;
        Add(next_, advanced, text, pos+width);
      }
    }
    if (!width || (found && next_.empty())) { scanned_ = pos; return found; }
    pos += width;
    current_.swap(next_);
  }
}

bool RegexMatcher::Like(std::string_view text) { return Find(text, 0, true); }
std::string_view RegexMatcher::Extract(std::string_view text, int group) {
  return Find(text, 0, false) ? Capture(text, match_, group) : std::string_view{};
}

// A higher-priority alternative may scan far beyond the chosen match. Repeating
// that search for every replacement would be quadratic. A reverse Thompson pass
// records which instructions can reach Accept at each 128-byte boundary. Forward
// searches can then overrun a chosen match by at most one block. The table costs
// one bit per instruction per block and is built only after a long overrun.
void RegexMatcher::IndexSuffixes(std::string_view text) {
  const auto size = seen_.size(), words = (size+63)/64;
  const auto blocks = text.size()/stride;
  if (blocks > checkpoints_.max_size()/words)
    throw EngineError(ErrorCode::ResourceLimit, "Regular expression exceeds supported memory limits");
  checkpoints_.assign(blocks*words, 0);
  std::pmr::vector<uint8_t> here(size, 0, resource_), after(size, 0, resource_);
  std::pmr::vector<int> stack(resource_);
  for (size_t pos = text.size();;) {
    auto [c, width] = Decode(text, pos);
    std::ranges::fill(here, 0);
    for (size_t i = 0; i < size; ++i) {
      auto inst = program_.code[i];
      if (inst.code == Code::Accept ||
          (inst.code == Code::Consume && width && after[inst.out] && Contains(program_.symbols[inst.arg], c))) {
        here[i] = 1;
        stack.push_back(static_cast<int>(i));
      }
    }
    while (!stack.empty()) {
      const auto pc = stack.back();
      stack.pop_back();
      for (int parent : program_.epsilon_parents[pc]) {
        if (here[parent] || !AtAnchor(program_.code[parent], text, pos)) continue;
        here[parent] = 1;
        stack.push_back(parent);
      }
    }
    if (pos/stride != (pos+width)/stride) {
      auto* bits = checkpoints_.data() + (pos/stride)*words;
      for (size_t i = 0; i < size; ++i) if (here[i]) bits[i/64] |= uint64_t{1} << (i%64);
    }
    if (!pos) break;
    after.swap(here);
    --pos;
    while (pos && (static_cast<unsigned char>(text[pos]) & 0xc0) == 0x80) --pos;
  }
}

bool RegexMatcher::Replace(std::string_view text, bool all, size_t limit, std::pmr::string& output) {
  checkpoints_.clear();
  // Size the complete row before allocating. An enclosing conditional can
  // discard an overflowing lane even when the query has a small memory budget.
  for (bool write : {false, true}) {
    size_t bytes = 0, copied = 0, previous_end = missing, start = 0;
    auto append = [&](std::string_view part) {
      if (part.size() > limit-bytes) return false;
      bytes += part.size();
      if (write) output.append(part);
      return true;
    };
    while (Find(text, start, false)) {
      const size_t lo = match_[0], hi = match_[1];
      if (lo != hi || lo != previous_end) {
        if (!append(text.substr(copied, lo-copied))) return false;
        for (const auto& p : program_.rewrite)
          if (!append(p.group < 0 ? std::string_view(p.literal) : Capture(text, match_, p.group))) return false;
        copied = previous_end = hi;
        if (!all) break;
      }
      start = hi;
      if (lo == hi) {
        if (hi == text.size()) break;
        start += Decode(text, hi).width;
      }
      if (checkpoints_.empty() && scanned_-hi > stride) IndexSuffixes(text);
    }
    if (!append(text.substr(copied))) return false;
    if (!write) { output.clear(); output.reserve(bytes); }
  }
  return true;
}
}  // namespace quixote::detail
