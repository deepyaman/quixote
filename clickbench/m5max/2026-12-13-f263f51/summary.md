# ClickBench (partitioned-100, 99,997,497 rows) on arm

Total of median seconds across passed queries (3 timed runs per query; all 43 queries (Q00-Q42)). Source f263f51db2, core pinning: none.

| Threads | Quixote (SQL) | DuckDB | DataFusion |
| ---: | ---: | ---: | ---: |
| 18 | 9.16 s (43/43) | 10.65 s (43/43) | 10.40 s (43/43) |
| 8 | 15.15 s (43/43) | 18.09 s (43/43) | 18.76 s (43/43) |
