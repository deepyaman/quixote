# Quixote

Quixote runs queries on Arrow data and local Parquet files. Build the query in
Python or C++, then collect the result, stream its batches or write a Parquet file.

## Start here

1. [Install Quixote](installation.md) from source or a candidate wheel.
2. Run the [Python](python.md) or [C++](cpp.md) quickstart.
3. [Read and write Parquet](parquet.md).

## Current scope

The engine accepts 19 nullable scalar types, including integers, floats,
decimals, strings, bytes, dates and timestamps. Struct, List, LargeList and Map
can hold scalars or other nested types. See the [type table](semantics.md#values-and-reductions)
for the full list.

- Filter rows, select columns and compute expressions.
- Compute sum, count, average, minimum and maximum across all rows or by group.
  Use the grouped result in another query, for example to filter by a total.
- Join two queries with an inner, left, right, full, semi, anti or cross join. An optional
  filter on fields from both sides determines which candidate pairs match.
- Sort rows by one or more keys and limit the result. Sorting preserves the
  input order of rows with equal keys.
- Apply window functions or combine results with union, intersection and difference.
- Use a spill directory for large sorts, grouped aggregates, intersections and differences.
- Inspect time and memory by operator and export traces. See [profiling](profiling.md).

The standalone [Parquet reader and writer](parquet.md#supported-files) support
flat and nested columns. Scans can skip row groups and indexed pages, filter
dictionary IDs and use runtime filters from joins.

Use the Python or C++ expression API to build a query. Quixote has no SQL parser. See [behavior and limits](semantics.md) for type,
ordering and memory rules. The source checkout includes Python query plans for
TPC-H Q1 through Q22 in `benchmarks/tpch/`.

Download the [page index](llms.txt) or the [complete guide with examples](llms-full.txt).
