# Benchmarks

Quixote runs TPC-H Q01 through Q22 over local Parquet files to test correctness and execution speed on Linux x86-64 (AVX2) and Apple Silicon (NEON). Every query is checked against DuckDB 2.0.1 and Apache DataFusion 55.0.0 on the exact same Parquet files.

<div class="qx-chart" markdown>
![TPC-H SF 100 total execution time: Quixote vs DuckDB 2.0.1 vs DataFusion 55.0](assets/tpch-sf100-summary-light.svg#only-light)
![TPC-H SF 100 total execution time: Quixote vs DuckDB 2.0.1 vs DataFusion 55.0](assets/tpch-sf100-summary-dark.svg#only-dark)
</div>

## Summary by scale factor

All 22 queries matched the verified golden outputs at every scale on both platforms (commit `8c70ca9`).

| Scale | Platform | Quixote | DuckDB 2.0.1 | DataFusion 55.0 | vs DuckDB | vs DataFusion | Max peak working |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| SF 1 | Linux x86-64 | **0.58 s** | 0.95 s | 1.23 s | 1.65x faster | 2.14x faster | 57.5 MiB |
| SF 1 | Apple M4 | **0.40 s** | 0.61 s | 0.82 s | 1.52x faster | 2.03x faster | 55.4 MiB |
| SF 10 | Linux x86-64 | **4.63 s** | 7.74 s | 12.51 s | 1.67x faster | 2.70x faster | 177.7 MiB |
| SF 10 | Apple M4 | **3.97 s** | 6.02 s | 9.58 s | 1.51x faster | 2.41x faster | 169.9 MiB |
| SF 100 | Linux x86-64 | **46.19 s** | 77.80 s | 155.68 s | 1.68x faster | 3.37x faster | 1,294.3 MiB |
| SF 100 | Apple M4 | **42.70 s** | 63.56 s | 133.22 s | 1.49x faster | 3.12x faster | 1,293.8 MiB |

SF 100 spans roughly 23 GiB of Zstd-compressed local Parquet files (600 million `lineitem` rows).

## Methodology

These are informal, back-of-the-envelope engineering numbers collected during development, not an audited or apples-to-apples SQL benchmark.

- **Hand-written plans vs SQL engines.** Quixote has no SQL parser or query optimizer. It executes hand-written Python physical plans in `benchmarks/tpch/`, while DuckDB 2.0.1 and Apache DataFusion 55.0.0 parse, plan, optimize, and execute standard TPC-H SQL (`tpch_queries()`).
- **Same inputs and boundary.** All three engines read the exact same Zstd-compressed Parquet files (`65,536` rows per row group) from local SSD with warm OS page cache, and materialize each query result into an Arrow table at the Python boundary (`pa.table(query.collect())` for Quixote, `.to_arrow_table()` for DuckDB and DataFusion).
- **Thread limits.** Every engine ran capped at `8` CPU threads: Quixote with `8` CPU threads (`2` I/O threads at SF 1/10, `8` I/O threads at SF 100), DuckDB with `threads=8`, and DataFusion with `target_partitions=8` and `TOKIO_WORKER_THREADS=8` using its default settings (`pushdown_filters=false`, which measured faster than `pushdown_filters=true` on these files).
- **Timing and verification.** Each query ran 1 warmup execution verified against golden Parquet outputs before taking the median of 5 timed runs (SF 1 and SF 10) or 3 timed runs (SF 100) on idle hosts, with zero disk spill under Quixote's memory limits (`2 GiB` / `4 GiB` / `8 GiB` query budget).
- **Quixote build.** Built with `-O2 -g0 -DNDEBUG`, vendored static Zstd 1.5.7, and runtime AVX2 (Linux) or NEON (Apple Silicon) dispatch.

### Hardware

| Host | CPU | SIMD | Memory | OS |
| --- | --- | --- | --- | --- |
| Linux workstation | AMD Ryzen Threadripper PRO 5995WX (64 cores, capped to 8 threads) | AVX2 | 512 GiB | Ubuntu Linux |
| Apple Silicon | Apple M4 (10 cores, capped to 8 threads) | NEON | 24 GiB unified | macOS |

### Reproduce locally

From a source checkout with the `interop` group installed:

```sh
# 1. Generate local Zstd Parquet tables, golden answers, and DuckDB reference timings
uv run --no-project benchmarks/tpch/generate.py build/tpch-data/sf1.0 --scale 1.0 --threads 8 --timing-runs 5

# 2. Run Quixote against DuckDB reference timings
uv run --no-sync python benchmarks/tpch/eval.py \
  --data-dir build/tpch-data/sf1.0 --mode benchmark \
  --runs 5 --threads 8 --io-threads 2 \
  --memory-limit "4 GiB" --query-memory-limit "2 GiB"

# 3. Run Apache DataFusion 55.0.0 on the same Parquet files
TOKIO_WORKER_THREADS=8 uv run --no-project benchmarks/tpch/bench_datafusion.py \
  --data-dir build/tpch-data/sf1.0 --threads 8 --runs 5
```

Replace `--scale 1.0` with `10` or `100` (using `--runs 3 --io-threads 8 --memory-limit "16 GiB" --query-memory-limit "8 GiB"` at SF 100) to run the larger scales.

## Per-query SF 100 breakdown

<div class="qx-chart" markdown>
![Per-query TPC-H SF 100 latency for Q01 through Q22 across Linux x86-64 and Apple Silicon M4](assets/tpch-sf100-queries-light.svg#only-light)
![Per-query TPC-H SF 100 latency for Q01 through Q22 across Linux x86-64 and Apple Silicon M4](assets/tpch-sf100-queries-dark.svg#only-dark)
</div>

Median elapsed milliseconds per query at SF 100 (`8` threads) and max Quixote peak working memory (`MiB`):

| Query | Linux Quixote | Linux DuckDB | Linux DataFusion | M4 Quixote | M4 DuckDB | M4 DataFusion | Peak MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Q01 | 2,205.4 | 3,293.0 | 5,723.1 | 2,592.1 | 2,830.0 | 4,922.1 | 20.0 |
| Q02 | 456.0 | 735.7 | 1,611.0 | 375.7 | 553.8 | 1,223.0 | 110.6 |
| Q03 | 2,469.8 | 4,076.7 | 4,654.3 | 2,143.2 | 2,971.0 | 3,478.0 | 786.1 |
| Q04 | 1,464.2 | 2,410.7 | 2,259.5 | 1,370.4 | 1,945.0 | 1,587.9 | 472.9 |
| Q05 | 2,833.8 | 4,333.4 | 6,882.7 | 2,581.4 | 3,535.7 | 5,192.0 | 254.0 |
| Q06 | 1,074.8 | 1,810.2 | 2,214.0 | 1,009.3 | 1,434.5 | 1,682.6 | 11.0 |
| Q07 | 2,994.7 | 4,009.0 | 13,157.0 | 2,454.5 | 3,272.4 | 8,867.4 | 349.9 |
| Q08 | 3,514.2 | 5,367.2 | 6,623.9 | 3,429.3 | 4,258.2 | 5,678.3 | 208.1 |
| Q09 | 5,291.0 | 7,319.9 | 11,912.1 | 4,505.0 | 6,365.1 | 10,520.0 | 1,294.3 |
| Q10 | 2,560.8 | 4,332.6 | 5,274.3 | 2,091.5 | 3,253.1 | 5,031.5 | 1,071.8 |
| Q11 | 384.0 | 636.7 | 1,707.2 | 304.3 | 543.7 | 1,240.2 | 410.5 |
| Q12 | 1,422.0 | 2,268.2 | 3,316.8 | 1,581.3 | 1,757.0 | 3,814.2 | 99.8 |
| Q13 | 2,586.1 | 5,117.1 | 6,110.5 | 2,588.6 | 4,844.0 | 4,880.2 | 326.5 |
| Q14 | 1,985.5 | 2,854.8 | 2,653.7 | 2,046.2 | 2,486.3 | 3,035.5 | 642.3 |
| Q15 | 2,125.3 | 2,715.6 | 5,250.8 | 1,956.5 | 2,270.6 | 4,993.9 | 701.3 |
| Q16 | 409.1 | 720.1 | 918.7 | 344.1 | 562.8 | 709.2 | 332.9 |
| Q17 | 1,903.8 | 4,435.3 | 13,610.9 | 1,951.4 | 3,494.2 | 11,555.0 | 135.3 |
| Q18 | 1,509.9 | 6,027.7 | 32,672.2 | 1,272.3 | 4,337.3 | 23,401.5 | 26.0 |
| Q19 | 1,992.2 | 3,066.4 | 4,596.8 | 2,176.6 | 2,701.9 | 3,359.7 | 37.0 |
| Q20 | 2,184.1 | 3,315.9 | 4,375.2 | 2,187.6 | 2,801.2 | 3,881.1 | 202.2 |
| Q21 | 4,252.9 | 7,960.9 | 19,099.4 | 3,307.7 | 6,604.4 | 23,467.7 | 1,084.6 |
| Q22 | 571.8 | 988.5 | 1,050.8 | 428.3 | 739.0 | 696.3 | 261.6 |

## Feature status

| Area | Status | Notes |
| --- | --- | --- |
| Arrow scalar types | Implemented | 19 nullable types via Arrow C Data / C Stream |
| Nested Arrow types | Implemented | Struct, List, LargeList, Map (including nested Parquet I/O) |
| Physical operators | Implemented | Filter, project, all 7 joins, groupby, aggregates, sort, top-K, window, set ops, UTF-8 regex |
| Standalone Parquet | Implemented | V1/V2 reader, V2 writer, Zstd/Snappy/LZ4_RAW/Gzip, row-group and page-index pruning |
| Spilling & budgets | Implemented | Query-wide working/reserved/held accounting; disk spill for sort, Grace joins, grouping, set ops |
| Profiling | Implemented | Operator counters, JSON, OTLP/HTTP JSON, Perfetto traces (`QueryProfile`) |
| SIMD dispatch | Implemented | Runtime AVX2 (x86-64) and NEON (arm64) kernels verified against scalar implementations |
| SQL parser | Out of scope | Physical plan API only |
| API & ABI stability | Experimental | Alpha (`0.1.0a1`); Python and C++ APIs may change |
