# Behavior and limits

## Values and reductions

**An empty/all-null sum returns null, unlike Polars' zero.** Counts return zero.
Scalar reductions return one row on empty input; grouped aggregation returns no
groups. `count()` counts non-null values, including false; `count_rows()` counts
all selected rows.

| Type | Operations and limits |
| --- | --- |
| Int32 | Arithmetic wraps modulo 2³². Sum returns Int64. |
| Float64 | Numeric arithmetic, comparisons and reductions. All NaNs compare equal and sort after numbers in ascending order. |
| Utf8 | Bytewise comparisons, sorting, grouping, min, max and count. |
| Int64 | Arithmetic/sum wrap modulo 2⁶⁴ and interpret the bits as signed int64 |
| Boolean | Comparisons, null tests, three-valued `&`/`|`/`~`, grouping/counts |
| Date32 | Signed days since 1970-01-01; comparisons, grouping/counts, no date arithmetic/sum |
| Decimal128 | Precision 1–38, scale 0–precision; exact arithmetic/comparisons/sum/count, no decimal grouping keys |

Decimal operations derive precision/scale and fail on overflow; sum uses
precision 38 and preserves the input scale. There are no implicit numeric casts.
Division and average return Float64. Average, min and max ignore nulls and
return null for an empty or all-null input. Use `cast(type)` to convert numeric
operands explicitly. Reducing the scale truncates toward zero.

Arithmetic and comparisons with a null return null. Filters keep only true,
non-null values.
`false & null` is false and `true | null` is true; the other value/null cases
remain null. Boolean operations evaluate both arguments. A decisive boolean
does not suppress an arithmetic failure in the other argument; null tests also
preserve such failures.

`if_else(condition, yes, no)` selects `yes` for true and `no` for false or null.
Decimal branches use a common scale and can include integer literals. A selected
value that needs more than 38 digits at that scale raises an overflow error.
`day.year()` returns the Gregorian year as Int64.
For integer and string columns, `is_in(values)` returns null for null inputs.
A missing value returns null if the list contains null, and false otherwise.

String expressions support `starts_with`, `ends_with`, and `contains`.
`like(pattern)` matches the whole string. Use `%` for any sequence and `_` for one
Unicode code point. `substr(start_1based, length)` counts code points starting
at one. These operations preserve nulls and match case exactly.

Group keys may be integers, Float64, Utf8, Boolean or Date32. Null keys form their own groups.
Use `group_by(*keys).agg()` or C++ `GroupBy(keys, {})` for one row per distinct tuple.
Group order is unspecified. Filter/project/limit preserve source order, subject
to any earlier unordered grouping. Direct column aliases retain field metadata;
computed expressions clear it. Schema metadata survives. Duplicate output names
and mixed scalar/reduction projections are errors.

`sort("key", "other", descending=[False, True])` orders rows by named columns.
Equal keys keep incoming order. Nulls come last by default in either direction;
use `nulls_first=True` to put them first. Sorting consumes all input before
producing output. Its index and engine-owned buffers must fit the query budget;
foreign Arrow buffers retain the usual imported-buffer accounting. There is no spill or
top-k optimization; `sort(...).limit(n)` still sorts the whole input.

## Joining queries

Both inputs must come from the same session. Use `left.join(right, on="id")`
for shared key names, or pass `left_on` and `right_on` for different names.
Lists match keys in order. Join keys support Int32, Int64, Float64, Utf8, Boolean, Date32 and Decimal128. Key types must agree. A null in any key prevents a match.

The default inner join returns every matching pair. A left join also returns
each unmatched left row with null right fields. Both retain all input columns.
Right fields that share a left name get `suffix` (default `"_right"`).
The resulting names must be unique. A cross join takes no keys and returns
every pair. The right input and its index must fit in working memory.

Use `how="semi"` to keep left rows with a match or `how="anti"` to keep
those without one. The optional `filter` expression sees fields from both
inputs, including suffixed names. Only pairs where it evaluates to true count
as matches. Semi and anti joins return the original left columns.

## Execution and lifetimes

Queries are immutable. In-memory array inputs and unchanged local Parquet scans
are repeatable; an imported Arrow stream has one admitted execution. Failed
admission does not consume that stream. After execution starts, failure or
cancellation does not make it reusable.

`limit(0)` validates the plan/schema without pulling input. Other limits stop
upstream work after the required rows, then drain already accepted work. Errors
from accepted work still propagate. Foreign stream callbacks and blocking file
I/O cannot be forcibly interrupted and can delay cancellation/close.

Results, exported Arrow objects and delivered batches remain valid after closing
their stream, session or runtime. Keep borrowed input storage immutable until
released. A `Result` has repeatable batch cursors/exports; a `Stream` is one
single-consumer cursor, so choose iteration or an Arrow consumer for that cursor.

The first execution failure is preserved; unpublished output is discarded and
accepted work drains. Already delivered batches remain valid. `Session.cancel()`
affects active queries in that session; closing the session rejects new work.
Closing a runtime drains its sessions and executors. Close is idempotent.

## Memory budgets

Each query has a working memory budget. It covers execution state, temporary
buffers and results that have not been handed to the caller.

- `collect()` keeps the whole result inside this budget until completion.
- `stream()` hands over one batch at a time. Once delivered, a batch belongs to
  the caller. Keeping earlier batches does not block the next pull.
- A slice keeps its entire backing allocation alive; two views of the same
  allocation count it once.

The runtime's `memory_limit` controls which queries can start. A query reserves
its full working budget at admission. A request fails immediately if its budget
exceeds the runtime limit, or if results you still hold leave too little space.
Release those results and retry. If active queries are the blocker, it may wait.
Smaller fitting queries can pass a larger waiting query.

An admitted stream keeps progressing even if the results you hold grow beyond
the runtime limit. **The runtime limit is not a cap on process memory.** Imported
Arrow data, some metadata, adapter/codec allocations and allocator overhead are
outside the working budget. The engine does not spill data to disk. A large
page, dictionary or group table can exhaust the budget even when streaming.

`runtime.stats()` / C++ `MemoryStats` expose `active_reserved_bytes`,
`working_live_bytes`, `held_bytes`, `imported_logical_bytes` and
`metadata_logical_bytes`. Logical imported/metadata totals are not RSS or unique
physical bytes.

## Errors

Python budget errors use `ResourceLimitError(MemoryError)`; actual allocation
failure can also raise `MemoryError`. Cancellation uses `CancelledError` and
Ctrl-C uses `KeyboardInterrupt`. Other binding/type/I/O/unsupported failures map
to ordinary Python exceptions. C++ uses exported `EngineError` with an `ErrorCode`.
Arrow C callbacks never propagate C++ exceptions: check status/error text and
release all exported objects.

## Common problems

| Problem | Next step |
| --- | --- |
| Import has no `Runtime` or `Session` | Check `quixote.__file__` in the interpreter you run. Use an isolated environment with `quixote-engine`; the unrelated `quixote` distribution shares the import name. |
| A query exceeds its budget | Use streaming for a large output, or increase the query budget and runtime limit together. Streaming still needs enough working memory for pages and group tables. |
| A second query cannot start while you hold results | Release unneeded results and retry. Raising the runtime limit allows more admission space. |
| An imported stream cannot run a second time | Import the producer again. A PyArrow RecordBatch input is repeatable; an imported Table uses its one-shot stream interface. |
| A Parquet field is unsupported | Select supported numeric/date fields with `columns=[...]`; see the [file matrix](parquet.md#supported-files). |
| Output already exists | Choose another path or explicitly pass `overwrite=True`. Failed writes preserve the existing destination. |
