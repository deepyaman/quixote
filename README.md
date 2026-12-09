# Quixote benchmark data

Result files written by Quixote's benchmark harness. This branch has no code
and shares no history with `main`. Nothing here is built, tested or shipped.

Result files stay off `main` and off code branches. The charts on the
benchmarks page are drawn from a checkout of this branch:

```sh
git fetch origin benchmark-data
git worktree add build/benchmark-data benchmark-data
uv run scripts/render_benchmark_charts.py
```

## What is here

Every directory under `tpch/` is the output directory of one run of the
harness, copied whole and never edited. Each `suite.json` records the source
commit, the exact command for every run and the CPUs it was bound to.

| Directory | What it holds |
| --- | --- |
| `tpch/sf100-8t/` | SF 100 at 8 threads on a Linux workstation and an Apple M4 laptop, from commit `8c70ca9`. These runs predate the suite, core pinning and the Acero runner. |
| `tpch/sf100-scaling/sweep/` | The first core-scaling sweep on one socket of a dual AMD EPYC 7763 server: four engines at 64 down to 2 cores. Its Quixote runs predate the high-thread contention fix (`c9a3c4e`). |
| `tpch/sf100-scaling/rerun/` | The same host and data after that fix: Quixote at every core count from 64 down to 1, plus the 1-core DuckDB and Acero runs the sweep had not reached. |
| `tpch/sf100-scaling/2026-12-04-d6ed218/` | The first sweep with quiet-machine measurements and hashed reports, on the same server: four engines at 64 down to 2 cores, and Quixote at 1 core. Quixote is built from `d6ed218`, before the fixes for scaling past 32 cores (`ac770db`). The sweep was stopped before the other engines' 1-core runs. DataFusion timed out at 2 cores after 90 minutes. |
| `tpch/sf100-scaling/2026-12-05-755d70a/` | Quiet-machine sweep on the same AMD EPYC 7763 server (one socket, pinned physical cores, other-process CPU <= 0.24%): Quixote (`755d70a`, after the scaling-past-32-cores and parallel join-build work), DuckDB 2.0.1 and Arrow Acero 26.0.0 from 64 down to 1 core, plus DataFusion 55.0.0 from 64 down to 4 cores (timed out at 2 cores after 90 minutes). Reusable as a verified `--baseline-dir` for subsequent same-host Quixote sweeps. |
| `tpch/sf100-scaling/2026-12-06-6337f6b/` | Quiet-machine Quixote-only sweep on the same AMD EPYC 7763 server and SF 100 dataset (one socket, pinned physical cores, other-process CPU <= 0.21%): Quixote (`6337f6b`, including BETWEEN pruning, RightSemi/RightAnti joins, late-materialized TopK, whole-plan column pruning, and parallel TopK) from 64 down to 1 core. Overlays onto `2026-12-05-755d70a` via `--baseline-dir`. |
| `tpch/sf100-scaling/2026-12-06-6337f6b-sql/` | 64-core SF 100 `eval.py --frontend sql` run on the same AMD EPYC 7763 server, commit `6337f6b`, and dataset hash with `suite.py`'s default 8 GiB per-query cap: 12/22 queries pass (36.38 s), 10/22 hit the 8 GiB cap. |
| `tpch/sf100-scaling/2026-12-06-6337f6b-sql-128g/` | 64-core SF 100 `eval.py --frontend sql` run on the same AMD EPYC 7763 server, commit `6337f6b`, and dataset hash with a 128 GiB server budget (socket 0 has 251 GiB RAM): **22/22 queries pass** in 201.41 s total (peak working memory 52.4 GiB on Q17), compared with 12.52 s (peak 2.5 GiB) for the 22 hand-written plans. |
| `tpch/sf100-scaling/2026-12-06-polars-2.2.0/` | Quiet-machine Polars 2.2.0 hand-written LazyFrame sweep (`engine="auto"`) on the same AMD EPYC 7763 server and SF 100 dataset (one socket, pinned physical cores, other-process CPU <= 0.22%, 0.00% on 64–2 cores): 15.92 s @ 64c, 22.83 s @ 32c, 41.58 s @ 16c, 78.21 s @ 8c, 147.45 s @ 4c, 282.10 s @ 2c, 543.98 s @ 1c (22/22 verified at every core count). Reusable via `--baseline-dir` alongside `2026-12-05-755d70a`. |
| `tpch/sf100-scaling/2026-12-07-045a15f/` | Quiet-machine Quixote plans + Quixote SQL sweep on the same AMD EPYC 7763 server and SF 100 dataset (one socket, pinned physical cores, default 16 GiB / 8 GiB budget, other-process CPU <= 0.24%, 0.00% on 64–16 cores): Quixote (`045a15f`) hand-written plans (`11.95 s` @ 64c to `382.42 s` @ 1c, peak `2.54 GiB`) and unmodified SQL (`17.94 s` @ 64c to `452.50 s` @ 1c, peak `5.45 GiB`, 22/22 verified inside the 8 GiB per-query budget at every core count). Overlays onto `2026-12-06-polars-2.2.0` and `2026-12-05-755d70a` via repeatable `--baseline-dir`. |
| `tpch/sf100-scaling/2026-12-08-483c304/` | Quiet-machine Quixote plans + Quixote SQL sweep on the same AMD EPYC 7763 server and SF 100 dataset (one socket, pinned physical cores, default 16 GiB / 8 GiB budget, other-process CPU <= 0.24%, 0.00% on 64–32 cores): Quixote (`483c304`, including primary-key GROUP BY reduction #170, group-below-join #172, outer-group subquery rewrite #175, decimal/filter optimizations #163–#169, and key-word sort #177) hand-written plans (`11.97 s` @ 64c to `382.37 s` @ 1c, peak `2.54 GiB`) and unmodified SQL (`16.15 s` @ 64c to `422.42 s` @ 1c, peak `2.68 GiB`, beating DuckDB on all 22 queries at 64 cores). Overlays onto `2026-12-06-polars-2.2.0` and `2026-12-05-755d70a` via repeatable `--baseline-dir`. |
| `tpch/sf100-scaling/2026-12-08-chdb-4.5.1/` | Quiet-machine chDB 4.5.1 (`chdb-core 26.11.1`, embedded ClickHouse) SQL sweep on the same AMD EPYC 7763 server and SF 100 dataset (one socket, pinned physical cores, `join_use_nulls=1`, other-process CPU <= 0.07%, 0.00% on 64–4 cores): `54.04 s` @ 64c, `68.97 s` @ 32c, `109.00 s` @ 16c, `192.93 s` @ 8c, `366.17 s` @ 4c, `700.87 s` @ 2c (22/22 verified at 64–2 cores; timed out at 1 core after 90 minutes on Q21). Reusable via `--baseline-dir`. |

`sweep/` and `rerun/` are history, not publishable results. They were
recorded before the suite measured what other processes used during a run and
before it hashed its reports, so the chart script refuses to publish them. It
still draws them for local viewing.

The sweep ran at commit `3f225ef`, whose engine source is identical to `main`
at `7e6b70b`.

DataFusion has no result at 2 cores or 1 core in these sweeps. Its Q18 ran for
more than three hours at 2 cores without finishing, against 39 seconds at 4
cores, and we stopped it. A second attempt at Q18 alone, limited to 20
minutes, also did not finish. The 1-core run was not attempted.

## Adding results

Run `benchmarks/tpch/suite.py` from a clean checkout of the commit you want to
measure, with `--max-background-cpus` so `suite.json` shows the machine was
quiet. Copy its whole output directory under `tpch/` and commit it here. Do
not edit a result file: the chart script checks each report against the hash
the suite recorded.
