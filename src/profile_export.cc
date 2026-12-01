// SPDX-License-Identifier: Apache-2.0
#include "quixote/profile.h"
#include <algorithm>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string_view>

namespace quixote {
namespace {
using Stream = std::ostringstream;
Stream StreamOut() {
  Stream s;
  s.imbue(std::locale::classic());
  return s;
}
std::string Quote(std::string_view value) {
  constexpr char hex[] = "0123456789abcdef";
  std::string out = "\"";
  for (unsigned char c : value) {
    if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
    else if (c < 32) {
      out += "\\u00";
      out += hex[c >> 4]; out += hex[c & 15];
    } else out += char(c);
  }
  return out + '"';
}
std::string Hex(uint64_t id) {
  auto out = StreamOut();
  out << std::hex << std::setw(16) << std::setfill('0') << id;
  return out.str();
}
template<class F> void Metrics(const OperatorProfile& p, F emit) {
#define FIELD(x) emit(#x, p.x)
  FIELD(rows_in); FIELD(rows_out); FIELD(batches_in); FIELD(batches_out);
  FIELD(wall_ns); FIELD(cpu_ns); FIELD(io_reads); FIELD(io_bytes); FIELD(io_ns);
  FIELD(row_groups_total); FIELD(row_groups_pruned); FIELD(pages_total); FIELD(pages_pruned);
  FIELD(runtime_filter_rows_in); FIELD(runtime_filter_rows_pruned);
  FIELD(build_rows); FIELD(probe_rows); FIELD(build_ns); FIELD(probe_ns); FIELD(spill_bytes_written); FIELD(spill_bytes_read);
  FIELD(spill_ns); FIELD(peak_working_bytes); FIELD(start_ns); FIELD(end_ns);
#undef FIELD
}
template<class F> void Totals(const QueryProfile& p, F emit) {
#define FIELD(x) emit(#x, p.x)
  FIELD(total_wall_ns); FIELD(total_cpu_ns); FIELD(start_unix_ns); FIELD(peak_working_bytes);
  FIELD(peak_reserved_bytes); FIELD(peak_spilled_bytes); FIELD(total_spilled_bytes);
  FIELD(cpu_threads); FIELD(io_threads); FIELD(spans_dropped);
#undef FIELD
}
struct Separator {
  bool first = true;
  const char* Next() { if (first) { first = false; return ""; } return ","; }
};
template<class Emit> void VisitTrace(const QueryProfile& p, Emit emit) {
  for (const auto& span : p.spans) emit(span, nullptr);
  for (const auto& op : p.operators) {
    TraceSpan span{2ULL + op.id, op.parent_id ? 2ULL + *op.parent_id : 1ULL,
                   op.id, 0, op.name, op.start_ns, op.end_ns, op.cpu_ns, op.rows_out, op.io_bytes};
    emit(span, &op);
  }
}
template<class F> void Attributes(const QueryProfile& p, const TraceSpan& span, const OperatorProfile* op, F emit) {
  if (op) { emit("operator_id", op->id); Metrics(*op, emit); }
  else if (!span.parent_span_id) Totals(p, emit);
  else {
    emit("operator_id", span.operator_id); emit("thread_id", span.thread_id);
    emit("cpu_ns", span.cpu_ns); emit("rows", span.rows); emit("bytes", span.bytes);
  }
}
}
QueryProfile& QueryProfile::operator=(const QueryProfile& other) {
  if (this != &other) *this = QueryProfile(other);
  return *this;
}

std::string QueryProfile::ToJson() const {
  auto s = StreamOut();
  s << "{";
  auto field = [&](const char* key, uint64_t value) { s << Quote(key) << ':' << value << ','; };
  Totals(*this, field);
  s << "\"trace_id\":" << Quote(trace_id) << ",\"operators\":[";
  Separator ops;
  for (const auto& op : operators) {
    s << ops.Next() << '{';
    Metrics(op, field);
    s << "\"id\":" << op.id << ",\"parent_id\":" << (op.parent_id ? std::to_string(*op.parent_id) : "null")
      << ",\"name\":" << Quote(op.name) << ",\"detail\":" << Quote(op.detail) << '}';
  }
  s << "],\"spans\":[";
  Separator events;
  for (const auto& t : spans) {
    s << events.Next() << '{';
    field("span_id", t.span_id); field("parent_span_id", t.parent_span_id);
    field("operator_id", t.operator_id); field("thread_id", t.thread_id);
    field("start_ns", t.start_ns); field("end_ns", t.end_ns); field("cpu_ns", t.cpu_ns);
    field("rows", t.rows); field("bytes", t.bytes);
    s << "\"name\":" << Quote(t.name) << '}';
  }
  s << "]}";
  return s.str();
}
std::string QueryProfile::ToOtelJson() const {
  auto s = StreamOut();
  s << R"({"resourceSpans":[{"resource":{"attributes":[{"key":"service.name","value":{"stringValue":"quixote"}}]},"scopeSpans":[{"scope":{"name":"quixote.query"},"spans":[)";
  Separator events;
  VisitTrace(*this, [&](const TraceSpan& t, const OperatorProfile* op) {
    s << events.Next() << "{\"traceId\":" << Quote(trace_id) << ",\"spanId\":" << Quote(Hex(t.span_id));
    if (t.parent_span_id) s << ",\"parentSpanId\":" << Quote(Hex(t.parent_span_id));
    s << ",\"name\":" << Quote(t.name) << ",\"kind\":1,\"startTimeUnixNano\":\"" << start_unix_ns + t.start_ns
      << "\",\"endTimeUnixNano\":\"" << start_unix_ns + t.end_ns << "\",\"attributes\":[";
    Separator attrs;
    Attributes(*this, t, op, [&](const char* key, uint64_t value) {
      s << attrs.Next() << "{\"key\":" << Quote(key) << ",\"value\":{\"intValue\":\"" << value << "\"}}";
    });
    if (op) s << attrs.Next() << "{\"key\":\"detail\",\"value\":{\"stringValue\":" << Quote(op->detail) << "}}";
    s << "]}";
  });
  s << "]}]}]}";
  return s.str();
}
std::string QueryProfile::ToChromeTraceJson() const {
  auto s = StreamOut();
  s << std::fixed << std::setprecision(3) << "{\"traceEvents\":[";
  Separator events;
  VisitTrace(*this, [&](const TraceSpan& t, const OperatorProfile* op) {
    s << events.Next() << "{\"name\":" << Quote(t.name) << ",\"ph\":\"X\",\"pid\":1,\"tid\":" << t.thread_id
      << ",\"ts\":" << t.start_ns / 1e3 << ",\"dur\":" << (t.end_ns - t.start_ns) / 1e3 << ",\"args\":{";
    Separator attrs;
    Attributes(*this, t, op, [&](const char* key, uint64_t value) { s << attrs.Next() << Quote(key) << ':' << value; });
    if (op) s << attrs.Next() << "\"detail\":" << Quote(op->detail);
    s << "}}";
  });
  s << "]}";
  return s.str();
}
std::string QueryProfile::Summary() const {
  auto s = StreamOut();
  s << std::fixed << std::setprecision(2) << "Query " << total_wall_ns / 1e6 << " ms wall, " << total_cpu_ns / 1e6
    << " ms CPU\n";
  std::vector<std::vector<size_t>> children(operators.size());
  std::vector<std::pair<size_t, size_t>> pending;
  for (size_t i = operators.size(); i--;) {
    const auto parent = operators[i].parent_id;
    if (parent && *parent < children.size()) children[*parent].push_back(i);
    else pending.emplace_back(i, 0);
  }
  size_t name_width = 8;
  std::vector<std::pair<size_t, std::string>> rows;
  while (!pending.empty()) {
    const auto [i, depth] = pending.back();
    pending.pop_back();
    auto& name = rows.emplace_back(i, std::string(depth * 2, ' ') + operators[i].name).second;
    name_width = std::max(name_width, name.size());
    for (auto child : children[i]) pending.emplace_back(child, depth + 1);
  }
  const int width = static_cast<int>(name_width);
  constexpr std::string_view row_groups = "Row groups skipped/total", pages = "Pages skipped/total";
  constexpr int group_width = row_groups.size() + 2, page_width = pages.size() + 2;
  s << std::left << std::setw(width) << "Operator" << std::right
    << std::setw(10) << "Wall ms" << std::setw(11) << "CPU ms" << std::setw(8) << "CPU %"
    << std::setw(11) << "Rows in" << std::setw(11) << "Rows out" << std::setw(11) << "I/O MiB"
    << std::setw(group_width) << row_groups << std::setw(page_width) << pages << std::setw(12) << "Spill MiB" << '\n';
  auto pruning = [](uint64_t pruned, uint64_t total) {
    return total ? std::to_string(pruned) + "/" + std::to_string(total) : "-";
  };
  for (const auto& [i, name] : rows) {
    const auto& op = operators[i];
    s << std::left << std::setw(width) << name
      << std::right << std::setw(10) << op.wall_ns / 1e6 << std::setw(11) << op.cpu_ns / 1e6
      << std::setw(8) << (op.wall_ns ? 100. * op.cpu_ns / op.wall_ns : 0.)
      << std::setw(11) << op.rows_in << std::setw(11) << op.rows_out << std::setw(11) << op.io_bytes / 1048576.
      << std::setw(group_width) << pruning(op.row_groups_pruned, op.row_groups_total)
      << std::setw(page_width) << pruning(op.pages_pruned, op.pages_total)
      << std::setw(12) << op.spill_bytes_written / 1048576. << '\n';
  }
  return s.str();
}
}  // namespace quixote
