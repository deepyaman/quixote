# Quixote

Quixote runs queries on Arrow data and local Parquet files. Build the query in
Python or C++, then collect the result, stream its batches or write a Parquet file.

## Start here

1. [Install Quixote](installation.md) from source or a candidate wheel.
2. Run the [Python](python.md) or [C++](cpp.md) quickstart.
3. [Read and write Parquet](parquet.md).

## Current scope

The query engine supports nullable Int32, Int64, Float64, Boolean, Date32,
Decimal128 and Utf8 columns.

- Filter rows, select columns and compute expressions.
- Compute sum, count, average, minimum and maximum across all rows or by group.
  Use the grouped result in another query, for example to filter by a total.
- Join two queries with an inner, left, right, full, semi, anti or cross join. An optional
  filter on fields from both sides determines which candidate pairs match.
- Sort rows by one or more keys and limit the result. Sorting preserves the
  input order of rows with equal keys.

The standalone [Parquet reader and writer](parquet.md#supported-files) support
plain, dictionary and delta encodings. Scans can skip row groups, filter
dictionary IDs and use runtime filters from joins.

Write [SQL](sql.md) or build queries with the Python and C++ APIs. Quixote
supports window functions. Nested types and disk spilling remain open. The Python distribution, `quixote-engine`,
has no PyPI release yet. See [behavior and limits](semantics.md) for type,
ordering and memory rules. The source checkout includes Python query plans for
TPC-H Q1 through Q22 in `benchmarks/tpch/`.

Download the [page index](llms.txt) or the [complete guide with examples](llms-full.txt).
