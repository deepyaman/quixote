# Development status

Quixote is an experimental C++20 query engine for Apache Arrow data and local
Parquet files with Python (`quixote-engine`) and C++20 APIs.

## Current baseline (`8c70ca9`)

- **Arrow interchange and types**: Arrow C Data and C Stream interchange for 19
  nullable scalar types and nested `Struct`, `List`, `LargeList`, and `Map`
  columns.
- **Physical operators**: filters, projections, linear-time UTF-8 regular
  expressions, inner/left/right/full/semi/anti/cross joins, scalar and grouped
  aggregates, union/intersection/difference, stable sort and top-K, and window
  functions.
- **Standalone Parquet I/O**: V1/V2 reader and V2 writer for flat and nested
  columns without linking `libarrow` or `libparquet`; supports uncompressed,
  Zstd, Snappy, LZ4_RAW, and Gzip compression, plus row-group and page-index
  pruning.
- **Runtime, memory, and spilling**: work-stealing CPU thread pool with bounded
  fairness, lock-free memory accounting, optional disk spilling for sorts,
  Grace hash joins, grouped aggregates, and set operations, and `QueryProfile`
  export (JSON, OTLP/HTTP JSON, and Perfetto trace JSON).
- **SIMD**: runtime-dispatched AVX2 (x86-64) and NEON (arm64) kernels verified
  against scalar implementations.
- **Verification**: 45 native CTest suites, 1,974 Python tests (Linux) / 1,964
  Python tests (macOS arm64), 16 relocated C++ SDK consumer checks, and TPC-H
  Q01–Q22 verified against DuckDB 2.0.1 at SF 1.0, SF 10, and SF 100 on both
  Linux x86-64 and Apple Silicon.

## Scaling past 32 cores (`bbc0da3`)

At SF 100 the 22 TPC-H queries took as long on 64 cores as on 32, and kept
only half of the 64 cores busy. Three causes are fixed:

- **Planning read the Parquet footer slowly on one thread.** Each `lineitem`
  scan spent 115 to 220 ms building objects for 146,000 column chunks. Row
  groups are now decoded in place.
- **Scans that publish in file order stalled together.** A scan feeding a
  join's build side could hold one or two finished batches per context, so 64
  contexts each read a row group and waited for the slowest. A filtered scan
  can now run 16 batches ahead while few rows are waiting.
- **Memory claims retried without bound.** Every allocation claimed budget
  bytes in a compare-and-swap loop that the other threads kept invalidating.
  A claim is now one subtraction, settled exactly when the budget is nearly
  used up.

Sum of the best of three runs per query, one socket of the dual EPYC 7763
host, one thread per pinned core:

| Cores | Before | After | Context switches before | After |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 22.3 s | 18.7 s | 7.6 million | 5.1 million |
| 32 | 22.5 s | 20.0 s | 1.8 million | 1.2 million |
| 16 | 32.9 s | 30.8 s | 0.44 million | 0.31 million |

No query is more than 3% slower at 64 cores. Q01 at 16 cores measured 7%
slower and has not been rechecked. These are not the published benchmark
numbers: they come from a diagnostic script, not `benchmarks/tpch/suite.py`.

Still open at 64 cores: Q09 (2.2 s), Q21 (2.3 s) and Q13 (2.1 s) are barely
faster. A join probe still publishes its output in strict order with one
pending batch per context, and Q13 spends 1.5 s finishing a 10-million-group
aggregation on about seven threads.

See [docs/user/benchmarks.md](user/benchmarks.md) for current TPC-H reference
numbers and reproduction steps, [docs/design/engine.md](design/engine.md) for
architecture contracts, and [docs/releases/0.1.0a1.md](releases/0.1.0a1.md) for
the alpha release checklist.
