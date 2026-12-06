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

## High-thread contention (`c9a3c4e`)

At 64 threads, Q22 and Q13 ran slower than at 8. Each aggregate scan morsel
woke every waiting context, and each woken context took the runtime lock about
four times before waiting again: Q22 at SF 100 woke 3.5 million contexts and
took the lock 16 million times. `c9a3c4e` removes that per-morsel wake, makes
CPU task entry lock-free, hands a finished context's successor to the same
worker, replaces the pool's park lock with atomic accounting, and lets internal
channels buffer several batches when memory allows.

Measured on the Linux workstation at SF 100, two runs each, in-process:

| Query | 8 threads | 64 threads before | 64 threads after |
| --- | ---: | ---: | ---: |
| Q22 | 0.67 s | 6.6 s | 0.38 s |
| Q13 | 2.8 s | 8.8 s | 2.1 s |
| Q02 | 0.46 s | 1.15 s | 0.61 s |

Q02 is still slower at 64 threads than at 8. It makes about 1.3 million
voluntary context switches, from many join and publication wakes that each
wake about one context. That is the next contention case to study.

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

### Q13's count merge

Q13 counts orders per customer. Each context counts into its own array over
the customer key range, 30 MB each, and the arrays are added together when
the scan ends. One context added all of them, 32,768 keys per invocation, and
then freed them: 1.2 s on one thread with 64 contexts, while the scan itself
took 0.7 s. That is why Q13 was slower on 64 cores than on 32. The earlier
note here blamed the 8-partition group merge, which Q13 does not use.

The contexts now split the key range between them to add the arrays, each
frees its own, and all of them emit the merged counts. Best of three runs,
same host and script as above:

| Cores | Q13 before | Q13 after | All 22 queries before | After |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 2,087 ms | 1,014 ms | 16.47 s | 15.44 s |
| 8 | 3,238 ms | 3,146 ms | 52.52 s | 52.38 s |

Q22 also got faster, from 428 ms to 336 ms at 64 cores. Four
queries measured 3% to 12% slower in that sweep (Q16, Q18, Q17, Q05). Seven
more runs of each build, alternated twice, put them within 3% of each other.

### Parallel join builds and unordered scans

At 64 cores, single-threaded hash-join build work stalled upstream scans and left
large pauses between stages: `JoinState::Invoke` decoded build keys on one
thread, `IntegerIndex` initialized and filled dense and paired slot tables on
one thread, and `MakeFilters` allocated, zeroed, and populated large runtime
filter bitmaps (up to 134 MiB) on one thread. Unordered scan pipelines also
contended on `Pipeline::mutex_` and `OrderedBatches` when feeding downstream
joins or aggregates.

Integer join builds with multiple contexts now stage batches without decoding
keys under the build lock, extract keys and order/run metadata in parallel at
EOF into uninitialized storage, fill dense and paired slot tables across
disjoint key partitions, and zero and populate large runtime filter bitmaps in
parallel. Unordered internal-sink scans now push directly to their output
channel without taking `Pipeline::mutex_`, and filter-only semi-joins forward
bursts with `try_to_lock`.

Paired SF 100 medians (3 runs per query, pinned to 64 physical cores on a
64-core Threadripper PRO 5995WX, `io_threads=8`; diagnostic script, not the
published `benchmarks/tpch/suite.py` sweep):

| Scope | Before | After | Speedup |
| --- | ---: | ---: | ---: |
| All 22 TPC-H queries @ 64 cores | 15.59 s | 12.60 s | 1.24x |
| Q03 @ 64 cores | 1,054 ms | 604 ms | 1.75x |
| Q09 @ 64 cores | 1,770 ms | 1,222 ms | 1.45x |
| Q21 @ 64 cores | 1,778 ms | 1,330 ms | 1.34x |
| Q13 @ 64 cores | 938 ms | 803 ms | 1.17x |

Representative 8-core checks on the same host also improved or stayed flat
(Q03 1.08x, Q05 1.03x, Q09 1.10x, Q13 1.05x, Q15 1.00x, Q21 1.26x).

Still open at 64 cores:

- Q13 still allocates 64 × 30 MiB per-context dense count arrays (1.92 GiB,
  ~693k minor page faults, ~187 ms merge), saturating L3/DRAM during the
  `orders` scan.
