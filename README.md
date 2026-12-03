# Quixote

[![Docs](https://img.shields.io/badge/docs-quixote.sh-0f766e)](https://quixote.sh/)
[![Python](https://img.shields.io/badge/python-3.11%E2%80%933.14-3776ab)](https://quixote.sh/installation/)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599c)](https://quixote.sh/cpp/)
[![License](https://img.shields.io/badge/license-Apache--2.0-475569)](LICENSE)

Quixote is an experimental C++20 query engine for Apache Arrow data and local
Parquet files, with Python and C++ APIs. It is a research project built to
explore vectorized execution, standalone Parquet I/O, explicit memory budgets,
disk spilling, and zero-copy Arrow C Data/C Stream interchange.

Both APIs are alpha (`0.1.0a1`) and there is no SQL parser. Build physical
query plans in Python or C++, then collect results, stream batches, or write
Parquet. Full documentation lives at [quixote.sh](https://quixote.sh/).

## TPC-H reference benchmarks

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="https://quixote.sh/assets/tpch-sf100-summary-dark.svg">
  <source media="(prefers-color-scheme: light)" srcset="https://quixote.sh/assets/tpch-sf100-summary-light.svg">
  <img alt="TPC-H SF 100 total execution time: Quixote vs DuckDB 2.0.1 vs DataFusion 55.0" src="https://quixote.sh/assets/tpch-sf100-summary-light.svg" width="760">
</picture>

| Scale | Platform | Quixote | DuckDB 2.0.1 | DataFusion 55.0 | vs DuckDB | vs DataFusion | Max peak working |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SF 1 | Linux x86-64 | **0.58 s** | 0.95 s | 1.23 s | 1.65x faster | 2.14x faster | 57.5 MiB |
| SF 1 | Apple M4 | **0.40 s** | 0.61 s | 0.82 s | 1.52x faster | 2.03x faster | 55.4 MiB |
| SF 10 | Linux x86-64 | **4.63 s** | 7.74 s | 12.51 s | 1.67x faster | 2.70x faster | 177.7 MiB |
| SF 10 | Apple M4 | **3.97 s** | 6.02 s | 9.58 s | 1.51x faster | 2.41x faster | 169.9 MiB |
| SF 100 | Linux x86-64 | **46.19 s** | 77.80 s | 155.68 s | 1.68x faster | 3.37x faster | 1,294.3 MiB |
| SF 100 | Apple M4 | **42.70 s** | 63.56 s | 133.22 s | 1.49x faster | 3.12x faster | 1,293.8 MiB |

Informal engineering reference runs (commit `8c70ca9`, 8 threads, warm cache,
identical Zstd Parquet files, 22/22 verified results). Quixote executes
hand-written physical plans in `benchmarks/tpch/`, while DuckDB and DataFusion
parse, optimize, and run SQL. See
[methodology, hardware, per-query breakdown, and reproduction commands](https://quixote.sh/benchmarks/#methodology).

## Quickstart

Install `quixote-engine` in a fresh virtual environment and import it as
`quixote` (the unrelated `quixote` web framework uses the same import name).
The wheel has zero runtime Python dependencies; add `pyarrow` to exchange Arrow
batches:

```sh
uv venv .venv --python 3.14
uv pip install --python .venv/bin/python quixote-engine pyarrow
```

```python
import pyarrow as pa
import quixote as qe

sales = pa.record_batch({"shop": ["east", "west", "east"], "units": [4, 2, 7]})
with qe.Runtime() as runtime, qe.Session(runtime) as session:
    query = session.from_arrow(sales).filter(qe.col("shop") == "east")
    result = query.select(qe.col("units").sum().alias("sold")).collect()
    assert pa.table(result).to_pydict() == {"sold": [11]}
```

Prebuilt wheels target CPython 3.11 through 3.14 on Linux x86-64
(`manylinux_2_28`) and Apple Silicon (macOS 15 or later). See the
[installation guide](https://quixote.sh/installation/) for source builds and
the C++20 SDK.

## What is built

- **Arrow C Data and C Stream.** 19 nullable scalar types (signed/unsigned
  integers, Float32/64, Boolean, Date32/64, microsecond Timestamp, Decimal128,
  Utf8/LargeUtf8, Binary/LargeBinary) and nested Struct, List, LargeList, and
  Map columns without linking `libarrow`.
- **Vectorized physical operators.** Filters, projections, linear-time UTF-8
  regular expressions, inner/left/right/full/semi/anti/cross joins, scalar and
  grouped aggregates, union/intersection/difference, stable sort and top-K, and
  window functions with runtime AVX2 and NEON kernels.
- **Standalone Parquet I/O.** Reads V1/V2 and writes V2 flat and nested Parquet
  files (uncompressed, Zstd, Snappy, LZ4_RAW, Gzip) with row-group, page-index,
  dictionary, and join runtime pruning.
- **Memory budgets, spilling, and profiling.** Query-wide working, reserved,
  and caller-held memory accounting, optional disk spilling for large sorts,
  grouped aggregates, and set operations, and `QueryProfile` export to JSON,
  OTLP, or Perfetto traces.

## Links

- Documentation: [quixote.sh](https://quixote.sh/)
- Benchmarks and methodology: [quixote.sh/benchmarks/](https://quixote.sh/benchmarks/)
- Agent exports: [llms.txt](https://quixote.sh/llms.txt) · [llms-full.txt](https://quixote.sh/llms-full.txt)
- Examples: `examples/` and `benchmarks/tpch/`
