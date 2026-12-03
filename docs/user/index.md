---
hide:
  - toc
---

# Quixote

<div class="qx-hero" markdown>

<p class="qx-lead">
An experimental C++20 query engine for Apache Arrow data and local Parquet files, with Python and C++ APIs. Built to explore vectorized execution, standalone Parquet I/O, and explicit memory accounting.
</p>

<div class="qx-actions" markdown>
[Install](installation.md){ .md-button .md-button--primary }
[Benchmarks and methodology](benchmarks.md){ .md-button }
[GitHub](https://github.com/wesm/quixote){ .md-button }
</div>

<div class="qx-metrics">
  <div class="qx-metric">
    <div class="qx-metric-value">46.2 s</div>
    <div class="qx-metric-label">TPC-H SF 100, Linux x86-64 (8 threads)</div>
  </div>
  <div class="qx-metric">
    <div class="qx-metric-value">42.7 s</div>
    <div class="qx-metric-label">TPC-H SF 100, Apple M4 (8 threads)</div>
  </div>
  <div class="qx-metric">
    <div class="qx-metric-value">1.26 GiB</div>
    <div class="qx-metric-label">Max peak working memory at SF 100</div>
  </div>
  <div class="qx-metric">
    <div class="qx-metric-value">0 deps</div>
    <div class="qx-metric-label">Standalone Parquet and Arrow C wheel</div>
  </div>
</div>

</div>

<div class="qx-chart" markdown>
![TPC-H SF 100 total execution time: Quixote vs DuckDB 2.0.1 vs DataFusion 55.0](assets/tpch-sf100-summary-light.svg#only-light)
![TPC-H SF 100 total execution time: Quixote vs DuckDB 2.0.1 vs DataFusion 55.0](assets/tpch-sf100-summary-dark.svg#only-dark)

<p class="qx-chart-note">
Informal reference run on identical Zstd Parquet files. Quixote has no SQL parser and runs hand-written physical plans, while DuckDB and DataFusion run SQL. See <a href="benchmarks/#methodology">methodology, hardware, and all 22 queries</a>.
</p>
</div>

## Quickstart

=== "Python"

    ```sh
    uv venv .venv --python 3.14
    uv pip install --python .venv/bin/python quixote-engine pyarrow
    ```

    ```python
    --8<-- "examples/getting_started.py"
    ```

=== "C++20"

    ```sh
    cmake -S examples/cpp -B build/quickstart -G Ninja -DCMAKE_PREFIX_PATH=/path/to/sdk
    cmake --build build/quickstart && ./build/quickstart/quixote_quickstart
    ```

    ```cpp
    --8<-- "examples/cpp/main.cc"
    ```

## What is built

<div class="grid cards" markdown>

-   **Arrow C Data and C Stream**

    19 nullable scalar types (integers, floats, Decimal128, UTF-8/Binary, dates, timestamps) plus Struct, List, LargeList, and Map. Zero `libarrow` runtime dependency.

-   **Vectorized C++20 operators**

    Filters, projections, UTF-8 regex, all 7 join types, grouped aggregates, window functions, set ops, and sort/top-K with runtime AVX2 and NEON dispatch.

-   **Standalone Parquet reader and writer**

    Reads V1/V2 and writes V2 flat and nested Parquet (Zstd, Snappy, LZ4, Gzip) with row-group, page-index, dictionary, and join runtime pruning.

-   **Memory budgets, spilling, and profiling**

    Query-wide working/reserved/held memory limits, disk spilling for large operators, and `QueryProfile` export to JSON, OTLP, or Perfetto traces.

</div>

## Scope

Both Python and C++ APIs are alpha (`0.1.0a1`) and may change. Quixote executes physical query plans directly and does not include a SQL parser.

Agent exports: [llms.txt](llms.txt) · [llms-full.txt](llms-full.txt)