- Q21's late `SharedResult` replay into the final semi-join runs near 1 core
  for ~150 ms across 6,645 small batches.

## SQL frontend (in progress on `feature/sql-and-adbc`)

- `Session::Sql`/`Execute` and Python `session.sql`/`execute`/`register` lower
  PostgreSQL-style SQL with DuckDB analytical conventions into `Query` plans.
  Design: [docs/design/sql-and-adbc.md](design/sql-and-adbc.md).
- DuckDB's unmodified TPC-H Q01–Q22 SQL matches DuckDB 2.0.1 names, Arrow types,
  decimal scales, rows and order at SF 0.01 (`tests/tools/test_tpch_sql.py`)
  and was checked once at SF 1 on Linux x86-64. The only type difference is
  `SUM(int)`: `int64` instead of `decimal(38, 0)` (Q12).
- Limitation: SQL plans are correct but slower than the hand-written TPC-H plans.
  Warm SF 1 medians on Linux x86-64 with 8 CPU threads: Q01 84 ms (hand-written
  29 ms), Q03 183 ms (37 ms), Q07 860 ms (39 ms), Q18 869 ms (21 ms), Q19 860 ms
  (32 ms). Likely causes: wider decimal arithmetic, no column pruning through
  joins and first-table join order. Published benchmarks still use the
  hand-written plans.
- ADBC 1.1 driver: `Quixote::adbc` (static) and `libquixote_adbc` (exports only
  `AdbcDriverInit` and `QuixoteAdbcDriverInit`; links no Arrow, Python or Parquet
  shared library), bundled in the Python package as `quixote.adbc`. Checked by C11
  tests (static and `dlopen`), `adbc_driver_manager` tests, and a manual build of a
  C consumer against a relocated installed SDK on Linux x86-64. Not yet part of
  `scripts/qualify_install.py` or verified on macOS.
- ADBC Driver Foundry validation suite (`validation/`, framework pinned to
  `e4c18a5`; `uv run --project validation pytest validation/tests`): on Linux
  x86-64 against `build/dev`, 326 tests pass and 12 skip (first run: 140
  passed). The skips are features declared unsupported: CHECK, foreign-key,
  primary-key and unique constraint metadata (4), statistics, a second catalog's
  table schema, changing the current catalog, changing the current schema,
  ingest into and replacement in a second catalog, transactions, and decimals
  with a negative scale. `validation/queries` records where Quixote keeps a time
  zone or large offsets that the suite normalizes, and marks `TIMESTAMP(p)`
  precision as partial (stored at an Arrow unit, not rounded to p digits). The
  wheel workflow runs the suite against a candidate wheel's driver on Linux and
  macOS. Parquet does not yet read or write non-microsecond timestamps, zones
  other than UTC or time-of-day types.

## Vortex scan and writer (on `feature/vortex-scan`)

- Optional `Quixote::vortex` component (`QUIXOTE_BUILD_VORTEX`, off by default)
  wraps Vortex 0.93.0's C FFI (commit `c1439e6`, Rust 1.99.1). C++ `ScanVortex`,
  `WriteVortex`, `EnableVortexSql`, `RegisterVortex`; Python `scan_vortex`,
  `sink_vortex`; SQL `read_vortex` and `COPY ... (FORMAT VORTEX)`. Not in the
  default wheel or ADBC. Design and research plan:
  [docs/design/vortex.md](design/vortex.md); reference: [docs/vortex.md](vortex.md).
- Verified on Linux x86-64 only: 57 native tests (5 Vortex), 1,818 Python tests
  with Vortex and Parquet enabled, the GCC ASan/UBSan runner over all 5 Vortex
  targets (`benchmarks/experiments/vortex_baseline/sanitize.toml`; Rust code not
  instrumented), installed-SDK consumers (`lib` and `lib/x86_64-linux-gnu`), a
  build with the component off, and TPC-H Q01–Q22 at SF 1 returning identical
  results from Quixote-written Vortex files and the original Parquet
  (`benchmarks/tpch/vortex_parity.py`).
  macOS arm64 is not yet built or tested.
- Sizes from the RelWithDebInfo development build: `libquixote_vortex.a` 8.3 MB,
  Rust `libquixote_vortex_ffi.a` 155 MB (no Rust debug info), a linked test
  executable about 149 MB. SF 1 tables: 253 MB as Vortex, 221 MB as Parquet.
  No timing has been measured; the first scan pushes down only column selection.
