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

See [docs/user/benchmarks.md](user/benchmarks.md) for current TPC-H reference
numbers and reproduction steps, [docs/design/engine.md](design/engine.md) for
architecture contracts, and [docs/releases/0.1.0a1.md](releases/0.1.0a1.md) for
the alpha release checklist.
