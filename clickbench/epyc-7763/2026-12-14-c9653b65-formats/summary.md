# ClickBench (partitioned-100, 99,997,497 rows) on AMD EPYC 7763 64-Core Processor

Total of median seconds across passed queries (3 timed runs per query; all 43 queries (Q00-Q42)). Source c9653b6526, core pinning: physical.

| Threads | Quixote (SQL) | Quixote (SQL, Vortex) |
| ---: | ---: | ---: |
| 64 | 10.79 s (43/43) | 10.16 s (43/43) |
| 32 | 12.40 s (43/43) | 11.49 s (43/43) |
| 16 | 18.54 s (43/43) | 17.26 s (43/43) |
| 8 | 31.23 s (43/43) | 30.01 s (43/43) |