- Found while qualifying: Vortex 0.93 never fully frees a session that has run a
  scan (about 90 KB, RSS +91 KB per scan over 2,000 scans with one session each).
  Queries now share one session that rotates only when a scanned file is
  replaced; RSS then stayed flat over 2,000 scan queries. Vortex also reads
  paths as globs, so Quixote resolves paths and rejects glob characters.
  Neither is reported upstream yet.
- Not yet supported: nested columns with string or binary values (the writer
  refuses them; Arrow import converts views only at the top level), and
  profiles label Vortex operations `ParquetScan`/`ParquetWrite`.

### E1: fetching rows by position (on `feature/vortex-experiments`)

The question: can Vortex fetch k rows by position much more cheaply than
Quixote's best Parquet path, once every fetched value is consumed?
- **Vortex side:** a private take scan reading Vortex's row-index selection.
- **Parquet side:** a `row_id IN (...)` filter, which uses Quixote's page-index
  pruning.
- **Data:** TPC-H SF 1 `lineitem` plus `row_id`; 6.0 M rows, 17 columns.
  Parquet is 161 MB, with 131,072-row groups, 8,192-row pages and page indexes.
  Vortex is 178 MB, default layout: FastLanes bit-packing, dictionaries, FSST
  for `l_comment`, and `row_id` as a computed sequence.

Two independent seven-block series per condition ran on Linux x86-64
(`benchmarks/experiments/vortex_fetch/`), with frozen evidence
`build/experiment/vortex-e1-evidence.tar.zst`. Each run checked the row count
and a checksum of every fetched value. Vortex is the candidate and the ratios
are for seed 1 / seed 2. The host was shared: load averages were 12–21 on 128
CPUs during the warm series and 36–43 during the cold ones.

| Case (file reused) | Warm speed | Cold speed | Bytes read per request, Parquet → Vortex |
| --- | ---: | ---: | --- |
| 1 row | 2.31–2.43× | 1.19–1.41× | 0.25 → 4.5 MB warm; 0.54 → 6.6 MB from the device cold |
| 1,024 clustered | 5.02–5.09× | 2.83–3.15× | 0.28 → 4.5 MB; 0.61 → 6.7 MB |
| 32 scattered | 2.56–2.87× | 1.84–1.95× | 6.9 → 106 MB; 9.8 → 113 MB |
| 1,024 scattered | 8.21–8.81× | 9.29–10.75× | 122 → 178 MB; 154 → 178 MB |

Opening the file per request ("fresh") gave similar warm ratios: 2.1–3.0×
below 1,024 rows and 4.5–8.5× at 1,024. Vortex used 10–47% of Parquet's CPU,
except for 32 scattered rows (87–89%). Single-row cold wins were narrow:
5–6 of 7 pairs, with similar p95.

What this means:
- The falsifier did not trigger. Through the C interface and the engine, on a
  local NVMe drive, Vortex fetched rows faster than indexed Parquet in every
  case.
- The win comes from CPU efficiency and a few large reads, not from reading
  less. To fetch one row, Vortex read about 12× the bytes Parquet did. For 32 or
  more scattered rows it read nearly the whole file. The C-interface scan does
  not prune I/O to the selected rows; Vortex's Rust benchmark uses a different
  scanner. On bandwidth-limited storage, such as object stores, this would
  likely reverse.
- Quixote's Parquet point lookups have their own fixed cost: about 130 read
  calls and 2.6 ms for one row. That is Parquet-side work worth doing whatever
  happens with Vortex.
- Apple M4 (kenn-mini-01, warm cache only; macOS has no unprivileged per-file
  cache eviction, and no read counters): two more seven-block series, all 168
  runs validated against the same checksums as Linux. Vortex was faster in every
  case and pair: 1.65–1.95× for 1 or 32 rows, at 27–43% of Parquet's CPU;
  3.4–3.7× for 1,024 clustered rows; 8.5× for 1,024 scattered rows, at about 10%
  of the CPU. Evidence: `build/experiment/m4-vortex-e1e2-evidence.tar.zst`. The
  Apple runs used a probe that draws positions from `mt19937_64` directly
  (`8f97744`), because `std::uniform_int_distribution` differs between
  libstdc++ and libc++. The Linux series used the earlier draw.
