# ClickBench (partitioned-100, 99,997,497 rows) on AMD Ryzen AI 9 HX 370 w/ Radeon 890M

Total of median seconds across passed queries (3 timed runs per query; all 43 queries (Q00-Q42)). Source f263f51db2, core pinning: physical.

| Threads | Quixote (SQL) | DuckDB | DataFusion |
| ---: | ---: | ---: | ---: |
| 12 | 26.75 s (43/43) | 29.53 s (43/43) | 52.94 s (43/43) |
| 8 | 28.57 s (43/43) | 32.77 s (43/43) | 54.72 s (43/43) |
