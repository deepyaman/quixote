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

## Scaling past 32 cores (`ecad311`)

At SF 100 the 22 TPC-H queries took as long on 64 cores as on 32, and kept
only half of the 64 cores busy. Four causes are fixed:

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
- **Ordered join probes waited their turn.** A context that finished a later
  4,096-row range waited for every earlier range, and each finished range woke
  all the waiters. Finished output is now parked in order and the context goes
  on probing.

Sum of the best of three runs per query, one socket of the dual EPYC 7763
host, one thread per pinned core:

| Cores | Before | After | Context switches before | After |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 22.3 s | 16.6 s | 7.6 million | 2.2 million |
| 32 | 22.5 s | 19.6 s | 1.8 million | 0.72 million |
| 16 | 32.9 s | 30.8 s | 0.44 million | 0.23 million |

At 8 cores the total is 52.8 s with these changes; the baseline was not
measured with the same script. No query is more than 2% slower at 64 or 32
cores. These are not the published benchmark numbers: they come from a
diagnostic script, not `benchmarks/tpch/suite.py`.

Still open at 64 cores: Q13 is unchanged at 2.1 s. After its scan ends it
spends about 1.2 s finishing a 10-million-group aggregation, and raising the
8-partition cap on the group merge did not help. Q09 (1.7 s) and Q21 (1.8 s)
are next: their scans still run at about half the cores.

See [docs/user/benchmarks.md](user/benchmarks.md) for current TPC-H reference
numbers and reproduction steps, [docs/design/engine.md](design/engine.md) for
architecture contracts, and [docs/releases/0.1.0a1.md](releases/0.1.0a1.md) for
the alpha release checklist.