- Decision: proceed to E3 (top-K late materialization) for local files. Before
  any remote-storage claim, find out why the C path over-reads, upstream if
  needed.

### E2: string filters with pushdown (on `feature/vortex-experiments`)

The question: does filtering strings inside Vortex speed up whole queries over
Quixote's Parquet path? E2 ran on one ClickBench partition, `hits_0`: 1 M rows
of `URL`, `Title`, `Referer` and `SearchPhrase`, plus three integer columns.
Parquet is 44.3 MB and Vortex 44.7 MB. Quixote's Parquet writer
dictionary-encodes the strings. Vortex 0.93 stored them as dictionaries whose
values use its `onpair` string encoding, not FSST, so this measures dictionary-
and compressed-domain filtering inside Vortex.

Each query was compared three ways: Quixote's Parquet scan, the Vortex scan
without pushdown, and with pushdown. The pushdown run used a research build
with the recorded `LIKE` patch. There were two seven-block series on Linux
x86-64 (`benchmarks/experiments/vortex_filter/`), with evidence frozen in
`build/experiment/vortex-e2-evidence.tar.zst`. Every run matched a checksum
of all result values. The host load average was about 4–13 on 128 CPUs.

| Query | Pushdown vs Parquet | CPU vs Parquet | No pushdown vs Parquet |
| --- | ---: | ---: | ---: |
| `URL LIKE '%google%'`, count (`URL`: 275 k distinct) | 1.42–1.46× | 0.54–0.55 | 1.06–1.08× |
| same, returning the URLs | 14.9–15.1× | 0.24 | 1.16–1.19× |
| `URL` equality | 2.26–2.27× | 0.37 | 1.03–1.07× |
| `Title LIKE '%Google%'` | 2.32–2.37× | 0.35 | 0.65–0.67× |
| `SearchPhrase LIKE '%google%'` | 1.53–1.57× | 0.39 | 0.62–0.63× |

What this means:
- The falsifier did not trigger. On the high-cardinality `URL` column, pushdown
  improved both latency and CPU, and all 70 paired runs per comparison favored
  pushdown.
- The gain comes from filtering inside Vortex. Without pushdown, Vortex only
  matched Parquet on `URL` and was a third slower on `Title` and `SearchPhrase`:
  converting string views and copying into the budget costs more than Parquet's
  own decode.
- Much of the 15× projected case is a Quixote Parquet weakness. Returning the
  95 matching URLs cost about 75 ms more than counting them, so the Parquet path
  appears to decode far more of `URL` than the survivors. That is worth fixing
  independently.
- Apple M4 (kenn-mini-01): two more seven-block series, all 210 runs validated.
  Pushdown was faster still: 2.47–2.48× for the `URL LIKE` count, 13.1–13.3×
  projected, 3.96–3.97× for `URL` equality, 3.61–3.65× for `Title LIKE` and
  2.94–2.99× for `SearchPhrase LIKE`, at 15–26% of Parquet's CPU. Unlike Linux,
  Vortex without pushdown was also faster on the `URL` queries (1.37–1.70×).
- Shipped builds push only comparisons. `LIKE` needs a Vortex C constructor,
  now proposed upstream as vortex-data/vortex#12864.

### E3: top-K late materialization (on `feature/vortex-experiments`)

The question: can a top-K query rank rows on a narrow key and fetch only the
K winning rows, and does Vortex's positional fetch make that pay where Parquet
cannot? E3 used the E1 data: SF1 `lineitem` (6 M rows, 17 columns) plus
`row_id`. It returns the K rows with the highest `l_extendedprice`, ties broken
by `row_id`.

- **Eager**: scan every column, sort and limit.
- **Late**: rank `(l_extendedprice, row_id)` only, then fetch the K rows. Vortex
  fetches them by position with a take scan. Parquet uses a `row_id IN (...)`
  filter with page-index pruning, its best option today. The probe then
  restores rank order.

The late plan is written by hand in `benchmarks/vortex/topk_probe.cc`; the
engine does not rewrite queries this way yet. Every run hashed all values of
the K rows in rank order and matched one pinned checksum per K, across formats,
strategies and hosts. Recipe: `benchmarks/experiments/vortex_topk/`. Each run
is 5 queries. Two seven-block series per host (all 224 runs validated per host).
Linux host load was about 15 on 128 CPUs.

