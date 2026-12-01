# Python

With Quixote and PyArrow installed, run `examples/getting_started.py`
to filter a nullable Arrow column, compute a total and stream the selected values.

```python
--8<-- "examples/getting_started.py"
```

The filter keeps 1, 2 and 3. Adding 10 gives 11, 12 and 13, for a total of 36.
The example reads the result after the session and runtime close.

## Group and sort

To find the two regions with the highest average sale, group by region and sort
the averages. The second sort key breaks ties by region name.

```python
--8<-- "examples/grouped_averages.py"
```

Use `qe.col("sale").stddev_samp()` or `.var_samp()` for a sample. Use
`.stddev_pop()` or `.var_pop()` for the whole population. To keep an arbitrary
non-null label per group, include `qe.col("label").any_value()` in `agg()`.

You can also filter, select or aggregate again after grouping. Operations run
in their written order. Filtering before a limit can give a different result
from limiting before the filter.

To page through sales by amount, choose a fallback for missing payments, round
the amount, then skip the first row in sort order.

```python
--8<-- "examples/sales_page.py"
```

## Profile a query

Use `profile = query.collect(profile=True).profile`, then print
`profile.summary()` to see each operator's input and output rows, worker time,
I/O and spilling. Operator wall times add time across workers and may exceed
elapsed query time. An operator’s memory peak records query working bytes
while that operator allocates. `profile.to_dict()` returns the counters and phase spans.
Save `profile.to_chrome_trace_json()` to open the timeline in Perfetto, or send
`profile.to_otel_json()` to an OTLP/HTTP trace endpoint as `application/json`.

For streamed results, read `stream.profile` after EOF or `close()`.
`query.sink_parquet(path, profile=True)` returns the writer and query profile.
A scan records reads during execution. Footer reads used to construct the query
occur before profiling starts. `FilterAggregate` measures a fused predicate and
partial sum. Its output row count is the number of rows that passed the predicate.

Trace storage grows within the query memory budget. The timeline retains up to
65,536 phase spans and may retain fewer under memory pressure. `spans_dropped`
counts the rest. Operator counters continue throughout. A retained profile counts
toward the runtime’s caller-held memory until you release it.

## Build and run a query

- Use `session.from_arrow()` with an Arrow C Array or C Stream producer. A
  PyArrow RecordBatch can run repeatedly. Import a PyArrow Table again for a
  separate execution because it supplies a single-use stream.
- Pass names or expressions to `select()`. Use `qe.col("amount")` to refer to a
  column and `.alias("name")` to name an output. Use `datetime.date` and
  `decimal.Decimal` for date and exact decimal literals. Pass `bytes` to
  `qe.lit()` for Binary. A naive or UTC `datetime.datetime` creates a microsecond
  timestamp. Use `qe.float32` in casts and `qe.lit_float32(1.5)` for a
  single-precision literal. A Python float passed to `qe.lit` uses Float64.
  A Python integer passed to `qe.lit` uses Int64. Use typed literals such as
  `qe.lit_int8(-128)` and `qe.lit_uint64(2**64 - 1)`. Cast with descriptors
  such as `qe.uint16`. Integer membership lists accept the full UInt64 range.
  Use `qe.Type.binary()`, `qe.Type.timestamp("us")` or
  `qe.Type.timestamp("us", tz="UTC")` to compare schema descriptors.
- Use `qe.col("ordered").date_add_days(7)` to add a week and
  `qe.col("shipped").date_diff_days(qe.col("ordered"))` to count elapsed days.
  Extract calendar parts with `.month()` and `.day()`.
- Use `qe.col("name").trim().lower()` to remove surrounding spaces and
  lowercase ASCII letters. Chain `.concat(other)` to append another string.
  Use `.replace(old, new)` to replace literal text and `.split_part("/", -1)`
  to take the last field of a path.
  See [Behavior and limits](semantics.md) for whitespace and length rules.
- Use `qe.null_if(qe.col("amount"), 0)` to treat zero as missing. Use
  `qe.col("amount") % 10` to compute a remainder.
- Combine parenthesized comparisons with `&`, `|` and `~`.
- Read `query.schema` or call `query.explain()` to inspect a plan before
  execution. Call `collect()` or `stream()` to read results. Use
  `sink_parquet(path)` or `write_parquet(path)` to write them to a file.
- Read a collected result with `pa.table(result)` or `polars.from_arrow(result)`.
  To read incrementally, use `with query.stream() as stream:` and pass each
  batch to `pa.record_batch(batch)`. The context manager closes the stream
  even if you stop early.

Set `memory_limit` on an execution to override the session's query budget.
Byte limits accept integers or strings such as `"64 MiB"`. Set `max_contexts=1`
to run with one execution context. The wheel includes typed Python signatures.

Read `runtime.stats()` after collection to see how much memory the query used.
`peak_working_bytes`, `peak_reserved_bytes` and `peak_held_bytes` give the
maximum working, reserved and caller-held bytes over the runtime's lifetime.
Use a fresh runtime to measure one query.

## Window functions

Rank sales within each region and show the cumulative total on every sale.
The two sales tied for first place both include the full tie in their total.

```python
--8<-- "examples/window_sales.py"
```

Use `qe.col("amount").lag(default=0)` to read the preceding sale in the
same region. Chain another `window()` to change the partition or ordering.

## Disk spilling

Pass `spill_directory` to `Runtime` to let sorts, grouped aggregates and set operations write temporary runs. For example, `Runtime(spill_directory=path, max_spill_bytes="16 GiB")` caps live runs across queries.

## Compare two query results

Use `left.intersect(right)` for rows in both queries and `left.except_(right)`
for rows found only on the left. To compare counts as well, pass `all=True`.
For example, `actual.except_(expected, all=True)` returns the extra copies
in `actual`.

## Count distinct values

Use `distinct()` to keep one copy of each row. Use `count_distinct()` to count
different non-null values in a group. Omit the keys in `group_by().agg(...)`
to count across the whole input.

```python
--8<-- "examples/distinct_suppliers.py"
```
