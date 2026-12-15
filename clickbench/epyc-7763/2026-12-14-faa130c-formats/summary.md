# ClickBench (partitioned-100, 99,997,497 rows) on AMD EPYC 7763 64-Core Processor

Total of median seconds across passed queries (3 timed runs per query; all 43 queries (Q00-Q42)). Source faa130c2d9, core pinning: physical.

| Threads | Quixote (SQL) | Quixote (SQL, Vortex) |
| ---: | ---: | ---: |
| 64 | 9.59 s (43/43) | 9.68 s (43/43) |
| 32 | 11.98 s (43/43) | 11.24 s (43/43) |
| 16 | 18.35 s (43/43) | 17.30 s (43/43) |
| 8 | 30.88 s (43/43) | 29.59 s (43/43) |
