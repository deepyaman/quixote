# Quixote

Quixote runs queries on Arrow data and local Parquet files. Build a query in
Python or C++, filter rows, select columns, compute sums or counts, then return
Arrow results or write Parquet. Query execution runs in C++.

## Start here

1. [Install Quixote](installation.md) from a candidate wheel or source.
2. Run the [Python](python.md) or [C++](cpp.md) quickstart.
3. [Read and write Parquet](parquet.md) with a complete working example.

The Python distribution is `quixote-engine`; the import is `quixote`. It is not
published on PyPI yet. Python wheels include Parquet and need no compiler.
PyArrow and Polars are optional ways to supply or consume Arrow data.

## Current scope

The alpha supports int64, boolean, Date32 and decimal128 columns, including
nulls. Queries support filtering, projection, scalar/grouped sum and count,
joins, stable sorting and limits. You can continue a query after aggregation and choose collection
or streaming for its results.

APIs may change. SQL, spilling, strings and floating point are
not implemented. The TPC-H example covers exact decimal Q6. The
[Parquet matrix](parquet.md#supported-files) lists file support;
[behavior and limits](semantics.md) covers nulls, ownership and memory.

For coding agents, start with [llms.txt](llms.txt), or read the
[complete guide as text](llms-full.txt). These exports include the same examples
as the pages above.