| K | Vortex late vs Parquet eager | CPU | Vortex late vs Parquet late | Parquet late vs Parquet eager |
| ---: | ---: | ---: | ---: | ---: |
| Linux x86-64 | | | | |
| 10 | 10.7–10.9× | 0.17–0.18 | 1.04–1.07× | 10.1–10.3× |
| 100 | 8.3–8.8× | 0.23–0.24 | 1.73–1.78× | 4.8–4.9× |
| 1,000 | 7.0–7.1× | 0.25–0.26 | 4.5–4.6× | 1.53–1.54× |
| 10,000 | 5.4–5.7× | 0.27–0.28 | 4.6–4.7× | 1.19–1.21× |
| Apple M4 | | | | |
| 10 | 8.6–8.8× | 0.17 | 1.10–1.12× | 7.8–8.0× |
| 100 | 7.2–7.2× | 0.19–0.20 | 1.54× | 4.6–4.8× |
| 1,000 | 6.1–6.3× | 0.21 | 4.3× | 1.43–1.46× |
| 10,000 | 4.6–4.7× | 0.25 | 4.3–4.4× | 1.07× |

Every one of the 7 pairs favored Vortex late in every comparison above.

What this means:
- The falsifier did not trigger. At small K the second pass costs little and
  ties stay in order: on Linux at K=10, one late query took about 140 ms on
  either format, against about 1.5 s for eager Parquet.
- Late materialization is worth having for both formats. At K=10 it gave
  Parquet the same 8–10× as Vortex. The first pass, a two-column scan and
  top-K, dominates there.
- Vortex keeps the gain as K grows; Parquet loses it. At K=10,000 Parquet late
  was barely faster than eager, while Vortex late stayed 4.6–5.7× faster at a
  quarter of the CPU. The likely cause, not yet profiled: page-index pruning on
  `row_id` keeps every page that holds a winner, and 1,000 scattered winners
  fall in nearly every page, so the fetch decodes most of the file. Vortex
  also reads nearly the whole file for scattered fetches (E1), so its
  advantage appears to be in decoding only the selected rows.
- Eager Vortex was 1.2–1.5× faster than eager Parquet, but used 1.25–1.48× its
  CPU.
- The Apple probe was built in the E2 research tree, which carries the `LIKE`
  patch; E3 does not use `LIKE`. Linux used the unpatched development tree.
  Evidence: `build/experiment/vortex-e3-evidence.tar.zst` (Linux) and
  `build/experiment/m4-vortex-e3-evidence.tar.zst` (Apple).
- Decision: late materialization belongs in the engine, as a plan rewrite for
  sort-and-limit over a scan that can fetch rows by position. Vortex provides
  that today. Parquet would need a position-based fetch of its own to keep the
  gain past small K.

## Windows

- clang-cl (LLVM 23.1.6) with the MSVC runtime builds core, Parquet, the ADBC
  driver and the Python extension; setup is in
  [docs/development.md](development.md#windows). The `Windows` workflow runs the
  native, Python and ADBC validation tests on windows-2025 (x86-64).
- Checked on a Windows 11 ARM64 host: all 52 native tests pass natively and as an
  x86-64 build under emulation. The x86-64 build also passes 1,783 Python tests
  (17 skipped: a POSIX signal test, `os.replace` over an open file, and two
  Linux-only accounting checks) and the validation suite (326 pass, 12 skip).
  Python tests need pyarrow, which has no Windows ARM64 wheels.
- Container growth differs from libstdc++: three Python memory-limit tests and one
  native join test need 3–35% more working memory on Windows and use measured
  Windows limits.
- Not yet: Windows wheels, installed-SDK qualification, `QUIXOTE_TASK_TRACE` and
  the release bundle.
  The SQL front end needs about 1.5 MiB of stack at its nesting limits, more than
  a default Windows thread (1 MiB) or macOS secondary thread (512 KiB) provides.

See [docs/user/benchmarks.md](user/benchmarks.md) for current TPC-H reference
numbers and reproduction steps, [docs/design/engine.md](design/engine.md) for
architecture contracts, and [docs/releases/0.1.0a1.md](releases/0.1.0a1.md) for
the alpha release checklist.
