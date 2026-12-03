# Development status

Updated 2026-12-02. Development uses feature branches and PRs against `main`.
Frozen source/binary manifests identify tested revisions. The
[development goal](development-goal.md) remains active as `quixote#hmn6`.

## Runtime scheduling and memory accounting

The plain CPU pool can run successive ready morsels on the same worker. It
returns the context to the scheduler when another context is ready or queued,
its own I/O needs service, or the query stops. Shared TBB workers return to
their arena between morsels. Private worker deques share the pool's existing
queue limit with external submissions. Working allocations claim their query's
remaining grant atomically. Export and grant changes still synchronize
with admission and caller-held memory.

Padding every execution context exhausted the working grant in the 8 KiB
Parquet writer test. The runtime now aligns the query's I/O bitmap and keeps
the context's original size.
In-place continuation in a shared TBB arena delayed an unrelated task on
its only worker. A native test exercises that case.

At TPC-H SF 100, Linux sampled 465 mutex, condition-variable or futex stacks
in 10,101 CPU samples on Q04, Q12, Q21 and Q09 at `6ab79fa`. The candidate
sampled 308 in 9,737. The per-thread sampler gave five equally busy calibration
workers 50, 50, 49, 50 and 49 samples. On Apple M4, the combined share of
the five profiled pthread and kernel synchronization functions fell from
16.05% to 10.24% on Q04, 15.02% to 11.04% on Q12, 14.10% to 9.94% on
Q21, and 6.05% to 5.19% on Q09. These are CPU sample shares. Wall-time
comparisons use separate unprofiled runs.

The table gives the median sum of query wall times in seconds and the median
within-pair change from `6ab79fa` to `b7bf967`. Linux ran four alternating
pairs and M4 ran two, all at `-O2` with eight CPU workers. SF 1 and 10 used
two I/O workers. SF 100 used eight, with 16 GiB per runtime and 8 GiB per query.

| Host | Scale | Queries | Control (s) | Candidate (s) | Paired change |
| --- | ---: | ---: | ---: | ---: | ---: |
| Linux | 1 | 22 | 0.685 | 0.632 | −8.7% |
| Linux | 10 | 22 | 5.456 | 5.100 | −6.1% |
| Linux | 100 | 9 | 31.156 | 29.673 | −4.9% |
| M4 | 1 | 22 | 0.469 | 0.442 | −5.8% |
| M4 | 100 | 4 | 11.597 | 11.141 | −3.9% |

All nine Linux SF 100 queries improved, ranging from 0.4% on Q14 to
10.6% on Q04. Linux Q18 took 4.6% longer at SF 1 and Q14 took 1.9%
longer at SF 10. M4 Q11 took 3.1% longer at SF 1.

In six alternating Linux pairs, 262,144 uncontended ready turns took a median
of 29.6 ms on the control and 1.3 ms on the candidate. Eight chains of worker
submissions took 238.3 and 46.5 ms for the same total number of tasks.
Eight threads making and releasing 524,288 allocations across independent
query budgets on one ledger took 261.1 and 127.1 ms.

Two mixed-load runs each used 14 alternating pairs. All 3,584 short queries
per variant completed during the four long-running clients' work. Median
within-pair changes in actual short-query latency were +1.8% at p50 and
−6.2% at p99. Scheduled p99 changed by −0.4%. Actual p99 varied between runs
(+1.9% and −14.2%). Suppressing the scheduler pump on every wake without a
waiting context increased actual p50 by a further 1.2% and long workload
wall time by 1.6% in its paired comparison.

Linux and M4 each passed all 45 native tests. Linux passed 1,961 staged
Python tests with PyArrow 26.0.0 and DuckDB 2.0.1, seven GCC ASan/UBSan
targets, the optional TBB and task-trace tests, the type check and the SIMD
audit. All 110 fresh DuckDB comparisons passed at each of SF 0.01 and 0.1.

At `b7bf967`, a yielding query ran all 64 turns of a regression test before
an older query got one turn. A cancellation hook occupied the other worker.
When a worker takes the newest task ahead of older work, its deque now serves
the oldest task on the next pop. The test keeps the hook occupied and checks
that the older query runs after at most one turn of the newer query.

In four alternating Linux comparisons, the fix reduced summed wall time
against `6ab79fa` by 0.9% at SF 1 (all 22 queries) and 7.4% at SF 100
(Q04, Q12 and Q21). Against `b7bf967`, eight paired comparisons including
four fresh head-to-head runs gave 0.5% less wall time at SF 1 and 1.4% more
at SF 100. In six runs per build, eight worker submission chains took a
median of 252.2 ms at `6ab79fa`, 54.8 ms at `b7bf967` and 51.6 ms with the fix.

At `cb8740d`, a caller could keep the injection queue nonempty and prevent a
worker from reaching its own deque. Each worker now alternates between the
two queues when both have work. The local turn serves the oldest task.
A two-worker runtime test keeps one worker in a cancellation hook while the
other runs eight ready turns of a sibling query and eight external queries.
Four alternating Linux pairs against `cb8740d` took 0.6% less summed wall time
at SF 1 (all 22 queries) and 1.6% less at SF 100 (Q04, Q12 and Q21),
using the median within-pair change. Each build won two pairs at each scale.

At `b537cd8`, a blocked worker could leave an accepted query in its deque
while another worker stayed busy with local or external submissions. After
sixteen local or external selections, a busy worker now checks one peer's
deque for its oldest task. Even with both queues busy, a worker visits every
peer within `16 × (worker count − 1)` local or external selections.
An idle worker checks every peer before parking. Both searches advance the
same rotating cursor. Local and external work keep their alternating turns.
A ready callback checks for runnable query work on every turn. It also checks
the whole executor on its first ready turn and every eighth turn thereafter
for callbacks submitted outside the query scheduler.

Four alternating Linux blocks compared this policy with both earlier builds.
Against `b537cd8`, the median paired change in summed wall time was +1.5% at
SF 1 (all 22 queries) and −0.1% at SF 100 (Q04, Q12 and Q21). Each build
won two blocks at each scale. Against the pre-wave `6ab79fa`, wall time fell
3.7% and 6.0%, respectively.

## Maps and nested Parquet

Arrow C Data and Stream preserve map buffers and the sorted-key flag.
Queries can project keys and values, look up a key and carry maps through
spilling operators. The standalone Parquet reader and writer support structs,
lists, large lists and maps with scalar or nested children. The reader checks
that sibling leaves agree on parent validity and list lengths.

Linux qualification covered all 45 native tests, the installed Python suite,
10 GCC ASan/UBSan targets and 16 relocated SDK consumer tests. PyArrow 26.0.0
and DuckDB 2.0.1 each read and wrote nested files across all scalar types.
The installed wheel matched 110 fresh DuckDB results at each of TPC-H SF 0.01
and 0.1. The guide passed its strict build, 16 HTTP routes, 11 Python examples
and the installed C++ quickstart.

## Nested Arrow columns

Queries accept Struct, List and LargeList columns through Arrow C Data and
C Stream. A parent null masks child values during field access and comparison.
Sort, joins, grouping and windows preserve nested payloads.

On Linux, 45 native tests, 1,870 Python tests and eight GCC ASan/UBSan
targets passed, including the Parquet corpus. Tests forced Grace spill for
all six keyed join types and checked cleanup after cancellation. With an
8 MiB budget, grouped `any_value` spilled 200 distinct 64 KiB values in
struct and list columns and matched DuckDB. A single 9 MiB value raised
`ResourceLimit` and left the spill directory empty. Streaming
2,097,152 nested rows across 64 slices took 0.022 CPU seconds after moving
child validation to construction, down from 0.505 seconds. The installed
wheel matched all 110 DuckDB 2.0.1 TPC-H results at each of SF 0.01 and
0.1. All 16 relocated SDK consumer checks passed on `5c68f0c` before the
review fixes.

## SF 100 supplier waits, customer ranking and join probes

Against the recorded eight-thread DuckDB 2.0.1 medians, Quixote won all 132
comparisons across SF 1, 10 and 100 on Linux x86-64 and Apple M4. At SF 100
the sum of the 22 query medians was **48.189 s on Linux** and **46.066 s on
M4**. Linux met its 51.5 s target. M4 exceeded its 46.0 s target by 66 ms.

Fresh operator and CPU profiles on both hosts identified three costs. Q21
spent 10.09 CPU seconds in two Linux grouping operators. It now determines
eligibility once per order and counts the surviving late lines with their
supplier and nation matches. Q09 spent 4.32 sampled Linux CPU seconds in
scattered join gathers. The engine now prefetches numeric payload addresses
in batches for large builds. Q10 read 757 MiB of customer data on Linux.
It now ranks singleton customer keys before fetching wide attributes and
retains every repeated key for the full SQL grouping. Exact build keys let
the Parquet scan skip 209 of 229 wide customer row groups and read 66 MiB.

Q05 carries nation keys through the fact joins and sums again by name.
Q08 carries a Boolean for Brazilian suppliers. An inner join that emits
only probe columns can now use an exact scan bitmap after the engine proves
the build keys are unique. Duplicate build keys still emit every matching
pair. In the isolated Q08 test the part join used 53 ms of Linux CPU,
down from 550 ms.

Three alternating SF 100 pairs compared `edde1ee` with `1f4a6c8` at
`-O2 -g0 -DNDEBUG`, eight CPU and eight I/O threads, and an 8 GiB query
limit. The table shows median wall seconds and median change within pairs.

| Query | Linux base | Linux head | Change | M4 base | M4 head | Change |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q21 | 6.203 | 4.406 | −28.4% | 4.868 | 3.986 | −18.8% |
| Q09 | 5.957 | 5.526 | −7.2% | 4.827 | 4.748 | −1.7% |
| Q08 | 3.693 | 3.727 | +0.9% | 3.593 | 3.560 | −0.9% |
| Q10 | 3.307 | 3.310 | −1.0% | 2.816 | 2.595 | −8.0% |
| Q05 | 2.971 | 2.894 | −2.7% | 2.919 | 2.796 | −4.7% |

Q08 peak working memory fell from 396 to 207 MiB on each host. Q21 fell
from 1,539 to 1,085 MiB on Linux and from 1,536 to 1,072 MiB on M4.
At the Linux 2 GiB limit, Q09 took 9.336 s and wrote 1.27 GB of spill.
Q21 took 5.509 s and fit in memory. At 1 GiB Q21 wrote 515 MB and took
7.946 s. All spill checks matched the reference and released their grants
and spill files.

Five paired blocks gave full-suite changes of −1.15% and −1.35% on Linux
at SF 1 and 10, and −1.81% and −1.28% on M4. Individual queries regressed.
SF 1 Q10 took 17.4% longer on Linux and 9.3% longer on M4. Its twenty
finalists span all three customer row groups at that scale. The shortlist
adds work there, and the baseline omits SQL grouping for duplicate customer
rows. SF 1 Q05 and Q09 also increased by 3.7% and 4.2% on Linux. The capsule
contains results for all 22 queries at each scale.

Separate Q21 witness joins, alternate Q08 join orders, and ranking Q10
exceptions separately failed to improve both hosts consistently. Direct
wide Q10 grouping took 14.07 s on Linux and 8.08 s on M4 at SF 100.
A larger scan bitmap alone removed false positives without a consistent
speedup. Forced Zstd long-sequence decoding slowed Q08 on both hosts.
Whole-page Zstd decoding regressed Linux Q21 by 5.6%. These experiments
remain in the capsule.

Each host matched 110/110 DuckDB goldens at each of SF 0.01, 0.1, 1 and
10, and 66/66 at SF 100. Both passed 45 native tests and the SIMD audit,
with zero baseline leaks or NEON symmetry gaps. Linux passed 1,823 staged
Python tests with zero skips using PyArrow 26.0.0, and six GCC ASan/UBSan
targets. The disabled profiler made zero profiler clock calls for the five
target queries. Typing, strict docs, 16 HTTP routes, 11 Python examples
and the installed C++ quickstart passed.

The verified two-host evidence capsule is `wave35a-1f4a6c8-linux.tar.zst`.
Its SHA-256 is `fc071f3f0b49336a41b5c9672812bd5a63769675d282407aa3bff4331b1be368`.

## UTF-8 regular expressions

C++ and Python can search, extract captures and replace matches in Utf8 and
LargeUtf8 columns. Patterns compile during binding. The ordered Thompson
matcher charges its working buffers to the query. When global replacement
has to scan far past a match, it indexes viable instructions at 128-byte
intervals to bound repeated work.

On Linux, 45 native tests, 1,815 pytest cases and seven ASan/UBSan targets
passed. The installed package matched 110 DuckDB 2.0.1 TPC-H results at
each of SF 0.01 and 0.1. All 16 relocated SDK consumer checks passed.

## Date64 and large Arrow string and binary columns

Queries preserve millisecond dates and 64-bit byte offsets through Arrow
interchange, expressions, joins, grouping, sorting and spilling.
An explicit Date64-to-Date32 cast floors to the UTC day. The Parquet writer
rejects non-midnight values and dates outside the signed 32-bit day range.
Parquet DATE reads as Date32. Arrow schema metadata preserves large string
and binary types in Parquet.

On Linux, 45 native tests, 1,773 Python tests and seven ASan/UBSan targets
passed. The staged package matched all 110 TPC-H results at SF 0.01 and
0.1 against DuckDB 2.0.1. Parquet round trips used PyArrow 26.0.0.

## SF 100 nation joins and supplier grouping

Q07 now classifies the two nation rows before joining suppliers and customers.
It carries the direction as a Boolean and restores both names after grouping.
A large single-key integer join can use a direct lookup array across gaps
when it fits within 1/128 of the query limit and 1/16 of the remaining
reservation. The SF 100 supplier and customer joins used this path. The
orders-to-customers join fell from 1.50 to 0.39 CPU seconds.
Q07 peak working memory fell from 485 to 365 MiB.

Q09 groups profit by supplier nation key and year before joining nation names.
A second sum preserves the result for distinct keys with the same name.
The partsupp and order joins fell from 5.82 and 1.88 CPU seconds to 4.33 and
1.19. Q15 scans lineitem once. Its date range excluded just one of 9,149 row
groups. Prefetching large integer group keys and comparing a single key
directly reduced supplier grouping from 4.59 to 4.28 CPU seconds.

Three alternating SF 100 pairs compared `5b30afa` with `13df592` at
eight CPU and eight I/O threads and an 8 GiB query limit. Times are wall
seconds. Percentages are medians of changes within each pair.

| Query | Linux base | Linux head | Paired change | M4 base | M4 head | Paired change |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q07 | 3.192 | 3.097 | -3.3% | 3.109 | 2.863 | -7.9% |
| Q09 | 6.293 | 5.773 | -9.5% | 5.324 | 4.788 | -10.1% |
| Q15 | 2.235 | 2.166 | -3.0% | 2.100 | 2.061 | -1.9% |

The standard eight-thread scoreboards won 132/132 comparisons against each
host's recorded DuckDB 2.0.1 medians across SF 1, SF 10 and SF 100.
Linux went from 56.12 to 53.82 s at SF 100.
Apple M4 went from 49.31 to 47.36 s. Each total adds all 22 query medians.

Each build matched 110/110 goldens in five paired blocks at each smaller
scale on each host. The paired changes in full-suite wall time were
+0.36% and -3.22% on Linux at SF 1 and SF 10, and
-0.81% and -1.09% on M4. At SF 100 each build matched 66/66 goldens
per host and all six additional 2 GiB checks on Linux.

Q07's scoreboard median fell from 4.010 to 3.567 s on Linux and from
3.189 to 2.870 s on M4. The paired reductions of 3.3% and 7.9% fell
short of the 10% target. M4 Q15 took 2.200 s on the scoreboard, up
from 2.176 s, despite its 1.9% improvement in the alternating pairs.

## Profiling overhead and SF 100 bottlenecks

The [profiling CLI](user/profiling.md) captures operator counters and native
samples for the same query. The Linux SF 10 enabled-path target remains open.
Five alternating blocks at eight CPU and two I/O threads compared the native
code at `9e36e50` with `29e6f5b` using `-O2`. Each mode matched all 110
DuckDB results per scale. Percentages are median paired differences in the
sum of the 22 query times.

| Scale | Off vs. base wall | Off vs. base CPU | On vs. off wall | On vs. off CPU |
| --- | ---: | ---: | ---: | ---: |
| SF 1 | −2.66% | −1.91% | +2.09% | +2.86% |
| SF 10 | −0.66% | −0.87% | +5.83% | +6.36% |

SF 10 enabled wall changes ranged from −6.99% to +13.08%. A second
five-block series with fixed CPU placement gave +11.14% wall and +8.85%
CPU at SF 10. With profiling disabled, the fixed-placement SF 1 median
increased 2.55% wall. Zero disabled-path regression remains unverified.

The baseline SF 10 per-thread CPU profile attributed 1.335 of 41.630 sampled
CPU seconds to the thread CPU clock, including its callees. The new code
shares adjacent scan and projection timestamps and skips redundant nested
CPU reads. The SF 10 probe counted zero thread CPU clock calls with profiling
off and 1,833,487 with it on. A separate SF 1 Q09 probe found four steady-clock
calls from condition-variable waits with profiling off on both revisions.
In a five-block diagnostic, substituting a monotonic clock for the thread CPU
clock reduced median wall time by 4.14% relative to normal profiling. That
substitution includes time blocked and cannot measure operator CPU accurately.

### SF 100 bottlenecks

The eight configurations below used eight CPU and eight I/O threads.
Wall, worker CPU, peak working memory and I/O come from one unsampled
`-O2` execution per configuration. Spill measures bytes written and summed
operator spill time. Table names identify scans and numbers identify operators
in the saved profiles. All eight counter runs and all eight sampled replays
matched the DuckDB results.

| Query / cap | Wall s | CPU s | Peak MiB | Read MiB | Groups skipped / seen | Pages skipped / seen | Spill MiB / ms | Top three operators (% of query CPU) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Q09 / 8 GiB | 9.07 | 57.47 | 1,759 | 7,712 | 0 / 12,964 | 0 / 63,744 | 0 / 0 | lineitem #2 54.7%, join #18 16.0%, partsupp #4 5.5% |
| Q21 / 8 GiB | 9.10 | 52.12 | 1,861 | 7,931 | 0 / 20,588 | 0 / 77,785 | 0 / 0 | lineitem #0 25.6%, lineitem #5 22.7%, group #16 14.7% |
| Q17 / 8 GiB | 3.70 | 25.93 | 161 | 7,120 | 0 / 18,603 | 0 / 46,657 | 0 / 0 | lineitem #0 55.8%, lineitem #2 33.9%, join #9 1.1% |
| Q07 / 8 GiB | 4.04 | 27.81 | 484 | 5,843 | 0 / 11,668 | 0 / 50,780 | 0 / 0 | lineitem #3 62.8%, orders #12 14.1%, join #19 8.0% |
| Q14 / 8 GiB | 2.96 | 18.99 | 874 | 5,287 | 1 / 9,454 | 0 / 37,202 | 0 / 0 | lineitem #0 81.0%, join #5 7.9%, part #3 3.9% |
| Q18 / 8 GiB | 1.65 | 11.99 | 29 | 2,030 | 0 / 11,651 | 0 / 27,848 | 0 / 0 | orders #2 46.8%, lineitem #4 28.3%, group #5 16.8% |
| Q09 / 2 GiB | 13.31 | 67.02 | 777 | 7,712 | 0 / 12,964 | 0 / 63,744 | 1,428 / 1,134 | lineitem #2 45.9%, join #20 15.9%, join #18 13.6% |
| Q21 / 2 GiB | 37.91 | 92.89 | 1,045 | 7,931 | 0 / 20,588 | 0 / 77,785 | 1,786 / 2,025 | lineitem #0 23.5%, group #16 21.0%, group #21 15.5% |

The symbol build used the same source with line symbols and frame pointers. Each row lists the five highest self-sample counts among functions that pprof identified by a qualified Quixote C++ name. The reports also retain inlined functions, codec and system frames.

| Query / cap | Quixote functions in descending self-sample order |
| --- | --- |
| Q09 / 8 GiB | `BuildStore::Gather`, `ColumnReader::ReadSelectedTyped`, `GregorianDate`, `ReadLane`, `BuildRows::operator[]` |
| Q21 / 8 GiB | `GroupState::InternKey`, `GatherColumn`, `ReadLane`, `EvaluateExprOp`, `BuildStore::Gather` |
| Q17 / 8 GiB | `RuntimeMaskAvx2`, `AccumulateExtended`, `Pipeline::InvokeBatch`, `DictionaryIdsValidAvx2`, `State::SelectScanRows lambda` |
| Q07 / 8 GiB | `IntegerIndex::Compare`, `BuildStore::Gather`, `ColumnReader::ReadSelectedTyped`, `GatherColumn`, `SwissTable::extract_group_ids_imp` |
| Q14 / 8 GiB | `BuildStore::Gather`, `SelectRanges`, `DecimalSum::AddWords`, `RangeMask`, `DictionaryIdsValidAvx2` |
| Q18 / 8 GiB | `SumFilter::Accepts`, `GroupState::PruneOrderedRange`, `GroupState::AccumulateNarrowSum`, `ColumnReader::ReadSelectedTyped`, `GatherAvx2` |
| Q09 / 2 GiB | `BuildStore::Probe`, `GraceJoin::WriteInput lambda`, `GregorianDate`, `Buffer::data`, `SwissTable::grow_double` |
| Q21 / 2 GiB | `GroupState::InternKey`, `GroupState::FindOrInsert`, `StringPool::Get`, `BuildStore::Gather`, `IntegerIndex::Compare` |

Zstandard decompression accounted for the largest sample share under a Quixote
caller in every configuration. The two lineitem scans in Q17 together used
89.8% of worker CPU. Q14 skipped one row group and none of the eight runs
skipped a page. At 2 GiB, Q21 wrote 1,786 MiB and took 37.91 s, up from
9.10 s at 8 GiB. Key interning led its Quixote self samples at both limits.

### SF 100 spilled grouping and date extraction

Three alternating Linux blocks compared `2e36fd8` with `0822692` at eight
CPU and eight I/O threads. The unprofiled median for Q21 at 2 GiB fell from
27.63 s to 15.15 s. Group workers now reduce independent disk partitions.
In separate counter profiles, worker CPU per second of wall time rose from
2.58 to 4.83. Both builds spilled 1,786 MiB. Peak working memory rose from
1,046 to 1,083 MiB. At 8 GiB, Q21 fell from 8.12 s to 6.57 s.

Q09 at 8 GiB fell from 7.53 s to 7.03 s, and at 2 GiB from 11.48 s to
11.41 s. Neither candidate Q09 profile had a separate `GregorianDate`
sample. Year extraction agreed with DuckDB for every date from 1600 through
2400. The 8 GiB Q18 grouping control fell from 1.71 s to 1.60 s.

All 110 results per build and scale matched DuckDB in the five-block,
22-query checks. The paired wall totals rose 1.33% at SF 1 and 2.09% at
SF 10. An eight-block repeat with fixed CPU placement gave −0.76% and
+0.92%, respectively. The zero-regression gate remains open.

## Earlier qualification

**Opt-in query profiles on Linux x86-64.** C++ and Python report operator
counters and a bounded timeline for collection, streaming and Parquet writes.
A fused filter and partial sum reports both its elapsed time and the number
of surviving rows. In an SF1 Q09 execution on `11c7691`, the lineitem scan read 57.81 MiB
and returned 319,404 of 6,001,215 rows. Its workers used 219.21 ms of CPU
within a 73.32 ms query.

A queued profiled scalar query's largest allocation fell from 3,670,016 bytes
on `a536c10` to 416 bytes. The same unprofiled query requested 1,216 bytes
in total on both builds. A 1 MiB query can drop phase spans under pressure
and return its operator counters. Retained snapshots count toward held bytes.

In a 32,768-row masked projection, the filter’s allocation saw a 5,913-byte
working peak. The projection’s peak reached 137,129 bytes while producing
16,384 results. A required Int64 Parquet predicate also reports filter time
when dictionary payloads require a separate selection or no rows survive.
For a plain decimal sum of squares filtered on Int64, the filter selected
4,096 of 8,192 rows. The query held 177,011 working bytes when the filter
allocated its selection buffer.

A four-worker Grace hash join rebuilt 655,360 rows from spilled partitions.
Its profile attributed those rows to build spans after the probe input arrived.
Spilled grouping also records the time spent merging partial aggregates.

Five alternating TPC-H blocks on `11c7691` at eight CPU threads and two I/O
threads matched all 110 DuckDB results per mode at each scale. The table gives
median paired changes in the sum of all 22 query times on Linux at `-O2`.

| Scale | Off vs. `be28bbc` wall | Off vs. baseline CPU | On vs. off wall | On vs. off CPU |
| --- | ---: | ---: | ---: | ---: |
| SF1 | +0.65% | +0.79% | +4.28% | +5.20% |
| SF10 | −0.20% | −0.20% | +6.10% | +5.94% |

Enabled wall time exceeded the 2% target in all ten blocks. Disabled SF1
wall time increased in all five blocks. The zero-regression gate remains open.

**Statistical aggregates on Linux x86-64.** C++ and Python support sample and
population variance and standard deviation on integers, floats and Decimal128.
Workers and spilled groups combine partial counts, means and squared deviations.
Across 35,000 spilled groups, each containing the three integers 1,000,000,001
through 1,000,000,003, sample standard deviation was 1 and population variance
was 2/3. A separate spill check preserved all 16 input types with `any_value()`.
The scalar APIs also support `null_if`, remainder, literal text replacement and
UTF-8 field extraction.

Variance and standard deviation now return NaN when a singleton infinity
and a second value meet in different worker or spill partials. Linux passed
45 native tests, the GCC ASan/UBSan query suite, 1,264 installed
Python tests and 319 tooling tests. Both relocated SDKs passed all 16 consumer
checks. The earlier revision `77b6879` passed the Apple M4 and Linux PR
verifier. Five alternating SF 1 pairs comparing that revision with `447a215`
at eight CPU and two I/O threads matched all 110 goldens per revision. The
median paired total increased 4.07 ms (+0.63%) with one run per query and
1.23 ms (+0.19%) with seven. In a six-query repeat with 19 runs, Q11 was
0.47 ms slower at the paired median. In six further Q11 blocks with 31 runs
and two identical base images, the candidate was 0.03 ms faster than the mean
of the controls at the median. The controls differed by 0.35 ms at the
absolute median. Strict per-query zero regression remains unverified.

**Fixed-width integers on Linux x86-64.** C++ and Python now support signed
and unsigned 8-, 16-, 32- and 64-bit integers. PyArrow 26.0.0 and DuckDB
2.0.1 read back all six added types, including the maximum UInt64, across
five Parquet codecs. A rewrite of 1,048,576 rows qualified all 32 row groups
for concurrent encoding. In 31 cases the next group was ready before the
previous group finished. All 45 standard native tests, 1,198 installed
Python tests and 319 tooling tests passed. Three native tests exercised
the new integer paths under GCC ASan and UBSan. All 16 relocated SDK
consumer tests passed.

On 1,048,576 rows with 128 groups, the same three columns occupied
12,597,487 bytes as Int8, UInt16 and UInt32 in uncompressed PLAIN Parquet,
and 25,186,167 bytes as Int64. The scan with two grouped sums peaked at
3,536,896 and 5,002,048 working bytes, respectively. Median wall time was
3.53 ms for the compact schema and 2.40 ms for Int64 over five pairs.

All 22 SF 1 TPC-H queries matched their goldens in each of five pairs
against `87075e3` with eight CPU and two I/O threads. The median paired
change in total query time was −2.035 ms (−0.29%) with one run per query
and −2.705 ms (−0.43%) with seven. Individual queries varied. Q14 was
4.47 ms slower in the single-run series and 0.74 ms faster in the longer
series. Q09 went from 0.49 ms faster to 4.92 ms slower. In a further
five-pair check of six queries with 19 runs each, Q09 was 3.32 ms faster
and Q20 had the largest positive paired median at 0.52 ms. These samples
leave small per-query regressions unresolved.

**Float32 on Linux x86-64.** Arrow and Parquet keep four-byte values through
scans, joins, grouping, sorting, windows and spill. On 2,097,152 rows with
256 keys, plain uncompressed Parquet used 16,798,986 bytes with Float32 and
33,581,389 with Float64. Median peak working memory fell from 1.38 to 0.77 MiB
for a scalar sum and average, and from 3.54 to 2.30 MiB for the grouped query.
Median wall times were 4.39 and 4.38 ms for the scalar query and 7.29 and
6.51 ms for the grouped query, respectively for Float64 and Float32. The
grouped scan read 33,581,490 and 16,799,087 bytes, respectively. DuckDB and
PyArrow read back all 64 row groups of a pipelined Float32 rewrite. All 45
native tests and 1,452 staged Python tests passed.

All 22 SF 1 TPC-H queries matched their goldens in each of five pairs per
revision with eight CPU and two I/O threads. The median paired difference
in total query time was +4.19 ms. Repeating each query seven times in a
second five-pair series gave −8.65 ms. Q09 and Q16 were slower in every
single-run pair and faster at the median in the second series. The largest
positive paired median there was Q13 at +2.98 ms, slower in three pairs.
These runs leave small per-query regressions unresolved.

**Keyed joins on Linux x86-64.** With a spill directory, a large build can
partition both inputs into anonymous files and replay one partition at a time.
Partitions with distinct hashes can split again. A hot key uses bounded build
chunks and carries probe matches between chunks, including residual matches
for outer, semi and anti joins. Spilled output follows partition order.

At a 64 MiB query limit, building on 15 million SF 10 orders and probing with
customers exhausted memory with spilling disabled. With spilling enabled, all
25 per-nation counts and order-key sums matched DuckDB 2.0.1 in 7.07 s. Working
memory peaked at 10,196,703 bytes. The join wrote 527,865,280 bytes to disk.
Live spill use peaked at 274,320,320 bytes and returned to zero.

At 128 MiB with two CPU threads, Q09 also exhausted memory with spilling
disabled. Its spilled result matched all 175 golden rows. Q10 matched its
20-row golden in both modes. Q13, Q18 and Q21 still exceeded the limit.
Allocation traces reached the group merge in Q13 and the grouped sum in Q18.
Q21's late-supplier grouping subtree alone exceeded the limit at both one
and two threads before writing any spill bytes. SF 100 and Apple Silicon
spill qualification remain open.

With spilling disabled, both the base and candidate matched all 22 DuckDB
goldens in both run orders at each scale. The table sums query medians on
eight CPU threads, five runs per SF 1 query and three per SF 10 query.

| Scale | Base then candidate (ms) | Candidate then base (ms) |
| --- | ---: | ---: |
| SF 1 | 522.16 → 505.60 | 513.66 → 558.98 |
| SF 10 | 5,390.96 → 5,694.20 | 5,088.76 → 5,301.25 |

The SF 10 difference changed direction with run order. In the slower
candidate run, Q06, which has no join, also rose from 110.8 to 134.7 ms.
Fifteen-run repeats changed direction for SF 1 Q05 and Q13 and SF 10 Q10.
SF 10 Q22 took 0.11 and 0.51 ms longer in the two repeats. These shared-host
timings leave the per-query no-regression gate open.

**External sort on Linux x86-64.** An opt-in spill directory lets a sort write
stable runs and merge them within its query budget. Sorting all eight SF 10
customer columns by nation key and descending customer key matched PyArrow
for all 1,500,000 rows. At a 64 MiB limit the in-memory control exhausted its
budget. The streaming external sort peaked at 22.56 MiB of working memory
and wrote 771.93 MiB across its runs and intermediate merges. Live disk use
peaked at 375.65 MiB and returned to zero. With spilling disabled, two
eight-thread SF 1 runs matched 22/22 goldens each. The sum of query medians
was 678.08 and 668.97 ms, against 648.87 and 682.56 ms for the base in
opposite run orders. Apple Silicon spill qualification remains open.

**Spillable grouping on Linux x86-64.** With a spill directory configured,
grouping writes partial aggregates to disk when its tables approach the query
memory limit. It merges one hash partition at a time, splitting it again if
needed, and releases each file as it finishes. The disk path supports the
existing grouping keys, nullable values, and Decimal128 aggregates. Fused
distinct-prefix counts deduplicate complete tuples before counting each prefix.

At SF 10, Q18 exhausted its 128 MiB working memory budget with spilling
disabled. With spilling enabled it matched all 100 rows of the DuckDB 2.0.1
golden at both limits below. Q13 (46 rows) and Q16 (27,840 rows) also matched.
Each query finished with zero live spill bytes. Wall times are single runs
on a shared host.

| Query | Limit, workers | Peak working bytes | Peak spill bytes | Total bytes written | Wall ms |
| --- | --- | ---: | ---: | ---: | ---: |
| Q18 | 128 MiB, 8 | 51,842,619 | 1,101,904,353 | 2,088,797,672 | 23,135.803 |
| Q18 | 64 MiB, 1 | 34,381,552 | 1,101,700,276 | 2,087,444,488 | 18,773.241 |
| Q13 | 128 MiB, 8 | 84,313,332 | 530,022,170 | 530,022,992 | 6,114.974 |
| Q13 | 64 MiB, 1 | 44,896,480 | 462,793,129 | 462,793,951 | 5,994.417 |
| Q16 | 128 MiB, 8 | 60,726,205 | 99,490,842 | 190,460,268 | 1,889.600 |
| Q16 | 64 MiB, 1 | 43,744,934 | 90,971,840 | 92,326,608 | 1,145.944 |

With spilling disabled, the candidate and base `6ca5966` matched all 22
goldens in both run orders at both scales. The table sums the eight-worker
query medians from five runs per SF 1 query and three per SF 10 query.
Each cell lists the base time followed by the candidate time.

| Scale | Base measured first (ms) | Candidate measured first (ms) |
| --- | ---: | ---: |
| SF 1 | 652.15 / 657.14 | 675.12 / 688.07 |
| SF 10 | 5,870.34 / 5,800.08 | 5,942.89 / 5,952.25 |

In focused 15-run SF 1 repeats, Q18 took 0.60 and 3.44 ms less than the
base. The differences for Q03, Q06, Q08, Q21 and Q22 changed direction with
run order. The per-query no-regression gate remains open.

**Peak memory in TPC-H runs.** The harness reports peak working and reserved
bytes for each query at the selected runtime and query limits. DuckDB can use
a separate memory limit and spill to the dataset volume during generation and
reference runs. On Linux x86-64, DuckDB 2.0.1 generated 59,986,052 SF 10
line items with a 1,536 MB limit and 8.35 GiB of spill files after generation.
All 22 SF 0.1 queries matched fresh DuckDB 2.0.1 goldens in correctness and
benchmark modes with a 512 MiB runtime limit and a 256 MiB query limit.
SF 100 still needs qualification. The SF 10 measurements below include the
24 GiB Apple M4.

**SF 10 grouping.** A separate instrumented run of Q18 on the Linux control
found 15,000,682 partial groups at the end of input. The eight contexts held
608.61 MiB of wide decimal sums, 304.30 MiB of ordinary accumulators,
128 MiB each of keys and hashes, and 19.02 MiB of key validity. They had
no hash slots. These capacities describe the merge boundary. Working peaks
also include temporary allocations during vector growth. Ordered, non-null
decimal sums feeding a comparison now keep the key, count and a signed
64-bit partial. A wide total, null or disordered input can resume the
ordinary decimal path.

In the SF 10 Q16 control, all eight destination partitions exceeded the
32,768-row sort limit (137,930 to 159,614 rows). Across 35 collects with
registered worker CPU timers, 33.9% of samples were in or below
`FindOrInsert`. Fused prefix counts now buffer tuples that fit in one 64-bit word
and assign multiple bounded sort partitions to each worker. Dense integer
distinct and count queries combine membership words across contexts and
publish directly from that state.

The candidate spent 1.52% of Linux Q16 CPU samples in or below
`FindOrInsert`. Large packed partitions sort only the bytes that vary.
Unfiltered semi and anti joins select probe offsets directly.

At SF 10 the candidate beat the saved DuckDB 2.0.1 median on all 22 queries
on both hosts. The table compares fresh runs of `6478940` and the candidate.
Times are medians of three runs at eight threads. Peak working memory is the
largest charge across the three runs.

| Query | Linux ms, base → candidate | Linux MiB, base → candidate | Apple M4 ms, base → candidate | Apple M4 MiB, base → candidate |
| --- | ---: | ---: | ---: | ---: |
| Q04 | 206.94 → 166.64 | 87.86 → 79.28 | 149.46 → 146.67 | 81.74 → 71.09 |
| Q13 | 447.64 → 287.31 | 402.79 → 184.05 | 384.70 → 251.69 | 403.79 → 183.39 |
| Q16 | 140.22 → 87.29 | 240.98 → 62.69 | 84.06 → 60.57 | 218.55 → 58.72 |
| Q18 | 387.22 → 223.53 | 1,588.28 → 518.06 | 183.15 → 145.01 | 1,112.74 → 438.05 |
| Q21 | 683.42 → 702.42 | 352.35 → 353.36 | 519.12 → 520.27 | 349.45 → 349.45 |
| Q22 | 168.11 → 64.23 | 292.95 → 55.76 | 158.90 → 47.91 | 295.02 → 58.96 |

The sum of the 22 SF 10 medians fell from 6,627.41 to 6,109.24 ms on
Linux and from 5,210.96 to 4,885.03 ms on M4. At SF 1.0, five-run totals
fell from 713.54 to 685.67 ms on Linux and from 487.55 to 474.54 ms on M4.
Reversing the Linux SF 1.0 run order gave 691.43 and 689.24 ms. The
per-query no-regression gate remains open. Nine Linux medians and four
M4 medians rose in the first full SF 1.0 pair. In focused Linux repeats
with 15 runs in each order, Q04, Q05, Q06, Q07 and Q09 were slower in
both pairs. Q21 used 353 MiB on Linux and 349 MiB on M4 at SF 10, close
to its control peaks on both hosts.

**Microsecond timestamps and binary values.** C++ and Python queries preserve
naive and UTC timestamps and opaque bytes across Arrow streams and Parquet.
The writer records signed timestamp bounds, bytewise binary bounds and null
counts. Corrupt-page tests verify that filters can skip excluded row groups.

On Linux x86-64, the staged `-O2` engine passed 44 CTests and 1,146 pytest
cases, including Parquet round trips with PyArrow 26.0.0 and DuckDB 2.0.1.
All 22 DuckDB 2.0.1 SF 0.1 goldens matched with four workers. The SIMD audit
found zero x86 baseline leaks and zero NEON symmetry gaps. The string-group
release test passed in ten fresh processes.

**Window functions.** C++ and Python queries can rank rows, read adjacent
values and compute whole-partition or cumulative aggregates. Ordered aggregates
include every peer of the current row. Windows retain their input within the
query budget and emit at most 4,096 rows per batch. Frame reductions scan at
most 4,096 input rows per scheduler turn. On a single worker, another query
can run while a partition or peer group is still being reduced.

On Linux x86-64 the staged `-O2` engine passed 44 CTests and 1,095 pytest
cases. All 22 SF 0.1 goldens generated with DuckDB 2.0.1 matched at one and
eight threads. The SIMD audit found zero x86 baseline leaks and zero NEON
symmetry gaps. On `392c088`, the string-group release check passed in ten fresh
processes, along with the installed SDK consumer, guide examples, typing check
and strict docs build.

**Grouped decimal sums and filtered date comparisons.** At TPC-H SF 1.0
with eight CPU workers, Q01 fell from 32.39 to 30.42 ms on Linux x86-64
and from 31.88 to 27.30 ms on Apple Silicon M4. Both candidates beat the
saved DuckDB 2.0.1 median on every query. The strict per-query regression
gate and a repeatable Linux Q21 improvement remain open.

Grouped decimal accumulation accounted for 15.77% of the Linux Q01 CPU
samples. On M4 it was the most frequent active leaf in the Q01 sample.
Four independent partial sums and counts let adjacent rows update the
same group independently. Each 512-row block sums 32-bit inputs in 64 bits
and 64-bit inputs in 128 bits before merging into the wide group total.

For a non-null Date32 comparison, the Parquet scan now intersects its mask
with join membership before emitting selected row positions. A diagnostic
build reached this path for 6,001,215 input rows in each of Q04 and Q21.
Zstd sequence decoding remained the largest sampled Linux CPU cost for
both queries (39.23% and 27.03%, respectively).

The table gives wall time in milliseconds. The control was `131c24d`.
Both engines used their native architectures. Both Quixote images used
`-O2`, eight CPU workers and two I/O workers. The Quixote values are
means of four block medians per image in ABBA/BAAB order. Each block
warmed up once, then took 13 observations on Linux and seven on M4.

| Query | Linux control | Linux candidate | Linux DuckDB | M4 control | M4 candidate | M4 DuckDB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Q01 | 32.39 | 30.42 | 40.93 | 31.88 | 27.30 | 32.70 |
| Q02 | 13.02 | 12.49 | 23.26 | 6.31 | 6.34 | 10.91 |
| Q03 | 33.81 | 34.63 | 43.15 | 23.11 | 23.63 | 28.16 |
| Q04 | 20.02 | 19.61 | 27.26 | 14.80 | 14.68 | 15.26 |
| Q05 | 37.17 | 35.10 | 45.90 | 27.67 | 27.49 | 28.91 |
| Q06 | 13.87 | 13.46 | 21.08 | 11.10 | 10.87 | 16.35 |
| Q07 | 38.68 | 35.33 | 46.67 | 28.76 | 29.04 | 30.15 |
| Q08 | 46.43 | 44.08 | 54.42 | 31.99 | 32.06 | 36.28 |
| Q09 | 70.72 | 67.02 | 77.91 | 46.65 | 46.39 | 55.35 |
| Q10 | 49.63 | 49.52 | 71.72 | 33.94 | 33.49 | 41.86 |
| Q11 | 9.62 | 9.54 | 14.34 | 5.30 | 5.19 | 7.63 |
| Q12 | 17.06 | 16.52 | 30.10 | 14.31 | 14.08 | 17.47 |
| Q13 | 48.40 | 48.45 | 60.72 | 32.82 | 32.72 | 46.94 |
| Q14 | 27.70 | 27.48 | 38.31 | 22.06 | 21.83 | 26.05 |
| Q15 | 19.30 | 19.62 | 27.33 | 15.22 | 15.19 | 18.50 |
| Q16 | 15.49 | 15.77 | 24.76 | 9.36 | 9.40 | 10.37 |
| Q17 | 29.12 | 30.33 | 50.95 | 21.48 | 21.00 | 34.63 |
| Q18 | 35.11 | 36.91 | 60.11 | 20.29 | 20.41 | 36.60 |
| Q19 | 32.85 | 34.11 | 42.72 | 23.99 | 23.98 | 30.31 |
| Q20 | 28.30 | 28.73 | 43.29 | 19.27 | 19.38 | 24.62 |
| Q21 | 59.54 | 61.79 | 76.27 | 43.45 | 43.37 | 47.72 |
| Q22 | 14.85 | 17.78 | 32.49 | 9.32 | 9.16 | 14.48 |
| Total | 693.08 | 688.70 | 953.67 | 493.08 | 486.97 | 611.24 |

The first Linux series used seven observations per block. Its sum fell
from 733.47 to 711.93 ms. Q04 was 0.25 ms slower and Q21 was 3.38 ms
faster. A 21-observation repeat put Q04 0.66 ms ahead and Q21 0.93 ms
behind. Both queries also changed direction between the two full series.
The Linux host had other workloads. CPU idle readings before the
confirmation were 82–88%, and both readings afterward were 88%. Q22's
confirmation includes a 24.09 ms candidate block. The first series put
Q22 0.66 ms ahead. All observations are retained.

On M4, a 21-observation repeat of the slower queries still put Q18
0.03 ms and Q20 0.01 ms behind the control. Q03 and Q07 improved in
that repeat. The M4 host reported no thermal or performance warnings.

Both measured modules passed 44 CTests, 132 TPC-H comparisons at three
scales and two worker counts, and 10 fresh-process string-group release
tests. Linux passed 1,067 staged pytest cases. M4 passed 1,058 and
skipped nine platform-specific cases. Both SIMD audits reported zero
baseline leaks and zero NEON symmetry gaps. Verified evidence SHA-256
`62cc52fc765c40ca68187ed90b669ccf94d3665cce6dcc6a09c8dbfab533e9f2`.

**Date and string expressions.** C++ and Python can extract Gregorian month
and day, shift a Date32 by a checked integer offset, and compute signed Int64
day differences. String expressions count code points or bytes, trim Unicode
space separators, change ASCII letter case and concatenate nullable operands.

On Linux x86-64, the staged `-O2` engine passed 44 CTests, 1,060 pytest cases,
10 fresh-process string-group release checks and all 22 SF 0.1 goldens from
DuckDB 2.0.1. The SIMD audit reported zero baseline leaks and zero NEON
symmetry gaps. The installed SDK consumer and strict user guide build passed.

**Nested join filters and joined payloads.** On Linux x86-64 at TPC-H SF 1.0
with eight workers, the 22-query sum fell from 710.95 ms on `47df4b9` to
695.89 ms. Q09 fell from 73.16 to 69.42 ms and Q21 from 65.21 to 60.24 ms.
All 22 candidate means beat the saved DuckDB 1.5.6 medians. Q05 took
36.61 ms (0.899× DuckDB) and Q07 took 36.68 ms (0.840×).

A Parquet probe can apply membership from a later join before the first join
gathers its output. This reduced Q07's probe rows from 145,703 to 11,723 and
Q08's from 43,693 to 2,603. Both still needed all 92 extended-price data
pages. The first join can also leave unreferenced columns out of its output.
Q09's supplier bitmap admitted all 319,404 rows that survived the part
filter. Using bounds for that nearly full second key keeps the supplier
column in the payload until the first key admits rows.

Six queries had higher wall means in the five-observation ABBA/BAAB run.
In a 19-observation-per-block repeat, Q01, Q03, Q04, Q10 and Q13 improved.
Q15 remained slower at 18.99 to 19.20 ms. The per-query regression gate on
Q15, the 640 ms Linux target and native M4 qualification remain open.

The measured Linux module passed 44 CTests, 964 staged pytest cases, 132
TPC-H golden comparisons and 10 fresh-process string-group release checks.
The x86 SIMD audit reported zero baseline leaks and zero NEON symmetry gaps.
Verified evidence SHA-256
`60ba59a8ae8507600de6395efacd695f99f7bfd18dd27e863c415ce0e43a2145`.

**Parallel group output and stable top-k.** At TPC-H SF 1.0 with eight CPU
workers, the Linux x86-64 sum fell from 729.41 ms on `49c0a2c` to 693.54 ms
(-4.9%). The candidate beat 22 of 22 saved DuckDB 1.5.6 medians (961.19 ms total).
Q16 moved from 20.31 to 16.97 ms. Q18 moved from 51.61 to 34.94 ms. Q10 moved from
55.39 to 53.60 ms.

On Q18, reducing and publishing group slices held the pipeline lock for 21.25 ms
of active wall time. Preparing the ordered merge took 0.08 ms. Workers now claim
disjoint slices and publish through the existing ordered queue. On Q16, the
partition merge already used eight workers and took 1.32 ms. Sampling tuples
before local deduplication and applying dense integer membership in the Parquet
scan reduce the work upstream. Q10 groups revenue by customer key before joining
the customer strings. Zstd sequence decoding accounted for 62% of its sampled CPU.
The 1.34 ms merge used two destinations. For merges above the existing 32K
threshold, the engine now sizes destinations at 8K groups apiece. In the Parquet
scan, a word with at most eight survivors probes just those keys. Q20 hit that
branch on 41,626 of 104,626 words in a diagnostic collect.

Positive adjacent limits now fuse with a stable sort at every k. For a small
result, a heap of row indexes keeps the winners and their original ordinals. When
a large limit covers at least half the input, the ordinary sort can finish from
the buffered index. Both paths charge their allocations to the query budget and
preserve null placement and input order among ties.

Q03, Q05 and Q07 increased by 0.52, 0.45 and 0.60 ms in the full run. In a
19-observation-per-block repeat, Q03 and Q05 remained 0.74 and 0.57 ms slower,
while Q07 improved by 0.57 ms. A same-image control moved by 1.08 ms on Q03 and
0.40 ms on Q05. Both queries used the serial group merge in a separate trace. The
strict per-query no-regression gate remains open on Q03 and Q05.

All 44 CTests, 962 staged pytest cases and 132 DuckDB golden comparisons passed.
The string-group release test also passed in 12 fresh processes. The x86 SIMD
audit reported zero baseline leaks and zero NEON symmetry gaps. Native Apple
Silicon timing remains open. Verified evidence SHA-256
`85782f06b512bdd020b47032ddcbee6cb21d3cf9f90f878bf8d58e01edf8aeea`.

**Parquet probes in grouped and covering joins.** On Linux x86-64 at SF 1.0,
the 22-query sum fell from 779.04 ms on `387bb2a` to 752.21 ms. All 22
candidate means beat the saved DuckDB 1.5.6 medians (961.19 ms total).
Both images used GCC 15.2, `-O2 -g0 -DNDEBUG`, eight CPU workers and two
I/O workers. Each arm contributed four five-run block medians in ABBA/BAAB order.

| Query | Full control ms | Full candidate ms | Guard control ms | Guard candidate ms |
| --- | ---: | ---: | ---: | ---: |
| Q03 | 34.96 | 33.77 | 34.79 | 33.14 |
| Q05 | 38.99 | 37.18 | 36.03 | 36.16 |
| Q08 | 49.92 | 45.01 | 46.56 | 44.46 |
| Q09 | 77.47 | 81.37 | 73.27 | 72.74 |
| Q14 | 33.35 | 29.32 | 32.04 | 28.01 |
| Q17 | 32.11 | 30.38 | 32.05 | 30.41 |
| Q21 | 71.41 | 69.43 | 68.19 | 69.28 |

Q17 retains selected positions and compact values when the grouped probe
and outer probe apply identical sparse integer filters to the same file.
The outer probe reads the additional payload only after grouping. Reads
of the shared key and quantity fell from 45,119,104 to 22,559,552 bytes.
Extended price still needed 20,781,422 bytes across all 92 groups.
Sampled peak working storage at a 1 GiB query limit fell from 82.9 to
11.0 MiB. Both images completed at 32 MiB and returned a resource-limit
error at 8 MiB.

On Q14, checking the decoded build keys and their validity levels proved
that the build covered the probe range. In a separate trace the probe
opened 7.06 ms before the join index was ready. The full-run Q09 mean
includes a 100.21 ms candidate block. Native Apple Silicon performance
remains unmeasured. The 730 ms total and 24 ms Q17 targets remain open.

All 44 CTests, 629 Python engine tests and 132 DuckDB golden comparisons
passed. The x86 SIMD audit found zero baseline AVX leaks and zero NEON
source symmetry gaps. Verified evidence SHA-256
`f01a209d476025d7e06edb6104ded611f4ee001555f21f06425d8e48e61416ac`.

**UTF-8 grouping at the query memory limit.** The Linux crash on `37f5d80`
matched [GCC PR 128264](https://github.com/gcc-mirror/gcc/commit/4a051eb720e9).
Grouping now allocates interned keys from a context-owned monotonic arena.
The four-worker budget test passed in 50 fresh processes. A single worker
returned both working and reserved bytes to zero at 112 query limits.

On Linux x86-64, grouping 240,006 rows by 120,003 UTF-8 keys took 44.17 ms,
down from 54.42 ms on `37f5d80`. Process CPU rose from 173.76 to 179.24 ms.
At SF 1 with eight workers, Q01 moved from 30.52 to 30.70 ms, Q09 from
87.86 to 88.04 ms, Q13 from 46.89 to 46.88 ms and Q16 from 25.40 to
25.64 ms. These are means of four block medians per image, in ABBA/BAAB
order, using GCC 15.2 and `-O2`. All timed results matched their references.
The verified evidence capsule SHA256 is
`12658006c6212bf742a5099195f7f98e69786447c87715f6d83a5a615e451762`.

**UTF-8 filters and plain Parquet strings.** On Linux x86-64, Q13 fell
from 54.77 to 43.39 ms at SF 1.0. Across all 22 queries, the sum of mean
block medians fell from 878.33 to 858.07 ms. The control was `32a6ba7`.
Both images used GCC 15.2, `-O2 -g0 -DNDEBUG`, eight CPU workers and two
I/O workers. ABBA and BAAB each used one warm-up and five measured
collections per query per block.

| Query | Control wall ms | Candidate wall ms | Control CPU ms | Candidate CPU ms | DuckDB wall ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q13 | 54.77 | 43.39 | 361.03 | 287.13 | 54.41 |
| Q14 | 33.90 | 32.93 | 201.97 | 202.30 | 33.29 |
| Q19 | 48.44 | 46.02 | 251.64 | 246.79 | 46.20 |

In registered-worker profiles of 20 control collections, Q13 spent 21.1%
of sampled CPU in LIKE matching and 11.9% reading Parquet strings.
Unanchored percent-separated literals now use AVX2 or NEON to find
candidate starts, confirm each full literal, and resume after its end.
Dense PLAIN pages reuse output offsets to locate input strings during the
copy. Q19 can compare a short membership list using two word loads and
the byte length. Zstd sequence decoding accounted for 72.0% of Q14 and
58.0% of Q19 control samples.

The candidate beat the saved DuckDB 1.5.6 medians in all four Q13 blocks,
three Q14 blocks and two Q19 blocks. Seventeen queries beat DuckDB on mean
wall time, including the 14 previous winners. Eight of those 14 had higher
means than the matched Quixote control. Q07 rose most, from 41.99 to
43.14 ms (+2.8%). The zero-regression gate remains open. The saved
SF 1.0 manifest sums to 961.19 ms for DuckDB.

All 22 queries matched the DuckDB goldens at SF 0.01, 0.1 and 1.0 with
one and eight workers. The x86 SIMD audit found zero baseline AVX leaks
and zero NEON symmetry gaps. The new NEON search passed guard-page tests
under AArch64 QEMU. Native Apple Silicon timing remains open. The verified
evidence capsule SHA256 is
`557d50c40143d074d0adc2a8ae4d627f8d589f45ff1218cdce8bb13d07f35f23`.

**Integer joins over Parquet probes.** The sum of the 22 TPC-H query medians fell
from 900.60 to 855.41 ms (5.0%) at SF 1.0. Summed CPU time fell from 5,024.10 to
4,793.20 ms.

| Query | Control wall ms | Candidate wall ms | Control CPU ms | Candidate CPU ms | DuckDB ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q03 | 43.98 | 38.48 | 252.61 | 227.91 | 36.79 |
| Q05 | 45.85 | 41.40 | 271.36 | 251.83 | 40.73 |
| Q08 | 54.39 | 49.72 | 332.95 | 315.92 | 48.04 |
| Q09 | 99.69 | 92.43 | 527.34 | 490.67 | 87.92 |
| Q17 | 46.67 | 43.34 | 302.95 | 276.46 | 39.70 |

Linux x86-64 timings used matching GCC 15.2 `-O2 -g0 -DNDEBUG` images, eight CPU
workers and two I/O workers. In each of the ABBA and BAAB series, every block
used a fresh module copy at the same path, one warm-up and five measured
collections per query. A is `32a6ba7`. B is the candidate. Wall and CPU
comparisons use the mean of four block medians per image. The DuckDB times come
from the SF 1.0 dataset manifest and sum to 961.19 ms.

Fourteen of 22 queries beat their saved DuckDB 1.5.6 times. Q05, Q08, Q09 and
Q17 still trail DuckDB. Of the 14 queries ahead of DuckDB on the earlier
scoreboard, Q02 (+6.7%) and Q06 (+0.6%) took longer than on the matched control.

An inner or semi join can pass integer bounds through earlier joins to its
Parquet probe. The planner follows projected keys back to file columns and stops
at an intervening residual or a potentially throwing expression. A direct semi
join can use the file scan's exact membership check as its result, including null
rejection. For a sparse integer build with verified key order, ordered lookup
avoids a second hash index and preserves duplicate order. Private join batches
retain narrow decimal payloads until projection.

Per-thread control profiles put Zstd sequence decompression at 49% of sampled CPU
in Q09 and 82% in Q17. Q09 spent another 7% gathering join output. Each of the
seven inspected lineitem columns had one data page in each of 92 row groups.
Q17's 204 selected parts matched 6,088 lineitems, at least 26 in every group.
Even the intersection of Q08's part and order filters retained at least 16 rows
in every group. These inputs leave little opportunity to skip whole payload
pages.

On Q03 the customer-and-orders subquery alone took 10.93 ms on the control and
9.07 ms on the candidate. Q17's grouped lineitem-and-part subquery took 16.58 and
13.74 ms. These standalone medians include result collection and exclude the
parent join build.

All 22 queries matched the DuckDB goldens at SF 0.01, 0.1 and 1.0 with one and
eight workers. All 44 CTests and 608 installed-wheel Python tests passed. The x86
SIMD audit found zero baseline AVX leaks and zero NEON symmetry gaps. The AArch64
runtime mask tests passed under QEMU. Native Apple Silicon timings remain open.

Verified measurement capsule SHA-256
`17967e7121c8ce2256a066dabbdc5bcc40206464a367f13b96af3bf6d58a9f51`.

**Shared query subplans.** At SF 1.0 the sum of the 22 query medians fell
from 1,060.72 / 1,061.20 ms on `b639e6c` to 1,003.77 / 1,015.44 ms
with reuse. The Linux x86-64 ABBA run used GCC 15.2, `-O2 -g0 -DNDEBUG`,
eight CPU workers, two I/O workers and five measured collections per query
after warm-up. Q07 took 2.4% longer across the two pairs.

A repeated logical query can now supply multiple readers from one budgeted
collection. Raw scans and scan prefixes that can receive a join filter keep
their separate probe pipelines. Queries with streaming limits retain their
existing evaluation order. The planner also checks that sharing a projection
preserves the evaluation of expressions that can throw.

The control's logical plans repeat the following subqueries. The standalone
costs below are medians of four warm collections and include publishing the
subquery's result. The file byte counts come from successful positioned reads
during a separate whole-query trace, including footer reads.

| Query | Shared work | Standalone wall / CPU ms | Traced file | Bytes before / after | Whole-query wall change |
| --- | --- | ---: | --- | ---: | ---: |
| Q02 | Supplier offers | 9.96 / 39.33 | partsupp | 8,046,930 / 4,029,868 | -39.2% |
| Q11 | German supplier stock | 5.36 / 29.32 | partsupp | 11,439,054 / 5,725,930 | -28.1% |
| Q15 | Revenue by supplier | 18.06 / 119.15 | lineitem | 91,455,833 / 45,802,145 | -41.4% |
| Q20 | Forest part keys | 10.83 / 23.06 | part | 4,288,676 / 2,146,611 | -21.5% |
| Q22 | Customers by phone prefix | 14.72 / 27.22 | customer | 3,480,064 / 1,835,411 | -27.0% |

Q21 issued 1,655 lineitem reads totaling 67,545,861 bytes in both traces.
All 22 queries matched the DuckDB goldens at SF 0.01, 0.1 and 1.0 with one
and eight workers. The x86 SIMD audit found zero baseline AVX leaks and zero
NEON symmetry gaps. Native Apple Silicon timings remain open.

**Clustered grouping and compound distinct counts.** At TPC-H SF 1.0,
Q18 fell from 136.55 to 55.93 ms and Q16 from 59.21 to 29.67 ms. Q22 fell
from 38.83 to 32.39 ms. The sum across 22 queries fell from 1,085.72 to
952.66 ms. These are means of four block medians on Linux x86-64 with
eight CPU workers, two I/O workers and matching GCC `-O2` builds. The
control was `b639e6c`. The two series ran ABBA and BAAB. Each block used
one warm-up and three measured collections per query.

| Query | Control wall ms | Candidate wall ms | Control CPU ms | Candidate CPU ms |
| --- | ---: | ---: | ---: | ---: |
| Q01 | 36.03 | 30.46 | 269.66 | 225.79 |
| Q03 | 44.31 | 44.68 | 255.92 | 251.96 |
| Q04 | 28.04 | 25.02 | 156.49 | 148.78 |
| Q06 | 13.20 | 13.00 | 96.00 | 93.35 |
| Q13 | 60.34 | 57.76 | 385.33 | 377.50 |
| Q16 | 59.21 | 29.67 | 151.59 | 109.52 |
| Q18 | 136.55 | 55.93 | 555.72 | 256.00 |
| Q22 | 38.83 | 32.39 | 156.92 | 117.36 |

In the Q18 control profile, fixed-key lookup accounted for 29.39% of CPU
and merging for 31.63%. Ordered integer runs can now share a local group,
and workers can publish contiguous ranges after combining shared endpoints.
Sparse decimal sum filters check overflow before emitting matching groups.
Q16 partitions distinct tuples by their grouping prefix, counts each new
tuple once, and sorts the compound result with stable counting passes.
Effective CPU use rose from 2.56 to 3.69 cores. Q22 combines bitmaps when
worker tables cover compatible integer ranges.

All four candidate blocks met the Q18, Q16 and Q01 limits. Q06 took
12.66 / 12.58 / 13.69 / 13.06 ms against its 13.50 ms limit. Q14 had the
largest relative slowdown across the blocks (4.8%). The SF 1.0 manifest
records a 961.19 ms DuckDB total. The separate 945.57 ms reference remains
7.09 ms faster than this candidate mean.

All 22 queries matched DuckDB at SF 0.01, 0.1 and 1.0 with one and eight
CPU workers. Every timed collection also matched and released its working
bytes and reservation. The x86 SIMD audit reported zero baseline leaks
and zero NEON gaps. Portable and NEON guard-page tests passed under
AArch64 QEMU. Native Apple Silicon performance remains unmeasured.

**Compact integer joins and Parquet selection.** At TPC-H SF 1.0 on Linux
x86-64, the sum of 22 query medians fell 1.4% and 1.1% in two ABBA series
against `b639e6c`. Q08 fell from 53.10 to 50.67 ms and Q14 from 35.15 to
33.92 ms, pooling 28 measurements per image. Q03 rose from 43.66 to
43.91 ms and Q17 from 45.72 to 46.44 ms. All six guard queries (Q01, Q06,
Q10, Q12, Q19, Q21) had lower pooled medians. Q06, Q12, Q19 and Q21 each
had a slower candidate average in one of the two series. None of the seven
target queries beat its saved DuckDB reference on pooled wall time.

The join uses a budgeted row-ID array for a single integer or date key when
its span is at most twice the number of non-null build rows. A reverse build
preserves input order for duplicate keys. Parquet intersects the build-key
mask with applicable dictionary and range masks before expanding row indices.
The remaining predicates evaluate on the surviving rows.

Registered-worker profiles covered 15 collections of each target on the
control. Zstd sequence decoding accounted for 34–78% of samples, including
67.6% on Q14. On Q14, SwissTable insertion accounted for 4.2% inclusive and
integer probing for 2.3%. On Q09, 319,404 of 6,001,215 line items matched
the filtered part keys. Exactly the same rows matched the full part/supplier
pairs. The plan can bind both scan keys. On Q08, intersecting the part and
order memberships would reduce 43,693 lines to 2,603. Propagation across the
intervening join remains open.

The lookup-only experiment slowed Q21 by 6.3%. A separate experiment with
wider SIMD bitmap probes and exact maps on ordered inputs improved Q03 by
5.6% and 6.4%, but Q01 and Q06 were slower in both series. Those figures
describe the experimental images. The retained image matched all 22 DuckDB
goldens at SF 0.01, 0.1 and 1.0 at one and eight threads. AVX2 isolation
and NEON symmetry passed, as did AArch64 QEMU lookup and guard-page tests.
Native Apple Silicon throughput remains unmeasured.

The verified local evidence capsule SHA256 is
`3a6a68c42686206a53bd72961f869b1a9cbd149029e995473c83ea41524f7581`.

**Parquet string predicates.** On standalone candidate `7046624`, Q19 took 48.76 and 50.27 ms at SF 1.0, down
from 302.77 and 316.43 ms on `b3edf50`. Q10 fell from 160.38 / 157.94 to
76.18 / 76.70 ms. Summed across all 22 queries, median wall times fell from
2,257.99 / 2,287.68 to 1,669.94 / 1,679.81 ms. Each pair gives five-run
medians from opposite-order blocks on Linux x86-64, with eight CPU workers,
two I/O workers and matching `-O2` builds.

| Query | Control wall ms | Candidate wall ms | Control / candidate effective cores |
| --- | ---: | ---: | ---: |
| Q01 | 40.38 / 39.75 | 34.08 / 35.37 | 7.53 / 7.45 |
| Q02 | 72.19 / 75.36 | 52.76 / 53.24 | 3.80 / 4.63 |
| Q06 | 13.37 / 13.95 | 12.89 / 12.35 | 7.34 / 7.28 |
| Q10 | 160.38 / 157.94 | 76.18 / 76.70 | 3.72 / 4.60 |
| Q12 | 65.11 / 65.21 | 33.42 / 34.94 | 3.98 / 5.67 |
| Q16 | 73.91 / 75.37 | 64.93 / 63.75 | 2.55 / 2.78 |
| Q19 | 302.77 / 316.43 | 48.76 / 50.27 | 2.72 / 5.19 |
| Q22 | 46.99 / 48.82 | 47.50 / 47.12 | 3.09 / 3.05 |

Q19's two dictionary filters keep 214,377 of 6,001,215 lineitem rows. Testing
the dictionary entries before decoding payloads reduced row selection from
47.85% to 17.46% of registered-worker CPU samples. Q12 already tested ship-mode
membership by dictionary ID. Q22's country code comes from a substring of
plain-encoded phone numbers, and its two wall-time pairs moved in opposite
directions.

Allowing each filtered scan context to queue two batches for the next stage
reduced Q19 from 64.88 / 67.30 to 49.25 / 47.63 ms on otherwise identical
images. A three-slot experiment reached 42.37 / 44.40 ms in the full suite,
ahead of the saved 46.20 ms DuckDB reference. Its Q06 medians were 13.23 /
13.14 ms, above the 13.10 ms limit. Q06 uses an aggregate scan and does not
enter this buffering path. In a separate Q01/Q06-only run, the two-slot image
also measured 14.39 / 13.86 ms on Q06. The absolute limits above apply to the
full-suite measurement.

All 22 queries matched the DuckDB goldens at SF 0.01, 0.1 and 1.0 with one
and eight CPU workers. The x86 audit found zero baseline AVX leaks and zero
NEON symmetry gaps. The portable and NEON guard-page kernels passed under
AArch64 Linux emulation. Native Apple Silicon timings remain open.

**Parquet runtime filters for hash joins.** On Linux x86-64, the sum of the
22 SF 1.0 query medians fell from 2,268 to 1,775 ms in one pair and from
2,262 to 1,760 ms in the reverse pair. Q05 and Q08 each ran more than twice
as fast across the two pairs. The control was `b3edf50`. Both modules used
GCC 15, `-O2`, eight CPU threads and two I/O threads. Each ABBA block used
one warm-up and three measured runs per query. Every timed result matched its
DuckDB golden. The shared host had 128 logical CPUs and two compiler processes
at the start of the 40-second window.

The build side of an inner or left semi join can reject probe row groups and
rows before the Parquet reader materializes payloads. Potentially throwing
expressions, limits and aggregate stages on the probe side fence pushdown.
A complete integer range needs only its bounds. On ordered row groups, the
join samples up to 32 endpoints against its index. If all match, it keeps the
bounds and omits the membership pass. The hash join still checks each surviving
tuple and its residual predicate.

The registered-worker CPU profiles cover twelve baseline collections per query.
The CPU percentage includes all scans below Parquet `State::Next`. The row
counts measure membership at the indicated join before residual predicates.
Compressed pages with any surviving row may still need decompression.

| Query | Probe / build keys | Probe rows | Matching rows | Rejected | CPU in Parquet Next |
| --- | --- | ---: | ---: | ---: | ---: |
| Q02 | partsupp / part | 800,000 | 2,988 | 99.63% | 39.42% |
| Q05 | lineitem / regional orders | 6,001,215 | 184,082 | 96.93% | 45.44% |
| Q08 | lineitem / part | 6,001,215 | 43,693 | 99.27% | 44.09% |
| Q09 | lineitem / partsupp | 6,001,215 | 319,404 | 94.68% | 40.16% |
| Q12 | orders / qualifying lines | 1,500,000 | 29,099 | 98.06% | 60.66% |
| Q17 | lineitem / part | 6,001,215 | 6,088 | 99.90% | 64.72% |
| Q21 | lineitem / candidate orders | 6,001,215 | 356,794 | 94.05% | 28.25% |

SF 1.0 wall times in milliseconds. Speedup divides the sum of the two
control medians by the sum of the two candidate medians.

| Query | Control A1 | Candidate B1 | Control A2 | Candidate B2 | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| Q01 | 40.24 | 39.25 | 40.11 | 40.52 | 1.01 |
| Q02 | 74.36 | 43.06 | 69.52 | 44.18 | 1.65 |
| Q03 | 89.02 | 50.51 | 83.02 | 55.75 | 1.62 |
| Q04 | 57.31 | 39.05 | 56.50 | 40.18 | 1.44 |
| Q05 | 99.98 | 46.76 | 100.64 | 49.89 | 2.08 |
| Q06 | 15.08 | 13.53 | 13.82 | 14.11 | 1.05 |
| Q07 | 84.86 | 47.02 | 83.04 | 48.81 | 1.75 |
| Q08 | 135.85 | 61.33 | 126.03 | 59.55 | 2.17 |
| Q09 | 177.54 | 112.74 | 179.35 | 112.46 | 1.58 |
| Q10 | 152.34 | 131.66 | 155.95 | 132.09 | 1.17 |
| Q11 | 25.31 | 17.44 | 24.39 | 17.15 | 1.44 |
| Q12 | 64.43 | 54.00 | 68.34 | 53.55 | 1.23 |
| Q13 | 72.41 | 65.46 | 67.92 | 67.33 | 1.06 |
| Q14 | 35.18 | 39.20 | 37.78 | 37.83 | 0.95 |
| Q15 | 36.68 | 36.88 | 36.79 | 37.97 | 0.98 |
| Q16 | 74.84 | 72.37 | 73.07 | 70.23 | 1.04 |
| Q17 | 82.46 | 54.89 | 80.68 | 54.65 | 1.49 |
| Q18 | 314.40 | 320.71 | 326.46 | 304.43 | 1.03 |
| Q19 | 301.30 | 304.43 | 302.75 | 290.91 | 1.01 |
| Q20 | 74.20 | 53.84 | 73.52 | 50.89 | 1.41 |
| Q21 | 210.89 | 124.98 | 215.38 | 129.82 | 1.67 |
| Q22 | 49.21 | 46.10 | 47.04 | 47.41 | 1.03 |
| Total | 2267.88 | 1775.19 | 2262.13 | 1759.68 | 1.28 |

Full-match semi joins over 6,001,215 lineitem rows used five timed repetitions
per block. Dense part keys took 49.07 → 48.42 and 48.56 → 48.67 ms. Sparse
order keys took 60.96 → 60.97 and 60.79 → 59.03 ms. Q14 regressed 4.02 ms in
the first pair and 0.05 ms in the reverse pair. The preceding run with
complete-range detection measured 37.79 → 37.79 and 37.21 → 37.49 ms.

All 22 plans passed the DuckDB goldens at SF 0.01, 0.1 and 1.0 with one
and eight CPU threads. The Linux x86 audit counted 34 AVX2 instructions in
the new kernel, zero baseline leaks and zero NEON symmetry gaps. The ARM64
kernel passed the membership and tail tests under QEMU. Native Apple Silicon
timings remain open. The full native suite passed 45 of 46 tests with the
optional Arrow reference enabled. The remaining Parquet nullable-buffer
accounting assertion also failed with baseline libraries. The new read-count,
overflow, cancellation, budget and SIMD tests passed.

The verified local evidence capsule SHA256 is
`c89a18fd8a752c46975a415bb26dd2d2791b9bdac80781a2f42f36d5b45fe3c8`.

**Grouped decimals and bounded sorts.** With the Parquet changes from #19,
Q01 took 40.66 ms at SF 1 on Linux x86-64 (seven-run median, eight CPU threads,
two I/O threads, native `-O2`, source `3f2964a`). All seven results matched the
golden table. This meets the 55 ms target. The saved DuckDB reference is 51.25 ms.

The earlier standalone grouping runs took 70.7 and 70.8 ms. In matched CPU profiles,
grouped aggregation fell from 56.0% to 17.5% of samples. Parquet string
decoding accounted for 47.0% of the candidate's samples.

Each cell gives the median wall time from two independent seven-block series.
The control used `a8ab395`. Both native modules used `-O2`.

| Workload | Control ms | Candidate ms |
| --- | ---: | ---: |
| Q01 | 170.1 / 171.1 | 70.7 / 70.8 |
| Q10 | 303.6 / 295.9 | 253.2 / 259.7 |
| Group 240,006 rows by 120,003 distinct UTF-8 keys | 344.2 / 352.2 | 116.1 / 88.6 |

Q09 was 7.1% slower in the first series and within 0.2% in the second.
Q02, Q03 and Q11 had mixed wall-time results. The installed wheel matched
Q01–Q12, Q18 and Q21 at SF 0.01, 0.1 and 1. The x86 audit found zero baseline AVX leaks
and zero NEON symmetry gaps. The decimal boundary tests passed under AArch64
Linux emulation. Apple Silicon performance remains unmeasured.

**Partitioned group merge, November 29.** On Linux x86-64, SF 1 Q18 fell
from 344.66 to 139.20 ms with eight CPU threads. Median process CPU fell from
650.61 to 611.98 ms. The control was `b3edf50`. Both native modules used GCC
`-O2 -g1 -fno-omit-frame-pointer -DNDEBUG` and two I/O threads. The separate
36.46 ms Q01 reference used the owning checkout's `-O3` build.

| Query | Control wall ms | Candidate wall ms | Median paired change |
| --- | ---: | ---: | ---: |
| Q01 | 42.04 | 41.90 | +0.5% |
| Q03 | 89.05 | 90.75 | +1.2% |
| Q04 | 60.23 | 58.02 | −4.9% |
| Q10 | 151.12 | 150.26 | −1.5% |
| Q13 | 68.42 | 56.80 | −16.5% |
| Q16 | 75.94 | 71.19 | −6.7% |
| Q18 | 344.66 | 139.20 | −59.3% |
| Q20 | 69.19 | 71.64 | +2.3% |
| Q21 | 207.38 | 184.80 | −9.2% |

Wall times are pooled medians from two seven-pair series. Each series
alternated control/candidate order and used the same launch path. Q01's paired
changes were +2.3% and −1.3%. Two single-core compilations were active when the
window opened. One-minute host load rose from 4.83 to 5.66 on 128 logical CPUs.

Registered per-thread profiles across ten Q18 executions attributed 236.2 ms
of CPU per execution to the control's serial merge and 144.0 ms to worker
accumulation. The candidate spent 166.2 ms in concurrent merges, 12.2 ms
partitioning, and 182.8 ms accumulating. All 22 queries matched DuckDB at
SF 0.01, 0.1 and 1 with one and eight CPU threads. The SIMD audit found zero
baseline AVX leaks and zero NEON gaps. Native and portable guard-page tests
passed under AArch64 Linux emulation. Apple Silicon timings remain open.

**TPC-H Q1 through Q12.** All twelve Quixote plans passed the DuckDB 1.5.6
golden comparison on Linux x86-64 at SF 0.01, 0.1 and 1.0. Q2 through Q5
and Q7 through Q12 use the existing Parquet, join and aggregate operators.
Across the ten new queries, three-run median wall times ranged from 11.73 to
53.18 ms at SF 0.1 (four CPU threads) and 99.16 to 402.11 ms at SF 1.0
(eight CPU threads). These measurements used the wheel built from source
identical to `958cdcf`.

**TPC-H Q13–Q22.** On Linux x86-64, all ten Parquet plans matched every
ordered DuckDB result value at SF 0.01, 0.1 and 1.0. The evaluator also passed
Q1 and Q6 at each scale, including its single-thread replay. Three-run
medians on the shared host ranged from 11.86 to 83.99 ms for Q13–Q22 at
SF 0.1 with four threads and from 62.62 to 901.08 ms at SF 1 with eight.
These runs used the retained wheel from the engine source in `958cdcf`.

**Integer hash joins.** On Linux x86-64, Q01–Q12 matched the DuckDB goldens
at SF 0.01, 0.1 and 1.0 with one and eight CPU threads. A registered-worker
CPU profile of the SF 1.0 control attributed 25% of Q09 samples to hash
lookup and 19% to payload gather. Parquet string reads accounted for 26% of
Q10 samples and 32% of Q12 samples. The join uses range-partitioned Swiss
tables for one or two integer/date keys. At SF 1.0 (eight CPU threads,
two I/O threads, native `-O2`), two pairs of five-run medians in opposite
order gave Q05 speedups of 2.90× and 3.02×, Q09 speedups of 2.46× and
2.29×, and Q12 speedups of 1.07× and 1.04× against `a8ab395`.
Apple Silicon whole-query timings remain open.

**Predicate-first Parquet scans.** At SF 1 with eight workers, filtering
line items before reading their payload cut Q12 from 270.27 to 87.29 ms.
Q1 fell from 167.62 to 129.60 ms with direct decoding of one-byte string
dictionaries. Q4 fell from 135.36 to 115.16 ms and Q10 from 291.36 to
232.13 ms. Q3, Q5 and Q7 took 7–10% longer in the same five-run comparison
against `a8ab395` on shared Linux x86-64.

SF 1 Q6 took 14.25 ms on the control and 14.59 ms on the branch in the
matrix. Two dedicated 17-run blocks per binary gave 15.03 and 15.64 ms on
the control, and 14.68 and 14.97 ms on the branch. Q1–Q12 matched the
DuckDB references at SF 0.01, 0.1 and 1.0. Portable, AVX2 and emulated
AArch64 comparison tests passed. Native Apple Silicon timing is pending.

**TPC-H Q6 and SIMD, November 29.** The Linux x86-64 evaluator scanned
DuckDB-generated Parquet through the installed Python module with eight CPU
threads. Each entry shows two independent five-run medians. The second series
reversed executable order. Both scales matched the exact decimal golden result.

| TPC-H Q6 | Control ms | SIMD ms | Control CPU ms | SIMD CPU ms |
| --- | ---: | ---: | ---: | ---: |
| SF 0.1 | 4.013 / 4.089 | 3.885 / 4.081 | 23.215 / 25.016 | 22.579 / 22.956 |
| SF 1.0 | 16.850 / 16.352 | 14.882 / 15.226 | 122.100 / 120.556 | 107.707 / 109.721 |

SF 1 throughput improved by 7.4% and 13.2% across the two series. At SF 0.1,
the second series was within 0.2% of the control. The saved SF 1 DuckDB
reference is 19.155 ms with eight threads. The SF 0.1
reference used four threads. The three dictionary columns in every SF 1 row
group used 4-bit discount indices, 6-bit quantity indices, and 12-bit ship date
indices. Both instruction sets now unpack those widths and apply the combined
date and decimal range mask. The exact decimal sum supports both direct and
complemented products.

The x86 audit found 256-bit integer instructions in all eight isolated AVX2
objects and zero AVX instructions in baseline core and Parquet objects. Linux
passed 41 native tests, 709 Python/tool tests, and nine fatal ASan/UBSan tests.
The AArch64 guard-page, decoder, writer-packing and SwissTable collision suites
passed under emulation. Apple Silicon performance remains unmeasured.
The [grouping measurements](design/group-index.md#fused-single-key-lookup)
cover both flag settings and the historical binaries.

**TPC-H joins and expressions.** Hash joins accept all seven engine types as
keys and payloads. The C++ and Python APIs support conditional values, civil
year extraction, membership tests and UTF-8 predicates and substrings. Empty
aggregate lists already produce distinct key tuples, including null keys.

The Linux x86-64 development build passed 40 native tests. Scalar and native
byte search agreed at every match position for lengths 0 through 128. The
binary audit found AVX2 in the string search object and no VEX/EVEX in baseline
objects. All 801 Python and tool tests passed with the installed wheel. Q1
and Q6 matched their SF0.01 reference results. Native Apple Silicon
verification is pending.

**TPC-H Q1.** On Linux x86-64, the lazy Parquet query returned the four ordered
DuckDB reference rows at SF0.01. Q6 also passed. All eight tables matched
PyArrow row for row, both after scanning and after a Quixote Parquet write.
The development build passed 39 native tests and the benchmark-enabled Acero
build passed 65, including the grouping probe. The installed wheel passed 722 Python
and tool tests. Scalar and grouped UTF-8 extrema over 4,096 monotonic rows
fit a 192 KiB query budget. Six focused native suites passed under ASan and
UBSan on the initial Q1 revision.

At SF0.1 on `c8f24cc`, five runs with four threads took a median of 44.32 ms for Q1 and
4.40 ms for Q6. The recorded DuckDB medians were 13.74 ms and 4.94 ms.
Other builds were active on the host. These timings are exploratory.
The experimental Acero lookup also passes the Q1 and Q6 golden checks on
Linux with these types. Apple Silicon qualification is pending.

**Right and full outer joins (2026-11-30).** Both APIs preserve unmatched
build rows, including rows with null keys and rows for which every candidate
fails the residual predicate. On Linux x86-64, the results agreed with DuckDB
for all seven key types at one and eight workers. All 44 CTests, 1,009 staged
pytest cases and ten fresh-process string-group release checks passed. All 22
TPC-H queries matched their goldens at SF 0.1 and 1.0 with one and eight
workers. The SIMD audit found zero baseline leaks and zero NEON symmetry gaps.
Quiet-host timing of the final module remains open. Qualification capsule
SHA-256: `2978e629017f7b794815ffa598a5e973190d497b99dc29c18a35f86653ccebc2`.

**Hash joins (2026-11-29).** Both query APIs support inner, left, semi, anti
and cross joins. A residual predicate can inspect both sides before a probe row
qualifies for semi/anti output. The build and probe share admission with upstream
and downstream stages. The portable Acero table and its AVX2/NEON starting-block
filters serve join lookup. Grouping keeps its existing production implementation.

Linux x86-64 checks passed with the installed wheel (728 Python/tool tests) and
the oneTBB-enabled build (62 native tests). With a blocked left read, two probe
contexts delivered all 524,288 matches in order across 100 runs on each executor.
SF0.01 Q6 matched its golden result with four workers. The build audit detected
AVX2 in the SwissTable object and none in baseline objects. The earlier
`ee02c12` join and query suites passed fatal ASan/UBSan. Join performance and
native Apple execution remain unmeasured for this revision.

**Grouping index investigation.** PR #3 merged as `1f7d1a9`. PRs #4, #5, #6
and #8 are merged through `abe4d4c`, preserving the fingerprint/SSE2/NEON experiment,
public-API benchmark and measured results. The final layer restores the original
production lookup and compiles the experimental index only into its test.
PR #9 merged the portable Acero batch lookup as a standalone test.
PR #10 connects it to ingestion and context merging and adds a NEON
starting-block filter. The M4 three-way comparison puts NEON at 75–80% of
the original throughput on low-cardinality single-key grouping and 119% on
non-null tuples. Linux portable also regresses common single-key cases.
See the [paired results](design/group-index.md#acero-integration-screen).
The original lookup remains in `main` pending performance qualification.

The follow-up on PR #10 bounds single-key staging to 1,024 rows and adds
Acero's AVX2 starting-block filter. A 224 KiB GroupBy query now succeeds on
both hosts. The revised candidate is 22–27% faster on non-null tuples on Linux
and 39–40% faster on M4. Linux low-cardinality single keys still lose 17–24%
and M4 skew loses 6–9%. See the
[regression investigation](design/group-index.md#regression-investigation).
Production SDK and wheel builds use the original lookup for ingestion and
merging. Benchmark builds select SwissTable with
`-DQUIXOTE_EXPERIMENTAL_ACERO_GROUPING=ON`.

The experimental builds passed native Linux and M4 checks, including relocated SDK consumers and both
installed host wheels: 685 Python/tool tests on Linux, 678 on M4 with seven
platform skips, 32 core and 39 Parquet native tests on each host, and eight
focused fatal ASan/UBSan tests on Linux. Guard-page tests check bounded SIMD
loads, all fingerprints and lane masks; native objects contain SSE2/NEON.

Performance does not justify adoption. The first M4 SIMD screen improves
low-cardinality throughput by 23–25%, but loses roughly 11% at high cardinality;
Linux loses on every tested shape. The home-probe revision still loses common
single-key cases and gives up the earlier M4 gains. The
[design and complete ratio table](design/group-index.md#owning-query-measurements)
record both versions. Keep the original linear table in production and as the
control for the Acero port. The investigation did not advance a project
performance gate.

**Ordered results.** The first Q1 increment added sorting:
C++ `Query::Sort` and Python `sort()` support named keys, per-key direction,
explicit null placement and stable ties for all existing types. The stage
retains budgeted indexes and sealed batches under the existing working-budget rules,
then copies bounded canonical output through ordinary channels. Later operators
stay after the sort. There is no spilling, top-k or sort-speed claim.

The new Python tests cover offsets, signed/decimal extremes, stable ties,
post-aggregate plans, source errors through C Stream, Parquet round trips and
retained streamed output beyond admission limits. A native handoff test exposed
and reproduced a duplicate-publication bug in the first implementation; the
sort now seals collected output after publishing once. Linux renewal passes
685 Python/tool checks against the installed host wheel, 31 core and 38 Parquet
native checks, relocated consumer suites (5/6/5), and seven focused fatal
ASan/UBSan suites with leak detection. Both SDK inventories verify after
relocation. A bare wheel environment runs the sorted Parquet smoke without
PyArrow/Polars; the updated guide strict-builds and its human/agent entry points
pass local HTTP checks. Apple and portable-wheel renewal remain CI gates;
earlier numeric artifacts do not qualify this source. Kata's selected daemon still reports that project `quixote` is not
registered, so this ledger and the PR record current work without initializing
a replacement tracker.

PR #3 review found two sort scheduling errors. The EOF wake could synchronously
run a cancellation hook under the output mutex, and sorting the complete index
in one invocation blocked query rotation. Regressions reproduce both failures.
The wake now releases the mutex first. Sorting yields after each 2048-row run
or 32K-row merge quantum, with budgeted workspace and resumable merge cursors.
Tests cover a synchronous EOF cancellation hook, independent-query progress on
one worker, cancellation during runs/merges, comparison bounds, stable ties
across merge boundaries and real PMR exhaustion of the second index. This is
correctness/cooperation qualification, not a new throughput or latency claim.

The next review exposed cancellation re-entry while releasing retained sort
input, even with the explicit EOF wake unlocked. A public C Stream regression
reproduces the deadlock when an imported array's release callback cancels its
session. Sort now releases input outside the output mutex and rechecks failure
before publishing the table or EOF. The test covers collection and streaming,
one and two workers, plus non-cancelling controls that verify copied results.

**Retained numeric baseline.** PR #2 merged as `d971117`. All hosted jobs for
its reviewed head `07c1e81` passed in
[run 43276561396](https://github.com/wesm/quixote/actions/runs/43276561396),
including both SDKs, eight repaired wheels, guide and candidate assembly.
The downloaded `quixote-alpha-candidate` has 252 verified files; each 31-file
SDK matches its producer inventory. Its source archive SHA256 is
`b0be74fad6a5228e1d49545e7cd1161cd77bc2c2017884fcc7ea478adf2598ef`.
The complete kit is frozen in the shared research workspace's
`results/quixote-hosted-alpha-20261113/candidate.tar.zst`, with its verified
manifest and source/run receipt. Release approval, publication and the original
performance gates remain open, including C69's Apple p99 loss.

## Earlier checkpoints

The entries below retain each checkpoint's source scope and then-pending gates.
The current position above supersedes those delivery status statements.

**Installed SDK identity.** PR #2's initial hosted bundle job passed, but review
identified that native test capsules did not cover the installed SDK
payload. SDK producers now record the installed file inventory and hashes before
relocation. Assembly requires that receipt and rejects missing or changed
libraries/headers before copying, leaving no candidate on failure. Both platform
fixtures reproduce the original gap and now reject all eight damage cases;
missing receipts are rejected too. All 660 Python/tool checks pass. The real
Linux producer passes both native suites and relocated consumers; its receipts
match all 24 core and 31 Parquet installed files after relocation. Fresh hosted
SDK inventories and bundle qualification remain required for this revision;
earlier artifact identities and qualification scopes remain unchanged.

**Hosted delivery and installable handoff.** PR #1 merged as `febc7da`.
Its reviewed source `5dfa8ec` passed the complete wheel workflow
([run 43081524918](https://github.com/wesm/quixote/actions/runs/43081524918)):
eight CPython 3.11–3.14 wheels, both native SDK/relocated-consumer suites and the
source-bound guide. Apple runs on macOS 15.8.2 with Xcode 26.3; Linux wheels run
in glibc 2.28. The source SHA256 is `dfdf03d1a1b1805d44a579ddd427a5d8107bb4080c3adb5a7ddc6ca71f0935ee`.

`scripts/release_bundle.py` now assembles these artifacts into one candidate
with install instructions, source, wheels, relocated Parquet SDKs, examples,
guide, receipts and file checksums. It reuses wheel validation, verifies native
capsule hashes and refuses to replace an existing output. Failed assembly leaves
no candidate directory. A Linux rehearsal installs from the bundle without an
index, runs both Python examples and exact Q6 **19.0000** outside the checkout,
and links the C++ example against its SDK (`total=36 rows=3`). The updated
workflow emits `quixote-alpha-candidate`; that new assembly step still needs
hosted execution. Existing performance gates and release approval remain open.

**Guide for people and agents.** The six-page guide now has a source-install
path, a complete temporary-file Parquet round trip, simpler budget/error guidance
and native Zensical `llms.txt`, per-page Markdown and full-guide exports. A clean
Linux Python 3.14 source install runs both examples and the grouped query; all
642 Python/tool checks pass. The source archive includes the new example and
rebuilds the same 25 site files. Desktop/mobile navigation, search, Markdown copy
and agent HTTP endpoints pass under a project subpath. Engine code is unchanged;
new portable-wheel/Apple execution and deployment are separate gates.
Hosted guide and source jobs pass. The Apple SDK build exposed the runner's
older default C++ library; the workflow now selects Xcode 26.3 explicitly for
SDK and wheel builds. Its hosted rerun remains pending.

**Apple support floor.** Current source now requires macOS 15.0 (Sequoia),
including standalone CMake, Python wheel builds and the release manifest.
Native Apple tests reject macOS 14 through both cache and environment overrides;
a default CMake build produces a Mach-O object with minimum OS 15.0.
Earlier macOS 14 artifact records retain their original qualification scope.
The updated Apple SDK/wheel cohort still needs hosted qualification.

**Repository baseline and PR policy.** The user requested a single-commit
`main` baseline from the current tree. The preceding 210-commit history ending
at `ac84d8f` is retained locally at `refs/archive/pre-baseline-20261111`.
`AGENTS.md` now authorizes routine feature-branch commits, pushes and draft PRs
as part of implementation, with explicit authorization still required for merges,
direct pushes to `main`, publication and further history rewrites. This is a
repository organization change; packaged source, frozen artifacts and their
qualification identities remain unchanged. Earlier branch names in this ledger
describe historical runs.

**Delivery comes next.** The [current work queue](roadmap.md#immediate-execution-order)
now separates the implemented Python/C++ API, eight local wheel candidates and
six-page guide from the remaining maintainer review, hosted wheel/SDK/docs runs
and final alpha handoff. Existing Kata issues retain those gates. No new engine
feature or research campaign is required before completing this delivery work;
publication and hosting remain separately authorized steps.

**Release guide now shares the wheel/SDK source (C77).** The wheel workflow's
source job strict-builds Zensical inside its extracted sdist and retains
`quixote-release-docs` before starting the dependent host builds. The separate
docs workflow remains a checkout preview. A local execution of that command
against C72's frozen archive produces all 17 guide files byte-identical to the
qualified guide; all 342 checked-in packaged files also match (the archive adds
generated `PKG-INFO`). Both workflows pass actionlint 1.7.12. No engine, package,
wheel or SDK changes, new dependencies, remote execution or deployment occurred.
See the [C77 record](../../arrow-execution-research/notes/quixote-release-guide-source-20261111.md).
Hosted results and maintainer review remain open.

**Clock-only native controls narrow the arrival-delay concern (C76).** A small
standalone C++20 diagnostic compares `sleep_until` and direct `mach_wait_until`
under the same 128 deadlines, using one or 128 callers and no engine work.
Linux checks the sleep CLI; native Apple checks both images, argument errors
and all deadline/sample contracts. Symbol/dependency inspection confirms the
distinct wait import and platform-only link closure. Ninja, bounded ccache,
Linux mold and the native Apple linker are used; no engine is rebuilt.

A pilot and two independently ordered seven-block series validate 60 clock
processes / 7,680 samples. With 128 callers, median launch lag is 6.6–7.3 ms
and launch p99 about 10 ms for both methods. One caller lowers the median to
about 0.34 ms, with roughly 4 ms p99. Direct native waits do not remove the
phenomenon. Quixote is not necessary for this pre-entry delay; its underlying
timer/host-scheduling mechanism and C69's engine call-latency loss remain
unresolved. No benchmark arrival policy, runtime default or acceptance gate
changes. Clock-read, CPU and fixed-schedule wall ratios are not query gains.

Exact source, images, flags, raw results and adverse blocks are retained. The
343 packaged members and current alpha artifacts are unchanged. Active tiny
control caches remain; redundant transfers/raw restores retire after canonical
verification. Hosted CI and maintainer review remain open. See the
[C76 record](../../arrow-execution-research/notes/quixote-arrival-clock-20261111.md).

**C69 latency is decomposed offline (C75).** The shared report tool now retains
per-block launch lag and the joint components of each actual/scheduled p99
query. A CLI regression fails before the change and passes after it; all 258
tool tests pass. Ten read-only CLI replays reproduce every original C69 report
object except the added diagnostic fields, validating 280 existing processes
and 28,672 short-query samples. No engine benchmark is launched.

The main plain comparison's actual and scheduled p99 queries differ in 25/28
processes. Parent idle controls also have about 8 ms median launch lag and about
10 ms scheduled p99, despite no long query active; parent controls show 4–9
submissions in a 1 ms window under nominal 1 ms spacing. This identifies a
pre-submission arrival-shape concern, not an engine cause. C69's paired actual
p99 ratios remain 1.0828/1.0588 and are not cleared by this analysis. Future
bounded diagnosis should check actual arrivals and caller scheduling before
changing engine admission or dispatch.

All 343 packaged members and the current wheel/SDK/guide bytes are unchanged.
Exact tool/test source, RED/GREEN logs, replay commands/results and original
input references are retained; temporary restored JSON is pruned after checking
its canonical archives. Alpha delivery still awaits maintainer review and the
authorized remote update/hosted CI. See the
[C75 record](../../arrow-execution-research/notes/quixote-alpha-latency-decomposition-20261110.md).

**Inline source/release review is recorded (C74).** The review covers runtime
submission and first-error drain, working/held accounting, execution stages and
limits, masked kernels, Parquet ownership/writing, Python bindings, C interchange
and packaging, with paths and applicable executed checks recorded explicitly.
No new blocking correctness issue is found in those paths. A suspected embedded
NUL alias truncation is refuted: the existing C Stream schema callback reports
an error rather than silently changing the name. No source patch follows.

The supplied release note now explicitly discloses C69's Apple native SDK
saturated-memory actual-p99 loss of 8.3%/5.9%; the cause and original performance
gates remain open. All 343 packaged source members still match C72, and all
binary/SDK/guide identities are unchanged. Only the current kit's release note
and checksums change; C73's metadata remains frozen. Existing passing suites are
referenced at their original source/flag scopes, not rerun or relabeled.

A single read of the remote confirms a private repository, no open feature PR
and no registered workflows. No remote mutation or CI polling occurs. This is
an author review, not independent maintainer approval. Maintainer branch review,
actual hosted wheel/docs execution and publication authority remain separate.
See the [C74 record](../../arrow-execution-research/notes/quixote-alpha-local-review-20261110.md).

**Self-contained local alpha handoff is assembled (C73).**
`build/release/alpha` contains the current source and eight wheels, both relocated
SDKs, guide, notices, release notes and checksums. Sixteen artifact files are
hardlinked to their verified canonical copies; there is no additional wheel/SDK
storage. The release note's obsolete pending-cohort claim is corrected.

The existing candidate recipe rehearses the kit on Linux in a fresh uv
environment: the Python/C++ quickstarts return 36/3, Q6 prints exact 19.0000,
and the installed native hash matches the repaired CPython 3.14 wheel. None of
those entry commands uses a research path. All 31 SDK files, 17 guide files and
supplied checksums verify. Sources/images/actual flags and raw receipts are
retained before temporary unpacked prefixes, consumers and environments retire.

This adds no engine change, fresh Apple run, full-suite renewal or performance
qualification. C71/C72 artifact identities remain explicit. It is an inline
packaging/handoff review, not independent whole-branch review. Hosted CI, final
branch/release review, C69's latency finding and original performance gates
remain open. See the
[C73 record](../../arrow-execution-research/notes/quixote-alpha-handoff-20261110.md).

**Wheel artifact retention is qualified (C72).** Eight repaired CPython
3.11–3.14 wheels from common source faaa8d72…bcc960cc pass installed checks:
384 per Linux cell; 383 plus one expected skip per Apple cell. Each cell retains
actual JUnit and CMake/Ninja flags, with wheel/module hashes checked against the
execution receipts. Linux captures these through a host bind mount. The same
collector rejects missing, corrupt, failed or inconsistent evidence.

Real runtime failure (383 passing, one deliberately corrupt Q6 fixture) and
actual auditwheel repair failure retain their wheel/module images and flags
after container exit. A complete intermediate Linux run exposed root-owned
receipt writes during host cleanup; a read-only-file regression and atomic
replacement fix pass before the final matrix. Thirty-one focused release-tool
checks pass. Failure probes use the preceding source; only host-side successful
retirement changes afterward. Exact sources, scopes and recoverable images are
preserved rather than relabeled as final-source failure runs.

All 236 native/SDK inputs and all eight native wheel payloads are unchanged from
C71. Its SDK/quickstart/Q6 and static binary audits remain scoped to that source;
the guide is unchanged. No new engine, sanitizer, optional Arrow/TBB or performance
qualification. Duplicate images and temporary failure output retire only after
verified recovery. `quixote#94ca` is resolved; hosted CI, final release review,
C69's Apple p99 finding and original performance gates remain open. See the
[C72 record](../../arrow-execution-research/notes/quixote-wheel-artifacts-20261110.md).

**Corrected portable wheels, SDKs and guide share one source (C71).** All eight
CPython 3.11–3.14 wheels build from C70 source b7f25ee3…6f7644c and pass repaired
installed checks: 384 per Linux cell; 383 plus one expected skip per Apple cell.
The collection checker binds every executed module hash to its wheel and the
common source. Linux ELF floors remain GLIBC 2.26 / GLIBCXX 3.4.22 / CXXABI 1.3.11;
Apple images are arm64 with minos 14.0 and platform-only dependencies. Apple
execution remains on 26.6.2, not macOS 14. No private codec/metadata exports or
imports are found by the selected symbol audits.

Both SDKs renew 30 core, 37 Parquet and 5/6/5 relocated consumer checks. Actual
Python/C++ quickstarts return total=36/count=3, and the shipped Q6 CLI prints
19.0000 on both hosts. The strict-built guide's 17 files are byte-identical to
the previously inspected C65 guide. Required images, source and receipts are
frozen; duplicate wheels, temporary installs and 30 ordinary passing test images
per host are retired. No engine changes or performance result.

The next release-tooling fix is `quixote#94ca`: Linux preserves structured test
receipts in build.log but discards per-cell JUnit and actual CMake/Ninja files
with the container. Apple retains those files. C71 does not claim that missing
evidence exists. Final release review, hosted CI, failure-artifact retention and
original performance gates stay open. See the
[C71 record](../../arrow-execution-research/notes/quixote-alpha-cohort-20261110.md).

**Python integer-option validation is corrected (C70).** Final alpha review
reproduced boolean coercion in writer row counts and decimal precision/scale.
Those four arguments now reject bool, check their integer ranges before native
conversion, and retain useful runtime signatures. Invalid writer options fail
before opening the output, including overwrite of an existing destination.
Eleven pre-fix regression cases fail as expected; the final source adds fifteen
cases covering bool and range boundaries. Installed suites pass on Linux
(384) and native Apple (383 plus one expected skip), with bare Parquet and exact
Python quickstart results on both. The owning development environment also
passes all 384 Python tests using the new installed wheel.

Final source b7f25ee3…6f7644c differs from C68 only in two binding files and their
tests; all 190 packaged native-engine/build inputs are unchanged. Initial SDK
qualification passes 30 core, 37 Parquet and 5/6/5 relocated consumer checks on
both hosts. Intermediate source/receipts remain distinct from the final binding
refresh. The shared experiment runner now has a small reusable installed-binding
recipe; no new driver or full build variant is added. Required artifacts are
frozen before temporary installs are removed. These are local CPython 3.14 wheels,
not a renewed eight-cell portable matrix. C65's frozen wheels retain the known
coercion issue and are not the next publication cohort. Hosted CI, final review
and performance acceptance remain open. See the
[C70 record](../../arrow-execution-research/notes/quixote-alpha-integer-options-20261110.md).

**Alpha regression evidence is complete; performance acceptance stays open (C69).**
The current C68 SDK is measured against the preserved C39 parent with the same
frontend: two independent seven-block memory/Parquet series on Linux and Apple,
plus preflights and Apple alias/inactive-path controls. All 840 timing processes
validate. Full CLI checks and seven loader checks per host pass. A diagnostic
Apple crash was reproduced as a benchmark helper using old private headers with
the new SDK; the helper now selects matching engine headers separately from its
frontend source. No engine behavior changes.

Apple main-series throughput and CPU remain within about 1.6% of the parent,
but plain saturated-memory actual short-query p99 loses 8.3%/5.9% in both orders.
Changed all-plain interleaving reverses that loss; identical-image controls also
show substantial p99 variation. Neither result clears the original finding or
establishes its cause. Linux's shared-host runs retain adverse plain saturated
Parquet and TBB mixed-Parquet tails; they are diagnostic, not clean qualification.
Exact current/parent images, raw results, flags, tools and the private-header
failure are recoverable without duplicate per-run image archives. C65's eight
wheels remain immutable. Final branch/release review, hosted CI and the original
performance gates stay open. Next finish the alpha delivery steps in the
[work plan](roadmap.md#immediate-execution-order); see the
[C69 record](../../arrow-execution-research/notes/quixote-alpha-regression-20261110.md).

**Prepared CI now gates the installed C++ SDK as well as Python wheels (C68).**
Each platform job qualifies the standalone core/Parquet SDK from the common
sdist before building wheels, runs relocated consumers and preserves selected
SDKs/test capsules/logs/flags. A local rehearsal passes on both hosts: 30 core,
37 Parquet and 5/6/5 consumer tests. Actionlint and 29 focused release-tool tests
pass. The qualifier now uses the shared ccache policy instead of overriding CI's
2 GiB limit with 8 GiB; a read-only real compiler probe discriminates the two.
Local development retains its 8 GiB policy. No engine inputs change.

The prepared source is now ba89d39a…827c89f, differing from C67 only in that
qualifier policy. Both hosts' exact SDKs/consumer images and records are
recoverable; unchanged Linux SDK files reference prior capsules. Thirty ordinary
passing images per host and temporary qualification output are removed after
verification. The source/member identities remain separate from C65's wheels.
This is local native rehearsal and workflow lint, not a GitHub run or a new
portable wheel/sanitizer/performance result. The commit/push/draft-PR approval
request remains pending. See the
[SDK CI record](../../arrow-execution-research/notes/quixote-sdk-ci-preflight-20261110.md).

**Supported API workflow audit and next source are prepared (C67).** Public
headers, Python exports/stubs and user guides agree in the reviewed numeric
scope; existing installed consumers cover composition, ownership, errors and
Parquet workflows. One developer wheel-install glob still used the old name;
it now matches the actual `quixote_engine` artifacts. The release runbook maps
advertised workflows to behavioral checks and requires their installed receipts.
A fresh sdist exactly reproduces C66's source hash (5ad96c8f…1a67bc4), differing
from C65 in only three test files. No engine changes or redundant test campaign
are claimed. This is an inline workflow audit, not final branch review. A new
portable cohort must keep its own source/receipts; C65 remains frozen. Hosted
wheel/docs CI awaits authorization for a commit, branch push and draft PR; the
remote has no registered workflows or open feature PR. See the
[API audit](../../arrow-execution-research/notes/quixote-alpha-api-review-20261110.md).

**Optional installed Arrow/TBB embedding is renewed (C66).** Both Linux and
native Apple pass 30 core, 31 Arrow, 49 TBB and 61 Parquet native checks, all nine
downstream consumer configurations, and full-feature installed Python suites
(369 Linux passes / 368 Apple passes plus one expected skip). Primary and
byte-distinct alternative loaded TBB mappings are verified. Typed C++ composition
checks sliced nullable boolean/date/decimal input, post-aggregate operations and
retained Arrow output. The separate Parquet-disabled TBB runs have 124 passes
and 245 feature skips; they do not replace full-feature qualification. Two test
setup failures are reproduced and corrected: a missing Parquet feature marker
and nested uv losing the Mac loader environment. All 617 developer tests pass.

Only three test files differ from C65; engine/public API inputs are unchanged.
This qualification's source hash and seven verified capsules are distinct from
the unchanged frozen eight-wheel kit. All 143 required artifact references per
host verify before temporary environments/SDK restores are removed. Each host
retires 53 ordinary passing test images, preserving required consumer/dependency
images and failures. Active cache source roots remain. No new sanitizer or
performance result is claimed. Hosted CI and final API/release review stay open.
See the [embedding record](../../arrow-execution-research/notes/quixote-alpha-embedding-20261110.md).

**The local 0.1.0a1 candidate is built and tested (C65).** Distribution
`quixote-engine` retains `import quixote` and the C++ namespace/CMake package.
One frozen source archive produces all eight repaired Linux/Apple wheels, each
passing bare execution, installed interoperability and the actual Python
quickstart. Linux passes 369 runtime checks per cell; Apple passes 368 plus its
expected path-encoding skip per cell. The source-bound eight-cell manifest and
binary dependency/private-export audits pass. Linux's imported symbol floors are
GLIBC 2.26 / GLIBCXX 3.4.22 / CXXABI 1.3.11; Apple arm64 binaries target 14.0 and
link only platform runtimes. Both source-built SDKs pass 30 core/37 Parquet tests,
relocated consumers (5/6/5) and the actual C++ quickstart. Fresh installed-wheel
CLI checks on both hosts return exact Q6 revenue 19.0000. The developer suite
passes all 617 tests with Parquet enabled; an earlier flag-free run's 244 skips
are retained as diagnostic evidence. Direct CMake derives numeric/full versions
from pyproject.toml; a compiler-backed prerelease regression first fails, then
passes. Source-built docs and desktop/mobile installation-page checks pass.

C64's 277 execution/header/fixture inputs are unchanged; only its pinned CMake
file differs for version metadata. No new sanitizer run or performance gain is
claimed here. Hosted workflows, optional native coexistence renewal and final
alpha review remain open. SDK/wheel/source/guide artifacts, raw receipts and
release notes are frozen; temporary environments/output and 30 ordinary passing
SDK-test images per host are removed. Active source/cache paths remain usable.
See the [candidate record](../../arrow-execution-research/notes/quixote-alpha-candidate-20261110.md)
and [release notes](releases/0.1.0a1.md).

**Full standalone sanitizer registry passes on both hosts (C64).** All 37
registered tests across 36 executable targets pass under fatal ASan/UBSan on
Linux and native Apple. Linux also enables leak detection; Apple explicitly
disables it, so no Apple leak-clean claim is made. Both runs bind the same 278
source/header/fixture hashes and runner version. Coverage includes scalar/native
SIMD kernels, malformed/multiple-writer Parquet corpus, C callbacks, exceptions
across shared libraries, cancellation/drain, limits, grouping and sinks. Sixteen
bounded-runner tests pass. A reusable standalone recipe and corrected development
commands run one executable at a time; 34 ordinary image capsules per host are
retired only after the entire suite succeeds. Required exception images, source,
flags and raw results are frozen in about 1.5 MiB of evidence. This renews the
standalone sanitizer scope, not optional Arrow/TBB, Python wheels, performance or
a final alpha identity. See the [sanitizer record](../../arrow-execution-research/notes/quixote-standalone-sanitizers-20261110.md).

**Alpha source-distribution rehearsal passes on Linux (C63).** A current
source archive contains the guide, both quickstarts and wheel qualification
entry points byte-for-byte. Its extracted files build the strict Zensical site
and a standalone Parquet-enabled PIC static SDK. After installation and prefix
relocation, all six downstream C++ tests pass, including ordinary/dynamic typed
exception catches, runtime/interchange/query and Parquet consumers. The documented
C++ quickstart returns total 36, rows 3; the Parquet consumer links only platform
runtimes. Twenty-two focused release-tool checks pass. The
[release preparation runbook](releasing.md) records identity, artifact checks,
required gates and eventual Trusted Publishing without enabling uploads. This
is a development-source rehearsal, not final alpha, hosted CI, full native/
sanitizer renewal or a performance result. Package naming remains pending.
See the [source check record](../../arrow-execution-research/notes/quixote-alpha-source-check-20261110.md).

**Minimal user documentation is locally verified (C62).** The six-page Zensical
site covers installation, Python, C++, Parquet and semantics/limits, with curated
API references and source-linked quickstarts. Both quickstarts pass against
installed artifacts on Linux and native Apple Silicon; Python retains its Arrow
results after close and C++ consumes a relocated SDK without Arrow/Python linkage.
Documented grouping, Parquet round trips and exact Q6 revenue 19.0000 pass on
Linux. Strict build and actionlint pass. Chromium desktop search and mobile
navigation/width checks pass; four captures were inspected. The prepared docs
workflow has not run on GitHub and deployment stays disabled. Required consumer
images, flags, site, sources and captures are frozen; temporary environments,
SDK restores and remote transport copies were removed. No engine/performance or
final alpha qualification is claimed. Next prepare one alpha source candidate
and execute wheel/docs CI after an authorized remote update. See the
[docs record](../../arrow-execution-research/notes/quixote-user-docs-20261110.md).

**Source-build deployment checks and candidate CI are prepared (C61).**
Ordinary CMake now defaults to macOS 14 and rejects lower cache/environment
targets; both native regression cases pass after reproducing their previous
acceptance. Default source-wheel packaging selects the same compiled target and
wheel tag, preserves Parquet/Python options and passes 368 installed runtime
tests plus the expected Mac skip on Python 3.11. An explicit lower wheel target
fails; a default native object is confirmed at 14. Linux configuration/build
and 379 API/typing tests pass. Thirty-one release-tool tests pass, with two
Mac-only skips on Linux. The SHA-pinned workflow builds one sdist and two host
jobs; its final checker binds eight wheel payloads to source identities and
execution receipts, and rejects bad inventories/metadata/tags. Actionlint passes;
the checker also replays the genuine C59/C60 artifacts. This is local validation,
not a GitHub run: the workflow has not been pushed or triggered. Disposable CI
uses 8/4 GiB build/headroom and 2 GiB ccache; developer limits stay 80/50/8.
Exact source-wheel/fixture/native-probe evidence is frozen and temporary output
reclaimed. Engine sources are unchanged; no full SDK/sanitizer/performance
renewal is claimed. User docs and final alpha remain open. See the
[source-build/CI record](../../arrow-execution-research/notes/quixote-source-floor-20261110.md).

**The eight-cell local wheel cohort passes (C60).** Native Apple CPython
3.11–3.14 wheels now join C59's Linux candidates from the identical source
archive. Each repaired Apple wheel passes bare Parquet and 368 runtime tests,
with one expected path-encoding skip; actual PyArrow/Parquet mappings are
recorded. Metadata, notices, stubs, arm64 Mach-O dependencies/exports and module
hashes pass. The Apple floor is revised to **macOS 14.0**: imported libc++ PMR
symbols require 14, and libc++ omits their availability annotation. Initial
11-target builds passed current-host execution and delocate but are retained
as rejected compatibility evidence. A real release-command probe now rejects
11 before building; corrected 14-target wheels pass all four cells. No older-OS
execution is claimed: the native host runs 26.6.2. Thirteen release-tool checks
pass on Linux, with native input checks also passing. Exact artifacts, flags,
failed-floor evidence and receipts are frozen; temporary environments/duplicate
remote artifacts are reclaimed. The native runner uses workspace-local uv
interpreters, one cache and shared bounded ccache. Ordinary sdist/CMake floor
enforcement, release CI, user docs and final alpha remain open. No engine or
performance change is claimed. See the
[Apple matrix record](../../arrow-execution-research/notes/quixote-apple-wheel-matrix-20261110.md).

**Four repaired Linux wheel cells are qualified (C59).** CPython 3.11–3.14
candidates built from one sdist pass bare Parquet/value/lifetime checks and all
369 installed runtime tests per cell, including PyArrow/Polars interchange,
import orders, exact Q6, cancellation and retained streams. Actual loaded Arrow
libraries come from the tested consumer installation. Wheel metadata, stubs,
notices, ELF dependencies/private exports and symbol versions are checked;
there is no Arrow/Parquet/Thrift/Zstd/TBB/Boost dynamic dependency. Eleven release
tool checks pass. The harness now selects the surviving test-environment Ninja
and measures engine-added libraries against an interpreter baseline: the image's
Python 3.14 standard library itself loads shared Zstd. Both earlier failed runs
and the discriminating loader probe are retained. Four uv-managed Apple arm64
interpreters launch from workspace-local prefixes; Apple wheels, CI and Zensical
docs remain open. Exact Linux wheels and source/logs occupy 24.5 MB of evidence;
duplicate output wheels were removed after hash checks. No engine or performance
change is claimed. See the
[Linux matrix record](../../arrow-execution-research/notes/quixote-repaired-wheel-matrix-20261110.md).

**Portable packaging has its first candidate (C58).** Package/CMake floors are
now 3.11 after Linux host qualification: 30 core/37 Parquet native tests, relocated
consumers, 369 installed Python tests and ten typing checks pass on Python 3.11.
The developer environment stays on 3.14 and passes 379 Python/typing checks after
restoring its cache. A repaired manylinux 3.11 wheel passes bare Parquet/value/
lifetime execution in glibc 2.28 and ELF dependency/private-symbol audits. The
planner selects exactly eight regular runtime cells; the Linux runner supplies
qualified ccache/mold tools and one shared 8 GiB cache. Ten release-tool checks
pass; the new loaded-library observer also passes a real dylib-load test on Apple.
An initial audit failure was the qualifier's use of Python 3.14-only dllist,
replaced with one OS-based observer for all runtimes. Failed artifacts are kept.
Native Apple interpreter provisioning, the other cells, full interoperability on
repaired wheels and release CI remain open. Preliminary checks use different
source snapshots, not the final common-sdist matrix. No engine code/performance
change is claimed. See the
[packaging checkpoint](../../arrow-execution-research/notes/quixote-portable-wheels-20261110.md).

**Composition milestone is qualified through installed artifacts (C56).**
Ordered limits join post-aggregate filter/project/reductions in Linux and native
Apple SDKs/host CPython 3.14 wheels. Each host passes 30 core/37 Parquet native
tests and relocated consumers; installed Python reports 369 Linux passes / 368
Apple passes plus one platform skip. Ten installed typing checks and runnable
example type checks pass on both. Apple renews five focused fatal sanitizer
suites; Linux inherits C55's identical-source ASan/UBSan evidence with leak
detection. Exact artifacts are frozen and temporary installs reclaimed. All 116
engine/header/Python hashes match; two preexisting non-code metadata differences
remain between host sdists. This completes `quixote#23xk`; portable/common-sdist
wheels, Zensical docs and alpha acceptance remain open. No original performance
gate or throughput gain is claimed. See the
[installed limit record](../../arrow-execution-research/notes/quixote-installed-limits-20261110.md).

**Ordered limits pass Linux development checks (C55).** C++ `Query::Limit` and
Python `limit(n)` form stage boundaries and count rows in source order. Zero
binds/validates without claiming or pulling input; later reductions see normal
empty-input semantics. Positive quotas stop preceding producers and drain
accepted work while downstream stages finish. A deterministic native test holds
a tail read open before allowing the quota to finish: intentional Cancelled is
suppressed, while a real I/O failure remains the query's first error. All 37
native tests, 379 Python/typing checks and five focused fatal ASan/UBSan suites
pass, with Linux leak detection. Coverage includes retained output beyond Q/R,
early close, explicit cancellation, Parquet source order/private decimals and
sink/empty-file round trips. Installed SDK/wheel and native Apple renewal remain
pending; C54 remains the last installed qualification, and `quixote#23xk` stays
open. No performance gain is claimed. See the
[local limit record](../../arrow-execution-research/notes/quixote-ordered-limits-20261110.md).

**Post-aggregate composition is qualified through installed artifacts (C54).**
Linux and native Apple SDK/wheel entry points execute grouped/scalar aggregation
followed by filter, projection and further reductions. Both pass 30 core and 37
Parquet native checks and relocated consumers; installed Python reports 362
Linux passes / 361 Apple passes plus one platform skip. Installed typing and
runnable in-memory/date/Q6 example type checks pass on both. Apple renews five
focused fatal ASan/UBSan suites; Linux inherits C53's identical-source sanitizer
evidence with leak detection. Source hashes match across all 116 engine/header/
Python files. Two preexisting host metadata differences remain between sdists;
these are host CPython 3.14 artifacts, not a portable/common-sdist release matrix.
Exact SDKs, wheels, consumer images and flags are frozen, and temporary installs
are reclaimed. Ordered limits remain next under `quixote#23xk`; no throughput or
original performance-gate improvement is claimed. See the
[installed composition record](../../arrow-execution-research/notes/quixote-installed-stages-20261110.md).

**Post-aggregate composition passes Linux development checks (C53).** Filter,
projection and further reductions consume sealed aggregate output through bounded
internal channels, sharing one admission, working budget and first-error state.
There is no collect/reimport intermediate. All 37 developer native tests, 371
Python/typing checks and five focused fatal ASan/UBSan suites pass (Linux leak
detection enabled). Cases include one-worker progress, source ownership and
cancellation, downstream failures, real PMR exhaustion, Parquet round trips and
retaining stream output larger than both Q and R. An obsolete native assertion
that projection must be rejected caused the initial sanitizer failure; it now
checks the actual result. Installed SDK/wheel and Apple renewal remain pending;
ordered limits are not implemented, so `quixote#23xk` stays open. C52 remains the
last installed qualification. No performance gain is claimed. See the
[local composition record](../../arrow-execution-research/notes/quixote-aggregate-stages-20261110.md).

**The inspectable, typed API milestone is delivered (C52).** Both APIs now expose
three-valued And/Or/Not and null tests, alongside C50/C51 inspection, cursors,
paths and strict operators. Checked decimal failures are deferred to expression
roots; strict null propagation masks failed branches, while eager boolean/null
arguments retain failures. Error-bearing internal rows stay valid so arbitrary
failed payloads cannot hide errors through null logic. Error bitmaps are budgeted
scratch; ordinary boolean/integer trees do not allocate them. Public help/stubs
cover the supported workflows. All nine typing checks pass against installed
packages, and the runnable in-memory/date/Q6 examples type-check on both hosts.

Linux/Apple each pass 30 core and 37 Parquet native checks, relocated C++ consumers
and five focused ASan/UBSan suites (Linux leak detection enabled). Installed Python
reports 353 / 352 passes plus one Apple platform skip; Linux developer checks total
362. Native SDKs and host wheels are frozen; duplicate qualification environments,
installs and intermediates are reclaimed. Reused cache/source paths stay fixed.
The Linux sanitizer cache now uses explicit `-O0 -g0` to avoid full template debug
output; fatal instrumentation is retained. Two preexisting non-code metadata
differences remain between host sdists; this is not portable release qualification.
C39 remains the performance control; no throughput gain is claimed. Next implement
ordered execution stages for post-aggregate composition and limits (`quixote#23xk`).
See the [API milestone record](../../arrow-execution-research/notes/quixote-boolean-validity-20261110.md).

**Subtraction and inequality are qualified through both APIs (C51).** C++
`Subtract`/`NotEqual` and Python `-`/`!=` preserve nullable values, modular int64
arithmetic and checked decimals, including mixed-scale cancellation and filtered/
null overflow suppression. Both hosts pass 30 core and 37 Parquet native checks,
relocated C++ consumers and focused query ASan/UBSan checks (Linux leak detection
enabled). Installed wheels report 346 Linux Python passes / 345 Apple passes plus
one platform skip; installed typing passes on both. Linux's developer suite has
353 passes including seven typing checks. Bare Parquet execution and retained
output pass; a Linux bare query also checks new operators with exact `[9, 7]`.
This renews C50's inspection/cursor/path APIs on Apple and in relocated SDKs.
Exact SDKs/wheels/consumer images and flags are frozen; duplicate working output
is retired. Source code matches across hosts, while two preexisting metadata
files differ between host sdists. These remain host CPython 3.14 artifacts.
Three-valued boolean/null operators and docstrings still block milestone 2;
composition, portable wheels and Zensical remain later milestones. No new runtime
performance claim; C39 remains the performance control. See the
[strict-operator record](../../arrow-execution-research/notes/quixote-subtraction-comparison-20261110.md).

**The API milestone is underway (C50, `quixote#bw23`).** Working-tree additions expose
bound schemas without pulling input, independent Python schema/type snapshots,
repeatable `Result.iter_batches()`, column names in `select` and `PathLike[str]`
Parquet paths. Linux passes 37 native, 338 Python and five typing checks; the native query test
also passes fatal ASan/UBSan with leak detection. Read-only metadata preserves
binary/duplicate pairs, descriptors do not pin result storage, and retained
batches survive runtime shutdown. Public stubs and `py.typed` are added with
locked ty 0.0.100. A clean Linux host wheel passes typing and the bare Parquet
round trip outside the checkout. Apple/relocated SDK renewal, richer docstrings
and nullable expressions remain open. C49 remains the prior full installed SDK/
wheel qualification; C39 remains the performance control. See the
[Linux API checkpoint](../../arrow-execution-research/notes/quixote-api-inspection-20261110.md).

**Self-contained installation is delivered (C49).** Normal CPython 3.14 wheels
include Parquet, and relocated C++ SDKs carry their private static Zstd codec.
Standalone execution needs no Arrow/Thrift/Zstd prefix. Both Linux and native
Apple pass 30 core and 37 Parquet native checks, relocated consumers, 327 final
installed Python checks, bare read/query/write with exact C Data values, and five
focused fatal ASan/UBSan checks. Official Parquet-first consumers pass too.
Both final wheels come from source archive
`5272afed883b97f2555294284399965ce4af18dbfe1ca1f55affe28eb4b379bb`.
These are host-specific development wheels, not portable PyPI release artifacts.
The 113 existing engine/header/binding files are unchanged; no runtime speedup
or executor-policy change is claimed. C39 remains the performance control.

Qualification now reuses the existing native/wheel caches, explicitly selects
the interpreter and native `-O2 -g0` flags, and keeps debug sections out of consumer
links. This prevents fresh CMake configurations from inflating a core SDK archive
from about 18 MiB to 261 MiB. Initial failures and exact SDKs/images are retained.
Apple sanitizer coverage uses the previously qualified ASan/UBSan options;
opt-in leak reports and an independent runtime control are recorded separately.
See the [delivery record](../../arrow-execution-research/notes/quixote-self-contained-package-20261110.md).
Milestone 1 is complete; next implement schema/type inspection, typed APIs and
query ergonomics under `quixote#bw23`. Portable wheels, Zensical docs, broader APIs
and the original performance gates remain open.

**The untraced codec profile is preserved (C48).** Five equally busy Linux
workers each receive 49 calibration samples. The current single-caller Zstd
cancellation profile places 61.23% of sampled CPU in the sequence decoder;
workspace/setup are small. No optimization follows from this attribution alone.
Raw profiles, source, exact images and runtime/calibration records are sealed.
The new delivery priority supersedes the proposed next codec experiment; see the
[profile record](../../arrow-execution-research/notes/quixote-codec-cpu-20261110.md).

**The next phase delivers an installable alpha.** The user's November 10 direction
prioritizes more complete Python/C++ APIs, portable wheel candidates for eventual
PyPI publication, and minimal Zensical documentation. The revised
[goal](development-goal.md) and [work plan](roadmap.md) own that sequence. Local
CPython 3.14 wheels and C39 qualification are a starting point, not portable
release qualification. The plan adds self-contained Parquet builds, schema/type
inspection, typed bindings, nullable expressions and operators after aggregation.
Q1 and joins follow the alpha. No new API, wheel matrix or documentation site is
implemented by this planning update. Existing performance issues remain open;
the research steps below describe their checkpoints rather than the active task
order. Track planning under `quixote#4bq9` and delivery under the six issues in the
work plan. No publication is authorized by this goal revision.

**Current admission and readiness observations are renewed (C47).** Both hosts
validate 80 observer processes and eight small capture/replay contracts. All 64
workload captures (48,463,329 events) and 36 calibration reports reproduce exactly
on Linux. Query-only short admission p99 stays below 14 µs Linux / 26 µs Apple
across the four original mixed/saturated shapes. Full-task short ready-to-submit
p99 ranges 28–56 / 18–31 µs; executor-entry p99 ranges 10–138 / 20–50 µs.
These are separate phase percentiles, not an additive critical path or a cause
of unrecorded p99. Captured slow callers have varied preparation, dispatch and
observation costs. Full recording materially changes CPU and tail ranks.

The two Linux plain single-caller compressed cancellation maxima spend 334/403 µs
after request inside final-task Zstd scopes, followed by 28/33 µs of query drain.
Whole-worker clocks conservatively bound at least 322/392 µs of those codec-scope
intervals as CPU. The scope includes workspace allocation/setup; this does not
identify decompression instructions or explain the unrecorded gap alone. Next
profile the untraced codec path to distinguish setup from decompression before
changing it. No further completion-CV patch follows from these varied tails.

The frozen C44 tracing SDK matches all 110 current C39 inputs. Only the reader
helper is relinked; ordinary helper bytes are restored before measurements and
native/sanitizer caches stay unchanged. All captures preserve zero dropped events
and valid clocks. New exact images, raw data and full source are frozen; verified
working/transport duplicates are reclaimed. C39 remains qualified, plain remains
default, and the full engine/performance goal stays open. See the
[current delay study](../../arrow-execution-research/notes/quixote-current-delays-20261110.md).

**C39 cancellation evidence is renewed against the original controls (C46).**
All 2,220 processes and 183,360 cancellation attempts validate on Linux and
Apple across the original memory, required/Zstd page, nullable and pressure
cases. The preflight and two independent seven-block orders retain prior
plain/TBB images and exact November 7 Acero controls. All 24 reports and pooled
tails reproduce after relocation to Linux. Every recorded source/executor
settlement ends with zero pending work and zero execution-buffer bytes; file
sources often still have pending work at the earlier public-completion boundary.

No parent-relative observation/release p99 loss above 5% repeats in both orders.
Plain compressed four-caller observation p99 improves 43–46% on Linux and
19–23% on Apple, winning at least six pairs per series. Keep the control gaps:
Linux single-caller Zstd plain observation/release p99 is 3.91/1.51x and
3.27/1.68x the page control; Apple four-caller Zstd observation also loses.
Its plain release medians favor Quixote, but only five pairs do in the first
order, so the six-pair rule is not met. Some Linux TBB memory
release tails lose to Acero. Stopped work differs, so these are cancellation
intervals, not throughput ratios or proof of every executor epilogue.

The engine and SDKs are unchanged. Current query and original file-control CLI
contracts pass per host; native/sanitizer/package qualification remains C39's
existing version-scoped evidence. New images are frozen once, original controls
retain their existing capsules, and duplicate working image pools are retired
with recovery maps. The full gate remains open for current admission/ready-task
observations, remaining cancellation/control gaps, writer tails and broader
coverage. Next use the existing trace tools for current admission and readiness,
and isolate the Linux single-caller Zstd release gap before another engine edit.
See the [renewal record](../../arrow-execution-research/notes/quixote-current-cancellation-20261110.md).

**Per-query completion notifications are rejected; C39 is restored (C45).**
All 528 screen/confirmation processes validate, and all 24 reports reproduce
exactly on Linux, including the relocated Apple records. Two independent
seven-block memory orders retain an Apple plain-pool mixed actual-p99 loss of
15.9%/17.6%, with essentially flat throughput and CPU. Linux isolated memory's
initial CPU regression does not reproduce; saturated throughput and tails
reverse between orders. Fewer cross-query notifications do not establish a gain.
Only the two trial-owned runtime files were restored. All 110 compiled inputs
match C39 on both hosts; each passes 14 restored native and 14 fatal sanitizer
checks plus reader/writer CLI contracts. All 36 canonical SDK files per host
remain unchanged, six cached library payloads match, and both matched writer
images reproduce C39 bytes. Exact trial sources, SDKs, binaries and adverse
records remain recoverable; duplicate working copies are reclaimed. C39 remains
the qualified engine. Next renew current cancellation/drain and admission/ready
delay evidence with the existing tools; another notification change needs a
discriminating measurement. See the
[trial record](../../arrow-execution-research/notes/quixote-query-completion-20261110.md).

**Native caller states expose cross-query completion notifications (C44).**
The clock-calibrated task/caller tools pass 74 checks on both hosts; eight native
recorder contracts pass per host. Two current-C39 Apple writer recordings join
all 128 callers with 0.500/0.498 µs anchor-derived error bounds and zero uncovered
phase time. Same-address CV broadcasts by short-query finalizers correspond to
127/123 returns by unrelated writer waiters before their own done markers.
This confirms the shared-notification mechanism, not its unprofiled p99 cost.
Recording changes tail ranks: the separate query-only actual p99 is 100.458 µs,
versus 49.000/60.125 µs disabled controls. Both state/query reports reproduce on
Linux. Normal trace-OFF caches, 110 source identities and 36 SDK files per host
verify. No engine policy change. Next trial isolates per-query completion CVs
while preserving the shared scheduler mutex and drain/close semantics. See the
[native state evidence](../../arrow-execution-research/notes/quixote-writer-wait-states-20261110.md).

**Finalization actors are now explicit in query traces (C43).** The reporter
preserves creator/finalizer native IDs per query generation, including reused
addresses. All66 task/caller-tool checks pass; four preserved Apple captures
replay without changing prior report values. Every exact p99 query in those
captures finalizes on its own caller. Both full-task p99 callers record no
post-done submissions; other callers do. That distinguishes caller-owned cleanup
from worker completion but does not identify mutex blocking versus descheduling
or explain current unprofiled writer tails. No runtime policy changes. Next
measure native caller states with calibrated clocks. See the
[actor evidence](../../arrow-execution-research/notes/quixote-finalization-actors-20261110.md).

**Qualified C39 reproduces the restricted plain-pool reader targets.**
All 96 preflight and 1,344 confirmation processes validate unchanged work,
placement, budgets, arrivals and retained output. The frontend matches frozen
C27 source; only its qualified SDK changes. Two seven-block orders retain every
original and matched Acero control and exact C27 plain/TBB images. Conservative
Linux/Apple speed medians are 1.574/1.352x for isolated materialized memory,
1.264/1.954x for mixed memory, 2.157/1.130x for isolated Parquet and 2.331/1.190x
for mixed Parquet. Every throughput pair favors plain Quixote against Acero;
CPU/query and both reader p99 medians improve. All 12 matrices and 1,032 derived
comparison records replay exactly on Linux.

Current Apple allocation evidence supplies the Parquet memory alternative:
7.34x lower isolated requested-live peaks against both original and matched page
frontends, and 10.40–10.78x lower mixed/saturated peaks. Every pair exceeds 2x
in both seven-block orders. The matched adapter is byte-identical to its frozen
control. All 170 captures and 855,395,096 events replay field-for-field on Linux,
including the preflight and fourteen common-domain observations. In-memory
materialized allocation peaks are near parity in those observations; its accepted
route is throughput. Native requested-live bytes exclude fixture/oracle storage,
recorder storage, stacks, VM, allocator caches/rounding and RSS. Instrumented times
are not acceptance evidence. The audit records 44 control/shape comparisons taking
the throughput route and four taking the native-memory route.

C27-relative single-order CPU/tail losses remain recorded; none repeats above
5% for plain in both orders. Optional TBB retains excess Apple Parquet CPU and
repeated saturated-memory actual-p99 loss against C27 TBB. Plain stays default.
**The full gate remains open:** current cancellation/drain and admission/ready-task
evidence, mixed-writer latency and broader workload coverage are not closed.
This renews current-engine reader evidence without an engine-policy change.

The refreshed Linux editable module passes the real 384 KiB decimal transcode,
326 plain-pool and 327 TBB Python checks. Its local TBB-only development RPATH
supports ordinary uv imports without loader variables; public Q6 returns 19.0000
with both executors. All 36 SDK files per host still match canonical C39, whose
full native/sanitizer/wheel/consumer qualification remains version-scoped. See the
[renewal record](../../arrow-execution-research/notes/quixote-qualified-gates-20261110.md).

**The completion-observation shortcut is rejected; C39 is restored.** Both
hosts validate 340 screen/confirmation processes overall, 43,520 timed writes
and 43,520 retained short sums. Two independent seven-block orders do not
reproduce the screen's tail benefit: required actual p99 versus C39 is
.866/1.286x Linux and 1.209/.906x Apple, with essentially flat throughput/CPU.
Apple nullable actual p99 versus Arrow PLAIN loses 5.1/6.5%; Linux nullable
scheduled p99 versus the original Qt parent loses 15.4/19.0%. No favorable
screen overrides these misses, and no causal mutex attribution follows.
All 110 compiled core/binding source files are restored to C39 on both hosts.
Restored 12 native and 14 fatal sanitizer checks pass per host; core archives
match C39 bytes on Linux and object payloads on Apple. Both restored mixed
frontends match C39 image bytes. All 24 native reports reproduce after Linux
relocation. Exact trial SDK/images/failures/sources survive in compact capsules;
duplicate trial SDKs, working records and ordinary passing test images are
reclaimed. C39 remains the latest fully qualified engine. The full performance
and cancellation gates remain open. See the
[trial record](../../arrow-execution-research/notes/quixote-completion-observation-20261109.md).

**The qualified engine retains the mixed-writer latency gaps.** A frozen original
frontend now builds against both C27 and C39 SDKs. Linux's parent rebuild is
byte-identical to its original image; Apple's differing rebuild remains a
separate control. All 60 three-block processes validate original work and
arrivals, with actual SDK library loads checked. Current plain writer throughput
and CPU remain strong, but Apple required actual p99 is 26% worse than Arrow
delta and Linux nullable scheduled p99 loses against Arrow PLAIN. Identical Linux
images also vary; this screen neither establishes a cause nor erases earlier
two-order losses. Existing C36 captures rule out a second blocked completion wait
for their two actual-p99 callers: both enter Wait after completion. They still
acquire the runtime mutex. No runtime policy changes or renewed full qualification
are claimed; C39's core artifacts remain current. See the
[renewal record](../../arrow-execution-research/notes/quixote-mixed-renewal-20261109.md).

**Private compact decimal scan-to-writer batches have isolated qualification.**
Direct/aliased decimal projections and selected gathers can keep sealed 4/8-byte
storage inside sink execution; public collect/stream results still use decimal128.
The real INT32-decimal scan/write that failed at a 384 KiB budget now succeeds.
Both hosts pass all 61 native, 60 fatal sanitizer, 980 fresh installed-wheel Python
and 19 relocated C++ consumer checks, including independent
Arrow-written p9/p18/p19 fixtures, nulls, predicate/output-only hydration,
arithmetic fallback and real C Data reads of retained streamed output. Private
storage is rejected at export. Two independently ordered seven-block plain-pool
series validate 280 processes and 71,680 timed transcodes. Relative to the preserved
compact C38 writer, p9/p18 ramp/irregular cases improve 4–48% on Linux and 4–46%
on Apple with lower CPU; each active case wins at least six pairs per order.
The unchanged int64 medians stay within 4% on both hosts; adverse pairs remain.
These prepared isolated cases establish no comparable actual-peak-memory or
mixed-tail result. All 340 screen/confirmation processes replay on Linux;
four native confirmation reports reproduce exactly. Prior SDK/control hashes
remain intact; generated environments and duplicate working records are reclaimed
after compact preservation. Original mixed/cancellation and full engine gates
remain open. See the
[sink record](../../arrow-execution-research/notes/quixote-sink-decimal-20261109.md).

**Compact decimal writes have current correctness and isolated performance evidence.**
The private writer selects INT32 through precision 9, INT64 through 18 and
FIXED16 above 18; public decimal128 buffers and schema semantics stay unchanged.
Each host passes 61 native, 60 fatal sanitizer, 953 installed-wheel Python and
19 relocated C++ consumer checks, plus alternate-TBB and host-Parquet checks.
All 560 confirmation processes validate. Two independent seven-block orders
show 3.00–6.96x faster decimal writes on Linux and 2.58–4.09x on Apple versus
the preserved wide writer, with lower CPU and every active throughput pair won.
Arrow's parallel PLAIN and delta controls also lose every active pair. These
are two-column p9/p18 ramp/irregular cases, not a general writer claim.
The final unchanged-int64 medians stay within 3% on Linux and improve on Apple;
earlier adverse screens and the 64-write diagnostic remain preserved, with
no claim that their cause is established. The encoding is implemented in the
staged source; original mixed-tail, cancellation and full-engine gates remain
open. See the [compact writer record](../../arrow-execution-research/notes/quixote-compact-decimal-writer-20261109.md).

**Prepared exact-decimal Q6 now has a current native comparison.** Both hosts
validate all 136 processes and 8,976 results, including warmups. Two independent
seven-block orders put plain 2.66–2.82x ahead of the direct Parquet-generator
Acero control on Linux and 1.54–1.56x on Apple, with lower CPU/query. Prebuffered
Acero also loses every pair. This broadens the compressed date/decimal/dictionary
evidence, but the large file has no actual nulls and these prepared isolated
cases do not replace original mixed, checkpoint20, cancellation or memory gates.
TBB is about 10% slower with 23% more CPU on Apple. Native Apple sampling puts
about 60% of self weight in Zstd decoding, rather than the expression loops.
See the [Q6 record](../../arrow-execution-research/notes/quixote-q6-native-20261109.md).

## Development workspace

Source is hosted in the private [wesm/quixote](https://github.com/wesm/quixote)
repository. Development presets use Ninja, mold on Linux and a shared 8 GiB
ccache. They enforce an 80 GiB
build budget with 50 GiB free-space headroom. Reuse fixed configurations; see
[workspace upkeep](development.md#workspace-upkeep). At the last check after
qualification cleanup, active builds occupied about 20 GiB; the research results
occupied about 484 GiB. The build limit does not
cover that archive accumulation. Historical
artifact retirement remains unresolved; a 50 GiB evidence budget is proposed,
not yet adopted or enforced. Engine performance gates remain open.

**Current writer tracing narrows the latency question without a scheduler change.**
Both hosts complete 32 original-work diagnostic processes plus two targeted
query-only repeats: 8,704 writes and 8,704 verified short sums overall. The
recorded short queries each use one CPU task. In the two Apple plain-pool task
captures, the same p99 callers spend only 0.6/1.0 us in executor queueing, while
handoff takes 29.8/16.3 us. An added real CLI guard first fails for missing export
evidence; compile-time hooks then distinguish runtime-lock acquisition from
ownership transfer. In both targeted Apple repeats, those p99 callers spend
0/0.042 us acquiring that lock; their larger delays occur before output readiness
or after query completion. This does not establish a common export-lock cause.
Full task recording also materially perturbs work; its times are diagnostic.
The shared runner's selected-CTest support passes 160 tooling checks, and each
host passes both eight-check recorder rounds plus real writer/short CLI guards.
Trace-disabled builds are restored: all six Linux archives match the qualified
normal SDK bytes, and all six Apple archives match its object payloads. Original
controls and SDK prefixes remain intact. No engine scheduling/default change or
performance acceptance follows. All 36 native trace reports reproduce exactly
on Linux; verified cleanup removes 610 duplicate working files while retaining
canonical evidence. See the
[task-cost record](../../arrow-execution-research/notes/quixote-writer-task-cost-20261109.md).

**Full-work concurrent Apple allocation evidence now clears the memory target.**
All 56 native processes complete the original 744 long queries and 128 scheduled
short arrivals at Q128/Q512. Two independent seven-block orders show 10.40/10.27x
lower mixed peaks and 10.42/10.39x lower saturated peaks versus the matched Acero
page source, with every pair above 2x. Relocated Linux replay reproduces all
810,724,280 events and every native report field. Together with the existing
uninstrumented throughput/CPU/p99 series, this closes the concurrent memory
evidence gap for the qualified C27 plain SDK. Observer times establish no speed
claim; staged C34 source, broader shapes, cancellation, writer and TBB issues
retain their existing status. The tool suite passes 116 checks. One-at-a-time
capture/replay bounds temporary raw output; verified Apple duplicate cleanup
removes 4.00 GiB of logical content. Historical retirement remains pending. See
the [allocation record](../../arrow-execution-research/notes/quixote-concurrent-heap-20261109.md).

**Collection skips an unused schema copy in the staged candidate.** A calibrated
caller probe verifies one fewer allocation for a narrow result and 259 fewer
for 64 fields with metadata, avoiding about 21 KiB of requested bytes; stream
counts, schemas and values are unchanged. Each host passes 61 native, 60 fatal
sanitizer and 869 fresh installed-wheel Python checks. All 224 timing processes
and 14,680,064 results replay, but short-query speed has no consistent gain.
Apple plain nullable is 2.5%/5.5% slower across the two orders, so allocation
counts are not a performance acceptance claim. Original mixed/saturated and
Acero/page gates stay open. Existing controls/SDKs remain canonical; duplicate
images and uv environments are removed after compact capture. See the
[allocation trial](../../arrow-execution-research/notes/quixote-collection-schema-20261109.md).

**Prepared-query service is fast; mixed-tail causes remain unresolved.** The
maintained writer probe now supports prepared 64-row sums and a separately
labeled background-write control. All 84 processes and 4,724,736 results
validate and replay across Linux/native Apple. Warm serial plain service is
1.94–2.53x faster than Acero with lower CPU; it does not explain the original
cold mixed tails. Apple tails worsen with writes disabled in the load screen,
and current/original probe images can move Linux reference tails substantially.
These are diagnostics, not replacement gates or a scheduler fix. Original
controls remain authoritative. Source inspection found an unused collection
schema copy for the next measured cleanup trial. See the
[service record](../../arrow-execution-research/notes/quixote-prepared-short-20261109.md).

**Current writer throughput is confirmed on Linux and native Apple.** A valid
mixed reference runs Acero short sums on the Arrow writer's CPU pool; the
original Quixote mixed images remain controls. All 520 new timing processes
and 34,816 short results validate and replay. Both seven-block orders win every
throughput pair against Arrow delta: plain isolated writes are 4.85–5.25x faster
on Linux and 2.99–4.39x on Apple; mixed writes are 5.21–5.57x and 3.01–4.44x.
These are restricted two-column ramp inputs, not the full query-engine gates.
Apple required actual short p99 loses 20–29% versus Arrow delta in both orders.
Linux nullable actual p99 improves versus Arrow PLAIN, while scheduled p99 loses
17–57%; the earlier broad claim that this latency loss did not persist applied
only to actual p99. TBB uses 49–52% more nullable CPU than plain on Linux and
90–92% more on Apple, with only modest speed gains; Apple TBB actual tails also
lose. The next target is current concurrent service, dispatch and caller costs,
not more encoder tuning. Core/SDK source is unchanged; preceding native,
sanitizer and installed-package qualification remains current. The one-target
benchmark helper is about 17 MiB and reuses the SDK. See the
[control record](../../arrow-execution-research/notes/quixote-writer-controls-20261109.md).

**Current Linux writer screens supersede the old compressed-write deficit.**
All 24 fixed-work processes validate. Plain required/nullable ramp writes are
4.68x/5.05x faster than Arrow's parallel delta writer in this three-block screen,
with smaller files; PLAIN comparisons and actual file sizes remain explicit.
This is not two-order or mixed-tail acceptance. Current profiles put about 30%
of required CPU in delta encoding and 10% in Zstd. A grouped AVX2 preparation
trial reduces call boundaries but earns no consistent whole-writer gain across
48 paired processes. Its native/fatal checks pass; preserve the rejected trial
and restore the exact parent, whose checks and six native archive identities
reproduce. No Apple/package campaign or engine adoption follows. Next renew
Apple and whole-writer baseline confirmation. See the
[writer cost study](../../arrow-execution-research/notes/quixote-writer-codec-20261109.md).

**The original-control comparison now qualifies useful plain-pool components.**
All 1,080 timed processes validate. Two independently ordered seven-block series
give least-favorable materialized-memory speedups of 22% on Linux and 36% on
Apple against all four Acero CPU settings, with lower CPU and short-query p99.
Linux Parquet exceeds 2.1x across original and matched controls. Apple isolated
plain is 14% faster than original page; a separate two-order native allocation
series measures 7.35x lower requested-live peaks, supporting the isolated memory
alternative within that scope. All 84 allocation captures replay identically
after relocation to Linux. The full-work mixed/saturated confirmation above now
supplies the previously missing allocation evidence.
TBB misses three Linux memory throughput rows and uses up to 28% more Apple
Parquet CPU; the earlier parent-relative memory tail loss also stays open.
Keep plain default and the candidate separate from the installed parent.
No engine changes or repeated full SDK/package builds; temporary observer,
replay and duplicate measurement output is pruned after verification. Continue
the open compressed-writer/resource work without closing the wider gates. See
the [original-control study](../../arrow-execution-research/notes/quixote-original-gates-20261109.md).

**Apple's memory-tail check gives no basis for an execution-cost patch.** Both
generic closures have the same stack frame and static call count; isolated 4K
SUM CPU ratios stay within 2.2% across the real-image comparisons. All 112
diagnostic processes validate. Identical-image aliases show mixed actual-p99
shifts as large as 25%, and the earlier loss does not repeat in this TBB-only
matrix. That does not erase the prior adverse result or establish its cause.
No library code changes. Return to the original Acero/page and memory gates to
guide the next implementation change. See the
[invocation check](../../arrow-execution-research/notes/quixote-memory-invocation-20261109.md).

**The bounded decoder now has installed-package qualification.** Each host
passes 1,159 installed Python tests, 19 relocated C++ consumer tests and four
additional loading checks. Saved wheel members match the actual installed
modules; the SDK also works from a copied prefix. Source is unchanged from the
61-native/60-sanitizer checkpoint. Temporary environments and consumer builds
are removed; the parent controls remain intact. All 784 processes in two seven-block
orders validate. Linux compressed four-caller cancellation observation p99
improves 39–47%, winning every pair; release improves 21–55%. Isolated compressed
throughput stays within 4% of parent. Apple TBB mixed-memory actual short p99
instead rises 10–11% in both orders. Its short SUM uses the changed generic
pipeline, so unchanged runtime/collector objects do not rule out an engine
effect. Keep the candidate experimental; the tail and original Acero/page
targets remain unresolved. See the
[installed decoder study](../../arrow-execution-research/notes/quixote-block-decode-qualified-20261109.md).

**Bounded Zstd decoding is under qualification.** The private decoder retains
owned page buffers across 128 KiB work allowances and preserves valid large-window
frames. Real regressions cover short-query progress, suspended decoder ownership
and dictionary/read transitions on both executors and hosts. Each host passes
14 focused native, 14 fatal sanitizer and eight trace checks plus public probe
contracts. The final three-block screen keeps Zstd throughput within 3% of the
qualified parent; Linux four-caller cancellation observation p99 is roughly
halved. Apple TBB release p99 instead loses about 7% in that order, so no gain
is accepted. Each host now passes all 61 native and 60 fatal sanitizer tests;
installed-package and two-order performance gates remain. Current candidate
artifacts are separate from the unchanged qualified parent. See the
[bounded decoder study](../../arrow-execution-research/notes/quixote-block-decode-20261109.md).

**Codec scopes identify the captured Linux cancellation tail.**
Sixteen observer processes validate 2,048 cancellations on Linux and Apple.
Zstd work covers 94–98% of the final post-request invocation interval in the two
critical Linux captures; neither critical Apple task contains a codec scope.
Both hosts pass eight native trace checks and public query contracts; tooling
passes 206 Linux / 201 Apple checks with five skips. Historical coverage stays
unobserved instead of becoming zero. Trace-disabled SDK/probe identities reproduce
the preceding qualified revision. This identifies a codec boundary, not a new
speedup or an Apple root cause. See the
[codec study](../../arrow-execution-research/notes/quixote-zstd-task-spans-20261109.md).

**Generic initialization now has diagnostic phase boundaries.**
Both hosts pass eight native trace/clock/lifetime checks and the public query
probe; tooling passes 199 Linux / 194 Apple tests with five skips. Four real
calibration captures replay per host and two historical captures preserve old
values. All ten focused ZSTD observer processes validate 1,280 cancellations.
The two critical task captures spend about 415 / 633 us after request inside
the final invocation, followed by only 35 / 28 us of query drain. Whole final-task
CPU exceeds 99% of wall time; no request overlaps a recorded initialization
scope. Investigate execution-stage work next, preserving prior codec-format
findings. No runtime scheduling policy changes here. Trace-disabled SDK/probe
identities reproduce the prior qualified revision on both hosts. See the
[generic initialization study](../../arrow-execution-research/notes/quixote-generic-init-phases-20261109.md).

**Serial startup now has installed-package qualification and paired timings.**
The source that passed 61 native / 60 fatal sanitizer tests per host now also
passes 1,159 installed Python tests, 19 relocated-consumer tests and four loader
checks on Linux and Apple. All 672 unprofiled processes validate, including
32,254 cancellations and two valid completed parent-control queries. Linux TBB
memory-one observation p99 improves 21–34%, winning 7/7 and 6/7 pairs; release
medians improve but miss the pair threshold in the second series. Throughput
has no consistent gain, and Linux plain ZSTD cancellation tails repeat a loss
on a path that does not use the finite serial-start policy. Keep the revision
experimental. Current SDKs/wheels contain it; the ordinary editable environment
is older. See the [qualified startup study](../../arrow-execution-research/notes/quixote-serial-init-qualified-20261109.md).

**One-context initialization is staged for finite filtered collection.**
Four earlier Linux/TBB captures attribute 9–11% of whole-worker CPU to tasks
that enter shared initialization without owning it. The new private startup
policy waits to release peer contexts until shared state is ready. A real-pool
one-worker regression first fails on both backends and hosts, then passes;
each host qualifies all 61 native and 60 fatal sanitizer tests. Tooling passes
195 Linux / 190 Apple checks with five Apple skips, preserving old replay fields
on eight captures. At that checkpoint, unprofiled comparisons and installed-package
checks were outstanding and SDK/probe artifacts still matched the preceding
revision. The newer qualification is recorded above. See the
[serial initialization study](../../arrow-execution-research/notes/quixote-serial-initialization-20261109.md).

**Finite filtered collection now checks cancellation before a data batch.**
The real-executor regression first fails on both hosts/backends, then passes;
that checkpoint qualifies 61 native, 60 fatal sanitizer, 1,159 installed-wheel Python,
19 relocated-consumer and four loader checks per host. The analyzer separates
final invocation from subsequent query drain, with 194 Linux / 189 Apple tooling
checks passing (five Apple skips) and all old values preserved on eight captures.
Critical initialization owners still dominate the long drain; construction and
reservation-driven pumping need a finer split. All 672 unprofiled processes validate,
including 32,256 cancellations. Throughput stays near parity, but Linux memory-one
cancellation and Apple TBB mixed-memory tails repeat losses. Keep the checkpoint
experimental and original performance gates open. Exact images and adverse records
are preserved, then verified duplicates and disposable workspaces are pruned.
See the [initialization/cancellation study](../../arrow-execution-research/notes/quixote-cancel-poll-phases-20261109.md).

**Nonpositive query waits now poll directly under the runtime mutex.** Both Linux
executor regressions first fail, then pass without parking the caller; a real-query
syscall check drops nine caller timeouts to zero. Each host qualifies 61 native,
60 fatal sanitizer, 1,159 installed-wheel Python, 19 relocated-consumer and four
loader checks. All 1,152 unprofiled processes validate, including 78,336 cancellations.
Linux TBB mixed-Parquet actual p99 improves 18–31%, winning 7/7 and 6/7 pairs;
throughput and Apple stay near parity. Linux TBB memory-one cancellation and
Apple plain ZSTD release tails still repeat losses. The candidate stays experimental;
original-control and broader gates remain open. Exact images and adverse evidence
are preserved, then verified duplicates and disposable workspaces are pruned.
Next separate observation and caller release in the confirmed cancellation case.
See the [zero-time polling study](../../arrow-execution-research/notes/quixote-zero-time-poll-20261109.md).

**Eligible cleanup now precedes unrelated dispatch.** A held-submission regression
first fails on both backends and hosts, then passes with the changed pump order.
Current source qualifies 61 native, 60 fatal sanitizer, 1,159 installed-wheel Python,
19 relocated-consumer and four loader checks per host. All 1,904 unprofiled processes
validate, including 78,336 cancellations. With 512 parked streams, throughput gains
13–14% / 17–18% on Linux plain/TBB and 27–28% / 41–45% on Apple, winning every
pair in both seven-block series with lower CPU/query. This diagnostic does not
replace the original Acero/page gates. Linux TBB mixed-Parquet actual/scheduled
p99 and ZSTD cancellation tails still repeat losses; Apple plain pressure
cancellation observation p99 also loses. Keep the change experimental. Current
SDKs and wheels contain it; the ordinary editable Python environment is older.
Verified duplicate run images and disposable package environments are pruned;
fixed build caches remain. Next isolate the confirmed Linux TBB mixed-Parquet tail.
See the [cleanup-priority study](../../arrow-execution-research/notes/quixote-cleanup-priority-20261109.md).

**Collection drain no longer dispatches unrelated work while callbacks own it.**
A stalled-submission regression first fails on both backends and both hosts;
the three-line runtime change passes all 61 native and 60 fatal sanitizer tests
per host and both installed public probes. The query still waits for its accepted
I/O and cleanup. All 1,496 unprofiled processes validate, including 78,336 drained
cancellations. The initial Linux TBB Q512 gain does not hold: full-series actual
p99 ratios are 1.109/1.066 against the preceding gate. Linux TBB memory-four and
Apple plain memory-four cancellation release tails also repeat losses. No success
guard repeats a CPU/query loss above 5%. Keep the implementation experimental;
current SDKs contain it, while wheel and relocated-package qualification still
belongs to the preceding source. Next test whether dispatch delays eligible query
cleanup before changing pump order. See the
[drain ownership and dispatch study](../../arrow-execution-research/notes/quixote-short-dispatch-20261109.md).

**Submission-gate confirmations retain three tail failures.** Two independent
seven-block series validate all 448 Linux/Apple processes, with unchanged engine
sources and measured images. Linux TBB mixed-memory actual p99 ratios are
1.270/1.166; Q512 actual/scheduled p99 ratios are 1.189/1.273 and 1.171/1.195.
Apple plain Parquet C8 actual p99 is 1.085/1.100. No case repeats a CPU/query loss
above 5%. Sixteen separate Linux trace processes validate 2,048 cancellations;
they show more post-initialization work active at cancellation with the gate,
without isolating one delay source. Four trace calibrations and both matched
public probes pass. Keep the gate experimental. Next inspect short-query dispatch
in the confirmed failing memory shapes. Trace/helper builds and duplicate raw
copies are pruned after verified capture; normal native archives again disable
tracing. See the [phase and confirmation study](../../arrow-execution-research/notes/quixote-cancel-phases-20261109.md).

**External submission coordination reduces oneTBB caller cleanup.** Direct
callback recordings identify multiple caller-thread cleanups in the large Linux
tail. A small gate keeps external callers from competing in executor submission
while allowing existing CPU workers to dispatch ready work. Both regressions
first fail, then pass on both backends. Each host passes 61 native, 60 fatal
sanitizer, 1,159 installed-wheel Python, 19 relocated-consumer and four additional
loader checks for the current source. Linux TBB four-caller released-marker p99
improves 25–32% for memory, 36–38% for files and 20–39% under pressure versus the
preceding candidate. Request-to-observation p99 still loses in some repeated
comparisons, and several successful-query guards need confirmation. The current
SDKs/wheels remain experimental; the ordinary editable environment is unchanged.
Both prototypes and all 2,256 unprofiled processes are retained, including
193,536 fully drained cancellations. See the
[external-submission and caller-cleanup study](../../arrow-execution-research/notes/quixote-cancel-request-tail-20261108.md).

**Failed collection now drains and reports its error once.** A consumed-handle
regression first fails on both backends. The change passes 61 native, 60 fatal
sanitizer, 1,159 installed-wheel Python, 19 relocated-consumer and four additional
loader checks per host. Both plain and TBB wheels execute real queries, including
a bare standalone file read. All 1,128 cancellation/success-guard processes
validate, including 96,768 cancellations with zero engine storage and successful
reuse. Apple plain single-caller observed p99 improves 11–15% against the immediate
parent in the two seven-block series. Its earlier median loss against the older
parent is absent, but that comparison wins only 5/7 pairs per series. Linux TBB
still has a substantial interval after the last Collect observation. Several
three-block successful-query p99 screens also need confirmation. Native SDKs and
current wheels contain this experimental candidate; the ordinary editable
Python installation is unchanged. Original Acero gates remain open. See the
[collection completion study](../../arrow-execution-research/notes/quixote-cancel-boundaries-20261108.md)
and the preceding [qualification and cancellation boundaries](../../arrow-execution-research/notes/quixote-submission-qualification-20261108.md).

**CPU submission outside the runtime lock improves the Apple plain screen.**
Both independent seven-block series improve Parquet throughput 10–11%, with
5–8% less CPU and lower actual short-query p99, against the initial-grant parent.
Linux throughput stays near parity and CPU rises 1–3%; the initial one-context
p99 loss does not repeat in the confirmations. All 320 screening/confirmation
processes validate. Each host passes 20 focused native and 20 fatal sanitizer
checks plus the public query-probe contracts. The new boundary tests first fail
on both parent backends, then verify cancellation during submission, early
callback ownership, rejection and foreign error cleanup. Only runtime.cc.o
changes in the installed library payloads. Native SDK/probes contain this
experimental implementation. Qualification above covers memory
and packages; cancellation losses and original Acero qualification remain open. See the
[Apple CPU and submission study](../../arrow-execution-research/notes/quixote-admission-apple-cpu-20261108.md).

**Initial scan grants expose an unresolved concurrency cost.** That candidate
passes 59 native and 58 fatal sanitizer checks plus installed public probe
contracts on each host. Real gated reads demonstrate progress before the first
scan completes; Q-based failure ceilings and unknown-plan fallback remain.
All 96 screening processes validate. Under R129/one context, plain throughput
improves 3.136x Linux / 1.965x Apple, but CPU/query rises 16% / 72%; short-query
tails also lose. TBB uses less CPU but still has tail losses. Similar plain CPU
costs already occur with the parent's roomier admission. Linux calibrated
profiles attribute about 77–80% of CPU through cached-read syscalls; read traces
show no extra transferred data. These results do not establish a particular
kernel cause or justify an allocator rewrite. The submission experiment above
builds on this candidate. Python/relocated-consumer checks now pass for that
combined implementation, while full performance qualification remains pending.
Original controls remain preserved. See the
[admission study](../../arrow-execution-research/notes/quixote-initial-scan-admission-20261108.md).

**The qualified plain parent meets both restricted baseline targets on both hosts.**
Two independently ordered seven-block series validate 840 processes and 96
comparisons against the original/matched controls; every wall pair wins 7/7.
Least favorable materialized-memory speed is 1.302 on Linux and 1.356 on Apple.
Linux Parquet is at least 2.103 times its fastest applicable control. Apple
Parquet is at least 1.036 times as fast, with a calibrated 7.35x reduction in
requested-live allocation peaks against the original page source in both series.
CPU and both short-query p99 measures improve throughout the plain comparisons.
Seventy original-control allocation captures and fourteen common-caller captures
validate and replay identically on Linux. Materialized output remains about
16/64 MiB; no memory-saving claim is made for that shape. Allocation metrics
exclude allocator rounding/caches, VM, stacks and observer storage.
At that checkpoint, the 36-file SDKs, query images and five protected controls
per host matched their qualified identities; no engine or dependency changes.
TBB's Apple Parquet CPU remains adverse, and the earlier parent-relative runtime
p99 finding remains open. See the
[current comparison](../../arrow-execution-research/notes/quixote-current-controls-20261108.md).

**A bounded TBB callback queue is rejected; the qualified executor is restored.**
All 120 shuffled screening processes validate, but Apple warm CPU is unchanged
and remains 53% above plain. Mixed-file throughput falls about 2% on Apple;
Linux mixed medians also lose throughput, with substantial tail variability in
inactive plain controls. The candidate and restored parent each pass 11 focused
native, 11 fatal sanitizer and public probe checks per host. All 36 SDK files,
the query image and five protected images match the parent identities on each
host. Only the new real-arena progress test remains; an unbounded-drainer
mutation fails it. No scheduler change or new performance acceptance.
See the [callback-batch study](../../arrow-execution-research/notes/quixote-tbb-callback-batches-20261108.md)
and [evidence](../../arrow-execution-research/results/quixote-tbb-callback-batches-20261108/manifest.json).

**The current Apple profile identifies TBB's steal backoff as a CPU hotspot.**
The exact untraced plain/TBB images each complete 2,048 warm queries correctly.
Sampled instruction offsets map 23.3% of TBB running samples to its 80-ISB pause
block and another 11.5% to the following yield call, before the separate leave
policy. The CPU reporter now preserves every leaf instruction location;
all 11 CPU/caller tool tests pass on Linux and Apple. This identifies a target,
not a demonstrated speedup from changing it. Engine binaries and dependencies
remain unchanged. See the
[worker profile](../../arrow-execution-research/notes/quixote-tbb-worker-profile-20261108.md)
and [evidence](../../arrow-execution-research/results/quixote-tbb-worker-profile-20261108/manifest.json).

**Most of the observed TBB CPU excess lies outside engine task bodies.**
Forty-eight Apple diagnostic runs validate, and all 24 native-PID-matched task
captures replay. With complete worker/caller CPU scopes, cold TBB has about
23.7 ms outside those scopes versus 0.7 ms for plain; measured engine work is
about 8–9 ms on both. Warm input shows the same pattern. Full tracing perturbs
costs, and the remainder does not identify a particular scheduler mechanism.
The recorder is disabled again, the public probe passes, and all 36 SDK files
plus its query image match the qualified parent. No scheduler policy changes.
See the [task CPU study](../../arrow-execution-research/notes/quixote-tbb-task-cpu-20261108.md)
and [evidence](../../arrow-execution-research/results/quixote-tbb-task-cpu-20261108/manifest.json).

**Query-wide read learning is rejected; the qualified parent is restored.**
Sharing slow-read observations removes two Apple cold reads, but two independent
seven-block series change throughput by only 0–0.7%, without consistent wins.
The current traces show hundreds of microseconds of initial probe delay, rather
than the older roughly 3 ms observation. The contemporaneous parent is about
2% faster than the page control and 6–7% faster than tuned Acero on this cold
shape; TBB still uses about 3.4 times the page control's CPU. These results do
not meet the overall performance gate. All 134 unprofiled processes validate.
The three experimental files are restored exactly; focused native, fatal
sanitizer and public probe checks pass on both hosts, and the installed SDKs
and query images match their qualified parent hashes. See the
[read-learning study](../../arrow-execution-research/notes/quixote-query-read-learning-20261108.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-query-read-learning-20261108/manifest.json).

**Kernel read advice does not explain the remaining cold-query gap.**
The file-backed Acero diagnostic can forward or suppress advice with identical
read/executor paths, preserving the original control. Native and fatal
ASan/UBSan contracts pass on both hosts. All 336 shuffled runs validate; page
queries request 32 advisory ranges and stock requests none. Apple cold advice-off
throughput changes only 1–2%, with no storage reads added after public completion
in these samples. Linux warm comparisons are imprecise, including inactive
controls, so their larger ratios are not accepted gains. All 36 installed SDK
files and the public query image remain unchanged per host. No engine prefetch
layer is added. Sharing slow-read observations to reduce startup probes also
fails to establish a useful gain, as described above. See the
[read-advice study](../../arrow-execution-research/notes/quixote-read-advice-20261108.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-read-advice-20261108/manifest.json).

**Read-buffer allocation now follows blocking I/O admission; the main performance gate remains open.**
With one I/O slot blocked and eight contexts queued, the old reader retains
about 277 KiB of working storage; the changed reader passes a bound below
128 KiB, including cancellation and complete drain. Both hosts pass 59 native
and 58 fatal sanitizer tests, and the matching installed C++ probes pass their
contracts. Twenty-four Apple allocation captures show cold whole-query peaks
falling from 8.25–8.30 MiB to 8.12–8.14 MiB, with warm peaks essentially
unchanged. All 632 unprofiled processes validate; two independent seven-block
series keep throughput within about 3% of the parent across the tested cases.
The initial Linux cold TBB loss does not repeat, and mixed short-query latency
effects vary between series. Both hosts also pass 1,159 installed Python and 19
downstream C++ tests, with TBB-on/off wheels and four real loader checks. This
is a small resource improvement, not a new Acero performance acceptance. See the
[admission-time allocation study](../../arrow-execution-research/notes/quixote-deferred-read-buffers-20261108.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-deferred-read-buffers-20261108/manifest.json).

**A header-startup diagnostic isolates work outside the query window.**
The research driver can warm four prefix bytes from a fresh copy, reporting its
separate storage/time cost and a distinct partially warmed cache identity.
Production validation and reader policy stay unchanged. Both hosts pass the
driver contracts; all 168 shuffled diagnostic runs validate. Apple timed-query
gains are 10–24%, but the separate warm read costs 3.4–3.7 ms. Adding that read
back leaves small or inconsistent gains; Linux's benefit is also inconsistent.
This does not qualify a cold-input engine improvement. The resource study above
addresses allocating page buffers before I/O admission. See the
[counterfactual study](../../arrow-execution-research/notes/quixote-header-warm-20261108.md).

**Shared query read hints are implemented and staged; the performance gate fails.**
An admitted I/O task now shares slow-read learning across contexts of one query
and can fill a validated adjacent range without another CPU/I/O handoff. CPU
retains ownership of page cursors. Cached headers discard range eligibility
before parsing; removing that guard makes both executor tests fail. New queries
start unlearned, and gaps, growing ranges, tight budgets and materialization
retain their fallbacks. Apple passes all 59 native and 58 fatal ASan/UBSan tests;
both hosts have focused reader/probe checks, with unchanged Linux SDK/probe bytes.
All 442 unprofiled processes validate. Cold traces fall from 48 to 38 reads;
warm stays at 512. Plain takes about 30 ms versus page's 26–27 ms; paired speed
against page is 0.891/0.928 in the two control series. Warm throughput stays
within 1% of the parent, but actual mixed-query p99 varies between series and
does not establish a latency improvement. Twenty-four allocation captures show
plain cold peaks 8.28–10.13 MiB versus parent 8.13–8.16 MiB; warm stays near
2.74 MiB. This does not close the original gate or earlier staged-runtime p99
finding. The current Apple revision also passes 1,159 installed Python and 19
downstream C++ consumer tests, including TBB-on/off wheels, actual alternative
runtime loading, bare queries and Arrow/Parquet load order. Linux retains its
previous qualification at exact unchanged SDK/probe bytes. See the
[package qualification](../../arrow-execution-research/notes/quixote-shared-range-packages-20261108.md) and
[shared-hint study](../../arrow-execution-research/notes/quixote-shared-range-20261108.md).

**Adjacent-column coalescing is implemented and staged on Apple.** After two
slow header reads and a complete working-grant check, the reader combines
exactly adjacent selected column chunks into one allocation capped at 4 MiB.
Immutable slices preserve per-column validation and predicate-first decoding.
Native and fatal sanitizer reader checks pass on both pools/hosts, including
reverse physical order, gaps, size/budget/materialized fallbacks and blocked
cancellation followed by an I/O failure. Public probe contracts pass; Linux's
36-file SDK and public probe are unchanged. Two independent seven-block series
validate 98 cold processes: plain gains 12.1/12.5% over the qualified 512 KiB
parent, wins all 14 pairs, and uses 12% less CPU. It remains about 8% slower than
page, so the performance gate still fails. Twenty-four native allocation
captures show plain cold peaks rising from 5.14 MiB to 8.13–8.16 MiB, with warm
peaks unchanged near 2.74 MiB. Separate traces show 256 to 96 cold calls, with
1 MiB of repeated header bytes; warm calls stay at 512. Both hosts pass all
59 native and 58 fatal ASan/UBSan tests; the rebuilt Apple public probe is
byte-identical to the measured candidate. Installed Python/consumer and mixed/wider qualification
remain pending for this candidate; no general acceptance is claimed. See the
[coalescing study](../../arrow-execution-research/notes/quixote-column-coalescing-20261108.md).

**The 2 MiB cold-window experiment is rejected; 512 KiB is restored.**
Two independent cold series validate 98 queries. The larger preference gains
5.8/5.5% plain throughput over 512 KiB, but remains 14% below the page control
and its plain CPU gain does not repeat. Three allocation captures per case show
cold peaks rising from about 5.14 MiB to 10–12 MiB; warm peaks stay near 2.7 MiB.
The existing Apple allocation observer now supports the same fresh-input helper,
with five real CLI contracts, unchanged decoder/calibration and 30 replayed
captures. Cold stock/page peaks are about 17.2–17.6/20.1 MiB in this observer's
scope, which excludes VM, allocator caches, stacks, oracle and recorder storage.
Both SDKs and public probes are restored byte-for-byte to the qualified 512 KiB
checkpoint; focused native/sanitizer and full probe checks pass. Linux tracing
finds 64 stock versus 32 combined page-control data reads, plus a footer read
each. Column coalescing is the next hypothesis; neither that observation nor
fewer Quixote reads establishes the cause of Apple's gap. The original gates
and staged-runtime latency finding remain open. See the
[window and allocation study](../../arrow-execution-research/notes/quixote-adaptive-window-20261108.md).

**Apple scalar read-ahead now has current native and installed qualification.**
Two consecutive slow reads enable a 512 KiB preference only when the complete
uncompressed reduction bound fits the unused query grant. Without a slow-read
streak the preference stays off; compressed, materialized and tight-budget paths
retain their existing policy. All observation
state and hooks compile out on Linux; its final 36-file SDK and public probe are
byte-identical to the parent. The Apple probe exactly matches the measured
candidate. Two independent seven-block series validate 560 processes: Apple
plain cold throughput improves 25.5/25.6%, CPU falls about 11%, and warm
throughput stays within 1%. Separate traces show cold reads falling from 512 to
256 at identical bytes, while both warm paths retain 512 reads. Both hosts pass
59 native, 58 fatal-sanitizer, 1,159 installed Python and 19 C++ consumer checks,
including real TBB/Arrow coexistence and standalone queries. Earlier Linux
prototype losses and non-repeating Apple p99 losses remain recorded. This
qualifies the read-ahead increment against its parent; it does not accept the
underlying staged runtime, establish current cold Acero superiority or close
the full performance gates. See the
[read-ahead study](../../arrow-execution-research/notes/quixote-adaptive-io-20261108.md).
Its 23 verified capsules occupy 141.5 MiB. Temporary package environments,
consumer trees, duplicate images/transports and unpacked record copies are
removed after verification. The active build slots remain about 19.9 GiB on
Linux and 16.5 GiB on Apple; the historical retirement decision is unchanged.

**Matched fresh-input controls expose an Apple I/O regression.** The existing
file-backed Acero probe now supports collection without cancellation and the
same post-preflight copy preparation. Stock/page collection and cancellation
contracts, plus fatal ASan/UBSan adapter/page checks, pass on Linux and Apple.
Two independent seven-block series validate all 140 scalar queries. Linux plain
Quixote is 1.65/1.63x faster than the page control and uses less CPU. Apple plain
is only .653/.659x as fast and uses 15–16% more CPU: about 32 ms versus 21 ms.
The cold Apple target therefore fails; the earlier warm-file result does not
qualify this workload. No control performs more storage reads after public
completion in these samples. Four separate Apple traces show 512 data reads
with unchanged sizes/bytes across one/three I/O workers. Three-worker cold read
spans occupy 32.4 ms with about 5% CPU-task overlap; warmed spans occupy 2.3 ms
with 93% overlap. These instrumented observations do not establish whether
request size or overlap causes the control gap. Earlier warm batching losses
remain relevant. No engine/API/default changes or acceptance relaxation. See
the [matched I/O study](../../arrow-execution-research/notes/quixote-io-controls-20261108.md).

**Fresh-input Parquet queries now run on both hosts.** The benchmark's
`--cold-copy` path creates one unwarmed file after oracle/preflight checks,
uses a 64 KiB copy buffer and cleans up after validation and runtime drain.
Native full-probe contracts and fatal ASan/UBSan copy/calibration checks pass
on Linux and Apple. All 72 shuffled diagnostic queries validate: warm windows
read zero storage bytes; fresh copies read 64.5 MiB on Apple and 68.0–69.7 MiB
on Linux for the 96 MiB, three-column fixture with two selected columns.
Plain reduction medians change from 4.32 to 14.92 ms on Linux and 3.19 to
32.11 ms on Apple. Apple TBB cold reduction uses 87.82 ms CPU versus 10.57 ms
with the plain pool, with wall times near 32 ms for both. This is an observed
CPU-cost gap, not an established cause or acceptance result. The normal
comparison reporter rejects Linux projection's slightly different retained
capacities; raw results and that limitation remain explicit. All 109 engine/header
hashes and the preceding exact controls are unchanged. Matched cold-sum controls
are now measured above; wider data and the full original acceptance matrix
remain open. See the
[query I/O study](../../arrow-execution-research/notes/quixote-io-query-20261108.md).

**Per-file storage-read controls are now qualified on both hosts.** A standalone
probe in the existing helper build creates a 64 KiB fixture through uncached
writes and verifies two unwarmed reads, a warmed control, byte equality and a
fixed checksum. Native and fatal ASan/UBSan checks pass on Linux and Apple,
including actual sanitizer loading, cleanup and existing-file protection.
Unwarmed reads fetch 65,536 storage bytes each; warmed buffered reads fetch zero.
Apple F_NOCACHE still serves already-cached data, even with a page-aligned buffer.
Its failed hot-input test is preserved. Future query measurements must prepare
an unwarmed copy after oracle/preflight validation; current file timings remain
warm-file timings. Nine selective capsules occupy under 0.3 MiB. Engine sources,
SDKs and original controls are unchanged. See the
[calibration](../../arrow-execution-research/notes/quixote-io-cache-20261108.md)
and [tool](../benchmarks/experiments/io_cache/README.md).

**Executor-queued CPU work is visible in a staged fairness change.** Real invocations
reproduce a fairness failure on Linux and Apple when an external TBB limit
allows one worker: the runtime dispatches competing work beyond that ceiling,
hiding it from the running query's yield check. Both failing binaries are
retained. Reducing dispatch capacity improves some Linux tails but loses memory
throughput/CPU; caching the limit does not clearly rescue it and fails live-limit
changes. The original TBB backend is restored. The current candidate instead
counts accepted CPU callbacks until worker entry and includes another query's
queued callbacks in ShouldYield. It retains dispatch depth and uses the existing
runtime mutex, with metadata charged by existing size accounting. Tests cover
host-limit changes, own queued contexts and cancellation/drain. The initial
counter layout passes all 59 native and 58 fatal-sanitizer checks per host; the
runner retires its 226 ordinary passing-test images. Its Linux mixed-memory
CPU/throughput loss remains unresolved. Object comparison finds all core
objects except runtime.cc unchanged, including the hot SIMD kernels. The current
candidate moves the phase flag into existing padding so the counter does not
grow QueryState; it passes all 59 native and 58 fatal-sanitizer checks,
1,159 installed Python checks, 19 C++ consumer tests, four loader/coexistence
checks and public-probe contracts per host. Both independent seven-block
confirmation series finish: all 784 processes validate. Median throughput and
CPU ratios stay within 5% of the parent in every case, backend and series.
Apple TBB mixed-memory actual short-query p99 still regresses by 10.5% / 14.2%
in the two series; scheduled p99 stays near unity. The cause is unresolved, and
the candidate remains staged. These are parent regression comparisons, not
the original Acero/page acceptance gates. Exact source hashes remain equal
between hosts; only runtime.cc/h differ from the parent.

Selective records and package capsules preserve 5,001 verified members; temporary
installed environments, consumer build trees and duplicate Apple transports are
removed after verification. This study's central evidence occupies about 108 MiB.
The historical archive backlog and broader retirement decision are unchanged.
Eight targeted Apple observer/control runs now validate, and four strict trace
replays each account for 640 queries and 128 short callers without lost events.
Frozen Linux replay exactly reproduces those reports. Full task recording adds
8.5% candidate CPU, so its spans do not establish a production latency cause.
The normal probe and all 36 installed SDK files are restored byte-for-byte;
both build caches have tracing disabled. The earlier p99 finding remains open.
The next step is to identify and run missing current-source and wider I/O gates.
Existing admission/cancellation and rejected fusion/tiling studies remain the
starting evidence, so those investigations need not be repeated.
Only runtime.cc/h change among engine/header files. See the
[study](../../arrow-execution-research/notes/quixote-effective-workers-20261107.md).

**Direct collecting checks are rejected; the qualified parent is restored.**
The zero-duration ownership check adds a real timed wait before collection.
Both direct-check variants recover Linux small-query cost versus the latest
revision, but stay near the earlier control and repeat mixed-query latency
losses across 2,712 validated processes. Neither is accepted. All 109 parent
engine/header hashes are restored on both hosts; fresh checks pass the 12
focused native tests and full public-probe contracts per host. Linux SDK/probe
bytes and Apple's probe/object payloads match the qualified parent, with tracing
disabled again. This does not renew the full sanitizer/package qualification.
The runner's preparation/replay feature remains: its tools qualification passes
187 checks on Linux and 182 on Apple, with five Linux-only skips. Compact
evidence retains the exact benchmark images once per host, all raw results and
48 exactly reconstructed reports. Verified duplicates, test scratch and 28
ordinary passing-test images are removed. See the
[study](../../arrow-execution-research/notes/quixote-worker-check-20261107.md).

**Collection rejects worker callers before starting or taking output.** Real
producer callbacks reproduced a one-I/O-worker deadlock and, with two workers,
child-input consumption before rejection. A worker could also take an already
ready collection's output before failing. The private guards now reject both
paths without consuming the child or its result; external retries succeed.
Both hosts pass 59 native, 58 fatal-sanitizer, 19 installed C++, four direct loader
and 1,159 installed Python checks. All 109 engine/header hashes agree across
hosts; only three private production files change from the restored baseline.
The increment retains about 79.5 MiB of evidence, retires 226 ordinary passing
test images, and removes temporary environments and verified duplicate output.
No throughput claim or historical unique-artifact retirement follows. See the
[study](../../arrow-execution-research/notes/quixote-worker-wait-20261107.md) and
[recipes](../benchmarks/experiments/worker_wait/README.md).

**Lifecycle queues remain experimental; the qualified engine is restored.** A
new probe parks real streams at consumer backpressure and validates their data
and EOF afterward. The existing registry scans roughly double Linux foreground
cost with 512 parked streams. The first queue design improves this workload in
both independent seven-block orders on Linux/Apple, but repeats mixed-query tail
regressions. Reusing its I/O link removes the added per-query metadata; that
variant also misses the tail guard. Both prototypes and adverse results remain
recoverable. No scheduler or package change is accepted. All 109 engine/header
hashes are restored on both hosts; rebuilt probes match their exact parent
controls. Restored code passes 12 native and 12 fatal-sanitizer checks plus the
complete public probe contracts per host. New queued-admission and blocked-hook
behavioral checks remain. See the
[study](../../arrow-execution-research/notes/quixote-lifecycle-queues-20261107.md)
and [recipes](../benchmarks/experiments/lifecycle_queues/README.md).

**Real-file cancellation controls are qualified on Linux and Apple.** Stock
Acero uses the original read-ahead and both CPU/I/O splits; the unchanged page
source covers required PLAIN and Zstd data. Native/fatal-sanitizer contracts
include successful races, cancellation, independent retries, source reuse and
post-start failure cleanup. All 168 diagnostic timing processes validate
13,440 cancellations. Stock sometimes retains queued source work after public
plan completion; its owners now survive a separately measured full source drain.
Quixote's four-caller public cancellation p99 is 0.21–0.41 ms Linux and
0.19–0.24 ms Apple across these inputs. Preserve the adverse cases: the page
control beats Quixote for single-caller Zstd on Linux and four-caller Zstd on
Apple. This changes benchmark code only and does not close the throughput,
CPU, cold/blocked-I/O or two-series acceptance gates. See the
[study](../../arrow-execution-research/notes/quixote-file-cancellation-20261107.md)
and [recipes](../benchmarks/experiments/file_cancellation/README.md).

**Matched in-memory Acero cancellation is now measured.** The shared probe
registers every caller before requesting cancellation and keeps completed races.
Both hosts pass its complete native/fatal-sanitizer contracts and five focused
sanitizer adapter/query/parallel checks. The original 58-test standalone sanitizer
configuration is restored. All 109 engine/header source hashes match the accepted
writer revision on both hosts; this increment changes benchmark code only.
Three randomized blocks per host validate 108 processes and 8,640 cancellations,
with independent retries, prepared-plan reuse and released execution buffers.
Four-caller pooled p99 is 0.21–0.39 ms plain / 0.20–0.32 ms TBB on Linux,
versus 1.65–3.22 ms Acero; Apple is 0.148–0.157 / 0.167–0.175 ms versus
0.36–1.32 ms. Single-caller results and every raw sample remain in the study.
Acero pool settlement is measured separately after caller joins and output
release; its memory counters are not comparable to Quixote's complete accounting.
These are diagnostic screens, not renewed two-series acceptance or Parquet
cancellation qualification. Original Acero/page controls and engine defaults
remain unchanged. See the [control and results](../../arrow-execution-research/notes/quixote-acero-cancellation-20261107.md)
and [recipes](../benchmarks/experiments/acero_cancellation/README.md).

**Historical duplicate consolidation reclaims 17.8 GiB without retirement.**
The installed `hardlink` tool compares frozen contents directly and consolidates
752 duplicate copies across 469 groups. All 1,221 paths retain their SHA256 bytes,
modes, owners and extended attributes. Research allocation falls from 500.0 to
482.1 GiB; the broader retention proposal remains pending. Source files,
environments, active builds and original Arrow checkout are outside this change.
See the [storage record](../../arrow-execution-research/notes/quixote-storage-dedup-20261107.md).

**The private writer byte buffer is qualified on Linux and Apple.** Completed chunks now
use move-only PMR storage with explicit bulk growth and initialized-prefix views.
The ownership/failure guard passes before and after the representation change.
Both hosts pass all 59 native and 58 fatal-sanitizer checks, 19 installed C++
consumer checks, four direct loader checks and 1,151 installed Python checks.
Both query-probe images still match the qualified parent. All 816 timing
processes validate; twelve reports replay from frozen records. Two independent
seven-block series reduce noisy Linux writer CPU by 21.1–23.5%, winning every CPU
pair. Apple isolated CPU stays within 1.6% in the confirmations. Mixed paired
ratios show no repeated loss above 5%, but adverse tail samples remain, including
Linux plain-required absolute p99 increases and an initial Apple plain-required
loss. This is a writer-component CPU improvement; original Acero, reader-tail
and full-goal acceptance remain open. Temporary environments, wheel builds and
duplicate run capsules are removed after recovery checks.
See the [byte-storage study](../../arrow-execution-research/notes/quixote-writer-bytes-20261107.md).

**Writer byte-buffer growth remains staged; the qualified parent is restored.**
A current-SDK Linux profile identifies GCC's byte-at-a-time PMR-vector relocation.
Explicit bulk relocation cuts noisy-write CPU about 20%, but two independent
seven-block mixed series raise TBB required actual p99 by 59% and 38%, losing
six of seven pairs in each series. All 320 timing processes validate. The initial
Apple variant gives no consistent gain; selecting the original Clang path
reproduces its exact parent image. Both hosts pass focused native/sanitizer
writer checks and public probes after restoration. All 116 engine/source inputs,
six Linux archives, 40 Apple object payloads and three helper images per host
match the qualified parent. No new package or performance acceptance is claimed.
The existing SDK helper now also builds the maintained writer and mixed probes.
See the
[writer chunk study](../../arrow-execution-research/notes/quixote-writer-chunks-20261107.md).

**Cooperative Zstd decoding is staged; the qualified parent is restored.** A
real-scanner guard fails the parent on both hosts and passes the resumable-page
prototype. Both hosts pass 12 focused native and 12 fatal-sanitizer checks, and
all 120 screen/cancellation processes validate. Throughput is mostly flat;
several TBB cancellation p99s worsen. A literal four-byte frame also proves that
the streaming window limit rejects input accepted by the old decoder. These
results do not justify full package qualification or integration. All eight
parent sources are restored, focused native/sanitizer checks and public probes
pass again, and restored probes match the qualified images exactly on both
hosts. Linux's rebuilt core/Parquet archives match exactly; Apple's 29 object
payloads match. This establishes no new performance acceptance. See the
[cooperative decode study](../../arrow-execution-research/notes/quixote-zstd-cooperative-20261107.md).

**Zstd decoder workspace accounting is qualified.** The owning reader
now charges one lazily allocated decoder workspace to each scan context's working
budget and reuses it across sequential columns and row groups. The old one-shot
API allocated 93.7 KiB outside the budget on the qualified Linux build. Both
hosts first fail a real 32 KiB missing-rejection guard; the corrected reader
passes focused native/sanitizer checks and a three-column, two-group query within
256 KiB, checking literal values and cleanup/reuse. Both hosts pass all 59 native
and 58 fatal-sanitizer checks, public query probes, 19 relocated C++ consumers,
four direct loader checks and 1,151 installed Python checks. All 102 build/check
receipts revalidate; eight JUnit suites have no failures, errors or skips.
All 104 timing processes validate. An adverse Linux plain Zstd screen (0.949
speed / 1.048 CPU) does not repeat in seven independent blocks (1.021 / 0.975).
Apple Zstd CPU changes by less than 1%. Six reports replay exactly. This fixes
accounting; it establishes no speed, latency or full-goal acceptance. Earlier
decoded-page package evidence below still refers to edbf50d3. See the
[decoder workspace study](../../arrow-execution-research/notes/quixote-zstd-workspace-20261107.md).

**Reusing final aggregate state remains staged.** The wide nullable/offset sum
passes within 96 KiB where the parent fails, and all 59 native / 58 fatal
sanitizer checks pass on each host. All 48 cost-screen processes validate, but
Apple plain concurrent CPU improves only 2.4% while serial CPU rises 1.3%.
The source is restored to the qualified parent; four query/parallel checks per
backend configuration and public probes pass on both hosts, with exact parent
probe bytes. Four reports replay from frozen raw records. No larger timing or
package matrix is justified. See the
[aggregate-state study](../../arrow-execution-research/notes/quixote-aggregate-merge-20261107.md).

**Decoded-page packages now pass on Linux and Apple.** The current edbf50d3
reader passes 19 relocated C++ consumer tests and four direct loader/coexistence
checks per host. Installed Python passes 287 plain-pool checks, 288 TBB checks,
288 alternate-preloaded-TBB checks and 288 TBB-free wheel checks per host.
Bare C Stream scans and Q6 examples pass; actual extension bytes and loaded
libraries are verified. All 76 build/check receipts and eight JUnit suites are
revalidated from frozen records. Temporary uv environments, wheel-build outputs
and transport copies are removed after recovery checks. Existing SDK evidence is
reused, and identical consumer binaries share recovery references. Functional
delivery is current; latency acceptance stays open. See the
[installed-reader qualification](../../arrow-execution-research/notes/quixote-zstd-installed-20261107.md).

**Owned decoded Zstd pages now avoid another value copy.** The candidate removes
one private reader exclusion while retaining immutable leases and accounting
for the full page capacity. A real two-page budget/lifetime guard fails the
previous reader and passes the candidate; all 59 native and 58 fatal-sanitizer
checks pass on Linux and Apple. Two independent seven-block series show plain
Zstd throughput gains of 14.3–17.3% on Linux and 14.5–14.6% on Apple, with less
CPU. All 528 screen/tuning/confirmation processes validate. At unchanged CPU5/IO3
resources Zstd still trails tuned Acero slightly. CPU7/IO1 helps compressed
input but substantially slows uncompressed Apple reads, so defaults stay fixed.
Concurrent qualification adds 560 validated processes in two independent
seven-block series per host. Zstd throughput improves 11.8–15.6%, CPU falls
10.4–13.2%, and admission-pressure p99 improves 10.1–15.0% against the immediate
parent. Every Zstd throughput comparison wins 7/7 pairs in both series. Apple
plain uncompressed Q512 actual p99 increases 5.9% / 8.0%; Linux inactive-path
results also vary substantially. Latency acceptance remains open; installed
packages are renewed above. Four frozen matrices and eight reports replay exactly; compact raw
capsules total 3.40 MiB and reference existing exact binaries. Verified duplicate
images and unpacked records are removed. See the
[recipes](../benchmarks/experiments/zstd_execution/README.md),
[decoder study](../../arrow-execution-research/notes/quixote-zstd-execution-20261107.md)
and [mixed-load results](../../arrow-execution-research/notes/quixote-zstd-concurrent-20261107.md).

**Busy-query cancellation is now observable on both hosts.** The prepared-query
probe cancels real collecting callers after registration, checks every outcome,
releases storage and proves session/runtime reuse. Seventy-two normal processes
validate 6,912 cancelled executions across memory, required/Zstd Parquet and
admission pressure; pooled request-to-caller p99 ranges from 0.123 to 0.869 ms.
Thirty-two task captures replay 1,304 query generations, including 576 targeted
executions, and distinguish query drain from owned worker settlement. The longer
Linux Zstd samples primarily drain executing queries; this is a diagnostic lead,
not a demonstrated decode root cause. A separate full-work calibration exposes
recorder perturbation, especially on Apple. Native/fatal-sanitizer probe gates
and tooling pass on both hosts, normal flags are restored, and the protected
controls are unchanged. No engine policy or public API change, Acero cancellation
comparison or new throughput acceptance is claimed. See the
[recipes](../benchmarks/experiments/query_cancellation/README.md) and
[study](../../arrow-execution-research/notes/quixote-query-cancellation-20261107.md).

**The query probe now exercises real admission pressure.** `--runtime-mib`
controls the actual runtime limit and defaults to the original 1024 MiB.
Both hosts pass the full probe contracts, including real Q8/R1 admission
failure. Eight valid task captures distinguish admission from ready-task delay:
with R129/Q128, long-query concurrency falls from four to one and median
admission rises to 8–10 ms; short admission stays near 2 us. The constrained
unprofiled workload loses throughput. Full tracing adds 9–21% Apple CPU in
these diagnostic samples, so it remains separate from performance evidence.
The first Apple capture configuration failed and remains preserved. Both hosts
return to normal flags and pass probe/native/sanitizer checks; all six Quixote
archive object payloads match their preserved SDKs. Original controls and
existing packages remain unchanged. Selected raw evidence is about 320 MiB;
verified unpacked duplicates are pruned. Cancellation/drain latency and the
full performance gate remain open. See the
[admission-pressure study](../../arrow-execution-research/notes/quixote-admission-pressure-20261107.md).

**The query-owned invocation prototype remains staged.** A real empty sum with
55 contexts collects and streams within a 16 KiB working budget on both hosts;
the parent fails. Both hosts pass 59 native and 58 fatal sanitizer checks plus
public query probes. All 248 timing processes validate. Initial Linux TBB
serial losses do not repeat in the two confirmations, but mixed screens have
adverse CPU and p99 cells. Those mixed losses are unconfirmed; no performance
gain is accepted. Stage the trial without another large confirmation matrix
and prioritize the explicit admission/cancellation measurement gaps. The four
exact parent files are restored, with query/parallel checks passing for both
backends in native and sanitizer builds on both hosts. Existing reader packages
remain unchanged. See the
[invocation-layout study](../../arrow-execution-research/notes/quixote-query-invocation-20261107.md).

**The aggregate-window simplification remains staged.** Omitting unused ordering
slots lets a real empty sum with 112 contexts collect and stream within a 32 KiB
working budget on both hosts; the parent fails. Both hosts pass 59 native and
58 fatal sanitizer checks plus public query probes. All 640 timing processes
validate, but Linux plain mixed-memory scheduled p99 is 14.2% / 9.4% higher in
the two confirmation series. Other adverse cells vary. The two parent files are
restored and their native/sanitizer query checks pass on both hosts. Preserve
the working-budget proof, all timing results and the existing reader packages.
This does not identify the latency
cause or renew engine performance acceptance. See the
[aggregate-window study](../../arrow-execution-research/notes/quixote-aggregate-output-20261107.md).

**The allocator prototype is rejected and the preceding allocator restored.**
Retiring a PMR allocation's in-flight count atomically removes a ledger lock,
passes its progress guard, and passes 59 native and 58 fatal sanitizer tests on
both hosts. The 272 validated query processes nevertheless show Linux plain
serial throughput 6.7–7.8% lower and CPU 7.2–8.8% higher in both confirmation
series. Concurrent gains lack consistent pair wins. The three exact parent
files are restored; native and sanitizer memory checks pass on both hosts. Existing
reader packages and protected controls remain intact. Preserve the prototype
and adverse results; skip further package or mixed-latency runs for it. See the
[allocator study](../../arrow-execution-research/notes/quixote-allocation-completion-20261107.md).

**The reader candidate passes correctness but remains unaccepted.** It omits
validity allocation/expansion when decoded levels prove every value valid, and
caches bitmap pointers for real-null batches. A real output-budget guard fails
before the change and passes afterward. Both hosts pass 59 native and 58 fatal
sanitizer tests. Two independent seven-block series find all-valid nullable plain
scans 1.87–1.97x faster on Linux and 1.60–1.61x on Apple than the preserved reader;
real-null scans also improve. The 896-process confirmation validates all results.
Zstd still trails tuned Acero. Apple plain mixed actual p99 is adverse in both
series; Linux concurrent results also vary. An additional 112-process control
using identical executable bytes produces apparent p99 changes above 5%, so
measurement variability is demonstrated but the candidate's latency effect is
unresolved. Keep the original threshold and adverse samples. Current SDK consumers,
both wheel builds, alternate-TBB loading and bare Python scans now pass on both
hosts; candidate performance acceptance remains open. The accepted images below describe the
preceding qualified revision and remain preserved. See the
[current investigation](../../arrow-execution-research/notes/quixote-broader-scan-20261107.md).

**Arrival diagnostics and the preceding reader packages are qualified.** The new tool
validates complete frozen matrices and reports the actual-p99 call's aligned
timing components, caller overlap and arrival clustering. Its literal-timeline
guards fail before implementation, then pass with all 199 tooling checks. The
112 identical-image process records show Linux usually has one outstanding short
call; Apple has 3–5 and 4–7 arrivals within a nominal 2 ms period, with about 10 ms
p99 arrival lateness. This demonstrates a difference in delivered workloads,
not the cause of the reader's latency result. Existing parent traces already
separate admission, dispatch, worker and caller costs; their observer overhead
prevents treating them as untraced candidate timings.

The preceding c059 reader passes 19 downstream tests plus four loader/coexistence checks
per host. Linux and Apple each pass 287 installed plain tests, 288 TBB tests,
288 alternate-preloaded-TBB tests, and 288 TBB-free wheel tests. Bare scans and
Q6 examples pass. A separate Apple profile of 131,072 isolated short queries
validates against the protected parent image: 1,121 ms sampled running CPU versus
1,113 ms process CPU, with 2 ms missing stacks. Arithmetic has 8.5% self weight;
CV/mutex functions total about 36%. These are CPU samples, not blocked wall time
or an explanation for mixed p99. See the
[calibration and packaging checkpoint](../../arrow-execution-research/notes/quixote-latency-calibration-20261107.md).

**The plain executor meets both agreed restricted baselines on Linux and Apple.**
The new Apple Parquet confirmation validates 252 processes in two independent
seven-block series. Plain wins every pair against original/matched controls,
is 1.7–9.0% faster than page controls, uses 13–20% less CPU and improves both
short-query p99 measures. Its separate calibrated allocation proof is 7.3x below
the original page path, satisfying the approved memory-saving route. The earlier
Linux Parquet and both-host materialized-memory throughput gates remain valid
for the byte-identical owning images. Materialized output still needs 16/64 MiB;
the allocator metric excludes overhead, VM and observer storage.
Apple TBB Parquet CPU remains 8.6–26.5% above page controls. Broader shapes,
actual admission/ready-queue/cancellation latency and current writer performance
remain open; historical Q512 cases alone do not prove current admission pressure.
Engine code and defaults are unchanged. See the
[combined decision](../../arrow-execution-research/notes/quixote-owning-parquet-apple-20261107.md)
and [allocation scope](../../arrow-execution-research/notes/quixote-owning-heap-20261107.md).

**A same-image framing experiment confirms a useful Apple component improvement.**
Finishing page framing in the accepted I/O callback reduces M4 callbacks by 12.5%
without changing selected bytes or blocking-read count. In an independent
seven-block mixed-file repeat, plain throughput improves 11.1% and TBB 6.3%,
winning 7/7 pairs with lower CPU. All 184 timing processes validate; each host
passes 12 focused native and 12 fatal sanitizer checks plus both-mode public
probes. Warm Linux observations never enter this callback; its inactive-path
timings vary. M4 inactive-memory actual p99 remains adverse, and original Acero/
page acceptance is not renewed. Keep staged; the owning defaults are unchanged.
See the [discriminator and full decision](../../arrow-execution-research/notes/quixote-framing-crossover-20261106.md).

**The exact owning images now clear materialized-memory throughput/CPU/p99.**
Both independent seven-block series validate against ordinary Acero CPU5/6/7/8,
across isolated, mixed and saturated work: 504 processes, 96 comparisons, all
winning 7/7 pairs. Least favorable speed ratios are Linux plain 1.248 / TBB 1.212
and Apple plain 1.355 / TBB 1.320, with lower CPU and both short-query p99 measures.
Acero lacks comparable allocation accounting, so this proves no memory saving.
An identical-image control does not reproduce the earlier 11% dormant-memory CPU
loss; retain that adverse series without assigning a speculative cause. Rebuilding
and relinking the integrated checkout reproduces the measured Linux and Apple
query probes byte for byte. These results apply to those exact images; Apple
Parquet performance and comparable real-memory gates remain open.
See the [current memory confirmation](../../arrow-execution-research/notes/quixote-owning-memory-acero-20261106.md).

**The qualified private-source composition is integrated into the owning checkout.**
All 27 reviewed implementation/test/trace files match the qualified source hashes;
unrelated work and the newer research README are preserved. The 64 KiB required-
sum guard is now in the main suite with its implementation. Linux and native
Apple each pass 59 native/C and 58 fatal sanitizer checks from the integrated
source, using the fixed build directories. Both native SDKs and the separate
sanitizer SDKs are installed; the native downstream consumers are rebuilt and
tested. See
the [integration and live qualification](../../arrow-execution-research/notes/quixote-owning-integration-20261106.md).

**The integrated owning source has current Linux/Apple packages.** Both hosts
pass 287 installed plain-executor checks, 288 TBB checks, 288 with an alternate
preloaded TBB runtime and 288 for a TBB-free wheel, plus 19 relocated C++ consumer
checks and four loader/coexistence processes. Bare collect/stream queries load
no Arrow/Parquet/Thrift/Zstandard shared libraries. A 64 KiB required-sum guard
fails the old wheel and returns 122887 from current collect/stream after owner
shutdown. The corrected source mirror contains 320 members. These checks use
the actual owning Linux checkout and its native Apple mirror, with refreshed
consumer/wheel CMake configurations and isolated uv environments. Existing exact
controls remain preserved; renewed evidence selects package artifacts and
qualification records rather than whole generated trees. See the
[owning qualification](../../arrow-execution-research/notes/quixote-owning-integration-20261106.md)
and [prior package controls](../../arrow-execution-research/notes/quixote-owning-cached-packages-20261106.md).

**Linux original-Parquet throughput/CPU/p99 is confirmed.** The two independent
seven-block series validate all 252 processes and all 48 comparisons against
six isolated original/matched stock/page controls and three concurrent controls.
Every row wins 7/7 pairs. Least favorable speed ratios are 2.051 plain / 2.034
TBB; maximum CPU/query ratios are .529 / .551, with lower actual and scheduled
short-query p99. This qualifies only the required-uncompressed Linux workload;
real memory, broader shapes, cancellation/admission delay and Apple performance
remain open. See the [original-control confirmation](../../arrow-execution-research/notes/quixote-owning-parquet-acero-20261106.md).

**Original-work Parquet screening isolates the Apple gap.** Three blocks on
each host validate all 108 processes. Linux exceeds 2x throughput against every
original/matched stock/page control, with lower CPU and both p99 measures. Apple
is at least 1.520x faster than stock, but only 1.025–1.108x faster than page
controls; TBB uses 1.082–1.270x CPU there. This is a screen, not the required two
seven-block series. A narrowly scoped I/O framing trial passes real progress,
cancellation/error and existing reader/corpus checks on both hosts, but its
144-process screen loses up to 12% Linux file throughput with 7–13% more CPU.
Reject it: the exact qualified cached-read sources, reader archives and probes
are restored on both hosts, and fresh public probe checks pass. The required
Linux seven-block original-control confirmations now pass in both independent
orders; see their [full scope](../../arrow-execution-research/notes/quixote-owning-parquet-acero-20261106.md). See the [composition study](../../arrow-execution-research/notes/quixote-cached-framing-20261106.md).

**Bounded available reads are ported into the owning snapshot.** Warm Linux
reads can complete on CPU without an I/O-pool handoff, sharing a 512 KiB allowance
per invocation and yielding to other ready queries. Both hosts pass 59 native/C
and 58 fatal sanitizer checks. New cancellation cases first exposed an extra
cached-column read after cancellation; the corrected path stops, drains and retries.
Linux also passes sixteen admission cases in each configuration, and independent
captures show identical transferred bytes. Seven blocks confirm Linux file
throughput gains of 40–83% plain / 52–66% TBB, winning every pair against the
owning reduction parent with lower CPU and better file-query tails. Apple stays
near parity. Keep staged: Linux isolated-memory TBB CPU rises 11%, plain mixed
scheduled p99 rises 12%, and Apple retains TBB tail losses. Original Parquet Acero/page
acceptance and wheel qualification are not renewed. See the
[port and confirmation](../../arrow-execution-research/notes/quixote-owning-cached-20261106.md).

**Specialized integer reduction is staged in the owning snapshot.** Required
int64 predicate/add/sum queries now use scalar/AVX2/NEON reductions without a
selection buffer. Linux and native Apple each pass 59 native/C checks and 58
fatal sanitizer checks; 64 KiB collect/stream cases that failed on each parent
now pass. All 192 screen/repeat processes validate, but mixed-query CPU and tail
losses prevent performance acceptance. Calibrated profiles confirm the new leaf
runs and reduces computation; file syscalls and TBB idle work remain substantial.
This increment renews no wheel or original Acero/page acceptance claim. See the
[qualification and performance decision](../../arrow-execution-research/notes/quixote-owning-reduce-20261106.md).

**Filtered collection is ported into the owning core and passes Linux/M4 checks.**
The context-owned collector, coalesced output and masked scalar/AVX2/NEON
projection now live in private core sources. A 64 KiB sparse collection that
exhausted the parent returns 9/8/7 through the native and installed Python APIs.
Each host passes 50 native/C checks, 50 fatal sanitizer checks, 19 downstream SDK
tests plus four loader/coexistence processes, and installed Python suites with
plain/TBB/alternative-TBB runtimes. The port keeps the owning admission,
cancellation and scanner policies.

Two independent seven-block orders confirm saturated-memory throughput gains
of 40–63% over the owning parent, winning every pair with lower CPU on both
hosts. They also reproduce a Linux TBB tail regression: paired actual p99 ratios
are 7.51–8.04x and scheduled ratios 6.08–6.68x. The inactive Parquet throughput/
CPU reversals from the initial screen do not repeat, but its tail samples remain
unstable. Performance acceptance stays open. Research remains ahead on concurrent shapes; the original
Acero/page gates remain open. See the
[port and qualification](../../arrow-execution-research/notes/quixote-owning-filtered-collect-20261106.md).

A staged follow-up locates observed millisecond stalls in full-Q admission.
Prepared collector bounds remove those stalls but expose CPU-ready waiting;
an explicit runnable-query composition improves Linux saturated-memory
throughput by 15–17% over the preceding owning collector in seven blocks, with
lower CPU and short-query p99. The subsequent six-case seven-block confirmation
retains memory gains but misses the cost gate: isolated TBB CPU rises 6–8%,
plain mixed-file CPU rises 5%, and saturated-file tails reverse sharply.
All 51 native/C checks, 50 fatal sanitizer checks and five additional contracts
per configuration pass. The change stays staged. Apple, package and original performance gates
remain open. See the [admission and scheduling evidence](../../arrow-execution-research/notes/quixote-owning-tail-20261106.md).

The subsequent CPU-cost study separates the frozen reservation and queue images.
Registered-thread profiles place most of the excess sampled time in unchanged
AVX2 kernels, while scheduling samples fall; placement diagnostics show that the
cost varies with the CPU mask. Neither establishes a kernel defect. A bounded
worker-local CPU continuation passes 51 native/C and 59 sanitizer checks, plus
nine native continuation contracts, but its seven-block confirmation worsens
plain mixed-file CPU by 12% and mixed-memory actual p99 by 55%. Reject it and
restore the preceding staged source and exact native/sanitizer archive identities.
The restored probe and 11 focused checks pass. Next audit the existing certified
Parquet scalar-reduction grant for the owning pipeline. See the
[cost study and rejected experiment](../../arrow-execution-research/notes/quixote-owning-cost-20261106.md).

The certified Parquet scalar-reduction grant is now ported into that staged
owning pipeline. Both old blocked-read guards fail progress; the port passes
51 native/C and 50 fatal sanitizer tests, plus 16 additional reader cases per
configuration. Four deliberate under-bound checks produce the exact real-PMR
Internal error; restoration reproduces the qualified probe and ten archive pairs.
All 252 seven-block processes validate against both preceding owning images.
Saturated-file actual p99 falls about 95% versus the immediate parent on both
backends, with throughput gains of 6% plain / 11% TBB. Mixed-file TBB CPU still
rises 7% there and 6% versus the earlier owning collector; plain saturated CPU
also misses the earlier collector's cost gate. Keep the port staged and profile
those costs before further scheduling changes. Apple, Python/package and
original Acero/page gates remain open. See the
[owning Parquet evidence](../../arrow-execution-research/notes/quixote-owning-parquet-20261106.md).

A calibrated mixed-file profile does not isolate the remaining CPU regression.
An I/O-framing experiment then removes the page-header CPU round trip while
preserving observed read counts/sizes. It passes 28 focused checks per native/
sanitizer configuration, including parked-CPU progress, cancellation and I/O
failure. Its 72-process repeat improves TBB mixed throughput 16%, but plain mixed
CPU rises 11% and saturated-file p99 worsens on both backends. Reject it and
restore the exact prepared-reader probe and ten native/sanitizer archive pairs.
Next audit the existing specialized predicate/add/sum reduction for a coherent
owning port. See the [profiles and framing study](../../arrow-execution-research/notes/quixote-owning-framing-20261106.md).

The preceding 24-process Linux diagnostic put the unmodified owning engine at
49–66% of research throughput. Its inventory counted 19 modified internal files
but omitted two research-only headers and five compiled experimental translation
units. That comparison motivates coherent algorithm ports; research results do
not qualify the owning library. Measure the exact owning artifacts after each
port while preserving cancellation semantics.

**The owning Linux SDK is relocated and qualified.** All 19 downstream consumer
tests and four direct loader/coexistence checks pass, as do the existing query
probe's literal/order/null/concurrency/failure checks against the installed
archives. A consumer-fixture module-scan setting was bypassing ccache; a real
pre-fix rebuild rejects six compiles, while the fixed warm rebuild records six
direct hits, zero misses/rejections and five passing core checks. All 23 consumer/
probe images remain byte-identical. Five capsules preserve about 42.7 MiB of
selected evidence; task-owned source/builds are removed. No engine algorithm
changes or historical retirement occur. Linux TBB-free-wheel qualification and
original performance gates remain open. See the
[SDK and composition study](../../arrow-execution-research/notes/quixote-owning-sdk-linux-20261106.md).

**The TBB-free owning Apple wheel is qualified.** All 285 Python checks pass,
including explicit TBB rejection, with no exclusions or skips. Q6 returns
19.0000. Installed-extension identity and file collect/stream progress pass
alongside PyArrow and in a bare uv environment. The bare process loads no
Arrow/Parquet/Thrift/Zstandard/TBB shared library. The new verifier first rejects
the exact older TBB-enabled wheel, then accepts the candidate. Three capsules
retain about 3.91 MiB of selected evidence; temporary builds and both environments
are removed after verification. The source base and old wheel reuse existing
capsules. No engine source or query timing changes. Linux TBB-free-wheel
qualification and original performance gates remain open. See the
[plain-wheel qualification](../../arrow-execution-research/notes/quixote-owning-wheel-plain-apple-20261106.md).

**The owning Apple SDK is relocated and qualified.** All 19 existing downstream
consumer tests pass against one relocated installation: core-only, standalone
Parquet and the Arrow/TBB components. Four additional processes pass with an
alternative preloaded TBB or actual library tracing. Standalone Parquet loads no
Arrow/Parquet/Thrift/Zstandard/TBB shared library; the host-Parquet-first reader
and writer round trip also passes. The source base and common dependencies reuse
existing evidence; the new SDK/consumer capsules total about 18.1 MiB. Temporary
builds, source and transports are removed after central verification. No engine
change, new timing or repeated sanitizer matrix is added. The Linux owning SDK
and separate Apple TBB-free wheel are qualified above; original performance
gates remain open.
See the [SDK qualification](../../arrow-execution-research/notes/quixote-owning-sdk-apple-20261106.md).

**Bounded recycling does not rescue segmented page reads.** A one-spare cursor
passes 27 native and 27 fatal sanitizer checks on each host, including retained/
exported leases, growing headers, budget failure and prompt column-end release.
It reduces fragmented payload allocations from 512 to 192 per scan, but still
requests 1.75x the contiguous reader's bytes and retains its higher payload peak.
All 112 real-read timing processes validate against exact prior controls:
Linux improves over naive fragments but remains 35–39% below the original
throughput; M4 is near parity. Keep this policy out of ColumnReader. The engine
and original acceptance gates remain unchanged. See the
[study](../../arrow-execution-research/notes/quixote-page-recycle-20261106.md).

**Segmented page reads need a different allocation policy.** The immutable
prefix/tail component passes its 12 native/sanitizer contracts on each host.
A real-file mechanism adds 13 native and 13 fatal sanitizer checks per host,
including calibrated allocation observation. Its 84-process timing screen
rejects the current policy: Linux throughput roughly halves and CPU roughly
doubles. M4 gains 7–11% with one worker but has no convincing four-worker gain.
Separate observations show 4x payload allocations, 5.44x cumulative allocated
bytes and a 66% higher single-worker payload peak. Existing in-place reuse is
lost when each new tail is allocated. Keep the prototype out of ColumnReader;
any further version needs bounded backing-buffer reuse and new measurements.
The engine and original performance gates are unchanged. See the
[mechanism study](../../arrow-execution-research/notes/quixote-page-fragment-costs-20261106.md).

**Moving the pool notification outside its queue lock is not adopted.** The
isolated change passes 18 native and 18 fatal ASan/UBSan checks per host, plus
public query-probe checks with queued/borrowed I/O. A 72-process mixed screen
keeps the original image and an unchanged-parent relink: M4 Parquet gains only
1–2%, Linux is near parity or slower, and some actual short-query tails worsen.
The pure-memory TBB path is an inactive control. No engine source changes or
additional package matrix follow this result. Selected evidence is about
15 MiB; duplicate memory-screen images reference the identical file-screen
payloads. See the
[study](../../arrow-execution-research/notes/quixote-pool-notify-unlock-20261106.md).

**The owning Apple Python wheel is qualified.** One native ARM64/CPython 3.14
TBB-enabled wheel passes 284 plain-pool, 285 TBB and 285 alternative-preloaded-TBB
Python checks on M4, with actual extension/wheel identity and loaded libraries
verified. The Q6 example returns 19.0000. A bare uv environment runs file collect
and stream with both backends and neither PyArrow nor Polars installed, loading
no Arrow/Parquet/Thrift/Zstandard shared library. The same source base is reused;
five new capsules/63 outer members total about 4 MiB. The temporary build and
both environments are removed. This qualifies the TBB-enabled host wheel;
the separate TBB-free wheel and relocated owning Apple SDK/adapter are qualified
above. Original performance acceptance remains open. See the
[wheel qualification](../../arrow-execution-research/notes/quixote-owning-wheel-apple-20261106.md).

**The owning checkout now passes native Apple qualification.** Its exact
cancellation-aware runtime/scanner and bounded nullable writer pass all 44 native
and 44 fatal ASan/UBSan checks on M4, with real C/consumer entry points and
plain/TBB cancellation between column reads. Calibration executions confirm
actual LLVM 21/TBB loading; the standalone corpus executable loads no Arrow.
Native and sanitizer builds reuse one SDK build directory, removed after verified
capture. Seventy-two ordinary passing-test capsules are retired; the selected
source/image/result evidence occupies about 63.3 MiB. Existing research controls
and the twelve protected owning inputs are unchanged. This qualifies native
correctness; the separate wheel study adds installed Python coverage. Original
performance gates remain open.
See the [qualification](../../arrow-execution-research/notes/quixote-owning-apple-20261106.md).

**CPU submission outside the runtime mutex remains staged.** Both hosts record
28 native and 28 fatal sanitizer checks, including submission lifetime,
cancellation, rejection/throw and foreign error cleanup. The 216-process initial
screen gains 11–12% on M4 plain-pool Parquet, but Linux includes adverse CPU/tail
results and substantial original-versus-relinked-parent variation. A focused
Linux profile reverses the TBB loss and attributes most sampled CPU to read
syscalls; it does not establish a stable regression cause or qualify a gain.
An independent 42-process, seven-block Linux mixed-file repeat puts TBB near
parity, but plain loses 5.5% throughput with 6% more CPU against the untouched
original, winning only two of seven pairs. Investigate that submission/read
interaction before another scheduler change. Only a replacement runtime object
is linked; production, original
archives and performance gates stay unchanged. No SDK/wheel matrix was added.
Selected evidence occupies 16.75 MiB; both hosts' temporary sidecar builds are
removed after verification, with historical evidence untouched.
See the [study](../../arrow-execution-research/notes/quixote-submit-unlock-20261106.md).

**The Linux submission follow-up transfers the same bytes.** Three exact-image
traces validate equal read bytes with no errors/short reads; 21 additional calls
in the candidate come from bounded range splitting. Full mixed-work resource
checks show strong placement sensitivity in all images. Installed pidstat finds
five busy threads and frequent cross-L3 moves in every image, without isolating
the candidate's slowdown. Keep it staged and investigate context/read locality;
original placement and acceptance gates remain unchanged. No build, observer
library or SDK/wheel matrix was added. A reusable pidstat report CLI passes five
behavioral checks and rejects a transition-count mutation; it reproduces the
actual recorded worker totals. See the
[follow-up](../../arrow-execution-research/notes/quixote-submit-read-dispatch-20261106.md).

**Existing traces expose the M4 read-to-CPU handoff boundary.** The replay tool
now separates CPU invocations by query generation/context, excluding cancelled
entries and distinguishing I/O producers from CPU workers. All 39 replay checks
pass, with two detected mutations. Four existing Linux/M4 parent traces replay
all 872 queries per case: long contexts change worker on 78–80% of CPU resumptions.
M4 has 190,464 I/O-to-CPU transitions per backend, with only 16 plain / 3 TBB on
the same thread. Pending reads alone block roughly 67.6% of runtime handoff checks;
removing that guard remains unsafe, and counts predict no speedup. Read the prior
shared-carrier failures before another prototype. No engine build or timed query
was added; restored CSV duplicates are verified and pruned one at a time. See the
[analysis](../../arrow-execution-research/notes/quixote-context-workers-20261106.md).
Selected evidence is about 1.35 MiB and references the existing raw archives.

**Reusing an aliased predicate load helps the M4 leaf, not query throughput.**
New left/right alias, equality, signed-extreme and protected-tail guards pass on
native/portable leaves and fatal sanitizers on Linux/M4. The M4 loop uses two
paired loads per four rows instead of three. Its primitive screen gains roughly
5–8%, but 108 original/matched-parent/candidate query measurements establish no
useful engine gain and retain adverse tails. Keep the prototype staged and the
production path unchanged. The experiment links only a replacement leaf object
against unchanged engine archives; no SDK/wheel matrix was run. See the
[study](../../arrow-execution-research/notes/quixote-reduction-alias-20261106.md).

**Native-page read layout does not justify a reader change.** A small standalone
probe passes 15 native and 15 fatal sanitizer checks per host and validates 168
warm-read measurements across Linux/M4. Matching destination and file offsets
modulo M4's 16 KiB page size gains 4–5% for intermediate ranges but loses about
2% for 16 KiB reads; page alignment alone has no consistent gain. Keep the
current reader and whole-query gates unchanged. No package matrix was run;
the [study](../../arrow-execution-research/notes/quixote-read-layout-20261106.md)
retains the small source/image/result bundles.

**Bounded nullable writing is integrated.** The private writer now feeds delta
blocks from immutable input slices without staging an entire decoded nullable
page. Small-budget native/Python cases cover int64/Date32, offsets, fragments,
uncompressed/Zstd output and independent/native readback. The owning checkout
passes all 44 native and 44 fatal ASan/UBSan checks; its fresh installed Linux
wheel passes 284 plain-pool and 285 TBB Python checks. A composition using the
qualified normal research runtime passes the full installed SDK/wheel matrix
on both Linux and M4: 144 verified artifact files and 286 Python checks in each
Parquet plain/TBB/preloaded-TBB configuration per host. Those package results
cover the normal research runtime. The owning checkout's separate runtime edits
now have separate native and TBB-enabled Apple-wheel qualification recorded
above; these remain distinct from the normal research runtime's package matrix.
The eight original development artifacts and four pre-existing source edits
retain their hashes. Plain remains default, and original Acero/mixed-tail
performance acceptance remains open.

Package qualification also found and fixed an unconditional research-probe CMake
registration. The installation harness now retires ordinary passing-test image
payloads while retaining SDK consumers, fixtures, calibration/control images and
all hashes/results. Its real CTest regression and all 158 tooling checks pass
on Linux; M4 passes 153 with five Linux-only skips. Temporary package builds and
environments are removed after verified capture. See the
[integration study](../../arrow-execution-research/notes/quixote-writer-bounded-installed-20261106.md).

**Bounded writer component qualified on M4.** All eight recorded checks pass:
plain/TBB full writer suites and native/portable selectors, in native and fatal
ASan/UBSan builds. The full-page control fails the 128 KiB nullable-page budget
fixture; the bounded writer passes, with a separate 256 KiB Zstd budget. The
linked writer uses the NEON selector, and the loader confirms the qualified
LLVM 21 ASan runtime. Explicit casts fix a Clang-only fixture compilation error;
the focused Linux full writer rerun passes. Original engine artifacts and prior
component sources are restored. This is staged component qualification; Apple
packages, original Acero acceptance and the Linux TBB tail issue remain open.
An isolated 72-process Apple writer screen keeps ramp throughput/CPU within
about 1–2%. A required-noise wall-time loss reverses in a 21-process repeat;
that variable case establishes neither a gain nor a unique cause.
See the [study](../../arrow-execution-research/notes/quixote-writer-bounded-apple-20261106.md).

**Configured and actual writer workers differ.** A new 48-process Linux screen
keeps exact original/bounded images, data, four contexts and placement while
changing the configured CPU count from four to three. Plain required throughput
improves about 17% with about 20% less CPU; TBB CPU stays nearly unchanged.
Actual executor calibration shows three workers for both TBB arena sizes on
four allowed CPUs, but three/four respectively on five CPUs. Native M4 detects
ten and reaches three/four/five for those arena limits, with actual TBB loading
verified. The earlier fifth-CPU study therefore also changed available TBB
workers; it did not isolate hardware headroom at fixed physical TBB concurrency.
The design/instructions now distinguish arena/task bounds from actual workers.
Keep defaults and global TBB controls unchanged. These are resource-sizing
diagnostics, not original performance acceptance. See the
[study](../../arrow-execution-research/notes/quixote-writer-worker-budget-20261106.md).

**Caller-cost diagnosis on Linux.** A caller-only observer distinguishes CPU,
runnable waiting and remaining wall time, after real busy/contention/sleep
calibration and fatal ASan/UBSan checks. The shared runner validates and reports
its counters; all 157 tooling checks pass. Three matrices validate 120 processes
and 15,360 short sums. Median observer CPU changes stay within 1.4% in its
repeat, but p99 still moves. Giving four runtime workers a fifth physical CPU
reduces plain-pool actual p99 in this diagnostic while raising TBB CPU by
31–33% without a throughput gain. Fresh calibrated profiles place most of that
extra CPU in TBB backoff/yield, with query-task CPU nearly unchanged. This
narrows the CPU-efficiency investigation; it neither resolves the original
tail regressions nor changes a production policy. Defaults and original
controls remain unchanged. See the
[study](../../arrow-execution-research/notes/quixote-writer-caller-cost-20261106.md).

Experiments now use the [shared runner](experiments.md): explicit TOML paths and
recipes, recorded builds/checks, paired query measurements, replay and verified
archive/prune commands. Each measured image is now captured in a verified
compressed capsule before timing; `$output` binds checks to their current run.
The current qualified normal-runtime reader passes all 278 Python checks in each
Parquet plain/TBB/preload configuration on Linux/M4. The tooling suite passes 157
checks on Linux; the earlier M4 run passes 142, with five Linux-only checks skipped there. Writer
probes can now declare their elapsed-time field for shared measurement/replay.
The archive runner now rejects directory captures containing CMake/Ninja build
markers or Python environments before creating an archive, while explicitly
selected flags and executables remain recoverable. This enforces the existing
generated-tree policy; it does not impose an aggregate archive quota. Full sanitizer
qualification now builds, tests, freezes and prunes one executable at a time,
reserving link headroom before every target. An all-target run had temporarily
exceeded the build budget; the bounded Linux rerun's largest recorded post-link
footprint is 71.5 GiB with 185 GiB free. The current baseline passes all 115
sanitizer checks across 79 executable targets on each host through this workflow.

Timeout handling lets Ninja stop its separate compiler job groups, then kills remaining
group members even when the wrapper exits first. Real lock tests for Ninja and
a silent SIGTERM-ignoring child pass on both hosts. Pinned inputs
are now enforced for build/check and each qualification phase too. Six new
tests reproduce commands running with changed or missing pinned files; those
commands now stop before execution.
The runner's `report` command revalidates a matrix
once and produces all variants against a selected control as JSON and Markdown,
including paired wins, CPU, tails and held bytes. It has replayed the 504 saved
tiled-projection records against both original and matched controls; this adds
no engine-performance acceptance. Measurement variants can append
opt-in flags while preserving the old control commands and one shared recipe.
Explicit seed and block overrides reuse a screen for independent confirmations;
replay checks both. Additional installation checks now go into qualification
output, so one experiment cannot leave its tests in the next source snapshot.
The runner's
`qualify` action waits for a successful build before checking its executables;
an unexpected build failure prevents checks even when older artifacts exist.
Selected-file
recovery verifies contents, preserves executable permissions and checks all
destinations before replacement. Replay permits unequal held capacities only when
both compared variants declare exact expected counters. Cleanup rejects
selections containing its active workspace lock, and snapshot qualification
uses the snapshot's probe script.
Native diagnostic builds,
positive/negative cancellation guards and real Parquet smoke runs pass on Linux
and M4. This replaces the latest ad hoc diagnostic driver; it adds no engine
dependency and does not establish a performance gain.

## Current implementation

Quixote has standalone int64/boolean/Date32/decimal128 scan/filter/project, scalar and grouped sum/count,
streaming/collection, a private numeric Parquet reader and writer, C++ APIs and
lazy Python queries with Arrow C interchange. Exact TPC-H Q6 now runs over ordinary
wide Parquet files through installed C++ and Python APIs. Joins, strings, ordering
and the remaining TPC-H plans are still outside the current numeric goal.

| Scope | State | Tracking |
| --- | --- | --- |
| Runtime, budgets, C/C++/Python APIs | Implemented and qualified | #f6kn complete |
| Plain/TBB contexts and coordinated Parquet CPU/I/O | Implemented; broader performance acceptance open | #532v, #n7jr |
| Standalone numeric Parquet, private Thrift and static Zstd | Linux corpus and downstream closure qualified | #ynrq complete |
| Numeric grouping and bounded Parquet writing | Native/Python semantics and external-reader round trips qualified | #fax2 complete |
| Exact decimal Q6 | Ordinary wide files, exact Arrow results and installed examples qualified on Linux/M4 | #n5xc |
| Parallel compressed writer performance | Implemented; required Zstd, TBB CPU and mixed tails still need work | #c2vs |
| Native Apple correctness and embedding | Qualified on M4; broader performance work remains | #qmk1 |
| Intermittent Acero scalar-control crash | Unresolved; later passing runs are not a fix | #mpp9 |

Only query/interchange contracts are public. Internal Arrow-like data structures,
mutable interfaces and ownership layouts may change, while published storage
lifetimes, accounting, ordering and failure semantics remain intact. See the
[engine design](design/engine.md) and [AGENTS.md](../AGENTS.md).

## Current investigation

**A capacity-bounded selector brings nullable writing close to the original.**
It fills output blocks directly, returns rows consumed and avoids rewriting
prepared definition bits. Linux native/portable and fatal selector checks plus
plain/TBB writer checks pass. The 72-process isolated screen and two seven-block
mixed series validate all 240 processes and 21504 short results. Throughput/CPU
stay close, but TBB actual-p99 paired ratios reverse and absolute medians rise
in both series; keep acceptance open. The selector and full writer pass native
Apple and fatal checks, with NEON code generation and the actual sanitizer
runtime verified. Installed composition and repository integration are recorded
above; original Acero acceptance remains open. Original control artifacts are
unchanged. See the
[study](../../arrow-execution-research/notes/quixote-writer-block-selector-20261105.md).

**The two initial streamed-writer prototypes were rejected.** A producer feeds the
existing delta blocks from immutable batch slices without a full decoded-page
buffer. The original writer fails the new 128 KiB uncompressed budget check;
the prototype passes it, including fragmented/offset input. Zstd still fails
at 128 KiB and is checked separately at 256 KiB. Native and fatal writer suites
pass for two revisions. A profile finds 8.3% candidate CPU in the byte bitmap
pass; a 64-bit refinement still loses 6–7% nullable throughput in the isolated
screen. All 144 pure processes validate, but neither version is adopted. No
mixed, Apple or wheel campaign was run. Original production artifacts remain
unchanged. See the [study](../../arrow-execution-research/notes/quixote-writer-stream-values-20261105.md).

**A wall-time encoding budget is not adopted.** Calibrated profiles confirm the
required input-copy cost disappears, while encoding and kernel/locking CPU
remain substantial. Two 50 us private encoder trials pass focused native and
fatal writer checks. All 264 timed processes and 15360 mixed short results
validate. The direct-page refinement gains 31% required plain mixed throughput
with 29% less CPU in a seven-block repeat, but nullable plain loses 6% throughput
and scheduled p99 rises 2.125x after an earlier 1.121x loss. Original and relinked
controls and adverse elapsed stalls remain in the records. Keep one-page default
behavior and reduce per-page work before another quantum policy. The existing
development/sanitizer registrations are restored, six final passing-test images
are retired with records, and all eight original native artifacts match exactly.
No Apple campaign, new wheel or original Acero acceptance is claimed. See the
[study](../../arrow-execution-research/notes/quixote-writer-time-budget-20261105.md).
The [verified evidence index](../../arrow-execution-research/results/quixote-writer-time-budget-20261105/manifest.json)
binds the prototype sources, raw receipts and exact measured-image recovery maps.
Fresh replay validates all four matrices without rerunning their workloads.

**Writer traces now distinguish admission, worker and caller delay.** An isolated
benchmark entry point reuses the existing optional recorder; eight native trace
contracts, 36 replay checks and final plain/TBB integration smoke replays pass.
All 30 observer processes and 3840 short results validate. Query-only admission
p99 is 2–6 us; complete nullable/plain traces show one CPU task per short query
and 13–16 us submit-to-worker p99. Larger tails occur at other boundaries too.
Full recording adds 26–34% CPU and changes p99 materially, so these captures
do not explain the earlier pure-run regressions or justify a scheduling policy.
All six native libraries and both original writer probes restore byte-for-byte;
the shared mixed main retains its original hash. Raw traces are compressed and
verified before pruning their temporary copies; no historical canonical artifact
is deleted. This is Linux diagnostic work, with no new package or Apple gate.
See the [study](../../arrow-execution-research/notes/quixote-writer-caller-trace-20261105.md).

**The writer now borrows contiguous required integer pages.** The immutable input
lease replaces full-page staging for int64/Date32 pages contained in one slice.
A 256 KiB decoded page now writes within a 128 KiB working budget; the previous
writer fails this case. Native and installed Python checks verify the unchanged
input and independent readback. Four focused Linux native checks, both fatal
writer sanitizer suites and the installed combined-TBB wheel pass (277 TBB,
276 plain checks with one TBB-absent assertion excluded). The M4 component passes
six native and six fatal sanitizer checks against matching staged headers/core;
the full owning-checkout Apple build/package gate remains open. Its fourteen
parent archive/probe identities stay unchanged.

Required-page isolated throughput improves 12–26% on Linux and 12–29% on M4
against the prior adaptive writer. All 176 timed processes and 10,240 mixed short
results validate. The Linux mixed screen and seven-block repeat retain tail
losses: nullable plain scheduled p99 rises 20% and nullable TBB actual p99 rises
40% in the repeat. This candidate is not performance-accepted. The earlier
elapsed stalls remain unexplained. See the
[study](../../arrow-execution-research/notes/quixote-writer-borrowed-pages-20261105.md).
Only small selected evidence is added; eighteen passing-test executables are
retired under the approved policy. Historical archive retirement still awaits a
decision; the original Acero gates remain unchanged.

**The owning checkout now has an adaptive writer candidate.** It combines native
int64 compaction with the current delta encoder and reuses two value buffers.
PLAIN/delta/all-null transitions, exact footer encodings and external/native
readback pass. The initial composition passes all 44 Linux fatal-sanitizer checks;
the buffer correction passes both fatal writer suites and all four relevant
native tests. The final installed combined-TBB wheel passes 273 Python checks
with TBB and 272 with the plain pool, excluding the one TBB-absent-build assertion.
All 120 timed processes validate against the actual default PLAIN writer and
the first composition. Compressible ramp cases gain 7.5–20.8x, with smaller files
and lower CPU; random-data elapsed losses remain. The correction also has a
12.5% median CPU loss on four-worker plain required writes versus the first
composition. Keep the implementation pending; no mixed performance, matched
Arrow writer, Apple or independent confirmation gate is claimed. Next separate
CPU work from the observed elapsed stalls before another larger matrix. See the
[composition study](../../arrow-execution-research/notes/quixote-writer-compose-20261105.md).
Only current source builds are changed; earlier frozen controls remain.
Its [verified evidence](../../arrow-execution-research/results/quixote-writer-compose-20261105/manifest.json)
occupies 29.97 MiB. Passing test executables and verified transport duplicates
are retired; no whole build or environment is archived.

**Nullable SIMD preparation substantially improves the packed writer.** Native
AVX2/NEON compaction passes offset/tail/canary guards and real plain/TBB writer
suites on Linux/M4, including fatal sanitizers and external Arrow readback.
The initial whole-write screen reaches 1.282/1.278x Linux plain/TBB nullable
throughput and 1.581/1.565x M4, with unchanged file sizes and lower CPU.
Required inactive-path cases stay near parity. All 172 timed processes and
12,800 timed short-query results validate. Initial Linux mixed-tail losses
reverse in a targeted seven-block repeat; both records remain. M4's original
32-write nullable case ends before all short arrivals in the faster version;
the added 128-write cases retain complete overlap. Keep this candidate staged:
full independent confirmations, production composition and package gates remain.
That earlier study leaves the default writer, reader, executor and public API unchanged. See the
[study](../../arrow-execution-research/notes/quixote-writer-prepare-20261105.md).
The full study occupies 25.84 MiB. Thirty-two routine passing-test executables
are retired with source, flags, hashes and receipts retained; measured and
corruption-control images remain. No whole build or environment is archived.

**Mapped kernel copies are rejected as a reader backend.** Native M4 shared-map
guards pass 128 native and 128 fatal sanitizer cases; private mappings fail
completed-write visibility, and raw shared mapped memcpy faults on truncation.
All 252 copy measurements validate. Repeated-range aligned gains reverse when
cycling through 64 ranges: Mach loses all seven pairs in every size/alignment
case, with speed ratios 0.428–0.891. No engine integration or full query matrix
is justified. Existing parent probes and protected root edits remain unchanged.
Selected raw records and already-created small capsules are verified centrally;
no bulk build archive is added. See the
[study](../../arrow-execution-research/notes/quixote-guarded-copy-20261105.md).

**Skipping empty SIMD reduction groups is rejected.** Eight native and eight
fatal sanitizer checks pass per host, with public probes in both I/O modes.
All 168 kernel measurements validate. M4 empty/sparse cases improve, but
dense/alternating CPU rises 17% and irregular CPU rises 32%; clustered gains
are only 1–2% across hosts. Both ordinary parent probes restore byte-for-byte.
No full query matrix or package/performance acceptance is claimed. See the
[reproducer](../benchmarks/experiments/reduction_empty/README.md) and
[evidence](../../arrow-execution-research/notes/quixote-reduction-empty-20261105.md).

**Task-phase traces confirm the reservation effect and separate the remaining delays.**
All 64 observer processes and 32 exact-receipt trace replays validate on Linux/M4,
with no dropped events. Saturated median long admission falls from milliseconds
to microseconds with the certificate; mixed admission is already in microseconds.
Collection publication/wakeup, ready dispatch and full worker CPU/non-CPU spans
are measured separately. Recording materially perturbs results, so none of these
single-block observations replaces acceptance. Fresh calibrated/native profiles
show Linux cached-read CPU and substantial M4 TBB arena/yield costs. Both ordinary
parent probes restore byte-for-byte; no production policy or package gate changes.
See the [study](../benchmarks/experiments/reservation_delays/README.md) and
[evidence note](../../arrow-execution-research/notes/quixote-reservation-delays-20261105.md).
Live builds are about 17.3 GiB. With explicit user approval, 399 archived
executables from complete passing CTest suites are retired, reclaiming 6.24 GiB;
source, flags, logs and image manifests remain. Benchmark, failure, calibration,
control, SDK and wheel artifacts are retained. The bounded runner now retires
routine image capsules only after the entire suite succeeds, preserving resume
evidence for incomplete suites and explicitly retained calibration targets.
All six M4 capsules are verified centrally. These changes control future growth;
the research results still occupy about 488 GiB after retirement.

**A conditional reservation wake does not resolve the measured latency gaps.**
The follow-up skips the preparation-time scheduler pass when no query is queued
for admission. A new two-worker guard proves that an already queued short query
must still start before the preparing callback returns; actually deleting that
wake fails both executors on Linux/M4. The conditional version passes 18 focused
native and 18 fatal sanitizer checks per host, plus public C++ probe checks.
All 216 paired-screen processes validate, but M4 throughput is nearly unchanged
from the reservation parent. Linux plain mixed scheduled p99 rises 5.264x;
M4 memory actual tails also retain losses. The page-source throughput target
and TBB CPU cost remain unresolved. Reject this optimization, preserve its
guard/results, and restore the qualified reservation parent. This does not renew
full-suite/package/Python qualification or establish a cause for noisy tails.
See the [experiment](../benchmarks/experiments/reservation_wake/README.md) and
[evidence note](../../arrow-execution-research/notes/quixote-reservation-wake-20261105.md).

**Certified Parquet reservations improve admission; mixed latency blocks adoption.**
A private bound covers uncompressed scalar scans' overlapping input leases,
decode/scratch storage and finalization. Unknown, compressed, grouped and escaping
output paths retain their original query reservations. Q and held-result failure
checks are unchanged. A real blocked-file query at Q=R=64 MiB now permits a
48 MiB short query to finish before I/O release; compressed input does not.

Both original guards fail as intended. Linux and M4 each pass 131 native and
131 fatal ASan/UBSan checks across 81 targets, four actual under-bound PMR checks,
public C++ probes and real loader checks. Positive probes rebuild identically
after the mutation is removed. All 216 screen processes validate. M4 saturated
plain/TBB throughput improves 15.7%/14.2% over the exact parent, with 6.9%/8.6%
less CPU. Isolated work stays near parity. Mixed actual p99 still loses 58.5% on
Linux plain and 22.6% on M4 TBB; every M4 TBB pair loses. Inactive memory timings
also vary materially. Held capacities match; no peak-memory saving follows.

Keep this qualified experiment staged. Mixed latency, original legacy controls,
independent confirmations and fresh installed/Python gates remain. The normal
parent's prior qualification and memory acceptance remain separate evidence.
The [prepared-reservation contract](design/engine.md#resource-limits-and-completion)
permits only allocator-enforced bounds, never guesses. See the
[study](../../arrow-execution-research/notes/quixote-parquet-reservations-20261105.md)
and [recipes](../benchmarks/experiments/parquet_reservations/README.md).

**The non-null materialized-memory comparison passes; Parquet remains open.**
One coherent normal-runtime reader snapshot now passes 115 native and 115 fatal
ASan/UBSan checks across 79 targets per suite on Linux and native M4. Fresh
relocated C++ consumers, SDKs and reader wheels pass, including 278 Python checks
in each plain/TBB/preloaded-TBB configuration. All 144 qualified package artifacts
per host verify before temporary installation trees are removed.

Two independent seven-block series compare both executors with ordinary Acero
CPU5/6/7/8 in isolated, mixed and saturated materialized-memory cases. All 504
processes validate; every throughput comparison wins 7/7 pairs per series.
The least favorable median speed ratios across all cases, controls and series
are Linux plain/TBB 1.310/1.255x and M4 1.355/1.323x. Every median CPU/query and
actual/scheduled short-query p99 comparison favors Quixote. Acero's unavailable
allocation ledger establishes no peak-memory saving.

This confirms the non-null materialized-memory throughput/CPU/p99 portion of the
goal. General nullable performance, admission/ready delays, cancellation latency,
Parquet and writer acceptance remain open; plain stays default. Exact sources,
images, commands, dependencies and raw evidence recover from verified capsules.
Root production sources and the four pre-existing edits are unchanged. Continue
the Apple page-source throughput, TBB CPU and Parquet short-query tail work. See
the [study](../../arrow-execution-research/notes/quixote-baseline-qualification-20261105.md)
and [reproduction recipes](../benchmarks/experiments/baseline_acceptance/README.md).

**Keep condition-variable notification after matched trials.** Replacing the
plain pool's ready condition variable with a counting semaphore passes 66 focused
native and all 115 fatal sanitizer checks per host, but loses in all nine Apple
plain Parquet pairs. Throughput falls 12–13% and CPU rises 23–26%; Linux plain
materialized-memory throughput falls 7–10% in isolated and saturated cases.
All 252 screening processes validate. Held capacities match. The qualified M4
profile locates semaphore backoff, clock reads and runtime mutex activity;
changing the primitive does not remove coordination cost.

Both hosts restore the exact pool and reproduce their original reader probe
bytes. The queued-close guard remains, with all accepted work and captures
drained before return. The accompanying three-block memory screen is superseded
by the independent confirmations above. Parquet and the original complete
performance gate remain open. See the
[study](../../arrow-execution-research/notes/quixote-pool-notification-20261105.md)
and [recipes](../benchmarks/experiments/pool_notification/README.md).

**Sanitizer qualification resumes after storage recovery.** The runner verifies
unchanged inputs, recipes, commands, receipts, registration and image capsules
before skipping completed targets. Each attempt records its runner revision;
earlier evidence is preserved. A real Linux suite resumes after its storage stop
and completes all 115 checks without repeating the completed tests. Tool checks
pass 140/140 on Linux and 135 with five Linux-only skips on M4. Historical images
are frozen before pruning; active configurations, sources, original controls and
the bounded shared ccache remain. See [the runbook](experiments.md).

**Normal-runtime payload lookahead is qualified and remains staged.** Both hosts
reproduce their exact original normal-runtime probes. The qualified reader's
eleven production files compose with five unchanged runtime/executor files;
the adapted coalescing guard fails on the earlier reader. Linux and native M4
each pass 42 focused native and 42 fatal sanitizer checks, public C++ probes and
actual-library checks. That earlier study did not include installed packages;
the baseline qualification above now covers this composition.

All 126 screen processes validate. Linux mixed plain/TBB throughput improves
10.1%/14.6% over the corresponding normal control; M4 changes by +0.1%/+1.1%.
M4 saturated throughput remains 11.3%/9.4% below the matched Acero page source,
and its TBB CPU is 14–26% higher across the three cases. Linux mixed TBB actual/
scheduled p99 worsens 51%/28%; adverse saturated tails remain. Held capacities
match, which proves no peak-memory saving. Keep the reader staged and retain
the original acceptance targets. Sources, exact images, failures and raw reports
are frozen; completed qualification executables are pruned after verification.
See the [study](../../arrow-execution-research/notes/quixote-normal-lookahead-20261105.md)
and [recipes](../benchmarks/experiments/normal_lookahead/README.md).

**AOT physical plans are an explicit compiler target.** The
[compilation direction](design/query-compilation.md) proposes build-time native
objects linked with the existing runtime and no deployed LLVM dependency. It
reuses prior lowering research while preserving scheduling, I/O and Arrow
lifetimes. Compound fusion gains and simple-query compiler losses remain
separate evidence; no new compiler implementation or speed claim is made.
AOT stays secondary to the runtime, reader, writer and Apple performance work.

**Payload lookahead removes the deferred reader's extra read transition.** A
predicate witness in initialized PLAIN filter bytes requests payload bodies with
the filter body, bounded by every page and the CPU row remainder. Completing
already-fetched values before returning the batch also avoids an unnecessary
hydration path. Real dispatch, later-match, page-boundary and synchronous-read
guards fail on the corresponding earlier or mutated versions and pass now.

Both hosts pass 132 native and 132 fatal sanitizer checks, public C++ probes
and actual-TBB loader checks. All 144 screen processes validate. Apple recovers
the prior deferred-reader loss and stays near the arena parent. The readiness
follow-up's Linux mixed medians improve 9–11%, but a losing TBB pair and adverse
short-query tails prevent acceptance. Its AVX2 sample cost returns to 6.86 s
from 19.74 s with identical kernel machine code. Held capacities match.

Keep this candidate staged. The arena is itself a research parent; normal
runtime and original Acero/page confirmations remain required. Both hosts pass
SDK/wheel checks, including 278 Python tests in each Parquet plain/TBB/preload
configuration. Seven new cases cover large-page collection and retaining a
4 MiB stream beyond both 2 MiB limits. Core-only builds exposed a Parquet test
registration bug; the test overlay now checks that the component exists.
Verified capsules retain sources, measured images, failures and package evidence;
temporary SDK builds and environments are removed after recovery checks. See the
[study](../../arrow-execution-research/notes/quixote-payload-lookahead-20261105.md)
and [reproduction plan](../benchmarks/experiments/payload_lookahead/README.md).

**Deferred payload hydration is qualified and rejected for adoption.** The
final reader passes 122 native and 122 fatal sanitizer checks on each host,
public C++ probes, queued/borrowed I/O and actual-library checks. Required PLAIN
pages rejected by the predicate avoid 87.5% of requested payload bytes in the
guarded fixture. Partial-page resumption, real-file truncation, one-worker
progress, cancellation and the smaller PMR budget are covered.

All 84 unprofiled processes validate across the first and final readers.
The final mixed speed ratios against each backend's exact parent are
0.832/0.898 on Linux and 0.662/0.561 on M4 (plain/TBB). Apple isolated ratios
are 0.666/0.526. Removing an added selection pass does not recover mixed
throughput. Apple profiles retain much more synchronization work with similar
read and filter/sum samples; the particular synchronization cause is unresolved.
Held capacities match; no peak retained-memory gain is established. Both hosts
again reproduce their exact parent sources and probe images. No new SDK/wheel
or acceptance claim is made. See the
[study](../../arrow-execution-research/notes/quixote-deferred-payload-20261105.md)
and [recipes](../benchmarks/experiments/deferred_payload/README.md).

**Allocator policy explains only part of the reader regression.** All 36
Linux paired runs validate with exact frozen images and matched process-local
settings. Raising the trim threshold helps the rejected whole-column reader,
but it still loses 33% mixed and 25% isolated throughput against the parent
under that same policy. Mixed RSS rises; held capacities match.
Two calibrated profiles retain extra read and AVX2 reduction CPU. Keep allocator
defaults and the small-window reader; inspect input residency and the late
hydration boundary before another reader intervention. This adds no engine,
Apple or installed-package qualification. See the
[study](../../arrow-execution-research/notes/quixote-allocator-policy-20261104.md)
and [recipes](../benchmarks/experiments/allocator_policy/README.md).

**Bounded whole-column reads and direct-I/O placement are rejected.** Both
hosts pass 110 native and 100 fatal sanitizer checks for the first reader;
all 270 screen processes validate. The guarded read count falls 18 to two with
identical requested bytes, but Linux loses 30–40% throughput with 40–70% more
CPU. M4 plain improves only 2–3%; mixed TBB improves 20% while isolated TBB CPU
rises 14%. Linux mixed RSS increases; held-result capacities are unchanged.

Profiles locate extra CPU in reads and the AVX2 reduction, with visible heap
trimming. A guarded direct-I/O intervention passes focused Linux checks and
18 pilot runs, but does not recover throughput. Neither version is adopted.
Both hosts again have the exact arena source and byte-identical parent probes.
No new SDK/wheel qualification is claimed. Investigate matched allocation and
working-set effects before another reader change. See the
[study](../../arrow-execution-research/notes/quixote-bounded-chunk-20261104.md)
and [reproduction recipes](../benchmarks/experiments/bounded_chunk/README.md).

**Deferred I/O publication is qualified and rejected.** Both hosts pass 106
native and 96 fatal sanitizer checks, strengthened ownership/cancellation guards,
queued/borrowed I/O, public C++ probes and loader checks. All 270 screen processes
validate. Publishing I/O only after its CPU invocation yields removes StartIO's
lock/pump, but M4 plain file throughput stays within about 2% of the parent;
TBB gains 2–5%. Linux retains throughput/CPU losses and adverse tails. Held-result
capacities match; no peak retained-memory saving is established.

The exact arena parent is restored on both hosts, including byte-identical
untraced probes. No new SDK/wheel qualification was attempted for this rejected
candidate. The next study should target scan/read work granularity using prior
bounded-headroom evidence. See the [study](../../arrow-execution-research/notes/quixote-deferred-io-20261104.md)
and [reproduction recipes](../benchmarks/experiments/deferred_io/README.md).

**The completion-pump experiment is qualified and rejected for adoption.**
Both hosts pass 108 native and 98 fatal sanitizer checks, installed SDK/wheel
checks and all 270 original-shape screen processes. Another 36 runs reject
disabling read-completion borrowing: M4 TBB loses 7% throughput with 9% more CPU.
Deferring a sole ready CPU turn enables local reuse with spare capacity, but
does not materially improve M4 throughput. Adverse CPU/tail cases remain.

The exact CPU-arena parent source is restored on both hosts and passes fresh
borrowed/queued contracts and public probes. No default or main source changes.
Preserve the experiment and investigate scan work granularity before another
small dispatcher intervention. See the
[completion study](../../arrow-execution-research/notes/quixote-completion-pump-20261104.md)
and [reproduction recipes](../benchmarks/experiments/completion_pump/README.md).

**Matching TBB's arena to CPU grants removes much of the staged CPU regression.**
All 270 Linux/M4 screen processes validate. Against the exact local-successor
image, memory CPU falls 35–38% on Linux and 30–32% on M4; file CPU falls
38–41% and 12–28%, respectively. Each host passes 106 native and 96 fatal
sanitizer checks, four SDK configurations, relocated consumers and installed
Python checks. Temporary package builds and environments are removed.

Keep this staged: M4 mixed Parquet still loses 26% throughput and uses 26% more
CPU than the earlier TBB runtime. Linux saturated tails and an inactive plain
mixed-file regression remain unresolved. Held bytes are unchanged, and the
original Acero/page acceptance gates stay open. See the
[arena study](../../arrow-execution-research/notes/quixote-cpu-arena-20261104.md)
and [reproduction recipes](../benchmarks/experiments/cpu_arena/README.md).

**Local CPU reuse recovers much of the shared prototype's memory-workload loss.**
All 342 Linux/M4 screen processes validate. M4 plain-pool mixed/saturated memory
throughput improves 46% over shared dispatch, but remains 2–4% below the earlier
runtime. M4 Parquet remains near its shared-dispatch throughput; the matched page
control still wins the saturated case. TBB retains substantial CPU regressions
against the earlier runtime. The performance gate stays open.

Worker traces now include native settlement, and Chrome traces preserve exact
nanosecond timestamps. Both regressions reproduce before correction on each
host. Each host passes 19 focused diagnostic/scheduler checks, the precision
regression, four installed SDK configurations, nine relocated consumers and the
full applicable Python suite with plain/TBB/preloaded runtimes. Temporary package
builds are removed after verified recovery archives. See the
[corrections and screen](../../arrow-execution-research/notes/quixote-cpu-successor-diagnostics-20261104.md).

**Bounded CPU callback reuse passes Linux/M4 correctness qualification.**
A staged executor runs up to eight callbacks on the current worker, after
capture cleanup, while retaining runtime query selection and grant accounting.
Each host passes 103 native and 95 fatal sanitizer checks, 18 additional I/O
policy checks and both public C++ probe modes. Seven verified capsules preserve
the source, images, commands and failures; completed test images are pruned.
Installed-package and performance qualification remain open for this revision.
See the [study](../../arrow-execution-research/notes/quixote-cpu-successor-20261104.md)
and [reproduction recipes](../benchmarks/experiments/cpu_successor/README.md).

**The qualified shared dispatcher still regresses throughput and CPU use.**
Each host validates 72 Parquet, 63 materialized-memory and 18 worker-capacity
diagnostic runs, plus borrowed/queued public probes and actual library loading.
Compared with the previous normal runtime, shared plain dispatch loses 16–20%
memory throughput on Linux and 11–33% on M4. M4 mixed Parquet with shared TBB
loses 32% throughput and uses 68% more CPU than the previous TBB runtime.
Held-result bytes are unchanged; these three-block screens do not pass acceptance.

Separate CPU profiles show much more lock/wakeup work. M4's pure-memory diagnostic
also slows as unused I/O capacity grows, while its old runtime stays steady.
That supports testing CPU dispatch that reuses a retiring worker after capture
cleanup, without waking another worker for every turn. Preserve grant ownership,
accepted-work ordering and constrained-TBB progress; no affinity policy or weaker
cleanup accounting is justified. See the
[screen and profiles](../../arrow-execution-research/notes/quixote-shared-workers-screen-20261104.md).
Exact images, failures, sources, dependencies, commands and raw results are frozen.
Main engine source and defaults remain unchanged.

**Shared dispatch passes installed C++ and Python qualification on Linux/M4.**
Each host passes four SDK configurations and nine relocated consumer
configurations. Each Parquet wheel passes all 271 Python checks with plain,
TBB and an alternative preloaded TBB runtime. Core/TBB wheels each pass 84
applicable checks in three configurations, with 187 Parquet checks skipped.
The harness rebuilds wheels from a source distribution, verifies isolated
imports and actual loaded libraries, and checks private dependency closure.
Linux consumer and wheel images also confirm mold in their ELF metadata.

Verified capsules retain sources, wheels, SDKs, test images, commands and loaded
dependency identities. Temporary installation builds and environments are
removed after verification; Linux build storage returns to 67.3 GiB.
See the [package study](../../arrow-execution-research/notes/quixote-shared-workers-installed-20261104.md)
and [reproduction recipes](../benchmarks/experiments/shared_workers/README.md).
This remains staged. Retained-memory and the original Acero/page performance
gates are open; main engine source and defaults remain unchanged.

**Shared dispatch now passes full native and fatal sanitizer checks on Linux/M4.**
Both hosts pass 94 native checks, 86 fatal ASan/UBSan checks and 18 additional
borrowed/queued reader, writer, lifetime and allocation-failure checks. TBB now
routes blocking I/O to independent carriers while the runtime retains its CPU,
I/O and callback grants. Its CPU and I/O pending counts retire independently.
Real guards reproduce arena starvation with one TBB worker and a combined-count
rejection; the original M4 writer checks pass after the fixes. No budget or
failure expectation was relaxed to accept the writer.

All 170 full-suite images per host are frozen and pruned. Twelve verified
capsules retain sources, failures, commands, compiler caches' configuration and
exact images; duplicate build/transport output is reclaimed after verification.
See the [study](../../arrow-execution-research/notes/quixote-shared-io-dispatch-20261104.md)
and [reproduction recipes](../benchmarks/experiments/shared_workers/README.md).
Installed qualification is recorded above; actual retained-memory and
performance qualification are open. The old query probe is an observer control,
not a binary of this composition. Main engine source and defaults are unchanged.

**Shared CPU/I/O workers have focused Linux/M4 qualification.** A staged runtime
uses one N+M executor with separate CPU, I/O and physical-callback grants. A real
progress guard now passes where the two-pool control fails; a separate guard
keeps CPU capacity charged through foreign cleanup. Each host passes 32 focused
checks, including 14 runtime/query/C-interchange checks in both continuation modes.
The 16 executable images per host are frozen and pruned. This earlier prototype
had focused coverage; the independent-I/O revision above adds full native,
sanitizer and installed-package coverage. See the
[recipes](../benchmarks/experiments/shared_workers/README.md) and
[evidence](../../arrow-execution-research/notes/quixote-shared-workers-20261104.md).
The engine source and approved runtime composition remain unchanged.

**Queued reads dominate M4 handoff rejections.** New diagnostic-only
events identify simultaneous eligibility blockers and their check order. Across
three blocks, mixed runs record 190,464 decisions each: queued reads are the first
blocker in 78–79%, while only 5–34 reservations succeed. Early completion stays
below 1%. TBB also falls back to its CPU queue for most accepted reservations.
Linux records no asynchronous completions on this warm-file shape. These results
favor testing shared worker dispatch with separate CPU/I/O grants and callback
lifetime accounting, rather than deferring reads solely to prevent early completion.

All 108 screen processes and 36 trace replays validate. Counting costs 1–4%
throughput versus the recorder-disabled M4 image and perturbs some actual short
tails, so these are diagnostics, not acceptance results. The instrumented
snapshot passes all 87 native checks on both hosts; no new sanitizer or installed
package result is claimed for this observer. See the
[recipes](../benchmarks/experiments/read_handoff/README.md) and
[study](../../arrow-execution-research/notes/quixote-read-handoff-20261104.md).

**I/O retirement is corrected in the staged continuation prototype.** Two
progress guards reproduce pending reads stranded behind foreign cleanup or the
last release of a stored exception. The callback now releases its query capture
and finishes cleanup before retiring its I/O slot. Failed replacement submission
reclaims that slot; a real allocation-failure guard verifies the following query
can still read. The final source passes all 79 native and 79 fatal-sanitizer
checks on both Linux and M4, plus focused handoff/queued controls and query probes.
Bounded sanitizer qualification peaks at 71.6 GiB of build storage on Linux and
15.4 GiB on M4; completed images are archived and pruned.

The three-block file/memory screens validate 342 processes. M4's default plain
file path gains 1–4% over the previous continuation prototype, but remains 2%
slower than the fused control in isolation and saturation. Linux's plain isolated
file path loses all three pairs against that fused control, with 6% lower median
throughput and 5% higher CPU. Mixed TBB on Linux and M4's tuned mixed TBB path
also retain CPU/tail regressions. Materialized memory controls show no consistent
gain. Single-query geometry captures show nine M4 handoffs at CPU5/IO3 and one
at CPU1/IO7; Linux uses available reads without handoffs. Keep the composition
staged. The handoff diagnostics above guide the next runtime change. See the
[recipes](../benchmarks/experiments/io_retirement/README.md) and
[study](../../arrow-execution-research/notes/quixote-io-retirement-20261104.md).

**File-worker balance differs across Linux and M4.** The unchanged fused image
validates 72 three-block screen processes with eight total workers. On M4,
CPU2/IO6 wins every throughput pair: +11% isolated, +25% mixed and +15% saturated
versus CPU5/IO3, with lower median CPU and actual p99; scheduled p99 stays near
parity. Linux loses every throughput
pair at all tested alternatives. A separate nine-process M4 isolation boundary
gives CPU1/IO7 +19% throughput / -28% CPU. Geometry captures confirm Linux's
available-read path runs on CPU workers while M4 uses its I/O workers. Keep the
default and original acceptance controls; next test bounded completion
continuation with the current kernels/queues and unchanged resource limits.
See the [recipes](../benchmarks/experiments/read_balance/README.md) and
[study](../../arrow-execution-research/notes/quixote-read-balance-20261104.md).

**Fused scalar reduction saves CPU, but throughput and tails still miss.** A
staged AVX2/NEON leaf combines required-int64 filtering, addition and sum in one
pass. It creates no index or mask array. Borrowable scans use a new private
transactional output-view operation; dictionary/nullable payloads retain selected
hydration. A real 32,769-row collect/stream query now fits 64 KiB, including
independent offsets, aliases and a selected tail after an empty CPU turn. This
working-budget result is not a whole-query peak-memory comparison.

Linux/M4 each pass 73 native checks, public probes and 12 focused fatal
sanitizers. Mixed-encoding files cover a predicate outside the output, a borrow
miss after a borrowable column, nullable hydration and empty-stream EOF. Native
M4 profiling confirms the file reaches the SIMD leaf. All 144 screen processes
validate. Plain file throughput gains 4–8% on Linux and stays near parity on M4;
plain file CPU falls 4–8% and 6–7% respectively. Saturated Linux file tails and
M4 memory/plain actual p99 regress. Keep the implementation staged. The complete
sanitizer/package matrix, original confirmations and integration remain open.
See the [workflow](../benchmarks/experiments/masked_reduce/README.md) and
[study](../../arrow-execution-research/notes/quixote-masked-reduce-20261104.md).

**The original Parquet comparison still misses the M4 target.** All 36 one-block
preflight processes validate against the preserved original and matched controls.
Plain Linux throughput is 2.333x the original page control in isolation and
1.743/1.767x matched page under mixed/saturated load. M4 is .985x original page
in isolation and 1.058/.890x matched page under concurrent load. M4 saturated
actual short-query p99 is 11.218x in that block; scheduled p99 is .998x.
These are preflight observations, not independent acceptance series or a cause
diagnosis. Keep the original 242/744-query cases and arrival schedule; they
differ from the materialized-memory workload. Original probes have no comparable
held-memory ledger. The runner now binds their explicit arguments and separate
user/system CPU counters without changing the frozen controls or raw output.

Native M4 CPU profiles identify pread, selection, expression accumulation and
coordination costs. TBB additionally spends about 20% of samples in arena
processing and 9% in `swtch_pri`. A private fast-leave prototype passes 65 native
checks and five fatal TBB sanitizer checks per host, but its 144-process
file/memory screen does not recover that CPU cost. File CPU ratios versus
automatic are .987–1.010 Linux and .999–1.001 M4, with little throughput change.
M4 memory mixed actual p99 rises 25%; keep this adverse result too. Retain the
automatic policy and plain default. The prototype does not proceed to package
qualification. Linux comparisons use a matched mold-linked automatic image;
the older GNU-linked image remains preserved.
See the [original-control recipes](../benchmarks/experiments/parquet_gate/README.md),
[policy screen](../benchmarks/experiments/tbb_leave/README.md) and
[study](../../arrow-execution-research/notes/quixote-parquet-gate-20261104.md).
The [verified evidence index](../../arrow-execution-research/results/quixote-parquet-gate-20261104/manifest.json)
binds six capsules with 2,569 members, 4.52 GB raw / 500 MB compressed. Both
restored probes match their automatic controls exactly and pass public checks.
Completed qualification executables and duplicate raw/transport copies are
pruned. Build use is 66.5 GiB Linux / 14.2 GiB M4, within the shared budget.

**Required-int64 collection clears the throughput target on both hosts.** The
complete staged collector combines context-owned execution, SIMD masks and
immutable 1 MiB output chunks while keeping 32K input turns and exact tails.
Two independent seven-block series validate all 504 processes, 258,048 long
queries and 43,008 short queries. Default plain-pool throughput versus original
Acero with eight CPU workers is:

| Host | Isolated, series 1 / 2 | Mixed | Saturated |
| --- | --- | --- | --- |
| Linux | 1.579 / 1.484x | 1.290 / 1.330x | 1.312 / 1.289x |
| M4 | 1.357 / 1.352x | 1.946 / 1.926x | 1.913 / 1.905x |

Every shape wins all seven pairs in each series against original Acero5 and
Acero8. CPU and actual/scheduled short-query p99 improve. Against the matching
compact parent, plain CPU and tails have no repeated median regression above
5%. The earlier Linux isolated loss remains preserved; neither its separate
35-process confirmation nor these series repeats it. Its cause is unproven.

Installed qualification exposed a real 200 KiB streaming regression: only finite
collection used compact masks. Reusing the same kernels in eligible non-scan
streaming restores the budget. Both hosts now pass 65 native checks, public
probes, 48 fatal sanitizers and full installed qualification. Parquet plain/TBB/
alternate-preload configurations each pass 276 Python cases; core configurations
pass 89 with 187 Parquet cases skipped. Public-header C++ consumers verify
unaligned sliced input, output tails, lifetime after runtime close and final
held-byte release. Temporary SDK builds and environments are frozen and pruned.

This qualifies required-int64 throughput, not the complete performance goal.
Comparable peak-memory accounting, broader nullable/expression shapes and the
original Parquet/page comparisons remain open. Keep the composition staged and
the plain pool as default. See the [collection workflow](../benchmarks/experiments/coalesced_collect/README.md),
[streaming workflow](../benchmarks/experiments/masked_stream/README.md) and
[current study](../../arrow-execution-research/notes/quixote-coalesced-isolation-20261103.md).
The [verified evidence index](../../arrow-execution-research/results/quixote-coalesced-isolation-20261103/manifest.json)
covers 23 capsules and 2,465 members; SHA256
`e2eb95f3ec8bb4558afa6540a78986f6251b863eec2ce15909c9007f921334d8`.
After pruning, builds use 66.4/80 GiB Linux and 14.2/80 GiB M4.

**Query-phase recordings leave the unrecorded latency cause open.** The collector
now passes all 40 fatal sanitizer checks on each host. A lighter v3 recorder
passes eight native and eight fatal observer checks per host, public probes and
117 Linux / 112 M4 tool checks. All 144 observer-screen processes validate; 48
captures replay 30,720 queries with no drops. Recording still changes tails:
compact Linux plain actual p99 grows 31–45%; M4 mixed plain grows 16%. The first
export-wait-heavy preflight does not generalize to the largest short latencies.
Keep the collector staged. That study motivates the bounded output coalescing
prototype above. See the [workflow](../benchmarks/experiments/context_handoff/README.md)
and [study](../../arrow-execution-research/notes/quixote-context-handoff-20261103.md).

**Existing SIMD masks compose with the new collector, with latency still open.**
The staged composition passes a second public resource guard: 32,775 sliced,
unaligned input rows with three outputs now fit Q64 KiB; both generic executors
fail. Both hosts pass 57 native/C checks, public probes and 40 fatal
sanitizer checks, including native/portable kernels. No kernel or row-quantum
change is involved. All 90 screen processes validate. Plain throughput rises
25–33% Linux / 8–16% M4 versus the generic collector; versus original Acero8 it
is 1.689/1.163/1.164x Linux and 1.299/1.504/1.527x M4, for isolated/mixed/saturated
work. CPU falls and held bytes stay equal, but mixed actual p99 rises 2.044x on
Linux and 1.134x on M4. Keep staged and investigate shared handoff/destruction
costs before attributing or fixing the latency. A calibrated Linux per-thread
profile accounts for 52.90/52.92 CPU seconds in the generic collector and
45.07/45.11 in the composition. Selection/addition still takes about 78% of
sampled CPU; table export takes .28 seconds in each. This does not establish
the cause of blocked wall time or short-query tails. The independent seven-block
series and installed/package/page gates remain open.
See the [recipe](../benchmarks/experiments/context_collect_masked/README.md) and
[study](../../arrow-execution-research/notes/quixote-context-masked-20261103.md).

**Context-owned collection improves the first materialized-query screen.**
The staged generic operator gives each context its own input range and output
list, retaining the existing kernels and 32K row limit. A 1,000-column aliased
input now fits a 64 KiB public query budget on both executors/hosts; the exact
parent fails. Each host passes 55 native/C checks, public probes and all
36 fatal sanitizer checks, including ordering, null/offset, empty, budget,
bounded overflow and cancellation/drain tests.
All 90 screen processes validate. Plain throughput versus the exact parent
improves 15–27% on Linux and 8–21% on M4, winning all three pairs in each shape.
Against original Acero8, isolated throughput is 1.240x Linux / 1.209x M4;
Linux concurrent throughput still trails, at .937/.947x, while M4 is
1.348/1.292x. Retained bytes are unchanged. M4 mixed actual p99 rises 12%; TBB
also retains adverse latency results. Keep the operator staged while completing
worker-scaling and complete performance/embedding qualification. See
the [experiment](../benchmarks/experiments/context_collect/README.md) and
[study](../../arrow-execution-research/notes/quixote-context-collect-20261103.md).

The subsequent 126-process screen repeats the CPU5 gains: 14–26% Linux and
9–23% M4 versus the exact plain parent. CPU7/IO1 adds Linux throughput but costs
11–23% more CPU than the new CPU5 path; M4 concurrent throughput falls 5–8%
and CPU rises 40–49%. Keep CPU5/IO3. TBB mixed actual p99 again rises about 10%
on Linux / 18% on M4 against its own parent. The plain M4 tail changes direction
between screens, so it still needs the independent seven-block confirmations.

**More workers increase shared pipeline coordination cost on M4.**
The longer unprofiled workload reproduces the loss: CPU7/IO1 gives .858x
throughput and 1.242x CPU versus CPU5/IO3, losing all three pairs. All six native
CPU profiles validate. Mutex-primitive Running samples rise from 1.50–1.64 to
4.57–5.32 seconds; filtering/projection samples change little. This is sampled
CPU, not blocked time or a complete critical-path explanation. Nearest-caller
addresses identify the pipeline's shared acquisition/publication mutex after
initialization. Disassembly and import stubs distinguish it from the lazy
initializer despite their common compiler wrapper.
The shared CPU analyzer now retains caller return addresses, image-relative
offsets, per-core weights and unattributed coverage. Its new tests fail before
implementation; all 110 Linux / 105 M4 tooling checks pass, with five intended
Linux-only skips on M4. The context-owned trial above follows that evidence,
preserving existing kernels, 32K turns, prepared bounds and complete query
contracts. Earlier mask/context operators retain
their adverse latency evidence. See the
[recipe](../benchmarks/experiments/worker_scaling/README.md) and
[study](../../arrow-execution-research/notes/quixote-worker-scaling-20261103.md).

**Cached reads and runnable queues substantially improve Linux file work.**
The staged reader now combines bounded available reads with constant-time
competing-query inspection. Linux and M4 each pass 53 native/C checks, public
query probes and 34 fatal sanitizer checks, after two discriminating reader
failures. All 288 unchanged screen processes validate. Against the exact
queue/reservation parent, Linux file throughput improves 41–59% and CPU falls
31–55%; every file throughput pair wins. M4 throughput changes little, and
mixed-file actual p99 still worsens versus the SDK at the median. Inactive
memory paths vary too, so the screen does not establish a latency cause.

Both independently ordered seven-block memory series validate all 504 processes
across both hosts. Against original eight-worker Acero, plain isolated throughput
is 1.081/1.058x on Linux and 1.006/1.018x on M4. Linux concurrent throughput
instead trails by 15–17%; CPU and both short-query p99 clocks improve. The full
throughput target remains unmet.

All 180 processes in the existing eight-worker
tuning screen validate. Six/two and seven/one CPU/I/O splits retain the original
five/three and every Acero control. Seven/one raises Linux throughput modestly
but adds CPU cost; M4 plain instead loses 13–16% throughput and uses 23–41% more
CPU, with every throughput pair adverse. Keep five/three and the candidate staged;
the profile investigation above follows that loss. Original
Parquet controls, installed artifacts and comparable actual memory remain open. See the
[experiment](../benchmarks/experiments/ready_cached/README.md) and
[study](../../arrow-execution-research/notes/quixote-ready-cached-20261103.md).

**Current file profiles favor revisiting coordinated reads over another ownership change.**
All twelve repeated Linux profiles validate. With the calibrated per-thread
sampler, positional reads still consume about half of plain-pool CPU, while
the queue/reservation prototype's dispatcher uses fewer sampled seconds than
the SDK in every block. TBB backoff is substantial. Profiling reverses some
unprofiled comparisons, so it does not establish the latency loss's cause.
The composition above follows these profiles while retaining every original
control and adverse cache result. Engine images were unchanged for the profile
study. Independent replay also confirms every saved
capture passes the validator requiring every receipt. Linux passes 108 tooling
checks; M4 passes 103 with five Linux-only checks skipped. See the
[recipe](../benchmarks/experiments/scheduler_cost/README.md) and
[study](../../arrow-execution-research/notes/quixote-scheduler-cost-20261102.md).

**Borrowing completion ownership does not resolve the remaining cost gates.**
The task closure already owns its query, so an isolated candidate lets its local
completion object borrow that reference. Linux/M4 each pass 53 native/C checks,
public probes and 25 fatal sanitizer checks; all 288 screen processes validate.
Some Linux cases improve against the exact combined parent, while M4 changes
are mostly small and several actual tails worsen. Against the matched SDK,
Linux mixed plain file throughput is 0.923 with CPU 1.073, and saturated TBB
actual p99 is 1.164. The exact combined parent is restored on both hosts, with
53 native/C checks, public probes and five fatal checks passing again. The
screen does not identify the redundant owner as the earlier losses'
cause. Continue measuring admission and dispatch costs with separate observer
controls; the full goal remains open. See the
[experiment](../benchmarks/experiments/completion_borrow/README.md) and
[study](../../arrow-execution-research/notes/quixote-completion-borrow-20261102.md).

**Prepared reservations improve saturated throughput; cost gates remain open.**
The queue prototype now composes with the earlier typed allocation certificate.
Both hosts pass 53 native/C tests, public probes and 23 fatal sanitizer checks,
plus 32 total under-bound mutation failures. A parked, unfinished query now
releases enough reservation for independent work. The canonical projection
reserves about 53.8 MiB after preparation against Q512; this proves admission
headroom, not lower actual memory. An importer-only control isolates the required
deterministic owner-import change. All 360 screen processes validate. Against
queues, saturated memory throughput gains 10–12% on Linux and about 35% on M4;
M4 CPU falls about 20%. Linux saturated TBB actual p99 still loses all three
pairs, and intermediate-control CPU/tail losses block adoption. Keep the full
combination experimental. The completion-ownership follow-up above preserves
the reservation/dispatch policy and complete gates. See the
[experiment](../benchmarks/experiments/ready_reservations/README.md) and
[study](../../arrow-execution-research/notes/quixote-ready-reservations-20261102.md).

**Explicit runnable queues improve mixed work; saturated latency still blocks adoption.**
The isolated dispatcher separates queries awaiting their first CPU assignment,
queries already using CPU, and pending I/O. Linux/M4 each pass 45 native/C tests,
public probes and 15 fatal sanitizer checks. All 216 screen processes validate.
Against the exact SDK parent, mixed-memory throughput improves 9–12% on Linux
and 16–17% on M4, with lower CPU use and three wins per case on both pools.
Saturated plain actual p99 instead rises 1.79x/2.52x; M4 saturated TBB rises
12%. Query metadata grows by 72 bytes, and held capacity is unchanged.
Twelve calibrated captures join 1,536 short arrivals, but observer perturbation
prevents attributing the unprofiled loss to their admission/dispatch fractions.
Keep the candidate experimental. Next combine runnable queues with certified
prepared reservations, preserving the original budgets and complete performance
gates. See the [experiment](../benchmarks/experiments/ready_queues/README.md) and
[study](../../arrow-execution-research/notes/quixote-ready-queues-20261102.md).

**CPU assignment rotation fixes controlled progress but misses cost gates.**
The experiment separates query rotation from unrelated task completions while
retaining one-worker yields. Linux/M4 each pass 45 native/C, public query probes
and 15 fatal sanitizer checks. All 216 screen processes validate. Linux isolated
plain memory uses 9% more CPU and mixed plain p99 rises 5.7x; M4 saturated TBB
p99 improves at the median but has an adverse pair. Keep the policy experimental.
The next scheduler design should represent runnable queries explicitly rather
than add another rotation hint. The shared runner now imports established case
sets by hash; all 97 tooling checks pass on both hosts. A complete source bundle
also replaces partial remote tool copies. See the
[experiment](../benchmarks/experiments/dispatch_rotation/README.md) and
[study](../../arrow-execution-research/notes/quixote-dispatch-rotation-20261102.md).

**Context-owned output improves M4 scaling but still fails latency gates.**
The fused operator now has a qualified experiment that separates 64K CPU windows
from output slab size. All 162 three-way screen processes validate against the
exact masked and per-window parents. On M4 it recovers most of the earlier mixed
throughput/CPU loss and gains 24% with one worker, but saturated TBB actual p99
still rises 21%. Linux saturated plain-pool p99 rises 4.9x (0.189–1.691 ms versus
0.171–0.196 ms), despite similar throughput. No engine change is accepted.
Both hosts pass 54 native/C checks, public query probes and 16 fatal sanitizer
checks. New guards measure actual invocation yields and retained working
capacity, check ragged slab boundaries, and preserve ordered output after runtime
destruction. A Linux VM trace finds similar syscall counts and no `mremap` in all
three variants; it does not explain the latency. Linux task captures put the
first two slow plain-pool callers behind two full 512 MiB reservations; mixed
TBB callers mostly wait ready for dispatch. Recording raises plain-pool p99 by
2.7x, so those phase fractions cannot explain unprofiled timing exactly. The
unprofiled excess is concentrated in the first two scheduled arrivals. Keep
the budget/yield guards, reject this candidate and revisit the earlier
grant/readiness evidence before changing either policy. See the
[experiment](../benchmarks/experiments/resizable_output/README.md#context-owned-slabs)
and [study](../../arrow-execution-research/notes/quixote-output-slabs-20261102.md).
Both hosts are restored to the exact original query images and pass the 43
native/C checks, public query probes and fatal memory guard again. Qualification
images and raw trace duplicates are pruned after verified preservation.

**Preallocated kernels reverse the large mixed-workload loss.** The threaded
projection probe now compares the same mask/add and fused leaves with static
windows and preallocated client outputs. Native, scalar and fatal sanitizer
checks pass on Linux/M4; the existing serial probe remains qualified. All 72
screen processes validate. M4 large/four-client fusion gains 6.6% with CPU 0.934,
where the per-query resizable operator lost throughput with CPU 1.061. Small
four-client work still loses (speed 0.962, CPU 1.050). Preallocation also changes
output placement/lifetimes and removes dispatch, so it does not identify an
allocator or scheduler cause. This led to the context-owned output experiment
above, preserving every original query/performance gate. See the
[probe](../benchmarks/experiments/tiled_projection/README.md#preallocated-scaling)
and [study](../../arrow-execution-research/notes/quixote-projection-scaling-20261102.md).

**One-pass projection helps one worker but still misses mixed-load gates.**
A staged resizable buffer removes the mandatory scratch copy and predicate-count
pass. On Linux/M4 it passes 52 native/C checks, public probes and 12 fatal
sanitizer checks. All 108 paired screen processes validate. Single-worker speed
improves 1.106x/1.216x against the exact masked parent, but M4 mixed throughput
falls 5–7% with about 6% more CPU; Linux saturated plain p99 rises 23%.
It remains experimental. Calibrated Linux profiles put 89–94% of candidate CPU
in the fused kernel, with allocation not prominent; they do not identify the
scaling or tail cause. Native allocator probes also show that a successful shrink
can retain the original physical block on M4. No physical-memory saving is claimed.
The original engine sources and exact query images are restored on both hosts,
with 43 native/C checks, public probes and the fatal memory guard passing again.
The original Acero/page, package and performance gates remain open. See the
[experiment](../benchmarks/experiments/resizable_output/README.md) and
[study](../../arrow-execution-research/notes/quixote-resizable-output-20261102.md).

**Per-query working allocation helps memory but still regresses TBB file work.**
The prototype passes 43 native/C tests, public probes and nine fatal sanitizer
checks. All 63 Linux screen processes validate. At eight CPU workers, memory
speed is 1.138 plain / 1.077 TBB with CPU 0.933 / 0.955 against the original;
TBB file speed is 0.759 with CPU 1.320. Scheduled tails also miss the gate.
Original/matched controls and calibrated profiles are retained; the change
remains experimental. A narrower admission snapshot is correctness-qualified,
but observed Q128 work has no admission pressure and gives it no performance
evidence. The original memory model and query images are restored. Retained
tests exercise concurrent ceilings, exact W→H transfers and close during
allocation; both hosts pass 43 native/C tests and the fatal memory check, with
Apple's actual sanitizer runtime verified. The four root research edits stay
untouched; no backend, package or original performance gate advances. See the
[experiment](../benchmarks/experiments/query_budget/README.md),
[study](../../arrow-execution-research/notes/quixote-query-budget-20261102.md)
and preceding [shared-cache study](../../arrow-execution-research/notes/quixote-shared-cached-20261102.md).

**Placement dominates the small dispatch differences on Linux.** The unchanged
original runs 2.015x/2.168x faster on file workloads when confined to one L3 group,
winning all three interleaved pairs on plain/TBB and roughly halving CPU. Memory
gains 18–19%; TBB file p99 worsens. This changes placement and is not an engine
improvement or an acceptance result. Same-image inactive-path controls expose
variation in the earlier mode comparisons. Reports now retain absolute block
samples/ranges and can interleave launcher masks while preserving image identity;
all 34 tool checks pass on Linux/M4. Native/control checks, focused sanitizers,
profiles and all 132 unprofiled processes are retained in the
[cost study](../../arrow-execution-research/notes/quixote-completion-cost-20261102.md).
The exact original is restored. No scheduler, affinity or backend policy is
promoted; investigate data/worker locality with the original gates intact.

**Completion requests are qualified as a research control, with adverse costs.**
The pool-backed seam passes 45 native/C and 45 fatal sanitizer checks plus public
probes on Linux and M4. A deliberate guard omission fails on both Linux pools;
independent read counts match. All 48 paired-screen processes validate. Linux
file speed is 0.844 plain / 1.153 TBB, with CPU 1.183 / 0.869 and actual short p99
0.793 / 1.155. M4 file speed stays near parity; memory and some tails regress.
This does not justify integration or a new backend. Preserve this matched pool
control and require future work to beat the exact original too. See the
[experiment](../benchmarks/experiments/completion_io/README.md) and
[study](../../arrow-execution-research/notes/quixote-completion-io-20261102.md).
Both research native trees end on the exact original, with native/public checks.
Kernel integration, installed packages and original Acero/page gates remain open.

**Actual Linux asynchronous reads are qualified; raw read cost stays near parity.**
A pinned research-only liburing probe handles real reads, queue wrap, short/EOF
and error completions, forced out-of-order delivery and cancellation/drain.
Native and fatal sanitizer checks pass. The shared I/O trace tool now exports
exact request lists; all 93 current tooling tests pass on Linux and its 16
trace/export checks pass on Apple. An 18-sample warmed replay gives ring/pread
speed 1.016 / 0.940 / 1.004 at depths 1 / 3 / 8. This does not justify changing
the backend or establish query-level performance. The engine/dependencies remain
unchanged, with the exact original reader active. See the
[experiment](../benchmarks/experiments/uring_reads/README.md) and
[study](../../arrow-execution-research/notes/quixote-uring-reads-20261102.md).
Original Acero/page, mixed-query, Apple engine and package gates stay open.

**Competing-query yield still misses the latency gate.** A private ready-context
hint allows larger cached reads while yielding to other runnable queries. It
passes 43 native/C, public probes and 20 fatal sanitizer checks, including
one-worker service and exclusion of I/O/admission-blocked work. All 48 pure
screen processes validate. Against the original, file speed is 1.355 plain /
1.285 TBB, CPU 0.744 / 0.503, but actual short p99 is 1.985x / 1.742x. It recovers
throughput over yield128 while losing latency; neither fixed nor conditional
turns satisfy both gates. Preserve the policy and restore the exact original
reader for subsequent work. See the
[experiment](../benchmarks/experiments/adaptive_cached_read/README.md),
[study](../../arrow-execution-research/notes/quixote-adaptive-cached-reads-20261102.md)
and quixote#16jg. Apple, package and original Acero/page acceptance remain open.

**CPU yield exposes the cached-reader latency tradeoff.** Existing complete task
recordings show CPU service p99 near 197–200 us and short ready delay near
380–409 us, versus 84–86 / 41–64 us originally. Observer effects are measured;
the recordings do not uniquely identify the unrecorded cause. An explicit scan
yield with 128 KiB turns passes 43 native/C, public probes and 18 fatal sanitizer
checks. Its 36-process screen roughly halves file p99 versus cached 512 KiB,
but sacrifices 16–24% throughput. Against the original, file speed is 1.232
plain / 1.175 TBB and actual p99 remains 1.213x / 1.205x. Keep both staged
versions; no adoption or original Acero/page gate advances. Its source and images
are frozen. See the
[experiment](../benchmarks/experiments/cached_read_latency/README.md),
[study](../../arrow-execution-research/notes/quixote-cached-read-latency-20261102.md)
and quixote#16jg. Production and Apple remain unchanged.

**Bounded cached reads are promising but staged.** A private nonblocking prefix
read lets CPU tasks consume cached Linux file data within one shared 512 KiB
invocation allowance; the I/O facility finishes remaining suffixes. After a
cross-page test catches and fixes a per-batch allowance reset, the version passes
43 native/C, public probes and 18 fatal sanitizer checks. Its 24-process screen
improves file throughput 39% plain / 38% TBB with 14% / 46% lower CPU, while
memory throughput stays near the original. File short-query p99 worsens in every
pair (medians 2.416x / 1.865x), blocking adoption. Inspect invocation and ready-task
delay next; a cause is not yet established. See the
[experiment](../benchmarks/experiments/cached_read/README.md) and
[study](../../arrow-execution-research/notes/quixote-nonblocking-reads-20261102.md).
The candidate is frozen; later scheduling trials restore the original reader.
Production, Apple, package and original Acero/page gates are unchanged.

**Demand-read allocation stays on CPU workers.** Moving only allocation, reuse
and prefix copying to the accepted I/O task passes 43 native/C tests, public
probes, 18 fatal sanitizer checks and real allocation/lifetime failure checks.
Independent traces preserve all read sizes and bytes. Its 24-process Linux
screen has no throughput benefit: file speed is 0.947 plain / 0.970 TBB, with
roughly unchanged CPU. The original source/probe is restored exactly and passes
fresh native/public checks. Apple and production are unchanged. See the
[experiment](../benchmarks/experiments/io_allocation/README.md) and
[study](../../arrow-execution-research/notes/quixote-io-allocation-20261102.md).
The original performance gates remain open; this placement change is retired.

**Stronger input alignment remains experimental.** A budget-preserving padding
scheme passes both 43-test native suites, public probes, 18 fatal sanitizer
checks and exact-capacity/alias tests. Independent traces confirm equal read
counts and bytes. Its two Linux screens disagree against the original control.
A one-line 4096-byte allocation alternative then loses 17% plain file throughput
and raises CPU 22%; neither is adopted. All 108 measured processes and adverse
tails are retained in the [study](../../arrow-execution-research/notes/quixote-read-alignment-20261102.md)
and [replayable experiment](../benchmarks/experiments/read_alignment/README.md).
The original page source/probe is restored exactly, with fresh native/public
checks. Apple remains untouched. Next isolate allocation placement at current
read sizes; earlier allocation-on-I/O experiments also changed whole-column
windows and do not answer this narrower question. Original gates remain open.

**Byte copying remains a major file cost.** A matched snapshot control keeps
the page requests, destinations and scheduling policy while replacing positional
reads with memory copies. Its three-block Linux screen improves mixed-file
throughput 19% plain / 27% TBB versus matched pread. Plain CPU savings are uneven,
TBB short-query tails regress versus the matched control, and the memory/plain
negative control has a 6% CPU difference. The control retains about 96 MiB outside
query accounting; it is not a production cache or an accepted improvement.
Calibrated profiles move cost from pread into memcpy (40% of copy-mode samples).
The [reusable experiment](../benchmarks/experiments/read_copy/README.md) and
[study](../../arrow-execution-research/notes/quixote-read-copy-20261102.md) retain
both original/matched comparisons, every sample and the limitations. Next test
real-read destination layout at fixed counts and budgets, retaining the adverse
prior allocation/window policies. The original performance gates remain open.

**Current-default file reads match the selected data volume.** An independent
strace check on the unchanged Linux image observes 512 data reads / 67,119,168
bytes, plus three metadata reads / 11,152 bytes per execution. One and eight
contexts have identical counts and request sizes. The original mixed workload
matches 513 executions (including validation) plus fixed Arrow setup, with no
short reads/errors. There is no measured context-driven read amplification.
The [read analyzer](../scripts/io_trace.py) and
[recipe](../benchmarks/experiments/allocation_cost/reads-linux.toml) preserve this
check without engine instrumentation. These are requested/transferred bytes,
not physical disk traffic; tracer timings are not performance evidence. The
[read-volume note](../../arrow-execution-research/notes/quixote-read-volume-20261102.md)
records both captures. Next isolate byte-transfer/system-memory cost, retaining
the adverse prior allocation, window and mapped-lease results.

**Linux CPU sampling is now calibrated across workers.** Matching libc symbols
resolve the coarse runtime labels, and a real five-worker calibration catches
the old process timer's bias: equal 500 ms CPU tasks receive 31/30/21/138/29
samples. Per-thread registration gives 49 each; missing registration and lost
thread-return faults fail the checks. The
[reusable workflow](../benchmarks/experiments/allocation_cost/README.md) preserves
the engine image and validates the two original workload shapes. Corrected
Linux profiles place 51.45% of file samples under pread and about 74% of memory
samples in expression/selection loops. This redirects the next investigation
toward read volume and system-memory cost; it establishes no new speedup or
cause for old latency losses. The
[study](../../arrow-execution-research/notes/quixote-allocation-cost-20261102.md)
retains the biased profiles too. Original unprofiled results and gates stand.

**Empty selection groups remain experimental.** A two-line AVX2/NEON skip
avoids compaction-table reads and index stores for rejected four-row groups.
Existing exhaustive contracts, 43 native/C, public probes and 15 fatal sanitizer
checks pass per host. All 198 screen processes validate, but isolated memory
gains are only 1–3%. Linux mixed-file plain loses every pair (.922 speed,
1.085 CPU versus the exact default), while several mixed-query tails worsen.
Keep the [patch and recipes](../benchmarks/experiments/selection_empty/README.md)
outside production. Restored source passes the same qualification and both
native probes exactly reproduce the frozen defaults. The
[study](../../arrow-execution-research/notes/quixote-selection-empty-20261102.md)
preserves both controls and all adverse results. A post-screen PMU probe was
denied by the host policy; no hardware-counter or contention cause is claimed.
Inspect allocation/accounting costs before another selector tweak. Original
Acero/page performance gates remain open; no new package acceptance is claimed.

**Stack-only page headers rejected.** The bounded compact-protocol prototype
passes 44 native/C, public probes and 15 fatal sanitizer checks on Linux/M4.
All 198 screen processes validate, but M4 has no useful throughput gain and
Linux mixed-file plain loses every pair (.839 speed, 1.178 CPU against the
current default). Separate profiled runs reverse that loss; they do not replace
unprofiled evidence or establish a cause. Keep the
[prototype and replay recipes](../benchmarks/experiments/page_header/README.md)
outside production. The useful compatibility guard stays: a literal valid
ten-byte varint column page decodes through both Arrow and Quixote, and a
five-byte-limit mutation fails both reader suites on both hosts. Restored
production passes 43 native/C, public probes and both fatal reader suites per
host; native probe bytes match the frozen defaults. The mutable experiment
source now contains production plus that test; earlier context policies remain
frozen experiments. The [study](../../arrow-execution-research/notes/quixote-page-header-20261101.md)
preserves 25 verified capsules; duplicate executables/transports are removed.
No new installed-package or original Acero/page performance acceptance is claimed.

**Borrowed completion owner rejected.** The closure already owns each query;
borrowing that owner for its stack completion guard removes retain/release
operations in both hosts' generated code. All 47 native/C, public probes,
59 tooling and 21 fatal sanitizer checks pass per host. All 198 three-block
screen processes validate, but Linux mixed-file plain loses every throughput
pair against the exact parent (.842 speed, 1.190 CPU). Saturated plain actual
p99 is 1.742x parent on Linux and 1.339x on M4. Keep the ownership experiment
as a reproducer and restore the qualified parent. Fewer atomics do not establish
query performance; the [study](../../arrow-execution-research/notes/quixote-completion-owner-20261101.md)
preserves both controls and every adverse case. The shared sanitizer recipe
now includes both existing runtime suites. Original Acero/page gates stay open.

**First-dispatch preference remains experimental.** A one-worker guard proves
prompt startup with a bounded turn for an older continuation on both executors.
The initial and refined policies each pass 49 native/C and 23 fatal sanitizer
checks per host. Both three-block screens and two seven-block confirmations
validate all 1,386 processes. Against the unsplit parent, M4 mixed plain/TBB
actual p99 improves 28–32% / 23–35% across the confirmations, with throughput and
CPU nearly unchanged. The complete candidate still misses Linux gates: scalar
CPU is 21%/8% higher than default, and mixed-file TBB actual/scheduled p99
regresses in both series. The policy remains a reproducer; unsplit source is restored.
These are default/parent comparisons; original Acero/page acceptance remains
open. The [study](../../arrow-execution-research/notes/quixote-first-dispatch-20261101.md)
retains the rejected refinement, complete tables and exact images. The proposed
NEON nibble-count trial was dropped before editing: the agreed input bypasses
that compaction loop.

**Selection/materialization split rejected.** A resumable boundary between
these phases passes 47 native/C and 19 fatal sanitizer tests on each host,
including real budget exhaustion, cancellation and input-owner guards. All 198
screen processes validate, but every materialized throughput pair loses to the
unsplit context parent. M4 mixed throughput falls about 29%, with CPU up 38–40%.
The implementation and guards remain replayable patches; the current operator
returns to the unsplit version. Separate Linux/M4 CPU profiles put most running
samples in selection/add kernels. They do not identify a short-query blocking
cause. Inspect kernel costs before another scheduling-policy trial; the
[phase study](../../arrow-execution-research/notes/quixote-context-phase-20261101.md)
keeps the full comparison with both the parent and default engine. No default
promotion or original Acero/page acceptance follows from this experiment.

**Context integration rebased (experimental).** The old patch fails to compile
on the current core: its line-number insertions put factory dispatch in the
class body and duplicate scalar completion. Anchored hunks preserve the core's
release-before-output path. One recipe applies mask/context changes without
building an unused intermediate policy.

Linux/M4 pass 47 native/C, 19 fatal sanitizer and full installed gates, including
273 Parquet Python checks in each backend/runtime configuration and the extra
public C++ consumers. Trace-enabled captures/replays also pass; restored
uninstrumented probes match their qualified images byte for byte. The first
108 cost-screen processes validate and show large materialized-throughput gains
over the current default, alongside adverse M4 short-query and Linux file/TBB
tails. Both seven-block confirmations now validate all 616 processes, including
plain saturation and mixed-file boundaries. Materialized speed is 1.305–1.823x
Linux and 1.313–1.518x M4, winning every pair against the current default.
Keep this staged: M4 mixed actual p99 regresses 8–22% in both series, and Linux
saturated-TBB scheduled p99 also regresses in both. The next discriminator is
separate resumable selection/materialization phases with unchanged kernels and
64K output windows. Default adoption and the original Acero/page gate stay open.
See the
[study](../../arrow-execution-research/notes/quixote-context-rebase-20261101.md).

Automatic review then found generic initialization tracing enclosing execution.
Its scope now ends before invocation, and replay rejects initialization that
contains output publication in the publishing task. A captured native failure
reproduces the finding; corrected Linux/M4 captures pass. The uninstrumented
images remain byte-identical, so the cost results above stand. Discard the old
captures' generic initialization measurements.

**Borrowed scalar input (retired).** A finite-input lease avoids cloned batch
descriptors and lets a 512-column nullable/offset reduction fit 64 KiB. The
candidate passes 43 native/C and 13 fatal sanitizer checks per host, full
installed qualification and all 1,122 screen/confirmation processes on Linux/M4.
It fails the latency gate: the two seven-block Linux series repeat mixed-TBB
scheduled-p99 costs of 1.063x/1.059x and mixed-file/plain actual-p99 costs of
1.050086x/1.186x against `bf873bc`. The cause is unresolved. Scalar throughput
medians improve modestly, but do not excuse those losses or establish the
Acero/page targets.

Keep the implementation and guards as replayable experiment patches. The
restored default passes all 43 native/C checks and public probe checks on both
hosts; each probe is byte-identical to its pre-experiment control. See the
[study](../../arrow-execution-research/notes/quixote-scalar-input-20261101.md).
The context rebase above uses this qualified default and preserves its corrected
finite-completion path.

**Finite completion review corrections.** Automatic review identified a working
memory regression and an installation-test filename collision. Both reproduce
on Linux/M4 before the corrections. A same-runtime table with 512 nullable
columns now reduces within 128 KiB, verifies real 16 KiB exhaustion, drains and
keeps all 512 sums valid after runtime shutdown. Consumed work and imported
descriptors are released before allocating the scalar result. The experiment
test has a unique filename; the actual recipe now stages beside the normal
Python suite while retaining collision rejection.

Both hosts pass 43 native/C, 13 fatal sanitizer and 75 tooling checks. Full
installed qualification passes all four native configurations, nine consumer
variants and 271 Python checks per Parquet plain/TBB/alternate-runtime setting.
All 198 fresh screen processes validate with identical held capacities. Keep
the costs: several Linux actual-p99 medians are 9–29% higher than `22776c2`,
and M4 file/plain actual p99 is 11% higher. These are three-block observations,
not confirmed regressions or a new speed claim. The performance gate stays open;
the earlier confirmation figures below describe the pre-correction image.
See the [review study](../../arrow-execution-research/notes/quixote-finite-review-20261101.md).

**Finite scalar completion (integrated).** Collected scalar aggregates over
finite tables can publish in the final data invocation once every acquired
accumulator has settled. A gated one-worker test fails before the change and
passes on plain/TBB, including nullable offset input and cancellation/drain.
Linux and M4 each pass 43 native/C and 13 fatal sanitizer checks. Full installed
qualification passes four native configurations, nine consumer variants and
all 271 Python checks in each Parquet plain/TBB/alternate-runtime configuration.

The pre-correction `22776c2` validates all 1,122 screen/confirmation processes.
In its two seven-block series,
mixed-memory actual short-query p99 is .382–.501 of the original engine on Linux
and .511–.592 on M4, with equal held capacities. Long-query throughput is largely
flat; scheduled p99 improves substantially on Linux and only about 2% on M4.
Do not claim an isolated Linux scalar gain: it loses about 4% against the matched
control in both confirmations. M4 saturated-TBB actual p99 regresses in series A,
and Linux file/TBB tails regress in B against the original controls; both reverse
in the other series. No >5% CPU/p99 median regression repeats in both orderings
against either control. This accepts a narrow latency improvement, not the
original Acero/page throughput or memory gate. The first package attempts also
preserve a stale prototype-test failure; the owning harness now accepts extra
checks without modifying source. See the
[study](../../arrow-execution-research/notes/quixote-finite-default-20261101.md).

**Tiled mask/add projection (retired).** The guarded helper retains the existing
dense output kernels and checks every tile against caller-owned output capacity.
Native/portable and fatal sanitizer qualification passes on Linux/M4. All 792
count-first and output-capacity screen processes validate. Count-first loses on
both hosts; scratch/copy loses every Linux case and all but one M4 shape. Even
oracle-sized direct output loses the four large Linux medians. Reject query
integration and a buffer rewrite based on this evidence. The sidecar registration
is removed from both reused configurations; public-query smoke checks pass and
query/core images remain byte-identical to the qualified parent. Keep the
maintained helper, recipes, controls and adverse records for reproduction. See
the [study](../../arrow-execution-research/notes/quixote-tiled-projection-20261101.md).

**Grouped AVX2 mask extraction (retired).** A maintained preallocated C++ probe
checks complete mask words and exact counts at three input sizes. All 72 kernel
processes validate; grouped movemask extraction improves less-than medians 2–7%
and large-input equality 11–12%. Native/portable guard-page suites and fatal
sanitizers pass. All 27 isolated public-query processes also validate, but the
matched one-worker median is flat and matched five-worker TBB loses about 5%
throughput with 6% more CPU. Original/relinked controls vary materially; retain
both and retire the unroll. The next discriminator should isolate dataflow and
working-set size while retaining the dense output kernel. This Linux kernel
trial adds no broader performance acceptance. See the
[study](../../arrow-execution-research/notes/quixote-select-unroll-20261101.md).

**Shared-executor screen and capture retirement.** A private snapshot prototype
lets CPU and I/O tasks use one executor while keeping independent dispatch
limits and a combined execution bound. Default factories still use separate
pools. Linux and M4 each pass 49 native/C and 13 fatal sanitizer checks, public
probe checks and explicit shared memory/file probes on both backends. The real
separate-pool control fails the combined-concurrency and queue-capacity guards.
M4 also exposed a default plain-pool bug: moving a small `std::function` can
retain its owner in the queue after `Drain()`. A focused test fails before
swapping the queue slot into an empty local task and passes afterward. That
small fix belongs to the normal pool. All 240 policy-screen processes validate,
but M4 file throughput loses 9–19% against matched separate-pool controls; shared
CPU-eight also adds 30–59% memory CPU cost there. Linux gains have material
CPU/tail losses. Reject the policy and restore the prior private ABI, wrapper
and probe; both restored builds pass 47 native/C and 11 fatal sanitizer checks
plus the public probe suite. Qualification images are frozen and verified before
reclaiming 4.3 GiB on Linux and 1.6 GiB on M4. Keep the normal-pool capture fix;
no new performance acceptance is claimed. See the
[study](../../arrow-execution-research/notes/quixote-shared-executor-20261101.md).

**Installed context projection qualified.** The staged masked/context candidate
passes fresh-wheel and relocated C++ qualification on Linux and M4. Core, Arrow,
TBB and Parquet native configurations pass 24/25/39/46 checks per host; enabled
Parquet wheels pass all 273 Python checks on plain, TBB and an alternate loaded
TBB runtime. Required RecordBatch input fits 200 KiB, a 512-batch finite Result
fits 64 KiB, real 4 KiB exhaustion drains, and retained outputs survive close.
An additional C++ consumer exercises collect/stream through installed headers
and C Stream output on both executors, without Arrow linkage. The 110 audited
source files match `f599be7` apart from the two recorded integration patches;
wheel and native source bytes agree. The preexisting Python control fails its
200 KiB check; an older C++ SDK passes, so this does not isolate binding overhead.
Default integration and measured installed performance remain open. See the
[qualification](../../arrow-execution-research/notes/quixote-installed-context-20261101.md).

**Masked baseline restored; two SIMD trials rejected.** Restore the fixed-range
context implementation from `9c6b72d`; dynamic windows and fused projection stay
in Git and verified capsules. A weighted AVX2 selector passes Linux/M4 native
and sanitizer checks, but all three mixed-TBB p99 pairs regress, so restore it.
An eight-row dense-add screen then warrants two seven-block Linux series: all
336 processes validate, but mixed-TBB p99 regresses in both series against the
fixed parent and original-Acero targets still fail. Restore the original add
loop too. Expanded quarter-pattern guards stay; the explicit output no-alias
annotation produces the original native image and makes no speed claim.
Reuse the fixed-parent screen and acceptance recipes with explicit seeds;
duplicate per-trial recipes recover from capsules. Default integration and
installed API performance remain open. See the
[mask study](../../arrow-execution-research/notes/quixote-vector-masks-20261101.md)
and [add study](../../arrow-execution-research/notes/quixote-dense-add-20261101.md).

**Count then direct fused projection (rejected experiment).** Guarded exact-sized
output first faults with unbounded sparse SIMD stores; bounded AVX2/NEON tails
and independent vector-count checks then pass. Both hosts pass 51 native and
13 fatal sanitizer checks plus probe/tool suites. All 162 three-way processes
validate. Removing scratch/copy improves that rejected parent, but all fourteen
memory-throughput medians still lose to the original masked dataflow. Keep the
masked parent as the working control. Six validated Linux profiles place 82–93%
of candidate CPU samples in count/fused output, with output the larger component.
The mask/add follow-ups above retain their adverse results; flat samples do not
distinguish instruction cost from cache effects. The default core remains
unchanged. See the
[study](../../arrow-execution-research/notes/quixote-count-projection-20261101.md).

**Fused scratch/copy projection (rejected experiment).** AVX2/NEON and portable
guards agree on all sixteen-row patterns, signed extrema, aliases, offsets and
tails. Both hosts pass 51 native and 13 fatal sanitizer checks plus probe/tool
suites, including the existing 200 KiB public query. All 108 paired processes
validate, but every memory-throughput pair loses: mixed speed is 0.64–0.69x on
Linux and 0.77–0.80x on M4, with higher CPU and worse tails. Keep it outside the
default engine. Next isolate scratch/copy from fusion with vectorized counting
and direct exact-sized output. See the
[study](../../arrow-execution-research/notes/quixote-fused-projection-20261101.md).

**Dynamic bounded windows (experimental).** A real paused-invocation guard fails
the fixed-range parent and passes dynamic ordinal claims on Linux/M4 and both
executors. Out-of-order completion, real PMR exhaustion, cancellation and drained
accounting are covered; each host passes 47 native, nine fatal sanitizer and
probe/tool checks. All 780 screen/follow-up processes validate. M4 clears the
numerical original-Acero memory target in both seven-block series, with modest
mixed gains over the fixed parent. Linux still misses throughput/win-count
criteria and repeats a saturated short-query p99 regression against that parent.
Keep this prototype outside the default engine and retain the exact fixed-range
control for further kernel/dataflow work. See the
[study](../../arrow-execution-research/notes/quixote-dynamic-windows-20261101.md).

**Original-control memory qualification.** Two independent seven-block series
validate all 504 processes, keeping Acero CPU counts five through eight, both
candidate executors and the original five-CPU/three-I/O Quixote allocation.
M4 meets the numerical throughput/CPU/tail criteria against all four counts.
Linux misses the 20% target in three comparisons against eight CPUs; its second
saturated series gains only 12–17%. Keep the full gate open. Linux CPU profiles
put 78–88% of candidate samples in mask/add kernels. A sixteen-row AVX2 selector
passes 47 native and nine fatal sanitizer checks per host, but regresses mixed
throughput and tails and is rejected. Original source, Linux probe/core archives
and M4 probe are restored exactly; new guarded pattern coverage stays. All 180
resource-tuning processes also validate, but extra workers cost 15–36% more CPU
on M4 for little gain, and worsen Linux saturated CPU/tails. Keep the existing
allocation. The dynamic-window follow-up above does not resolve Linux acceptance. See the
[study](../../arrow-execution-research/notes/quixote-memory-acceptance-20261101.md).

**Borrowed finite-table input (experimental).** The context operator now retains
original immutable input owners and binds column pointers instead of cloning
batch/schema/buffer wrappers. A 512-batch query fits 64 KiB where the parent
fails; 32 KiB exhaustion rolls back. Aliases, same-ledger inputs, independent
offsets, unaligned buffers and foreign-release ordering are covered. Both hosts
pass 47 native checks, seven fatal sanitizer checks and probe/tool suites.
All 192 three-block comparison processes validate. Against nonblocking input
cloning, Linux mixed throughput improves 22–31% and M4 9–13%, with less median
CPU. M4 still loses 7–11% throughput and adds 15–30% CPU versus the earlier
finite-64K prototype; saturated actual p99 also regresses against nonblocking.
Keep all controls and keep this outside the default engine. See the
[study](../../arrow-execution-research/notes/quixote-table-bindings-20261101.md).
The separate original-Acero/committed-engine screen validates all 120 processes:
candidate/Acero memory throughput is 1.37–2.15x, with lower CPU and favorable
short-query p99 medians. All three throughput pairs win in every case. Replaying
against committed Quixote also passes exact held-capacity assertions. These
results warrant the required two seven-block series and installed-entry-point
qualification next; they do not establish final acceptance.

**Nonblocking initialization (experimental).** A gated real allocator proves
that the blocking parent prevents unrelated short-result progress with two
workers on plain/TBB and Linux/M4. A single constructor with Waiting followers
passes that guard, cancellation, allocation failure, 47 native checks, the probe
suite and six focused fatal sanitizer checks per host. All 144 screen and 36
observer processes validate. Linux mixed actual p99 falls 58–66% against
finite-64K, but M4 mixed throughput loses 16–17% and CPU rises 29–32%. Keep this
outside the default engine. Traces add about 7–9% tasks; matched native M4
profiles still put 73–74% of Running weight in the unchanged mask/add kernels.
Dispatch counts alone do not explain the CPU loss. Next discriminate input
binding/ownership work and locality before another scheduler policy. See the
[study](../../arrow-execution-research/notes/quixote-nonblocking-initialization-20261101.md).

**Initialization tracing (tooling).** The maintained analyzer now separates
construction owners, overlapping contexts and later entrants, reporting elapsed
and thread CPU time for each. The shared recipe builds, checks the native clock,
measures observer cost and replays both executors on Linux/M4. All 36 process runs
validate. Linux/plain has 1,860 overlapping scopes with median 161 microseconds
elapsed and 6 microseconds CPU; M4/plain has 1,936 at 52 and 3. These identify a
useful experiment, not the cause of every latency miss: tracing itself changes
Linux TBB actual p99 by 28%. This checkpoint adds no scheduling policy; the
nonblocking experiment above follows it. See the
[study](../../arrow-execution-research/notes/quixote-initialization-20261101.md)
and [workflow](experiments.md#scheduler-tracing).

**Finite scalar completion (experimental).** Traces locate three CPU tasks per
short reduction, with much more time in ready queues than invocation work.
Publishing in the final data task reduces this to one, with a real first-task
publication guard and unchanged stream/group/source behavior. Against the mask
parent, M4 mixed throughput gains 41–48% while median actual p99 stays within
2.4%; Linux still misses latency. A 32K projection task loses throughput without
fixing Linux and is rejected. The qualified 64K source, core archives and probe
are restored; each host again passes 47 native checks, the probe suite, six
focused fatal ASan/UBSan tests and 33 tool checks. The default engine is unchanged.
Initialization tracing above follows that miss; smaller tasks alone did not fix
it. See the
[study](../../arrow-execution-research/notes/quixote-finite-completion-20261101.md).

**Context-owned projection (experimental).** A lazy-initialization-only change
does not materially improve M4. A new physical operator gives contexts their
own input/output ranges and reusable masks, sharing a lock only at completion.
Whole-context and separate count/fill windows regress large-query CPU; retain
their adverse results. Selecting and filling within one bounded 64K-row task
reverses that loss in the initial M4 screen: small plain/TBB throughput is
1.63/1.77x the mask control, large is 1.15/1.19x, with lower median CPU. Linux
large TBB remains noisy and near parity. These are three-block implementation
screens, not Acero acceptance. All 47 native checks, the probe suite and four
focused fatal ASan/UBSan checks pass on each host. The component stays outside
the default engine: the broader screen gains 46–47% M4 mixed throughput but
regresses actual short-query p99 about 68%; Linux also loses latency. All 336
process runs validate, including adverse results. Resolve fairness before
package and original-control qualification. Output payload is unchanged;
fewer batch descriptors are not a twofold memory win. The
[study](../../arrow-execution-research/notes/quixote-context-projection-20261101.md)
links the preserved variants and evidence. Eight verified capsules retain
3,717 members. The latest verified pruning removes 3.42 GiB of completed
qualification images and inactive controls across the two hosts.

**Collection/scaling discriminator.** An ordinal-sorted collection prototype
passes 46 native checks and the probe suite per host, but gains only 1.5–1.7%
five-worker throughput on M4. It is rejected and removed from active source.
Across 84 validated processes, the pre-collector mask image scales worse on
smaller input: five workers are 18% slower than one on M4, with 3.52x CPU cost;
Acero scales 1.84x there. A native small-input profile puts about 39% of Running
weight in the two kernels, versus 75% for large input. This motivated the
context-owned study above. At that checkpoint the original 292 SDK source
files, native core archives and probes were restored on both hosts; three
verified capsules retain 1,075 members and completed
qualification/profile files are reclaimed. See the
[study](../../arrow-execution-research/notes/quixote-collection-scaling-20261031.md)
and [reusable scaling recipe](experiments.md#measure-and-replay).

**CPU core attribution (tooling).** The maintained CPU analyzer now reports
sampled time by recorded core for each ranked function, preserving image identity,
recursive-frame handling and unknown coverage. All six CPU replay checks pass on
Linux/M4. Replay of the saved committed-engine capture and a fresh native M4
capture/export/replay both succeed. The fresh five-worker mask capture validates
4,096 queries and records 16,172 ms of running-sample weight, with 1 ms missing
stacks and 72 ms unsymbolized leaves. Both kernel paths have P/E-core samples;
this does not establish the cause of the scaling loss or accept the candidate.
The [shared workflow](experiments.md#native-cpu-profiles) replaces local analysis
drivers; two verified capsules retain 230 members in
`arrow-execution-research/results/quixote-core-attribution-20261031`.

**Original Acero memory comparison (initial).** The shared runner now supports
per-engine arguments and additional literal checks, with unavailable held-memory
accounting rendered as null. Three-block screens validate 168 processes across
Linux/M4, keeping the original Acero image and a matched control. The mask
candidate's plain-pool throughput versus original Acero is 1.94/1.98x with one
worker, 1.56/1.18x with five, and 1.24/1.24x mixed. CPU/query is lower; saturation
is near throughput parity. M4's candidate scales only 1.35–1.38x from one to
five workers, versus Acero's 2.32x. Investigate parallel execution costs before
more leaf tuning. Held-memory accounting is not comparable, and no memory win
is claimed. Full tuned/same-split and two seven-block series, nullable coverage
and original file/page gates remain open. See the
[control study](../../arrow-execution-research/notes/quixote-engine-controls-20261031.md)
and [engine recipes](experiments.md#measure-and-replay).

**Compact predicate masks (experimental).** A versioned benchmark component
uses one bit per input row and exact-sized required int64 output. Coalescing
adjacent full words replaces M4's repeated 64-row bodies with a dense vector
loop. Against the previous mask prototype, five-worker M4 throughput improves
11–12% and CPU/query falls 16–17%. The full three-block committed-engine screen
gains 17%/30% one-worker memory throughput on Linux/M4; five-worker plain gains
19%/8% with lower CPU. Held output capacity is unchanged. Both SDKs pass 45
checks and the probe suite, including plain/TBB public queries under 200 KiB;
Linux passes two fatal component guards and M4 passes four fatal component/budget
guards. Seven-block file confirmation retains a 13% Linux scheduled-p99 increase
with wide pair variation. Keep the component outside the default pipeline;
original Acero/page acceptance remains open. The 8K morsel variant is rejected.
See the [dense-range study](../../arrow-execution-research/notes/quixote-mask-ranges-20261031.md),
[earlier mask study](../../arrow-execution-research/notes/quixote-masked-projection-20261031.md),
[rejected index-proof study](../../arrow-execution-research/notes/quixote-selected-runs-20261031.md)
and [reproduction workflow](experiments.md#compact-predicate-masks).

**Committed-engine CPU profiles (diagnostic).** Profiles now use clean committed
engine source at `fd3fcf6`, rather than the stacked scheduler experiments.
Linux/M4 each pass 41 SDK native checks and the probe suite. A reusable macOS
capture/replay recipe reports function/image identity and unknown-stack coverage;
its full recording path passes on M4, and Linux passes 121 Python/tool tests
with 187 skipped. M4 memory captures place about 77% of running-sample weight in
selection and projection. Linux's one-worker memory capture similarly places
90% in those kernels. Parquet captures also show substantial read/system-call
sample weight, without establishing its underlying cause. These are diagnostic
captures, not unprofiled performance comparisons. See the
[profile note](../../arrow-execution-research/notes/quixote-root-profile-20261031.md)
and [CPU-profile workflow](experiments.md#native-cpu-profiles).

**Between-column cancellation (staged).** An accepted Parquet I/O callback can
begin another column read after cancellation. The locked observer fails its cost
screen. An atomic observer and a smaller callback remove the large M4 throughput
loss, but seven-block confirmation retains Linux TBB file actual/scheduled p99
ratios of 1.131/1.110 against the original control. Keep that version unaccepted.
An explicit stopping phase keeps atomic loads out of locked scheduler paths but
does not consistently clear TBB actual-p99 differences: M4 file/memory ratios
remain 1.066/1.072 against the original control. Keep both versions staged;
measure ready/service/caller delays before changing state representation again.
All 420 screen/confirmation processes validate. Root passes 38 native/C and 10
focused fatal checks; full F72 SDKs pass 39 native/C and 10 fatal checks per host.
These are scoped implementation experiments, not Acero acceptance. See the
[current note](../../arrow-execution-research/notes/quixote-column-cancel-atomic-20261031.md)
and [earlier locked-check note](../../arrow-execution-research/notes/quixote-column-cancel-20261031.md).

**Scheduler tracing (diagnostic).** Opt-in private hooks now link caller, query
and task lifetimes through output handoff, capture release and executor settlement.
Both hosts pass 44 SDK native checks and five fatal tracer checks; normal Root
passes 38 native checks. All 54 final observer-screen processes validate, and
18 profiles replay 38.8 million events. Recording loses 8.5%/15.8% file throughput
on Linux/M4; even disabled hooks perturb Linux's file case. These traces do not
establish an engine gain or the cause of the earlier tails. Unprofiled M4 arrival
lag is about 10 ms at p99, versus 0.198–0.279 ms actual query p99. Compare matched
instrumented controls and native caller thread states next. See the
[tracing note](../../arrow-execution-research/notes/quixote-task-tracing-20261031.md)
and [tool usage](experiments.md#scheduler-tracing).

**Native caller states (diagnostic).** A reusable macOS System Trace recipe and
replay tool correlate benchmark deadlines with native caller IDs and sleep
intervals. With 128 short callers, busy/quiescent M4 captures show arrival-lag
p99 of 10.055/10.094 ms and blocked time beyond the requested sleep of
10.001/10.009 ms. Runnable/preempted p99 is 32.6/74.3 us; state coverage is
complete. Quiescent long work finishes before the first short arrival, so these
captures do not support long-query CPU contention as the cause of that delay.
The OS wakeup policy and earlier actual-query tail differences remain unresolved.
Both trace-disabled F72 SDKs pass 39 native checks and their probe suites;
tracer helper checks pass on both hosts. These are profiled diagnostics, with
no engine performance or installed-package acceptance. See the
[caller-state note](../../arrow-execution-research/notes/quixote-caller-state-20261031.md)
and [native recording instructions](experiments.md#native-caller-scheduling-on-macos).

**Metadata accounting and allocation ownership (#n7jr, staged).** A metadata
counter separated from the admission/buffer mutex improves F72 mixed-memory
throughput 10–12% on M4, but Linux TBB actual short-query p99 regresses 8.4%
in seven-block confirmation. Removing a duplicate ledger owner from each private
allocation adds no consistent gain and worsens M4 TBB actual p99 versus the
counter-only image. Both changes remain outside tracked engine source.
All 268 measured processes validate. Both SDKs pass 39 native checks and their
probe suites; Linux Root/M4 SDK pass 13 focused fatal checks per candidate.
These compare the same staged F72 parent, not accepted Root or Acero. See the
[metadata note](../../arrow-execution-research/notes/quixote-metadata-accounting-20261031.md).

**Thread CPU attribution (diagnostic).** The shared tracer now records caller
and worker thread CPU time, with clock and ownership validation during replay.
An actual busy-worker/sleeping-caller test distinguishes CPU use from blocked
wall time on Linux and M4. Both instrumented SDKs pass 45 native checks and six
fatal tracer checks; normal Root passes 38 native checks. All 108 observer-screen
processes validate, and 36 captures replay 82.7 million events. Recording costs
about 10%/16% file throughput on Linux/M4 against the matched production image.
In the instrumented Linux TBB memory case, the atomic metadata candidate's
slowest callers spend more time off CPU despite lower worker CPU time. The
completion-to-observation interval also grows; it includes notification,
scheduling and runtime-mutex reacquisition. This does not establish the cause
of the unprofiled regression or accept the candidate. See the
[CPU attribution note](../../arrow-execution-research/notes/quixote-thread-cpu-20261031.md).

**Completion observation (#n7jr, unaccepted).** Per-query atomic waits improve
Linux TBB memory throughput about 4%, but clean three-block screens retain
12–14% higher Linux TBB actual p99. Isolating zero-timeout polling still raises
Linux memory/TBB actual p99 about 21%; M4 memory/TBB throughput loses 2%.
Neither candidate enters the engine. Both pass 41 SDK native checks and
17 focused fatal checks per host; Root passes 40 native checks. Retain the
concurrent waiter/drain guard and a workspace lock that prevents runner-owned
archive maintenance from overlapping timing. Linux's initial overlapping screen
is invalid and preserved; all 90 processes validate, with 72 used for comparison.
Root's four pre-existing research files match their original hashes. End this
completion-state experiment and profile the current Root pipeline before more
scheduler changes. See the
[completion note](../../arrow-execution-research/notes/quixote-completion-wait-20261031.md).

**Single-pass required projection (#sbhf, rejected).** A private filter/add path
removes selection indices using budgeted value scratch and exact-sized output.
M4 one-worker throughput improves 36%, but five-worker gains only 3%; mixed plain
loses 6% and saturated actual p99 rises 8%. Linux parallel CPU/tails also regress.
Direct output improves M4 five-worker speed 6%, but retains about 2x output backing.
Neither version enters the engine. All 150 measured processes and 6,912 short
results validate; these are three-block screens, not full acceptance.

Native M4 profiles put 80.5% of direct-output Running samples in the fused
kernel. That locates hot work without establishing a cache or scheduler cause.
See the
[single-pass note](../../arrow-execution-research/notes/quixote-pass-project-20261031.md)
and [verified evidence](../../arrow-execution-research/results/quixote-pass-project-20261031/manifest.json).

**Compaction tiles (#sbhf, rejected).** A direct store for fully selected SIMD
groups loses 24% on random-half M4 input. Uniform-prefix tiles remove that loss;
four-row NEON loops generate paired loads/stores, but improve the target clustered
leaf only 1%/3% with one/five workers. All-selected gains 20%/11% do not establish
whole-query throughput. Stop this tuning branch before an engine build.
All 360 replay processes validate; final guarded modes and deliberate faults
pass on both hosts. Linux's unchanged x86 text reuses its prior adverse screen.
See the [tile note](../../arrow-execution-research/notes/quixote-full-group-20261031.md)
and [verified evidence](../../arrow-execution-research/results/quixote-full-group-20261031/manifest.json).

**Writer page batching (#c2vs).** Keep one page per CPU invocation. A four-page,
32K-row prototype reduces CPU submissions about 30%, but the two long Linux
nullable/plain series lose 15–16% throughput and raise actual short-query p99
18–21%. Required/plain writes gain 9–10% on Linux and 13% on M4; those gains
do not justify the nullable regression.

Moving type selection outside the page loop does not remove the loss. Its
three-block Linux screen gains about 2% with one worker but loses 16% with four;
the concurrency effect is unresolved. Both candidates pass native and fatal
sanitizer writer suites on both hosts. All 1,224 measured processes and 92,928
short-query results validate, with original and relinked controls retained.
Default PLAIN encoding remains unchanged. Source-line profiling subsequently
identified the delta block reductions optimized below; scheduling is unchanged.
See the [invocation note](../../arrow-execution-research/notes/quixote-writer-quantum-20261031.md)
and [verified evidence](../../arrow-execution-research/results/quixote-writer-quantum-20261031/manifest.json).

## Latest accepted changes

**Foreign buffer release (#n7jr).** The memory suite now drops the caller's
ledger reference, retains a sliced foreign buffer, and checks settled import
accounting from the final owner callback while the ledger is still alive.
A premature-release mutation fails this guard on Linux/M4; restoration passes.
Root passes 38 native checks and the fatal memory check. Engine behavior is
unchanged; the metadata/ownership optimizations above remain unaccepted.

**Cancellation boundaries (#n7jr).** New registered tests cover queued admission,
retained output and accepted source I/O, including same-session retry. A premature
drain fault fails on both executors/hosts. Linux passes 38 native/C/consumer tests
and four focused fatal cases; M4 passes four native and four fatal sidecar cases.
No runtime behavior changes.

A native baseline validates 9,216 final samples. Four-worker output drain p99 is
79–85 us on Linux and 175–180 us on M4; I/O settlement after source release is
62–71 us and 132–144 us. Linux measures accepted Root; Apple uses the unchanged
research F72 parent. Busy CPU, actual Parquet I/O and matched Acero cancellation
remain open. See the [cancellation note](../../arrow-execution-research/notes/quixote-cancellation-20261031.md)
and [verified evidence](../../arrow-execution-research/results/quixote-cancellation-20261031/manifest.json).

**Required projection boundaries (#sbhf).** Public queries now test required
inputs with absent validity bitmaps, independent predicates, reversed operands,
signed wraparound, row offsets 0–7, tails through 17 rows and retained streams. The
accepted Linux engine passes both query suites natively and fatally. On the
research ABI, a wrong-lane mutation passes the old suites and fails the expanded
suites on Linux/M4, both executors. Engine behavior is unchanged.

**AVX2 delta block reductions (#e0xm).** The private encoder now uses runtime-selected
AVX2 for full difference/minimum and residual blocks. Stack scratch is explicitly
disjoint from input; tails retain the portable loops. Native/fatal writer suites,
scalar controls and byte comparisons against `7982c88` pass on Linux/M4. New
258/514-value tests catch a missing carry after full 64-bit blocks. Apple codec
text matches its control and native throughput stays flat.

Two seven-block Linux series improve required four-worker writer-prototype speed
27% on plain and 39–40% on TBB, with lower CPU. Nullable plain mixed writes gain
13–14%, with favorable actual/scheduled tails against the original. Nullable TBB
actual p99 still regresses about 13%; automatic selection stays staged and the
public writer stays PLAIN. These gains do not close the original Acero/page gates.

The full SDK/consumer/wheel matrix passes on both hosts, refreshing current
public/default correctness and embedding evidence. Installed Parquet Python
suites pass 271 checks per executor and alternate TBB; core wheels pass 84 with
187 skipped. Python speed is unmeasured. See the
[block-reduction note](../../arrow-execution-research/notes/quixote-delta-blocks-20261031.md)
and verified [codec](../../arrow-execution-research/results/quixote-delta-blocks-20261031/manifest.json)
and [package evidence](../../arrow-execution-research/results/quixote-delta-blocks-20261031/packages-manifest.json).

**Fixed-width delta packing (#e0xm).** The private encoder now packs eight values
per group with constant shifts/stores and zero-filled tails. Native, scalar,
mutation and fatal sanitizer checks pass on Linux/M4; encoded bytes match
`0521730` across all widths and page tails. Apple O2 uses NEON in the 5-bit hot
loop as well as widening/copy paths. Both executor writer suites pass.

Two seven-block series improve nullable writer-prototype throughput 2.72× Linux
and 2.26–2.28× M4 over the exact previous delta prototype, with the same files;
all 14 pairs beat both original and naive relink controls by at least 20%.
Automatic writer selection stays staged after repeated mixed-query p99 misses.
Default/public APIs are unchanged; its original package baseline was `0521730`.
The block-reduction matrix above refreshes current embedding evidence.
See the [packing note](../../arrow-execution-research/notes/quixote-parquet-packing-20261031.md)
and [verified evidence](../../arrow-execution-research/results/quixote-parquet-packing-20261031/manifest.json).

**Budgeted integer delta encoder (#e0xm).** A private, independent encoder now
has fixed scratch, PMR output and official Arrow wire-oracle coverage across
integer widths, offsets, tails and wraparound. Linux passes 34 native/C and 34
fatal checks plus 280 editable Python checks; M4 passes 39 native/C and 39 fatal
checks. Both canonical SDK/wheel matrices pass. Real carry/frame mutations fail;
scalar controls agree. Apple O2 uses NEON for 32/64-bit differences and reductions.

Automatic writer selection remains staged. Two seven-block series show roughly
10× required-ramp and 2× nullable-ramp throughput over the PLAIN writer, with much
smaller files. Matched Arrow delta controls are retained. M4 actual short-query
p99 regresses in both fully overlapping required-column series, so the default
writer stays PLAIN. Separate profiles move the main CPU cost from Zstd to delta
encoding; variable-width packing is the next kernel target. The original
Acero/page performance gates remain open. See the
[writer note](../../arrow-execution-research/notes/quixote-parquet-delta-writer-20261031.md)
and [evidence](../../arrow-execution-research/results/quixote-parquet-delta-writer-20261031/manifest.json).
Replay verifies 5,362 members, 1,376 timed processes, 57,344 short-query results
and 26 native archives. Both research parents are restored exactly; temporary
builds and environments are pruned. Active builds are 64.0/80 GiB Linux and
11.7/80 GiB M4.

**Integer delta Parquet input (#e0xm).** The standalone reader now accepts
DELTA_BINARY_PACKED on INT32/INT64 storage, including Date32 and integer-backed
decimals. Fixed page-backed state supports sequential reads and selected
skipping without a decoded-page scratch buffer. Block geometry, varints, used
widths, padded bodies and value/null counts are validated with modular integer
arithmetic. The existing DuckDB V2 fixture now reads successfully; its bytes
remain unchanged. The writer still emits PLAIN/V2.

Actual Quixote source passes 34 native/C and 34 fatal checks on Linux, 39 of each
on M4, and both canonical installation matrices. Parquet wheels pass 271 Python
checks per executor and on alternate TBB; core wheels pass 84 with 187 optional
skips. Relocated C++ consumers and load-order/closure checks pass. Root Linux
pytest passes 280 per executor. All packed widths, offsets, tails and wraparound
match independent goldens; real overflow/skip mutations fail on both hosts.
Vectorization-disabled controls also agree. Apple O2 vectorizes 32-bit arithmetic
runs; its 64-bit loop remains scalar. No throughput gain is claimed.

The [delta note](../../arrow-execution-research/notes/quixote-parquet-delta-20261031.md)
and [verified evidence](../../arrow-execution-research/results/quixote-parquet-delta-20261031/manifest.json)
separate the research parent from the actual Root source. Eight capsules replay
3,462 members and 26 nested native archives; manifest SHA256
`78ce133eb4f86a38b573b796a39e476c3544e34b35b815ac3e03f8261196468a`.
Both research parents are restored exactly; temporary builds/environments are
pruned. Active builds are 63.7/80 GiB Linux and 11.6/80 GiB M4. Next implement
and measure a delta writer against the exact PLAIN and matched Arrow controls.
Original Acero/page, CPU/p99 and memory performance gates remain open.

**Executor capture retirement (#c2vs).** A new guard holds destruction of the
final task's captured owner and requires Drain to wait for it. The real pool
fails this guard if it reports idle before releasing captures. Linux root
passes both executor suites natively and fatally; the same guard passes on the
qualified research parent on Linux/M4. Engine scheduling is unchanged. The
[handoff note](../../arrow-execution-research/notes/quixote-writer-handoff-20261031.md)
records the rejected policy that motivated this coverage.

**Writer row-group boundaries (#c2vs).** New public tests check single-column
and mixed decimal/date output through official Arrow across ten groups, including
a fully null group, odd boundaries, unaligned inputs and one through four
contexts, with both codecs.
The Linux root passes both writer suites natively and under fatal sanitizers.
The one-lookahead pipeline passes these checks natively and fatally on Linux/M4;
its adoption remains open.

**Parquet validity boundaries (#c2vs).** Public writer tests now cover every
8-row null pattern, all source bit offsets, exact-size bitmaps and unaligned
int64/date32/decimal128 values across page, batch and row-group boundaries.
Official Arrow verifies values/nulls for both codecs; nullable columns without
bitmaps are included. A wrong-bit mutation fails. The Linux root passes both executor
suites natively and under fatal sanitizers. Native M4 checks use the same writer
on the staged parent. The tested encoder optimization stays outside the engine.

**Typed projection boundaries (#0yge / #41hx).** Permanent public query tests
cover nullable integer, Boolean, date and decimal outputs across offsets and
tails, dense/sparse selections and retained streams. Real budget exhaustion
drains and permits retry; null arithmetic masks checked overflow. Accepted
plain/TBB query suites pass natively and under fatal sanitizers on Linux/M4.
Missing-tail and reversed-bit mutations fail. Engine behavior is unchanged;
the packing/continuation composition below remains staged.

**Memory invocation bounds (#41hx).** New guards place a decimal fault after
the 32K-row boundary or after a sequence of empty batches. The first invocation
must yield before that fault, and cancellation there must drain without another
invocation. Accepted and staged engines pass on plain/TBB, natively and under
fatal sanitizers, on Linux/M4. Removing either staged bound fails its guard.
Accepted engine behavior is unchanged; the continuation optimization below is
still outside the default library.

**Cancellation between a Parquet header and body (#41hx).** A new large PLAIN
page regression blocks its header read, cancels the query and verifies that no
body read starts and working/reserved storage drains. The earlier short-file
case did not exercise page growth. The experimental page-fill path fails this
case when its post-read stop check is omitted. Accepted engine behavior is
unchanged; the asynchronous prototype below remains staged.
Linux passes 34 native and 34 fatal checks. M4's full Parquet suites pass on
both executors natively and under fatal sanitizers using the accepted engine.

**Budgeted Parquet reader state (#41hx).** Column readers now live directly in
the existing budgeted cursor vector. Their row-group lifetime needs no separate
heap owner. Read policy, kernels, scheduling and public APIs are unchanged.
Linux and M4 each pass 39 native/C and 39 fatal sanitizer checks, 259 installed
Python tests per executor and relocated static consumers (6 plain, 6 TBB,
7 official-Parquet-first).

The 408 paired diagnostic processes include two independently ordered
seven-block series per host. They show no consistent speedup; CPU and tail
effects vary between series and unchanged controls. This is an ownership and
accounting cleanup, not performance acceptance. Source `b636f5d1`, exact images,
failures and adverse results are preserved in the
[reader note](../../arrow-execution-research/notes/quixote-io-work-20261030.md) and
[qualified-source capsule](../../arrow-execution-research/results/quixote-io-work-20261030/handoff/manifest.json)
(826 verified members; manifest SHA256
`7e907e04e6d7994ed255e9136a1fe3978c20ae98437c623a2a85616270edd67d`).
Original Acero/page, memory, CPU/p99, writer and embedding performance gates
remain open.

**Decimal overflow corrections (review 4382).** Mixed-scale addition now permits
cancellation before rescaling, and nested checked arithmetic skips rows made
null by another branch of the final expression. Both reported failures were
reproduced through installed APIs before fixing them. Public Python and native
regressions cover operand order, signs, null comparisons/aggregates and genuine
overflow; 600 boundary additions also match an independent Python integer oracle
on each host.

Corrected source `193b8e53` passes 39 native/C and 39 fatal sanitizer checks per
host, 240 installed Python tests per Parquet configuration and 83 passed/157
skipped in core configurations. Root pytest passes 244. The two-scale Q6 answers,
30-artifact embedding matrix and downstream closure remain qualified. Current
600,572-row diagnostic wall medians for plain/TBB/DuckDB are 6.932/6.479/7.004 ms
on Linux and 3.785/4.098/4.201 ms on M4. These separate runs do not establish a
speedup from the fixes; the reference timings also changed. TBB still consumes
more CPU, and the original performance gates remain open.

The [correction note](../../arrow-execution-research/notes/quixote-decimal-corrections-20261028.md)
and [recovery capsule](../../arrow-execution-research/results/quixote-decimal-corrections-20261028/manifest.json)
preserve the review, failing cases, corrected source and final artifacts.

**Exact decimal Q6 (#n5xc).** Precision/scale travel through typed literals,
Arrow interchange, comparisons, checked addition/multiplication and scalar/grouped
sums. Wide partial sums preserve cancellation; integer accumulation stays narrow
and modular. The private reader supports DECIMAL on INT32, INT64 and fixed bytes
1–16, retaining narrow scan values until Arrow publication. The writer emits
canonical fixed 16-byte decimals. See the [decimal contract](design/decimals.md)
and [runnable Q6 example](../examples/tpch/q6.py).

Both hosts pass 39 native/C and 39 fatal sanitizer checks. Each installed
Parquet configuration passes 238 Python tests; core configurations pass 81 with
157 optional checks skipped. Each host qualifies 30 registered artifacts, relocated
C++ consumers, copied Python examples, alternate TBB loading and downstream
closure. Root Python checks pass 242 tests. Independent DuckDB DBGEN files with
60,175 and 600,572 rows give exactly 1,193,053.2253 and 11,803,420.2534 through
both installed executors on both hosts, within an 8 MiB working budget. This is
budget qualification, not a peak-process-memory comparison.

Exploratory warm-file Python Q6 medians at 600,572 rows are 8.169/6.925/7.960 ms
on Linux and 3.800/4.109/4.223 ms on M4 for plain/TBB/DuckDB. The runs include
planning and scalar result consumption with four CPU threads. TBB uses about
9%/20% more CPU than plain on Linux/M4. These are one seven-block diagnostic
series per host with installed `-O3` wheels; they do not replace the original
native `-O2` Acero controls, independent confirmation series or mixed-load gates.
Plain remains the default. GCC compile cost is tracked separately as #fc6z;
qualification now gives build commands a configurable 1,200-second deadline.

The [feature note](../../arrow-execution-research/notes/quixote-decimal-q6-20261028.md)
and [source/qualification capsule](../../arrow-execution-research/results/quixote-decimal-q6-20261028/manifest.json)
retain final source `262d88fa`, inputs, outputs, failures, commands and tested
artifacts. Throughput, actual-memory, compressed-writer and mixed-query latency
acceptance remain open.

**Projection from mixed flat Parquet schemas (#w73r).** C++ `ScanParquet` and
Python `scan_parquet` accept an optional column list. Omitted selects all;
an empty list preserves rows without reading value columns. Requested order
defines the typed schema. Files can contain unused strings, decimals, booleans
and other flat types; requested unsupported fields still fail. Full flat schema,
physical-column agreement and path validation remain in place.

Linux and native M4 each pass 39 native/C and 39 fatal sanitizer checks.
Both installed matrices pass: 150 Python tests per Parquet configuration,
78 passed/72 skipped per core configuration and 30 registered artifacts per host.
Native read observation rejects any overlap with omitted data ranges. Python
filters Date32 values, sums payloads and writes independently read output from
a mixed-schema file. Count-only and zero-field Arrow results preserve rows;
relocated C++ consumers execute the public selection API. Root pytest passes
154 tests with Parquet enabled.

The [feature note](../../arrow-execution-research/notes/quixote-wide-scan-20261028.md)
and [source/qualification capsule](../../arrow-execution-research/results/quixote-wide-scan-20261028/manifest.json)
retain the exact source, installed-test Parquet fixtures, artifacts and initial
missing-API failures. No runtime scheduling or value kernels changed at that checkpoint. The later
decimal slice above completes Q6; throughput, actual-memory and mixed-query
latency gates remain open.

**Date32 queries and files (#cj7c).** Signed 32-bit day columns now support
projection, comparison, grouping and counts through Arrow interchange, C++
`std::chrono::sys_days` and Python `datetime.date` literals. Date arithmetic and
mixed date/integer comparisons are rejected. The private Parquet path reads
and writes INT32 DATE columns with four-byte values, including dictionary,
PLAIN, required/nullable, V1/V2 and uncompressed/ZSTD input.

Linux and native M4 each pass 39 native/C and 39 fatal sanitizer checks.
Both installed-package matrices pass: 149 Python tests per Parquet configuration
and 78 passed/71 skipped per core configuration, plus 30 registered artifacts
per host. A one-caller/one-worker stream retains all 131,073 dates beyond both
its working budget and the runtime admission limit. Relocated static consumers
also execute date predicates and retain exported results after runtime closure.

The [feature note](../../arrow-execution-research/notes/quixote-date32-20261028.md)
and [source/qualification capsule](../../arrow-execution-research/results/quixote-date32-20261028/manifest.json)
preserve the exact source, artifacts and initial fixture-budget failure.
This is functional progress toward the [Q6 milestone](roadmap.md), without a
SIMD or throughput claim. Decimal execution was still missing at this checkpoint. The original
performance gates remain open.

**Int64 multiplication (#mt6a).** C++ `Expr::Multiply` and Python `*`/reflected
`*` use the existing fused batch evaluator. Products propagate nulls and follow
the same modular int64 arithmetic contract as addition. Filters, projections,
scalar/grouped sums and the standalone Parquet scan/write path share this code.

Linux and native M4 each pass 39 native/C and 39 fatal sanitizer checks on both
executors. Both canonical installed-package matrices pass: 127 Python tests per
Parquet configuration and 75 passed/52 skipped per core configuration, with
30 registered artifacts per host. A real file query returns products [14, -20],
sums to -6 and writes output independently read after runtime closure.

The [feature note](../../arrow-execution-research/notes/quixote-numeric-multiply-20261028.md)
and [capsule](../../arrow-execution-research/results/quixote-numeric-multiply-20261028/manifest.json)
preserve 1,135 verified members, including initial stale-ABI build failures.
Restaging now advances source timestamps; compiled pool symbols confirm the
production interface. No Task or mapped-reader change is included. This is
functional progress, without a throughput claim. The subsequent Date32 slice
adds dates; the later decimal slice completes Q6.

**Parquet stream backpressure (#yz68).** Scan streams now honor the existing
output-credit limit. A one-page Q600 KiB computed stream previously exhausted
its working budget when the caller waited before pulling; the original pipeline
fails the deterministic regression on both executors. The fixed path retains
all 40,000 values through runtime destruction and drains its working state.
Linux passes 34 native and 34 fatal sanitizer checks; M4 passes 39 of each. Both
canonical Python/package/embedding matrices and writer round trips pass.
The [validation note](../../arrow-execution-research/notes/quixote-stream-backpressure-20261027.md)
links the [source and qualification capsule](../../arrow-execution-research/results/quixote-stream-backpressure-20261027/manifest.json),
with 796 verified members. Temporary package builds were pruned. Throughput has
not been measured; read-ahead and collector experiments remain separate.

**Defined Parquet wire-enum validation (#68cr).** Private Thrift enums now keep
unknown signed i32 values defined until the reader rejects them. The existing
malformed physical-type corpus file previously triggered UBSan before rejection;
recovering sanitizer mode hid that failure behind a passing exit. Canonical
sanitizer builds now stop at the first diagnostic. Real footer/query coverage
includes negative and maximum-i32 values, and the large-header test still
exercises continuation with larger read windows.

Linux passes 34 native and 34 ASan/UBSan checks; native M4 passes 39 of each,
including benchmark harness checks. Both canonical package/embedding matrices
pass: 125 Python tests per Parquet configuration and 74 with 51 skips per core
configuration, plus relocated consumers and loaded-library checks. Each host's
30 registered final artifacts and relocated SDK files are preserved in compact
capsules; fresh package environments and duplicate transport archives were
pruned. This establishes correctness, not a throughput gain.
[Validation note](../../arrow-execution-research/notes/quixote-wire-enums-20261027.md),
[source and qualification evidence](../../arrow-execution-research/results/quixote-wire-enums-20261027/manifest.json):
754 decompressed members verified. The read-coalescing candidate is separate.

**Nullable NEON selection (#pnn9).** First int64 column/literal less/equal
predicates now handle validity on AArch64. At most three scalar prefix rows
align the four-bit validity mask; vector loads/stores and scalar tails remain
within bounds. General expressions and nullable x86 input retain portable paths.

Two independent native M4 seven-block series, following a 96-run screen, show:

| Workload | Throughput improvement | CPU/query change |
| --- | --- | --- |
| Nullable memory projection, one worker | 21.9–22.5% | 17.9–18.4% lower |
| Nullable memory sum, one worker | 37.6–39.2% | 27.3–28.2% lower |
| Nullable projection, mixed plain | 18.2–18.8% | 15.8–16.3% lower |
| Nullable projection, mixed TBB | 16.9–18.0% | 14.7–15.4% lower |
| Nullable compressed Parquet sum, mixed | 2.6–2.8% | about 2.6% lower |

Each targeted case wins all 14 confirmation pairs. Non-null controls stay within
0.6% in median throughput. The initial same-executable TBB/Parquet median actual
p99 regression does not repeat, but one pair reaches 1.998x actual p99 and 1.074x
scheduled p99. No general Parquet tail improvement is claimed. These are
before/after Quixote results, not acceptance against the original Acero targets.

Linux and native M4 each pass 39 native/C and 35 ASan/UBSan checks and the canonical
package/embedding harness. Each host's three Parquet Python configurations pass
125 tests; core configurations pass 74 with 51 Parquet skips. Exact-end and offset
characterization passes against both original and candidate; omitted validity
or offset mutations fail. Integrated Linux passes all 39 tests. Native timing
uses -O2; Release wheels use -O3 and establish correctness/embedding only.

Evidence: [nullable selection note](../../arrow-execution-research/notes/quixote-nullable-selection-20261024.md),
[manifest](../../arrow-execution-research/results/quixote-nullable-selection-20261024/manifest.json)
`7485aeef1971101a45d8e1a6b4d03a26712c1d6099b9f6022ce9a5713826836c`;
243 original/candidate files, 4,486 verified entries, 348 benchmark runs.

**Dictionary NEON widening (#pgsc).** Private unsigned 8/16-bit dictionary
unpacking uses bounded NEON loads. Two native M4 series show 7–8% one-worker
throughput gains and 8–9% mixed width-8 gains with lower CPU; mixed width-16 is
neutral. Both platforms passed the same native/sanitizer/package gates. Individual
tails vary; no general latency claim.
[Note](../../arrow-execution-research/notes/quixote-apple-dictionary-simd-20261024.md),
[manifest](../../arrow-execution-research/results/quixote-apple-dictionary-simd-20261024/manifest.json)
`c064756575fa3ef0dbcb1e93d2276fdc6ca983179a869ef30d167022ce98b14e`.

Earlier integrated changes include batch expression kernels, first non-null
int64 AVX2/POPCNT and NEON filters, selection-scratch reuse, exclusive page-buffer
reuse and collection handoff without a producer acknowledgment round trip.
Their gains and limits are recorded in the preserved history below. Plain remains
the default executor; no staged scheduler or ownership policy is included.

## Research index and next work

**Kernel compilation cost (#fc6z, staged).** A bound-type dispatch candidate
reduces measured uncached native compilation from 480 to 207 seconds on Linux
and 171 to 87 seconds on M4. Peak compiler memory falls from 8.68 to 4.98 GiB and
7.49 to 3.75 GiB, with unchanged optimization flags. Each host passes 39 native/C
and 39 fatal sanitizer checks, 247 installed Python tests per Parquet
configuration and the 30-artifact embedding matrix. Seven new public cases cover
mixed-width decimal expressions and composed Boolean comparisons.

The candidate remains outside the accepted source. M4 Parquet mixed actual
short-query p99 loses 7.6–8.6% in the original series and remains adverse in a
fixed follow-up. Isolated short queries and later comparisons are favorable;
unchanged-image controls also vary substantially. The cause remains unresolved,
so compiler savings do not justify integrating it. Accepted kernels and the
editable build are restored; the restored build passed all 251 Python tests.
Worker service versus queueing remains unresolved during output waits.
The [experiment note](../../arrow-execution-research/notes/quixote-kernel-dispatch-20261028.md)
and [verified evidence](../../arrow-execution-research/results/quixote-kernel-dispatch-20261028/manifest.json)
retain the candidate, intermediate variants and all adverse results: 4,524
independently verified members, manifest SHA256
`ffbc2f76b105d0e207f05c31b9f26feb727e2b0e62a427090f102679cf0a458a`.

**Native M4 wait measurement (#fc6z).** Seven new unprofiled blocks validate
21 parent/candidate/duplicate-parent processes. Candidate actual short-query
p99 loses all seven pairs, with a 5.1% median loss; long throughput and CPU are
essentially unchanged. The dispatch candidate remains staged.

OS traces now distinguish caller Running, Blocked and Runnable time without
rebuilding the engine. Both complete direct-launch captures reconcile all
128 callers, with clock-offset intervals below 0.8 us. Four damaged captures
are rejected. Waiting occurs at output delivery and the runtime mutex during
submission/handoff; final-drain waits are smaller overall. Recorded comparisons
reverse direction, so these observations establish neither a cause nor a fix.
The [wait-attribution note](../../arrow-execution-research/notes/quixote-kernel-latency-20261028.md)
and [recovery evidence](../../arrow-execution-research/results/quixote-kernel-latency-20261028/manifest.json)
preserve six traces, including two incomplete attempts, and every adverse result.
All 865 compressed members are independently verified; temporary trace output
and duplicate archives are pruned after verification.
No production change, new build configuration or performance acceptance is included.

**CPU task entry (#k0tk, staged).** Exact M4 instruction addresses locate 3,379
accepted-engine waits at the CPU callback's runtime-mutex cancellation check.
Publication-to-caller joins agree with native waker IDs in all 253 output-wait
cases; four damaged analysis copies are rejected. These observations locate
serialization without proving the earlier compiler candidate's latency cause.

A private atomic terminal flag removes that CPU entry lock. Its regression
fails on both original executors, then passes with the candidate on Linux/M4.
Each host passes 39 native/C and 39 fatal sanitizer checks. All 93 mixed-workload
screen/confirmation processes validate, but they establish no stable gain.
The initial large Linux Parquet tail loss does not repeat in seven confirmation
blocks. Candidate actual p99 is then 5.9% faster than the original and 2.2% slower
than the matched control. Both Linux controls have byte-identical images, so
their divergence demonstrates unchanged-image timing variation.

The candidate remains outside accepted source; installed-package and full
Acero/page acceptance have not run. The [experiment note](../../arrow-execution-research/notes/quixote-atomic-entry-20261029.md)
and [recovery capsule](../../arrow-execution-research/results/quixote-atomic-entry-20261029/manifest.json)
retain sources, measured images, both driver corrections and all adverse data:
209 independently verified members, manifest SHA256
`5fe087d4fb754230e72cbcea78e599b9f53e58948b766fe99ef47e7a7fd92ba1`.
Recovered raw exports and duplicate transport/control files are pruned after
verification. Existing native/sanitizer trees and the shared ccache are reused.

**Native task service (#4yt4).** Function-boundary recording on the unchanged M4
image now reconciles 8,356 query constructors, 1,672 timed short-query Collect
calls and 5,061 short invocations. Three native CPU/wait calibrations and six
damaged-capture checks qualify the actor joins and CPU-versus-wall distinction.
The application keeps its ordinary UID; no engine rebuild is required.

All 36 observer comparisons validate, but full recording raises long wall time
85–87% and actual p99 about 2.8x. Reduced invocation/Collect recording still
raises actual p99 22–40%. These spans describe recorded executions and cannot
explain the earlier pure latency loss or select a scheduler fix. No production
change is integrated. The [service note](../../arrow-execution-research/notes/quixote-task-service-20261029.md)
and [verified capsule](../../arrow-execution-research/results/quixote-task-service-20261029/manifest.json)
retain 200 compressed objects, manifest SHA256
`12c44fc7f7f416f94ad6c1ff7ecb96ba0cca83260afee6a38a70b88df3082e9f`.
The input-lease prototype below follows the existing positional-read CPU evidence.
Input mutation, accounting and lifetime behavior need qualification before any
default change.

**Budgeted input leases (#168e / #41hx, staged).** A standalone reader prototype
acquires read-only ranges on I/O, charges their full rounded backing and copies
file-backed views before publishing caller-held batches. Its small-window form
is slower. Acquiring whole column chunks only when they fit a per-cursor target
reduces real-source acquisitions from 512 to 64 per query, with the original
logical input bytes. An overlapping-window variant fails collected-result
budgets; the corrected policy passes all 39 native/C and 39 fatal sanitizer
checks on Linux and M4 without raising those budgets.

All 168 mixed-workload screen processes validate. The corrected candidate is
1.6–1.8x faster than original Quixote on M4 and 2.1–2.5x on Linux, with lower
CPU use. Linux actual and scheduled short-query p99 regress substantially;
M4 peak process RSS rises 32–34%. These are three-block screens. Acero/page,
peak-working-memory and installed-package acceptance remain open. Accepted
engine source is unchanged.
The follow-up below tests wider output headroom and matched positional reads.
Linux fairness, active-file and mapping I/O-failure contracts remain unresolved.
The [input-lease note](../../arrow-execution-research/notes/quixote-input-leases-20261029.md)
and [verified capsule](../../arrow-execution-research/results/quixote-input-leases-20261029/manifest.json)
retain source `24dbea06`, exact controls, all adverse versions and 485 verified
members, manifest SHA256
`e9ed5a71f7ffcbf9e7356536c6478898261e746c88e97d734c0f403d89143f91`.

**Input headroom and positional control (#41hx, staged).** The whole-chunk
prototype exhausts an 8 MiB working budget when streaming 56 computed columns;
holding all output succeeds with demand reads on both hosts and executors.
The revised private scan contract includes downstream scratch/output estimates
before allowing optional input. Unknown growth/expansion keeps demand reads.
Both hosts pass 39 native/C and 39 fatal sanitizer checks, plus direct memory/file
retention cases without raising budgets. Engine implementation remains staged.

All 96 new screen processes validate. Same-window positional reads take
1.4–2.4x as long as mapping and lose most of its throughput lead, while avoiding
most of M4's RSS increase. Mapped Linux latency remains adverse; byte-identical
Linux controls also vary materially. These are diagnostic screens, with no
Acero/page, actual peak-working-memory or broader performance acceptance.
The owned-input follow-up below measures allocation and exclusive reuse across
row groups, preserving 32K turns and held aliases.

The feature branch adds the wide-output contract to native C++ and Python
`list(stream)`/PyArrow `read_all()` tests. Accepted implementation passes 34
native/C and 34 fatal checks, and 253 Python tests each on the plain package and
a real TBB wheel. The wheel reuses the existing build tree; the ordinary editable
environment remains unchanged. Prototype packaging and full embedding remain
unqualified. The [headroom note](../../arrow-execution-research/notes/quixote-input-headroom-20261029.md)
and [verified capsule](../../arrow-execution-research/results/quixote-input-headroom-20261029/manifest.json)
preserve source `ffe9a368`, original/matched images, positional control, failures
and 606 objects, manifest SHA256
`a36cf3e6a9fa32145de47e7583ee0a08c75aa795e770e90493a265a6fb1097c4`.

**Owned input and range reuse (#41hx, staged).** A lean positional-read prototype
removes mapping and publication copies. Calibrated PMR observations preserve 64
input windows and 67,119,168 logical bytes per file, while exclusive reuse reduces
fresh payload allocations from 64 to 2 with one context or 16 with eight.
An otherwise matched reuse omission fails the allocation gate. Linux/M4 each
pass 39 native/C and 39 fatal sanitizer checks; removing ownership or capacity
guards fails real retained-row and shrinking-chunk tests on both executors.

All 96 pure screen processes validate, but reuse loses wall time and CPU in
every paired block against fresh allocation. M4 wall grows 21–25% and RSS about
19%; Linux actual/scheduled short-query tails remain adverse. Two M4 TBB CPU
profiles locate more Running samples in positional reads and arena activity,
with nearly unchanged invocation samples. This does not establish a causal
copy, allocation or scheduling cost. The follow-up below separates read thread
CPU and elapsed time, then intervenes on input retention.

The accepted implementation remains unchanged. Native and Python stream tests
now also protect 56 direct aliases from a large page without per-alias copies,
including Python consumers after runtime closure and file deletion. Linux passes
34 native/C, 34 fatal sanitizer and 255 Python tests per plain/TBB package;
the TBB run reuses an existing real wheel with verified library loading.
The [owned-input note](../../arrow-execution-research/notes/quixote-owned-input-20261029.md)
and [verified capsule](../../arrow-execution-research/results/quixote-owned-input-20261029/manifest.json)
preserve source `feafa795`, failures, controls and profiles: 838 verified members,
manifest SHA256 `203112dbb530fb4d1de51a44cd6289994571c38fa52570a02144c94e738fa84b`.
Original Acero/page, actual peak-working-memory and prototype embedding gates
remain open.

**Input working sets (#41hx, staged).** Real-allocator clock scopes locate an
extra 1.4–1.6 ms of M4 read CPU per file with retained reuse; large payload
allocation/free savings are below 0.06 ms. Calibration separates busy work from
a blocked pipe and rejects wall time substituted for CPU. Apple elapsed scopes
use the raw clock after the initial 1 us clock proved too coarse.

Increasing the retained destination set from two to 16 buffers per I/O worker
reproduces cost without a query scheduler: M4 file wall grows 23%, memory-copy
wall 25%. Hardware cache misses are not measured. Source `3b975e8d` releases
consumed chunks while preserving unread bytes, real output leases, small cursor
metadata, budgets and 32K turns. Both hosts pass 39 native/C and 39 fatal checks.

All 290 main diagnostic processes validate. The revised reader matches fresh
allocation on M4 and recorded read CPU falls about 20% against retained reuse.
It remains outside the accepted implementation: Linux plain wall/CPU losses and
TBB memory-negative p99 regressions persist. Byte-identical Linux controls also
vary materially; favorable comparisons do not erase those losses. Next measure
actual working-capacity highwater and active source context residency before
choosing backpressure or continuation changes.

Tracked one/four-row-group regressions now check every retained row after
teardown. Linux passes 34 native/C, 34 fatal and 259 Python tests per plain/TBB
package; the existing real TBB wheel and actual loading are verified.
The [working-set note](../../arrow-execution-research/notes/quixote-input-working-set-20261029.md)
and [verified capsule](../../arrow-execution-research/results/quixote-input-working-set-20261029/manifest.json)
retain 690 verified members, including failures and all raw results; manifest
SHA256 `4d81737bb63eea0f18599665a859e6896f7829ea1d6bae2086a834247c229982`.
Original Acero/page, actual-memory and prototype embedding acceptance remain open.

**Actual input residency (#41hx, rejected window candidate).** A calibrated
observer now measures successful owned/PMR capacity, held transfers, source
context lifetimes and I/O request-to-body delay without replacing the allocator
or changing engine layouts. Real alias/PMR/failure checks pass on Linux/M4;
omitting an export event fails calibration. The original mixed scan averages
about 8–10 MiB of live input despite 32 active contexts. Independent peaks,
foreign spans, logical metadata and RSS remain separate.

Source `c13e670e` bounds speculative reads to one 32K physical-row batch plus
lookahead. It passes 39 native/C and 39 fatal sanitizer checks per host, but
all 12 uninstrumented wall pairs lose against whole-column source `3b975e8d`.
Median wall regressions are 17–35%, with CPU regressions of 9–31%. I/O tasks
increase sixfold; mean per-request queue delay falls while total work grows.
Live capacity barely improves, and retained aliased input grows from
33,559,584 to 52,520,384 bytes. This candidate is rejected; it does not meet a
memory or throughput target. The previous research source is restored and again
passes 39 native/C plus 39 fatal checks per host. Accepted implementation remains
unchanged.

The [residency note](../../arrow-execution-research/notes/quixote-input-residency-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-input-residency-20261030/manifest.json)
preserve 84 main diagnostic processes, calibration, failures, sources and images.
The follow-up below measures total read/reread work and cumulative task/queue
cost together. Do not repeat a window-size sweep. Original Acero/page, CPU/p99
and embedding acceptance remain open.

**Read and task cost (#41hx).** The follow-up confirms 56.5% more requested
read bytes per file for the rejected rolling window, plus sixfold I/O tasks.
Cumulative queue time also grows despite lower mean delay per request. Nested
read/body/task CPU scopes pass calibration and mutation checks, but recording
perturbs some runs materially; their CPU totals cannot explain the unobserved
timings exactly. The complete staged reader remains unaccepted.

The [same note](../../arrow-execution-research/notes/quixote-io-work-20261030.md)
and [main capsule](../../arrow-execution-research/results/quixote-io-work-20261030/manifest.json)
retain 530 verified members from 168 diagnostic processes. The active research
source now follows the accepted reader cleanup above; older private-ABI
observers are removed after freezing. The page-completion and phase observations
below use that source and distinguish read work, admission and CPU readiness.

**Initial page completion on I/O (#41hx, staged).** Accepted-source observation
confirms 512 reads, 67,119,168 requested bytes and 7 MiB of copied prefixes per
file. A prototype finishes the initial header/body on I/O without enlarging
reads, reducing I/O tasks from 256 to 224. Decoding and operators stay on CPU.
Its progress test fails on both original executors on both hosts; cancellation
and missing-event mutations fail as intended. Both prototype revisions pass
39 native/C and 39 fatal sanitizer checks per host.

The locked stop-check revision loses about 4–5% M4 file wall time. An atomic
terminal flag removes that post-read lock while retaining the existing CPU
entry mutex. Two independent seven-block series show about 5–7% lower M4 file
wall time, with lower CPU. Linux remains unresolved: second-series actual
short-query p99 is 31–35% higher than the frozen control; matched-parent CPU
also regresses in one TBB series. Byte-identical Linux controls vary materially.
Keep those losses; the prototype is not accepted or package-qualified.

Recording materially perturbs timing, so nested clock totals are not an exact
decomposition of uninstrumented CPU. The phase observation below separates
admission, CPU readiness, executor entry and caller wakeup. Original Acero/page,
actual-memory, writer and embedding performance gates remain open.
The [experiment note](../../arrow-execution-research/notes/quixote-page-io-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-page-io-20261030/manifest.json)
retain 576 timing processes, sources, selected sanitizer images, mutations and
actually loaded dependencies: 1,134 verified members, manifest SHA256
`118f2f42946d9dabae78bb3fcee56c07a130c3f63b82c7244a1db1fe84eab616`.
The [measured-image appendix](../../arrow-execution-research/results/quixote-page-io-20261030/measured/manifest.json)
supplies saved timing copies omitted by the initial executable-mode filter;
cleanup stopped before deletion. The
[accepted-test handoff](../../arrow-execution-research/results/quixote-page-io-20261030/handoff/manifest.json)
preserves the cancellation regression and accepted-engine qualification.

**Short-query phase observation (#41hx).** A qualified observer now joins actual
caller IDs, query generations, context readiness, CPU entry and result delivery.
All 102 measured processes validate; 36 complete traces reconcile 4,608 timed
short queries. Real one-worker calibrations distinguish admission from CPU
capacity delay. Nine native/C consumer suites pass with recording off and on
for the Linux accepted/staged configurations and the staged M4 configuration.

Recorded memory p99 callers spend 1.15–1.60 ms on Linux and 0.43–0.53 ms on M4
ready for CPU capacity across three invocations. Admission is small in these
samples. File tails span several boundaries; recording changes them materially.
A new accepted relink is 19–25% slower than the frozen control in this screen,
despite matching source and recorded compiler flags. Preserve both controls and
the earlier losses; this does not establish the cause of the page-fill regression.

The bounded continuation experiment below follows this observation. It remains
separate from compiler-completion and page fill. Do not change admission grants
from these traces. Accepted engine behavior and the default executor are
unchanged; the original performance gates remain open.
The [phase note](../../arrow-execution-research/notes/quixote-phase-delay-20261030.md)
and [verified evidence](../../arrow-execution-research/results/quixote-phase-delay-20261030/manifest.json)
retain 524 independently verified members, including exact measured images and
all raw traces; manifest SHA256
`13335d99b2829333814640855f33e89c857ad41fcca7dc454531f23b6adbbfb3`.
Temporary observers, trace exports and duplicate transports were pruned after
verification. Active builds use 55.7/80 GiB and the shared 8 GiB ccache.

**Bounded memory continuation (#41hx, staged).** The prototype continues table
work within a total 32K rows and 32 batch/metadata steps per invocation. Acquire
uses the remaining row budget. Scans, external sources, runtime and kernels are
unchanged. Small collection publishes in its first invocation; that gate fails
on both original executors on both hosts. Each host passes 39 native/C and
39 fatal sanitizer checks, plus the new publication/bounds/cancellation gates.

All 120 screen processes validate. Mixed memory actual p99 falls 59–64% on
Linux and 49–52% on M4 against the frozen original. Keep the misses: Linux mixed
file wall/CPU rises about 21–24%, and saturated actual-p99 comparisons contain
large losses and reversals. Byte-identical Linux original/matched controls vary
materially; that does not excuse the candidate's adverse results. No two-series
performance or installed-package acceptance is claimed.

The same-executable control below separates policy cost from binary/run effects;
the frozen original and pure candidate remain primary controls. The default
library remains unchanged. The
[continuation note](../../arrow-execution-research/notes/quixote-memory-continuation-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-memory-continuation-20261030/manifest.json)
preserve 505 independently verified members, exact measured images, native/fatal
qualification, mutations and failed attempts; manifest SHA256
`5e8d5d958b9461e1da6868c6df225dff2ed0ddbb5c3550945c63a1fc4acc2a07`.
Verified cleanup leaves active builds at 55.9/80 GiB with shared ccache at
2.8/8 GiB. The original Acero/page, comparable-memory, CPU/p99, writer and
embedding performance gates remain open.

**Continuation policy control and CPU profiles (#41hx).** One diagnostic image
now runs continuation on or off at startup, with identical object layouts and
the same 32K-row cap. Both modes pass 23 native/C suites plus the CLI oracle
harness, natively and under fatal sanitizers on Linux/M4. The publication gate
passes on and fails off. This switch stays outside the public API and library.

All 168 narrow timing processes validate. Mixed memory/TBB same-image actual-p99
ratios are 0.418 Linux and 0.516 M4, with CPU ratios 1.014/1.021. Pure/original
actual p99 improves in all seven Linux pairs. The large file CPU loss does not
repeat at the median, but Linux ranges remain broad. Saturated pure/original
actual p99 improves in only four of seven Linux pairs; earlier losses remain.
These diagnostics do not qualify the optimization or replace the full gates.

Eight separate Linux CPU profiles again place substantial nullable-projection
samples in bitmap reads/writes. The earlier validity-packing work (#0yge) remains
the relevant implementation evidence. Its typed port and composition are now
qualified and screened below. No earlier staged implementation is adopted
from this observation.

The profiles also exposed a misleading nearest-symbol label: the apparent
`sem_trywait` PCs lie beyond its exported function and in a hidden syscall stub.
Do not infer semaphore contention from that name. The
[control note](../../arrow-execution-research/notes/quixote-continuation-control-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-continuation-control-20261030/manifest.json)
preserve 872 independently verified members, including exact images, profiles,
symbol checks and all adverse results; manifest SHA256
`11c147ad35c8e7ba7cfd19a73b1d01163f6e4e4f904b7f1cd0e1c3fac248e017`.
Cleanup leaves builds at 56.6/80 GiB. Accepted engine code and the default
executor remain unchanged; the development goal stays active.

**Typed packing and continuation (#0yge / #41hx, staged).** Only the old
writer's validity-byte helper is ported to current typed kernels; value,
decimal/date, allocation and error paths stay unchanged. Each candidate passes
39 native and 39 fatal CTests per host, plus typed public guards. All 210
composition-screen processes validate with equal paired held bytes and zero
final working bytes. Audits retain all 19,200 short-query submission samples.

Combined/original nullable one-worker throughput improves about 23% Linux and
39% M4. Mixed memory actual-p99 ratios are .355–.373 Linux and .521–.580 M4;
nullable Zstd/TBB projection improves on both hosts. These are three-block
screens against current Quixote controls, without installed-package, full
confirmation or Acero/page acceptance. The matched Linux baseline is itself
6.6% slower on mixed plain memory; the headline keeps the frozen original.

Linux saturated Q512/R1024 still vetoes integration: combined/original actual
p99 has paired median 4.076 and scheduled p99 3.523. Packing/base actual p99
loses all three pairs (4.993, 4.985, 7.410), despite faster long work. M4
packing/base Parquet actual p99 also remains adverse. Keep both components
staged. The saturated observer and typed reservation port below extend this
diagnosis; neither qualifies the combination for integration.

The [experiment note](../../arrow-execution-research/notes/quixote-typed-validity-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-typed-validity-20261030/manifest.json)
preserve 2,117 verified outer members, including independently verified nested
qualification archives; manifest SHA256
`269e569cfbbe11508606b7e29ed7d5c3724fd43069063025b9030194ea122d0d`.
An interrupted sanitizer qualification briefly exceeded the build cap. Per-link
headroom and four-test archive/verify/prune batches bounded subsequent work;
the failed attempts remain. Verified cleanup leaves builds at 57.0/80 GiB,
with 343.4 GiB free and shared ccache at 2.9/8 GiB. Source, active probes and
canonical native/sanitizer configurations remain; the goal stays active.

**Saturated admission observation (#41hx / #1zwg).** The reused calibrated
observer joins 2,304 short callers across 18 traces. All 66 diagnostic processes
validate. Seven of nine recorded Linux p99 callers primarily wait for admission
behind two full Q512 grants in R1024. This reconfirms the earlier reservation
mechanism; recording raises Linux base p99 about 10x, so it does not establish
the cause of the uninstrumented packing regression. The
[phase note](../../arrow-execution-research/notes/quixote-saturated-phase-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-saturated-phase-20261030/manifest.json)
preserve 1,476 members; manifest SHA256
`4959cd2cdb121789a289b473d374e61d6ff59f8384f2afc9538972711cf16818`.

**Typed prepared reservations (#1zwg / #41hx, staged).** The existing bounded
grant mechanism is ported to current finite table collect plans. Initial
admission still requires Q; preparation releases only capacity above an
allocator-enforced remaining-allocation bound. Boolean/date/decimal, nullable
scratch, ragged continuation chunks, aliased imports and held output are covered.
The private BudgetState grows from 64 to 72 bytes; all affected research objects
are rebuilt consistently. Root source and the installed default engine stay unchanged.

An independent query now progresses while another table query is parked before
publication; accepted controls fail that assertion. Both candidates pass 39
native and 39 fatal CTests per host, plus real PMR, ownership and typed stress
checks. All 32 bound-undercounting mutation runs fail as intended. The canonical
projection reserves about 53.8 MiB after preparation against its declared
512 MiB. This proves admission headroom, not a lower measured memory peak.

All 294 three-block screen processes validate; audits retain 26,880 raw short
submissions. Combined/original nullable one-worker throughput improves about
23% Linux and 40% M4. Linux saturated actual p99 falls to .327x the previous
combination, but remains **1.875x original**. Ordinary Linux memory/TBB p99 is
1.281x the previous combination, losing all three pairs. M4 saturated throughput
improves about 28% over original, while p99 loses all three pairs against the
previous combination. These adverse results block adoption.

The [port note](../../arrow-execution-research/notes/quixote-typed-reservations-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-typed-reservations-20261030/manifest.json)
preserve 3,246 outer members, including nested qualification and exact images;
manifest SHA256
`cf8458831361093f155665e730f471939a76d32de19bcfbde7c9b0b65f3dbee9`.
Duplicate outputs are pruned after verification; active builds use 60.4/80 GiB.
Next isolate grant on/off in one diagnostic executable with identical private
layout, importer and bound computation, limited to the two latency misses.
No broader performance, installed-package or Acero/page acceptance is claimed.

**Prepared-grant policy control (#1zwg / #41hx, staged).** One diagnostic image
now switches grant publication on/off at startup. The pipeline computes the same
bound in both modes; private layout, importer, packing and continuation match.
Both modes pass 39 native and 39 fatal CTests per host, plus allocator, ownership
and typed stress. The progress check passes on and fails off after both queries
drain. Source-tree and installed defaults stay unchanged.

All 140 seven-block diagnostic processes validate; audits retain 17,920 raw short
submissions. Linux saturated on/off actual p99 is .363 at the paired median,
with two adverse pairs. Ordinary Linux TBB CPU is **1.091x off**, losing six
pairs. M4 saturated wall/CPU improve in all seven pairs, while actual p99 is
**1.220x off**, losing five. Pure grant-combined/original saturated Linux p99
loses every pair (median **1.864x**); diagnostic-on/original also loses every pair.
The earlier ordinary TBB pure-combination tail loss reverses here; retain both
screens. These results still block integration.

Six separate Linux CPU profiles reverse the pure CPU comparison. Bitmap reads
and projection dominate samples; they do not establish a dispatch cause. Next
port the calibrated phase observer to the current 72-byte private ABI and trace
short-query readiness with active-query occupancy at the saturated boundary.
The [control note](../../arrow-execution-research/notes/quixote-grant-control-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-grant-control-20261030/manifest.json)
preserve 1,875 outer members; manifest SHA256
`2868ee73c59c08db72d48073d504068c55e7893cbc6393e9e9940f7bb93e1352`.
Exact images, failures and adverse pairs are frozen before duplicate cleanup.
Verified cleanup leaves builds at 60.5/80 GiB with 305.6 GiB filesystem headroom.
The original Acero/page, memory, CPU/p99, writer and package gates remain open.

**Readiness with prepared grants (#d99p / #1zwg).** The observer is ported to
the current 72-byte layout. Occupancy derives from existing admission/completion
events; no producer fields or events are added. Both hosts pass twelve real
capacity/admission/occupancy calibrations and malformed-record checks, plus
nine native/five fatal suites and extra typed/PMR/progress checks under all four
grant/record combinations. All 54 timings and 1,536 timed caller joins validate.

The three recorded Linux grants-on p99 callers wait 271–414 us ready for CPU,
with four long queries active and five slots assigned. At least 6–8 new long
submissions occur while each short query is ready. Grants-off tails mostly wait
for admission. Observer perturbation remains material; this identifies an
allocation opportunity without proving the pure tail cause. The
[phase note](../../arrow-execution-research/notes/quixote-grant-phase-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-grant-phase-20261030/manifest.json)
preserve 1,330 members; manifest SHA256
`96f287e552c7c6fe2eb49a274cabcd0f8fce660a392d563d56d3e7a64562a526`.

**CPU allocation among ready queries (#d99p, staged).** The new dispatcher gives
a ready query a CPU slot before giving extra slots to queries that already have one.
It uses existing context state, preserving I/O dispatch, budgets, layout and
public APIs. A controlled three-worker case fails on the old dispatcher and
passes with the candidate on plain/TBB, Linux/M4 and native/fatal builds. Each
complete candidate passes 39 native and 39 fatal CTests per host.

All 210 seven-case screen processes validate. Against the exact parent, Linux
mixed plain actual p99 falls about 51% and saturated p99 about 31% at the paired
median; M4 mixed and saturated tails improve in all three parent pairs. These
are diagnostic screens, without original Acero/page or package acceptance.

Adverse results still block integration. M4 nullable one-worker CPU rises about
5.6% against both parent and pure grants, losing every pair. Linux saturated
original p99 has median 1.019x with a **1.846x adverse pair**. Required-file
results also retain losses and wide Linux CPU/throughput ranges. The follow-up
below tests the single-worker scan hypothesis; broader confirmation is still
required.

The [implementation note](../../arrow-execution-research/notes/quixote-fair-cpu-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-fair-cpu-20261030/manifest.json)
preserve 1,801 members; manifest SHA256
`176bac835edd9aceeaa93509de57581124d6a8a7adc532d36267f31bce00b40d`.
Exact images, failures and all adverse pairs are frozen before duplicate cleanup.
At that checkpoint builds used 60.8/80 GiB; ccache used 3.2/8 GiB. The default
engine remains unchanged and every original goal gate remains required.

**Redundant CPU competition scan (#d99p, rejected for adoption).** A one-condition
guard skips the competition pass with one query or one CPU. It adds no state or
API option. Linux and M4 each pass 39 native/C and 39 fatal sanitizer checks for
the guard and both modes of a same-executable scan control. Real CPU progress
passes on both executors/builds. Plain-pool held-result release calibrations
confirm the scan switch on both hosts/builds, without recording in timing images.

All 280 predeclared seven-block timing processes validate, with 17,920 raw short
submissions independently audited. M4 nullable one-worker CPU improves 5.2%
over the previous prototype in all seven pure-image pairs, but the same-image
guard-on / forced-scan ratio is **1.0032**. The evidence does not attribute the
gain to skipped scans; executable/code-generation effects remain hypotheses.

The guard is not adopted: Linux mixed TBB CPU rises **7.8%** and actual short
p99 rises **18.3%**, losing six of seven parent pairs. M4 same-image actual p99
also loses 17.9% for mixed TBB and 10.3% for saturated plain. Linux saturated
guard/original p99 retains a **1.598x adverse pair**, despite a better median.
Keep the prior prototype staged and stop optimizing this scan based on the M4
loss. Next inspect exact nullable controls and isolate the complete CPU policy
within one executable before another scheduler change.

The [experiment note](../../arrow-execution-research/notes/quixote-cpu-competition-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-cpu-competition-20261030/manifest.json)
preserve 2,916 outer members; manifest SHA256
`c88b073137130ff050fa646947789d0374adc2e3bc935b48c09d692e8998c2d2`.
The accepted engine, original Acero/page, memory, CPU/p99, writer and package
gates remain unchanged. This narrow diagnostic closes no performance gate.
Verified duplicate cleanup leaves 61.1/80 GiB of builds; shared ccache uses
3.2/8 GiB.

**First-CPU policy and unflagged implementation (#d99p, staged).** A complete
policy on/off control now uses identical executable bytes. The blocked-worker
case confirms the intended scheduling choice on both executors/builds/hosts;
both modes return sum 5 and drain. Each mode passes 28 focused native/C and
28 fatal checks on Linux/M4. All 112 timing processes validate, including
7,168 independently audited short submissions.

Policy on/off actual short-query p99 ratios are .6834 for Linux mixed TBB and
.4644 under saturation, winning all seven pairs. M4 elapsed ratios are .9322 and
.9385, also seven wins. Single-worker CPU is nearly neutral. Adverse data remain:
Linux mixed CPU rises 2.9% at the median with a 1.163 pair; M4 mixed actual p99
rises 3.2%, losing five pairs. These are diagnostic results, not original Acero
or shipping-artifact acceptance.

Six native M4 profiles place roughly 92–94% of sampled CPU in projection and
selection; recognized scheduler stacks account for .35–.61%. Raw traces, exact
UUIDs, symbol resolution, generated code and helper failures are retained.
Moved loop addresses and equal instruction counts do not prove a layout cause.

The complete candidate now has no research switches in its selected runtime,
pipeline or kernels. It passes all 39 native/C and 39 fatal checks per host,
plus real CPU progress. A verified 258-file source snapshot supports the next
installed-Python/static-consumer qualification. Current evidence uses sidecars
on the 72-byte research ABI; root/default and canonical source remain unchanged.
Package, exact unflagged performance and all original goal gates remain open.

The [policy note](../../arrow-execution-research/notes/quixote-cpu-policy-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-cpu-policy-20261030/manifest.json)
preserve 2,947 outer members; manifest SHA256
`a78daa5d70f4a0023b57f027c26482f56b2ff73bcf61d0445bd2f7b5753a06b7`.
Verified duplicate cleanup leaves 61.3/80 GiB of builds; shared ccache remains
3.2/8 GiB.

**Unflagged installation qualification (#qmk1 / #n7jr, staged).** Linux and M4
pass the complete installed-package harness: four native SDK configurations,
nine relocated consumer variants, four source-distribution wheels, actual loaded
library checks, alternate TBB loading and private dependency/symbol checks.
Each Parquet backend passes 255 installed Python tests per host; Parquet/TBB
also passes all 255 under alternate preload. Core configurations pass 84 with
171 optional-feature skips. Copied Q6 examples and bare standalone queries pass.

The repository-owned qualifier now reuses one native and one wheel build tree,
resets optional components explicitly, and charges source snapshots to the shared
build budget. A native-only replay on both hosts verifies 26 exact executable
archives before reconfiguration can replace the images. Initial full package
runs and native replays are kept separately. The shared-budget regression and
all five tooling tests pass.

The [installation note](../../arrow-execution-research/notes/quixote-install-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-install-20261030/manifest.json)
preserve 1,621 members; manifest SHA256
`7798a4090df9fca4325e2862936e11b83b5ba54c795ab3f0e75f4b7a27b8a590`.
Temporary SDK/wheel trees and environments are removed; active installed SDKs
and qualified plain/TBB wheels remain. Linux builds finish at 62.4/80 GiB;
ccache uses 3.3/8 GiB. Root/default remains unchanged. Research source now contains
the unflagged implementation; old canonical native/ASan archives remain the
earlier base. Next measure exact installed artifacts against original Acero/page
and memory controls; package qualification closes no performance gate.

**Installed candidate versus original controls (#n7jr, staged).** Two independent
seven-block series complete on Linux/M4: all 784 processes and 57,344 timed
short queries validate. Exact installed PIC archives clear the isolated Linux
throughput target: memory 1.337/1.335x ordinary Acero; file 1.412/1.563x the
original page control. Both comparisons win all seven pairs in each series.
M4 memory reaches only 1.106/1.113x; file is .975/.978x the original page control.

Saturated file actual p99 remains 5.131/4.672x the matched page control on Linux
and 5.494/6.808x on M4. M4's scheduled p99 includes roughly 10 ms submission
lateness. Both latency measures and all adverse pairs are retained. TBB file
CPU remains much higher than plain; no default change is justified. Actual
memory, Python speed, cancellation, writer and complete acceptance remain open.

The [measurement note](../../arrow-execution-research/notes/quixote-installed-performance-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-installed-performance-20261030/manifest.json)
preserve 917 outer members; manifest SHA256
`35a6034c4293064b533d6afedbc1ef616e6bd620dd818010da331d2648853d52`.
At that checkpoint, prepared working bounds excluded scans and aggregates.
The following file-grant work tests and addresses that admission boundary.
Root/default stays unchanged and the goal remains active.

**Certified Parquet reduction grants (#1zwg, staged).** The earlier reservation
mechanism is ported to current inline/typed readers, including 128-bit scratch
and decimal accumulators. Two Q512 scans held in I/O/R1024 block a Q8 short
query on both old executors despite a proven free CPU worker; the port restores
progress before either read is released. Compressed/grouped/materializing scans
retain full reservations. Public caps and held-result/drain contracts are intact.

Linux/M4 each pass 39 native/C and 39 fatal sanitizer tests. Both also pass full
installed qualification: four SDK configurations, nine consumer variants, four
wheels and all thirteen exact native snapshots; 255 Python tests per Parquet
backend and alternate TBB preload. Qualified SDKs/wheels remain available.

All 210 diagnostic processes and 16,128 shorts validate. Against the prior
installed image, saturated plain throughput improves 16% Linux / 10% M4, with
actual p99 ratios .099/.174 (seven favorable pairs each). Linux ordinary mixed
plain initially raises median p99 5%; a separate seven-block confirmation gives
.916 actual / 1.028 scheduled, retaining substantial adverse variation. These
native screens do not establish final installed/original-control acceptance.

The [port and proof note](../../arrow-execution-research/notes/quixote-file-grants-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-file-grants-20261030/manifest.json)
preserve 2,230 outer members; manifest SHA256
`43466ecea5b0802f7b3f31017071bb35609fdaf00710fde08579671b901b901f`.
Temporary SDK/wheel/environment state and tested-image duplicates are pruned;
builds finish at 63.1/80 GiB, ccache 3.4/8 GiB. Root/default remains unchanged.
Research source and canonical native/ASan archives now contain the port; its
private ScanState interface must match those archives. The exact-installed
comparison below supersedes the native screens. M4 throughput, actual memory,
writer and complete goal gates stay open.

**Exact installed file grants (#n7jr, staged).** Both independent seven-block
series complete on Linux/M4: all 784 processes, 340,928 long queries and 57,344
timed shorts validate. Linux isolated throughput reaches 1.400/1.433x original
ordinary Acero for memory and 1.453/1.363x original page for Parquet, winning
all seven pairs per series. CPU is lower. M4 memory reaches only 1.118/1.119x;
file reaches .957/.971x page. The M4 throughput targets remain unmet.

Saturated file actual p99 paired medians improve against matched page on Linux
(.743/.542) and M4 (.836/.885). This removes the previous median loss, but Linux
still has adverse pairs up to 1.921x and only five favorable pairs in the second
series. M4 mixed-file throughput loses 6.7% in the first series. Preserve those
outcomes; the complete tail and throughput gates remain open. TBB's extra CPU
still prevents a default change.

Four post-timing native M4 profiles validate another 16,384 queries. Five-worker
CPU samples emphasize projection/selection and allocation accounting; syscall
traces also identify substantial pipeline-invocation mutex contention. Exact
addresses and disassembly distinguish two repeated sites after lazy publication.
Their inlined frames do not establish a removable lock or predicted speedup.
The first stack classifier wrongly counted outer worker wrappers as scheduler
waits; the corrected replay and both analysis versions are preserved.

The [measurement and profile note](../../arrow-execution-research/notes/quixote-file-installed-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-file-installed-20261030/manifest.json)
preserve 2,169 independently checked outer members; manifest SHA256
`bc3452cc0843a488637a0d99ae446bbf037757be0f04a1bc5e201698e405fb3b`.
Verified Apple trace/transport pruning reclaims 2.907 GiB; Linux builds remain
63.3/80 GiB. No engine source or default changes in this checkpoint. The following
publication trial tests one of those mutex sites. Keep actual memory,
cancellation/drain, writer, optional embedding and the full goal open.

**Ordered publication trial (#n6m1, rejected).** Context-owned slots publish
through release/acquire flags; an atomic active-work count removes the completed
batch's pipeline lock. Native M4 layout confirms the traced mutex offset. The
new handoff test passes ThreadSanitizer and rejects a weakened-order mutation;
the old serialized production path has no demonstrated data race. Linux/M4 each
pass 39 native/C and 39 fatal sanitizer checks plus probe functional controls.

All 144 screened processes, 70,488 long queries and 12,288 timed shorts validate.
M4 isolated plain memory improves 3.2%, but mixed-memory actual p99 worsens
21.9%, losing all three pairs. Linux plain mixed-file actual/scheduled p99 ratios
are 1.918/1.746; scheduled p99 loses all three pairs. Smaller gains and favorable
TBB cases do not justify adoption. No package or original-control gate advances.

The [trial note](../../arrow-execution-research/notes/quixote-ordered-publication-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-ordered-publication-20261030/manifest.json)
preserve 1,120 outer members and 152 independently checked nested executables;
manifest SHA256
`96da4311683fd7e0536754850cfe2a88fa8bedcc5cfe0d3e9aec7770e1f7f354`.
The three guarded experimental files are restored on both hosts. All 259 parent
source hashes and canonical native/ASan library hashes match the qualified
file-grant parent. Apple cached objects match, but archive timestamps differ;
exact frozen archives restore control identity. Rejected executables, duplicate
test archives and recovery transports are pruned after verification. Builds
return to 63.3/80 GiB; shared ccache is 3.5/8 GiB and records eight restore hits.

The existing compiler controls were reviewed against the current required
workload. Their compound-expression gains do not qualify the simple selected
projection; the follow-up kernel port below remains outside the default engine.

**Selected-add port (#sbhf, rejected).** The private selected-row addition
algorithm now has a typed-engine research port with guarded AVX2, native NEON,
scalar gaps/tails and arbitrary-index checks. Linux/M4 each pass 39 native/C and
39 fatal sanitizer checks, raw guard-page literals, scalar agreement and a real
Project negative-route test. All 260 candidate source hashes match across hosts.

All 144 screen processes validate 70,488 long queries and 12,288 shorts. M4
one-worker throughput improves 7.2%, but five-worker plain improves only 1.7%;
mixed-memory actual p99 worsens 11.9% plain and 6.4% TBB. Linux mixed-file plain
actual p99 worsens 7.1% and saturated-file TBB scheduled p99 worsens 29.3%, each
losing all three pairs by more than 5%. Favorable throughput does not justify
advancing this version. These paired medians do not identify a causal source
of the scaling/tail changes or establish original Acero/page acceptance.

The [port note](../../arrow-execution-research/notes/quixote-selected-add-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-selected-add-20261030/manifest.json)
preserve 1,166 outer members and 166 independently checked nested executables;
manifest SHA256 `a3c1bb8b0a19aaeac666e902c50bbc9e979932aaff24c4d8462d0f2e61f34a4b`.
Both hosts restore all 259 parent source hashes and exact canonical native/ASan
library hashes. Verified duplicate pruning reclaims 2.932 GiB Linux / 1.427 GiB
M4; Linux builds return to 63.3/80 GiB. Shared ccache remains capped at 8 GiB.
The rejected trial receives no package or larger performance qualification.

**Native M4 heap evidence (#n7jr / #qmk1).** A calibrated observer records native
system-allocator lifetimes through actual Quixote/PMR and Arrow paths. One-byte
aliases retain the full 64 KiB allocation; transient and concurrent peaks are
observed between snapshots. Thirteen decoder checks include independently
enumerated address generations. The failed Allocations launch, overflowed first
capture and strict-replay ambiguity remain preserved. No engine code changes.

Both independently ordered seven-block file series validate all 70 processes /
280 queries against original tuned, same-split and page controls. Plain's paired
median requested-live peak reductions are 7.181x/7.174x versus tuned stock,
6.510x/6.517x versus same-split stock and 6.017x/6.010x versus the original page
control. Every comparison clears 2x in all seven pairs per series; TBB also does.
All reported confirmation peak bounds coincide. This is the file-memory
component under allocator observation, not pure timing or total process footprint.

The 14 common-caller diagnostics validate another 140 queries. Four-caller
Parquet peaks are 13.335 MiB plain versus 71.137 MiB stock / 80.636 MiB matched
page. Materialized memory peaks are 68.447 MiB plain versus 65.318 MiB Acero;
retained output alone is about 64 MiB. That shape still needs the throughput
target. Requested-byte figures exclude common input/oracle, recorder, stacks/VM,
allocator rounding/caches and code. Observer scheduling effects remain separate.

The [native heap note](../../arrow-execution-research/notes/quixote-apple-heap-20261030.md)
and [verified capsule](../../arrow-execution-research/results/quixote-apple-heap-20261030/manifest.json)
preserve 765 members; all 70 confirmation event logs and ratios are independently
replayed. Manifest SHA256 `c49e3f337cdf9ef14f85f3aa677c88a92cfa66258037d8cc81a90ab6604c2f9b`.
Parent source, canonical libraries and protected controls match their original
hashes. Verified duplicate pruning removes 1.590 GiB Apple / 0.543 GiB Linux;
M4 builds return to 11.4/80 GiB. The default engine and full acceptance targets
stay intact; CPU/p99, materialized throughput, cancellation/drain, compressed
writer and embedding work remain open.

**Nullable writer bitmap trial (#c2vs, rejected).** Grouped validity extraction
and compaction passes the focused native/fatal writer suites on Linux/M4. All
134 measured processes and 7,936 short queries validate. M4 nullable four-worker
throughput improves 5.9% plain / 6.6% TBB, while Linux gains only 1.2% / -0.1%.
An independent seven-block Linux nullable/plain mixed repeat gives speed 1.006x
but actual/scheduled p99 ratios 1.366x/1.336x, adverse in five of seven pairs.
Keep the encoder unchanged and retain the new public-writer tests.

The [writer note](../../arrow-execution-research/notes/quixote-writer-bitmap-20261031.md)
and [verified capsule](../../arrow-execution-research/results/quixote-writer-bitmap-20261031/manifest.json)
preserve 952 members and independently replay every pair; manifest SHA256
`6722293c8f38d90f4011fb5f7d4ea38204f677e671f9f9e1d964b320aaee62fb`.
Both hosts restore all qualified parent source/library hashes. Pruning removes
1.754 GiB Linux / 0.599 GiB M4; Linux builds return to 63.3/80 GiB. No full CTest,
Python/package or broader performance qualification is claimed for this trial.
The row-group pipeline below now tests preparation across that barrier.

**Bounded row-group writer (#c2vs, staged).** The implemented two-group pipeline
prepares columns across group boundaries while one I/O context preserves order.
A real Zstd observer proves second-group progress and no third-group compression
while the first write is blocked; external readback and drain checks pass.
Four encoders give required/plain speed 1.915x Linux / 2.139x M4 against the
current writer, with CPU ratios 0.864/0.909. One extra encoder retains
1.695x/1.625x, but Linux short-query tails remain adverse.

A private per-query CPU quota passes real-pool progress/cancellation tests on
both backends natively and fatally on Linux/M4, but does not cure the benchmark
tails. Its matched 16-write required/plain actual p99 ratios are 2.554 Linux /
1.218 M4. Keep both policies outside the root engine. Original eight-write M4
underlap runs are preserved; matched longer cases keep all 128 arrivals during
writing. The following experiment measures full executor task lifetime and
caller runnable waiting, retaining observer perturbation controls.

The [pipeline note](../../arrow-execution-research/notes/quixote-writer-groups-20261031.md)
and [verified capsule](../../arrow-execution-research/results/quixote-writer-groups-20261031/manifest.json)
preserve 3,873 members, 456 processes and 30,720 validated short queries; manifest
SHA256 `9a2c84a9c41a248220dd5da3e6689f8ad383cf07d8eed08589cc4de408b91df0`.
Focused native/fatal checks pass; no new full CTest, Python/package, original
Arrow-writer or broader performance acceptance is claimed. Both staged parents
are restored exactly. Final pruning removes 6.207 GiB Linux / 1.642 GiB M4;
active builds are 63.4/80 GiB Linux / 11.4/80 GiB M4. Exact small controls remain
available for the next diagnostic. The default writer and executor stay intact.

**Same-query worker handoff (#c2vs, rejected).** Calibrated Linux recordings put
most slow caller time in runnable waiting and most same-pool submissions in
runtime completion. Recording changes both CPU and tails; these observations
do not establish the cause of historical p99 losses.

The implemented private hint keeps one same-query continuation on its finishing
plain worker, after capture cleanup, with older queued work first. Queue bounds,
close and failures pass 39 native/C and 39 fatal checks per host. Against the
identical pipelined writer, throughput is 2.8–4.1% lower on Linux and roughly
flat on M4. Linux required mixed actual/scheduled p99 ratios are 1.979/2.049;
nullable ratios are 1.401/1.316. This policy stays outside the engine. The
pipeline's earlier throughput gain remains separate from its unresolved tails.

The [handoff note](../../arrow-execution-research/notes/quixote-writer-handoff-20261031.md)
and [verified capsule](../../arrow-execution-research/results/quixote-writer-handoff-20261031/manifest.json)
replay 1,457 members, 114 measured processes, 9,984 short queries and 60 worker
records; manifest SHA256
`dda511883aea4d2db4d8f42e23cc836df0023911b306e99c935316159f5ed750`.
Both staged parents are restored exactly. Temporary images, saved archives,
objects and transports are pruned; builds return to 63.4/80 GiB Linux and
11.4/80 GiB M4. No new Python/package or original Acero acceptance is claimed.
Next examine useful preparation work per invocation and allocation traffic;
do not infer spare CPU capacity from runtime dispatch counters.

**Delivery direction.** The [working-system roadmap](roadmap.md) proposes an
end-to-end TPC-H physical-plan track: Q6, Q1, Q3, then the remaining plans.
This adds real types and operator composition beyond the current numeric goal;
it is a proposed scope expansion pending the product-priority decision. The
installed Python/C++ workflow is the delivery unit. Original Acero/page,
actual-memory, writer and concurrency performance gates remain open.

**Qualification tooling corrections.** Automatic review exposed two reproduced
bugs: a reused wheel cache packaged old native code after an sdist source change,
and external builds checked free space on the source volume. Extraction now
advances input timestamps; both storage commands inspect the build volume,
including before its directory exists. A real installed native wheel changes
its result from 7 to 42 across a reused build. All nine tooling checks pass on
Linux and M4; Linux's default suite passes 93 with 171 optional-feature skips.
The [verified evidence](../../arrow-execution-research/results/quixote-qualifier-fix-20261030/manifest.json)
preserves both hosts' failures and corrections. Engine sources and the qualified
installed artifacts are unchanged; original performance gates remain open.

Whole-query task CPU profiles and the positional-read diagnostic have completed
on Linux and M4. Both hosts validate all 72 read-screen processes. On M4,
substituting a preloaded byte image for identical positional requests improves
isolated five-CPU throughput about 16–23%; memory-only controls stay essentially
flat. The image is outside query accounting in both diagnostic read modes, and
mixed actual p99 worsens. This is a read-boundary/data-residency lead, not a
production reader, memory saving or Acero acceptance. Sources and raw results
are preserved in the [CPU/read diagnostic note](../../arrow-execution-research/notes/quixote-task-cpu-20261028.md)
and [verified capsule](../../arrow-execution-research/results/quixote-task-cpu-20261028/manifest.json),
with 1,078 decompressed members.
A mapped-reader prototype is now staged under #168e / #41hx, as described above;
it is not part of the accepted engine.

**Task capture/allocation research (#168e).** The shared-worker
experiment below does not justify changing physical worker coordination. The
owned-record prototype `e8536524` eliminates measured submission-capture
allocations and passes native/C/fatal lifetime and drain checks on Linux/M4.
Its 604 executed screen/adjacent processes include 24 retained contaminated
Linux runs. Small M4 gains and variable identical Linux controls do not establish
a dependable speedup. The [results and limits](../../arrow-execution-research/notes/quixote-task-records-20261028.md)
link [1,711 verified evidence members](../../arrow-execution-research/results/quixote-task-records-20261028/manifest.json).

The current candidate `2744b18e` isolates task storage on clean production source
`6d3772a`, preserving its completion ownership and scheduling/reader/kernel
policies. Each host passes 39 native/C and 39 fatal checks for baseline and
candidate, plus eight focused candidate commands. Four real query counter runs
per host confirm zero capture-construction allocations; the one-context baseline
makes 514 per file. All 216 file/memory screen processes validate. M4 file gains
are about 0–3.4%; memory projection is mostly unchanged. Linux identical controls
vary materially. A targeted M4 saturated-TBB follow-up wins all seven throughput
pairs with a 1.8% median gain, but individual adverse tails remain. Neither prototype is
integrated; actual peak memory and original performance gates remain open.

Both canonical Python/package/embedding matrices pass, with 30 registered final
artifacts per host and 125 tests per Parquet Python configuration. The
[isolated production evidence](../../arrow-execution-research/results/quixote-task-records-stock-20261028/manifest.json)
verifies 1,670 decompressed members, including failures and controls. Temporary
package builds/environments and observer output were pruned; Linux build output
is 20.5/80 GiB. Next inspect remaining whole-query CPU costs and the admission
boundary before another scheduling change. The [initial allocation study](../../arrow-execution-research/notes/quixote-task-captures-20261028.md)
retains earlier measurement and restoration evidence.

**Shared physical CPU/I/O workers (#xbr5).** One private facility keeps separate
CPU/I/O grants while allowing physical workers to serve both roles. Each host
passes 156 native and 156 fatal sanitizer suite checks, 48 focused commands and
16 actual-body resource-limit checks. A real CPU1/IO1 two-query check confirms
that a ready read can progress while a borrowed CPU body is held. This establishes
a resource tradeoff, not the cause of earlier benchmark losses.

All 384 pure processes validate. On M4, shared queued mode loses all 24 matched
throughput pairs; shared borrowed mode loses 23 of 24. Shape medians lose
3.3–11.9% and 0.5–14.4% throughput respectively, with higher CPU. Linux has mixed
gains and material CPU/tail losses. The policy is retired, with no production
integration. Source `41d8279a`, exact controls and M4 symbols are preserved in
[methods and results](../../arrow-execution-research/notes/quixote-shared-workers-20261028.md)
and [verified evidence](../../arrow-execution-research/results/quixote-shared-workers-20261028/manifest.json):
1,756 decompressed members. Disposable experiment images/objects and duplicate
archives were pruned after verification; the existing build trees are reused.

The earlier **fair I/O-to-CPU continuation** reserves a normal CPU grant and runs
one invocation on an owned I/O worker. Both scheduling modes pass 78 native and
78 fatal suite checks per host plus handoff and Drain checks. M4 plain CPU falls
about 15–21% against matched queued mode with throughput nearly flat; Linux has
throughput and tail losses. It remains staged. See
[implementation and limits](../../arrow-execution-research/notes/quixote-io-continuation-20261028.md)
and [sources/artifacts](../../arrow-execution-research/results/quixote-io-continuation-20261028/manifest.json),
with 1,330 verified members. The exact queued/borrowed image remains a control.
Public APIs and the production executor remain unchanged.

The preceding [worker-CPU diagnostic](../../arrow-execution-research/notes/quixote-io-handoff-20261027.md)
confirms the staged reader's M4 mixed TBB loss: about 7% more CPU than the exact
collector control. I/O-worker CPU rises about 0.45 ms per long query while
benchmark process CPU rises about 1.04 ms; the intervals differ, so these are
not exact components. Full per-task timestamps perturb the older control more
than the staged reader. They show fair spare CPU capacity at most completions,
but do not establish a continuation's benefit. Both executors pass native and
fatal sanitizer checks. All 144 diagnostic runs validate.
[Methods and limits](../../arrow-execution-research/notes/quixote-io-handoff-20261027.md),
[frozen evidence](../../arrow-execution-research/results/quixote-io-handoff-20261027/manifest.json):
1,167 verified archive members.

A private 2 MiB encoded-window experiment reduces reads from 192 to 64 and
I/O tasks from 96 to 32, with identical data bytes. Fresh input capacity doubles
from about 8 to 16 MiB per file query, and operator batches rise from 288 to 320.
Linux/M4 each pass 39 native and 39 fatal sanitizer checks, including tight
budgets, retained views, cancellation and large-header continuation. All 144
pure screen runs validate, but all 24 M4 CPU pairs lose against the protected
512 KiB/reuse image, by at least 9.6%. Mixed TBB CPU is 20% above the collector.
The larger window was retired, and source `17a63f33` was restored and requalified
on both hosts before the continuation experiment. Original controls remain unchanged.
[Results and decision](../../arrow-execution-research/notes/quixote-read-window-20261027.md),
[candidate evidence](../../arrow-execution-research/results/quixote-read-window-20261027/manifest.json),
[restoration evidence](../../arrow-execution-research/results/quixote-read-window-restoration-20261027/manifest.json).
The subsequent continuation prototype keeps the existing read size and remains
separate from this retired window policy.

Earlier [batch and allocator controls](../../arrow-execution-research/notes/quixote-read-cost-isolation-20261027.md)
also remain unaccepted. Completing natural batches restores 224 batches from
288 without resolving mixed losses. Retaining freed input windows helps Linux
but leaves M4 throughput/CPU unchanged and holds 32 MiB outside query charges.
Their [frozen evidence](../../arrow-execution-research/results/quixote-read-cost-isolation-20261027/manifest.json)
preserves all 180 uninstrumented screen runs. The
[prior exclusive-buffer reuse](../../arrow-execution-research/notes/quixote-rowgroup-read-ahead-20261027.md)
and [exact-image profiles](../../arrow-execution-research/notes/quixote-read-costs-20261027.md)
remain required context. The conservative read-ahead/collector/selection
candidate still has mixed CPU/throughput and tail regressions. Candidate packages,
peak memory, original Acero/page gates, collector latency and the intermittent
control failure remain open. No new window, allocator or scheduling policy is
integrated by these diagnostics.

Earlier [native profiles](../../arrow-execution-research/notes/quixote-nullable-profile-20261024.md)
of the accepted executable put 28.7% of nullable-projection flat CPU samples in
GetBit and 13.6% in SetBitTo, with their stacks under Project. Nullable sum has
43.7% in GetBit under Accumulate. These are inline sample attributions, not call
overhead or a speed comparison. They motivated packing output validity a byte at
a time, preserving offsets/tails and all controls; reduction validity is separate.
The resulting byte-packing candidate (#0yge, `build/validity-bytes`) passes
39 native/C and 35 sanitizer tests on each host, boundary/mutation checks and both canonical
package gates (125 Python tests per Parquet configuration). All 792 screen and
confirmation runs passed result validation. Two M4 series confirm 35–38% higher
one-worker nullable projection throughput and 15–19% under concurrent load, but
TBB Parquet actual-p99 is 8.4% worse in the second series. Linux's first series has
11.3% actual / 19.9% scheduled TBB Parquet p99 regressions; its second series is
not run. Same-executable controls disagree, so latency attribution remains open.
The candidate stays staged and production is unchanged. See the
[validity packing note](../../arrow-execution-research/notes/quixote-output-validity-20261024.md).
Frozen [evidence](../../arrow-execution-research/results/quixote-output-validity-20261024/manifest.json):
5,274 verified entries, SHA256 `046c5fa22bb83ff79aea1abe9fe3790d4b716da8a43132e06417bcda5314d691`.
Code size is diagnostic; measured performance and resource use determine acceptance.
Further source study is recorded in the
[dictionary execution note](../../arrow-execution-research/notes/quixote-dictionary-execution-20261024.md).
The staged dictionary-index reduction (#eyra, `build/dictionary-validation`)
uses a maximum check before hydration. Native M4 emits NEON; GCC remains scalar
at -O2. Both hosts pass focused page/corpus, sanitizer, scalar/control and mutation
checks. All 192 screen runs were independently audited. M4 one-worker dictionary
throughput improves 17–24%, but Linux loses 14–15% and mixed width-8 loses about
20%. M4 nullable/TBB actual-p99 is 79% worse in the screen. Keep this candidate
staged; next investigate skipping the bounds scan when the decoder's enforced
bit width already fits the dictionary. No integration or broad acceptance.
That separate candidate is now in `build/dictionary-range`: Linux/M4 each pass
39 native/C and 35 sanitizer checks, malformed-page mutations and pure/switched
probe suites. All 252 screen runs were independently audited. Required dictionary
one-worker throughput improves 13–15% on Linux and 21–26% on M4; mixed width 8
improves 21–24% across hosts with lower CPU. Partial-range throughput stays within
2%, but nullable and unchanged PLAIN controls have unresolved p99 regressions.
Canonical package qualification also passes on both hosts: each has 125 Python
passes per Parquet configuration, core suites and relocated consumers, including
actual TBB/Arrow loader checks. Keep staged pending the two planned independent
confirmation series and resolution of the tail regressions. M4's first series
is complete and independently audited (294 runs): required one-worker throughput
improves 20–26% with all seven pairs favorable, but unchanged PLAIN actual-p99 is
11% worse (10% switched). Linux's first series also passes all 294 run checks:
required one-worker gains are 13–15%, and mixed width-8 gains about 23%, but
nullable/plain actual/scheduled p99 worsen 39%/32% in six of seven pairs; its
switched control disagrees. Both M4 series are now audited (588 runs): required
gains repeat in all 14 pairs, but true PLAIN actual-p99 worsens 11% and 18%, and
nullable actual tails vary. Keep staged. Both Linux series are also audited:
all 1,176 confirmation runs are complete. Linux series 2 repeats required
one-worker gains of 13–15% and mixed width-8 gains of 22%, but true PLAIN
actual/scheduled p99 worsen 19%/18%. Late blocks overlap heavy external
build/test load; every pair and the host observation are retained.
Recorded M4 timestamps also locate about 10 ms of scheduled tail latency before
query submission; this does not explain the separate actual-latency regressions.
Actual page inspection caught the earlier
"plain" fixture as dictionary encoded; its unchanged-path interpretation is
withdrawn, the old evidence preserved, and a true PLAIN control qualified.
See the [range-validation note](../../arrow-execution-research/notes/quixote-dictionary-range-20261024.md).
Frozen [confirmation and package evidence](../../arrow-execution-research/results/quixote-dictionary-range-confirmations-20261024/manifest.json):
5,449 verified entries, 1,176 confirmation runs, all four audits replayed locally,
SHA256 `19d4ec134fa416e094c9ae3e4f6e67db714190f5028335bd2df16302ea93b1c5`.
The earlier immutable [screen evidence](../../arrow-execution-research/results/quixote-dictionary-range-screen-20261024/manifest.json):
1,744 verified entries, SHA256 `cc29928aa8a1e0c7c65882e3cd28ed71695b5ba0c1ace19ec2b8afd57dfe7928`.
The larger private dictionary-predicate prototype is tracked separately as
#00vj: filter decoded indices before materializing predicate values, reuse
context scratch, and preserve sparse PLAIN borrowing and corrupt-row validation.
Its private-interface plan and native/Python characterization drafts are in
`build/dictionary-predicate`. Native and Python tests are now incorporated in an
isolated copy of the accepted source. Both Linux and M4 originals pass 35 native/C
and 35 ASan/UBSan tests, plus the two retained-stream Python cases under each
executor through installed wheels. The staged candidate now implements the
private descriptor, budgeted dictionary matches and compact predicate hydration;
it passes those same checks on both hosts. Nine fault variants fail under both
Linux executors, including the real match-allocation budget test and stale
row-group matches. Two failure modes are a crash and a timeout; all raw results
are retained. Count/predicate-only research probes and per-column encoding checks
now pass on both hosts; the borrowing control has dictionary x and uncompressed
PLAIN y. Both predeclared screens completed and all 348 raw results were
independently audited. Nullable projection gains 21% on M4 and 24% on Linux,
but required width-8 sums lose 34% and 24%, with adverse mixed tails. Keep the
candidate isolated. Six Linux CPU profiles and four native M4 traces now identify
the new survivor/selection loops for investigation; they do not establish a cause.
A pointer-only intervention caches dictionary/match pointers and passes six native
and six sanitizer Parquet query/corpus/writer tests per host, plus both probe
harnesses. Both five-case screens completed and all 90 results were audited.
Caching recovers required width-8 throughput by 21% on Linux and 9% on M4 against
the prototype, but remains 8%/27% behind the accepted original; count barely
changes. A separate pre-sized-selection variant passes the same focused native,
sanitizer and probe checks on both hosts. All 90 screen records are audited:
required width-8 sum/count recover to roughly original throughput, and nullable
projection gains 36% on Linux and 44% on M4. Wide-dictionary predicate output still
loses about 10%. Fresh profiles identify match-table construction for the next
experiment. Caching its immutable parameters passes the same focused checks and
enables native Clang NEON comparisons at -O2. Its 90-run screen is audited:
nullable projection gains 36% Linux / 43% M4; M4's wide-dictionary case is within
1.3% of original, but Linux still loses 6.4% throughput and adds 6.8% CPU there.
An isolated private match-byte helper now uses the existing AVX2 dispatch and a
portable loop that Clang vectorizes with NEON. Focused native/sanitizer/probe
checks pass on both hosts; Linux forced-portable tests also pass, and literal
flag tests detect inverted flags and missing tails. All 90 new screen records
are audited, including Apple replay on Linux. Nullable projection gains 42%
Linux / 44% M4; wide-dictionary output is within 1.4% / 2.8% of original.
Linux count has an adverse 0.938 throughput / 1.066 CPU median, with individual
speed ratios from 0.836 to 1.097. Fresh count profiles locate selection/decoding
costs but do not prove why that result varies. The same-executable control now
passes both switch modes, including direct observation of real AVX2 entry.
Two independent seven-block Linux series (168 audited runs) show a 4.0–4.9%
wide-dictionary benefit from enabling SIMD, with 7/7 and 6/7 wins. Count changes
only about 1% between switch settings, yet the candidate loses all 14 pairs
against original (3.3–5.0% median slowdown; CPU +3.4–5.2%). The borrowing control
stays near parity and its query-level observer confirms zero match-helper calls.
The CountRows-only candidate now returns explicit matched cardinality without a
survivor-index vector, retaining all-index validation and unfiltered scheduling
accounting. Both hosts pass 35 native/C and 35 sanitizer tests, both probe
harnesses, and 29 installed-wheel Parquet tests per executor. Its six-case,
three-block screen adds 108 audited runs (984 total), with Apple replay on Linux.
Required count throughput improves 16.7% Linux / 24.2% M4 over original, and
nullable count improves 2.10x / 2.17x, with lower CPU. Non-count cases remain
within 1.3% of the prior SIMD candidate in median throughput; Linux width-8 sum
still trails original by 2.8%. Keep isolated; no accepted engine code changed.
Full canonical package/embedding qualification now passes on both hosts: 127
Python tests in each plain/TBB/preloaded-TBB Parquet configuration, 74 with 53
Parquet skips in each core configuration, and all relocated native consumers.
Both hosts retain 30 verified final artifacts and 17 relocated static archives.
The two independent seven-block M4 confirmations are complete: all 420 records
passed the remote independent audits. There are 15 before/after cases, including
mixed plain/TBB and Q512/R1024 admission. Required count, nullable count and
nullable projection win 7/7 throughput pairs in each series, with medians
1.260/1.262x, 2.171/2.190x and 1.435/1.447x versus original Quixote. Mixed and
saturated target throughput also wins 7/7. This is not the Acero/page gate.
Three second-series actual-p99 medians worsen by 7.5–13.2%; their first-series
medians improve. Saturated-TBB projection improves 6/7 p99 pairs in each series,
but adverse actual-p99 pairs are 0.207 -> 12.268 ms and 0.374 -> 13.152 ms.
Retain both losses; no uniform latency improvement or scheduling cause is
established. Both Apple audits now replay locally with byte-identical reports.
Exact screen probes/fixtures and all adverse records are preserved.

Both Linux series collected all 210 correct-result runs, then failed exact
metadata equality: 15/105 and 9/105 pairs differ by 256 bytes in either direction,
with identical held/imported bytes and zero working bytes. Separate audits
check the records and identities while retaining those failed gates. Required
count improves 17.2/17.1%, nullable count 2.113/2.109x and nullable projection
40.5/39.3%. Saturated projection loses all 14 actual and scheduled p99 pairs
per executor across the two series. Median actual-p99 ratios are 1.949/1.701
for plain and 2.215/2.454 for TBB. The candidate remains isolated.

Saved arrival sequences place every saturated-projection actual-p99 sample at
the second short caller. All queries slower than 5 ms form an initial prefix;
arrivals 32–127 finish within 0.756 ms across both series. This locates the
delays but does not establish their cause. Isolated original/candidate phase
observers now pass 39 native/C tests, 35 sanitizer tests and both probe harnesses
each with recording disabled. Four recorded qualifications reconcile 512 short
caller lifetimes and finalizations. Admission occupies 97.9–98.5% of the p99
caller's latency in these recordings, with two long queries reserving the full
1 GiB at registration. The predeclared 36-run observer comparison is complete;
its audit reconciles another 1,536 caller finalizations. Uninstrumented controls
retain the latency loss: median candidate/original p99 is 1.50x with the plain
pool and 2.70x with TBB. Instrumentation changes absolute tail latency despite
similar throughput and CPU use. Admission occupies 94.5–98.8% of p99 in the
recorded runs; that fraction is not established for uninstrumented executions.
The earlier grant prototypes cover scalar scans or finite in-memory tables,
not materialized Parquet. A scan-specific bound must include page/quantum output
splits and retained page owners; copying the table bound would be insufficient.
A separate uncompressed computed-Parquet grant prototype passes 37 Linux native/C tests,
37 ASan/UBSan tests, both probe harnesses and the full-size fixture on each
backend at Q128/Q512. It derives a conservative bound before payload I/O and
enforces it through the allocator. The independent-query progress test fails
on its CountRows parent and passes on the prototype. Compressed, borrowed-output
and unknown scans retain full reservations; cancellation and small-budget errors
are covered. Its screen was stopped after five complete runs when direct footer
inspection showed that the benchmark fixture is ZSTD, which leaves this policy
inactive. The partial records are preserved as an experiment-setup failure.
A new blocked-read check proves the full reservation on that fixture for both
earlier backends. The compressed revision enforces the declared uncompressed
column size before decode allocation. It passes 37 native/C and 37 sanitizer
tests, both probe harnesses and full-size result checks. Its actual-fixture
reservation is 212,366,018 bytes (about 202.5 MiB) on native and sanitizer
plain/TBB, with blocked-I/O cancellation drained. The comparison now requires
this policy-activation check. Both revisions remain isolated under
`build/dictionary-predicate/projection-grant*`. The compressed revision now also
passes 37 native/C and 37 sanitizer tests on M4. Both hosts pass the full package,
relocation and alternate-TBB harness: 13 native suites, 127 Parquet Python tests
per configuration and 74 core tests with 53 skips. The original fixture's grant
is 212,366,050 bytes on M4; results and cancellation drain are verified.

The completed three-block Linux screen improves saturated projection throughput
and short-query p99, but individual ordinary mixed tails still reverse. Two
independent seven-block confirmations retain all 15 prior cases on each host;
performance acceptance and integration remain open. Raw metadata rises by
1,056 bytes in each Linux mixed screen case. A separate real-collection check
on both hosts finds eight extra bytes per retained result, matching the larger
BudgetState; releasing results restores the same metadata baseline. The new
audits retain raw totals and report any residual separately. This does not clear
earlier failed metadata comparisons or establish peak-memory savings.

Both seven-block series and on-host raw-record audits are complete: 420 runs
per host. Saturated projection throughput versus original Quixote improves
4.55–4.57x plain / 4.01–4.03x TBB on Linux and 3.86–3.99x / 3.95–3.98x on M4,
winning all 14 pairs per executor with lower CPU. Saturated actual p99 improves
in all Linux pairs, but one M4 plain pair worsens 29%. The Linux PLAIN/TBB mixed
actual-p99 medians worsen 12.5% and 8.8%; scheduled p99 worsens 9.9% and 7.2%.
That repeatable regression prevents acceptance. M4's actual-p99 medians worsen
2.5% and 18.2% in the same case. Linux retains unexplained 256-byte metadata
differences in 16/105 and 15/105 comparisons after accounting for held results;
M4 has no residual. Local replay of all 420 M4 timing records reproduces both
on-host audit reports byte for byte; 745 evidence files are preserved locally.

The additional active-grant malformed-footer test and full admission suite pass
on both hosts with native and sanitizer builds, plain and TBB. Each host rejects
all six deliberately faulty variants at the intended assertions. The controlled
capture-ownership diagnostic also passes in all four configurations per host;
it does not establish the cause of historical metadata differences. Frozen
engine sources and archives remain unchanged. The candidate stays experimental;
the original Acero/page comparison and full performance acceptance remain open.

The focused Linux mixed-latency observer passes 41 native/C/probe tests,
37 sanitizer tests and both probe harnesses. Its two trace qualifications
reconcile 256 short-query lifecycles. The completed 18-run perturbation comparison
reconciles another 768 lifecycles. Pure candidate/original actual-p99 ratios are
0.912, 0.810 and 0.782, while recording reverses the direction in all three pairs
(median 1.109). Even recording-disabled executables change latency materially.
Dispatch delay occupies 64.9–85.9% of recorded p99, but these traces cannot explain
the earlier unrecorded regression. No scheduler change or acceptance follows;
evidence is under `build/dictionary-predicate/projection-grant-zstd/mixed-latency`.

Native M4 checkpoint-20 controls pass 24 native and 11 focused sanitizer tests;
the matched blocking-caller adapter passes both probe harnesses in each build.
The completed 30-run bridge is independently audited and replayed locally. Old
and new stock with zero read-ahead agree within 1%; tuned read-ahead improves
stock throughput 1.78x while using 2.07x query CPU. Matched/original page throughput
is 0.995x in the median, with pairs 0.954–1.008x; retain both references. Quixote's
file query takes about 2.61 ms versus the original page control's 2.73 ms, below
the 20% target. Original file controls retain extra generated input, so their
RSS/pool totals do not establish matched memory savings. All failures and exact
controls remain preserved under `build/apple-page-control`. No acceptance claim.

Four native profiles identify a selected-lane count experiment. Replacing NEON
popcount with a 16-byte table passes existing query and probe harnesses in native
and sanitizer builds; a wrong-count variant fails all four query configurations.
All 63 screen runs are audited and replayed. One-worker required-memory throughput
is 3.9% worse than the original executable despite improving 5.6% over an unchanged
relink. File throughput is essentially unchanged; TBB file actual-p99 is 6.4%
worse against the relinked control. Keep the candidate unintegrated in
`build/apple-selection-count`. A packed mask/count reduction also loses 3.9%
against the original in its first 63-run screen despite beating the relink.

The object-override recipe prepends the entire kernel object to the link. A
follow-up preserves the normal archive member order and link position; its
unchanged control has byte-identical executable text at the original address.
All 84 follow-up runs pass independent native audit and local replay. Required
one-worker memory throughput improves 5.8% with the table and 7.1% with the packed
reduction, while the unchanged control is within 0.2%. File throughput remains
essentially unchanged. Packed reduction has a 7.1% plain mixed-memory actual-p99
regression; three blocks cannot resolve repeatability or establish acceptance.
Both candidates stay staged. Native/sanitizer query and probe checks pass for
both link recipes, with eight intended wrong-count failures across the two
qualifications. These results warrant further qualification using the normal
archive layout, not integration or an attribution of the earlier slowdown to a
specific instruction. Sources, binaries, both screens and all failures remain
preserved; see the [packed selection note](../../arrow-execution-research/notes/quixote-selection-packed-20261025.md).
The follow-up shared-executable screen confirms the isolated packed improvement
(6.3% over its original mode, 7.2% over the accepted executable), but its unchanged
mode itself loses plain mixed throughput. The pure packed candidate then passes
35 native/C/consumer and 35 sanitizer tests plus four uv benchmark harnesses on
each host. Both independent seven-block series are complete and audited: isolated
required-memory throughput improves 6.6% in the median, winning all 14 pairs,
with about 6.2% less CPU,
while TBB mixed-file actual-p99 worsens 8.5% and 7.4%. Plain mixed-memory throughput
also loses 2.6–2.9%. Keep it staged; package qualification has not run and the
original Acero/page performance gates remain open. The
[confirmation note](../../arrow-execution-research/notes/quixote-selection-confirmation-20261025.md)
preserves all ratios, control perturbations and the initial recording failure:
a growing build log was mistakenly classified as an immutable input; a separate
audit verified the completed commands without rewriting that failure.

The native Apple completion observer passes 35 native/C/consumer and 35 sanitizer
checks, additional packed plain/TBB query checks and both matched probe harnesses.
Its 18-run diagnostic is audited on the host and replayed locally. Pure packed
actual-p99 worsens 16.1% at the paired median; an observer compiled with recording
disabled reverses the comparison, while recording gives a 32.7% loss. Keep the
candidate staged and do not attribute the pure regression to those traces.
Of 768 recorded short queries, 82 wait on the final drain predicate; the largest
false-predicate count is two. Slow samples vary between dispatch, output delivery
and runtime-lock acquisition, without identifying lock-owner CPU or exact blocked
time. A timestamp tie exposed an analyzer bug that included the destructor's
subsequent wait; caller event order now separates it, with the failed run retained.
See the [native completion note](../../arrow-execution-research/notes/quixote-apple-completion-observer-20261025.md).
Frozen [evidence](../../arrow-execution-research/results/quixote-apple-completion-observer-20261025/manifest.json)
contains 878 verified archive members, SHA256
`ad615de8f7ce4bd6f33cf0e790d1c168c8ff7b5cd7ccf66c5fc312de11489330`.

The metadata observer completed 26 close/release observations after all timing
jobs ended. Real worker closure removes exactly 256 metadata bytes in 24 cases
and zero in two; closed metadata then matches between original and candidate.
Held/imported bytes stay unchanged and results remain readable after closure.
This supports completed-task ownership as the explanation, without directly
identifying the retained object. It does not clear the original equality gate.

Twelve Linux allocation profiles passed calibration, result, release-boundary
and artifact checks. Required-count peak requested allocation is lower, but
four-caller nullable projection uses about 2.4% more peak memory. The 64 KiB
high-water interval prevents a firm 2x claim for the smallest count case.
Held-result release deltas match between original and candidate. These profiles
exclude common input/oracle allocations made before profiling, allocator
rounding/caches, stacks and mappings; they are not whole-process memory or
timing evidence. Saved peak stacks locate more live projection output and
Parquet index scratch in the candidate; both post-close held snapshots contain
64,985,944 requested bytes. Peaks occur at different execution positions, so
these stacks alone do not explain why the scratch capacities differ. The original
Acero/page memory gate remains open.
Both range drivers are terminal and their
complete evidence preserved. LLVM/MLIR pipeline compilation is tracked separately
as #3wxe in the [compiler research note](../../arrow-execution-research/notes/quixote-query-compilation-20261024.md),
with no new dependency or change to the accepted engine yet.
Frozen [predicate and pointer evidence](../../arrow-execution-research/results/quixote-dictionary-predicate-screen-20261024/manifest.json)
contains 438 timed runs and 3,798 verified archive members, SHA256
`1f1fae5d88960eecaa45f2c20f529c5d436ece6564d3e7da880cf8e183bad822`.
The standard zstd archives retain 8.33 GB of evidence in 1.36 GB; working originals
remain in place. This snapshot excludes the later selection, cached-parameter
and SIMD match-byte experiments, whose working evidence is retained separately.
Frozen [dictionary-validation evidence](../../arrow-execution-research/results/quixote-dictionary-validation-20261024/manifest.json):
1,693 verified entries, SHA256 `ac87f37fe793be918539337f8d6fac86a9ece95fe02a3e01b730b0e20b7f6fca`.
Continue the original Acero/page, mixed/saturated, CPU, memory and tail gates.
Do not add more timing matrices without a concrete implementation decision or
an unresolved hypothesis. Later algorithm work need not wait indefinitely for
every earlier performance miss.

The following ignored `build/` directories hold staged code, commands and detailed
plans. Their results are evidence, not current implementation. Frozen copies and
exact hashes are linked from the preserved history and Kata.

| Investigation | Current conclusion / constraint |
| --- | --- |
| `matched-controls`, `current-controls`, `heap-accounting` | Original throughput and comparable-memory gates remain open; retain both original and matched page binaries |
| `selection-reuse`, `selection-scratch` | Reuse integrated; preserve scalar controls and the Q512/R1024 retained-result admission boundary |
| `tbb-idle`, `artifact-controls`, `selection-counter` | No accepted TBB spawn/leave or scalar-counter win; fixed-copy launch controls required |
| `projection-runs`, `int64-add`, `int64-confirm` | Selected-add gives isolated gains but repeated mixed tails prevent integration; M4 qualification incomplete |
| `task-dispatch`, `release-dispatch` | Fewer allocations/dispatcher passes, adverse mixed throughput or tails; staged |
| `working-reservations`, `reservation-dispatch` | Enforced prepared bounds are staged; Q511/Q512 gains do not erase adverse ordinary mixed cases |
| `read-batching`, `rowgroup-reuse` | Fewer reads/allocations did not establish broad gain; no host-allocator tuning |
| `memory-quanta` | Four batches reduce dispatch but lose compact throughput; original shared-input gate and 32K quantum retained |
| `masked-project`, `mask-replay`, `fused-project`, `selection-empty` | Bitmap/unrolled variants have workload-dependent gains and adverse mixed tails; staged |
| `context-locality`, `dispatch-locality`, `scheduler-null`, `process-phases` | Worker changes/placement affect observations; no production affinity policy or reliable accepted locality gain |
| `cpu-continuation` | Bounded four-invocation continuation cuts submissions about 75% but has adverse spread results; staged |
| `lock-contention`, `lock-holds`, `lock-parts`, `lock-body` | Observers perturb timing; wall-minus-CPU is not exact blocked time; no broad lock rewrite selected |
| `metadata-counter` | Atomic counter gains inconsistent and raw/TBB tails adverse; staged |
| `table-reservations`, `table-latency`, `table-completion` | Prepared table grants/sorted importer/completion combination retains Q512 losses; staged |
| `table-completion-only`, `completion-latency` | Compact memory tails improve, other tails/throughput regress; keep staged; eager EOF requires collection-only guard |
| `input-views` | Fewer allocations but compact scattered projection slower; staged |
| `apple-simd`, `nullable-selection` | Dictionary widening and nullable selection integrated and frozen; unrelated prototypes excluded |

The completion-only corrected snapshot is
[93806047…21a5a07](../../arrow-execution-research/results/quixote-table-completion-only-20261024/manifest.json);
its initial stream-hang variant and interrupted measurements remain preserved.
The follow-up observer snapshot is
[ae881130…240b44](../../arrow-execution-research/results/quixote-completion-latency-20261024/manifest.json).
A 97-byte held result can change Q512/R1024 admission; retain original boundary
workloads instead of substituting Q511 or retained warmup results. Do not infer a
cache, allocator, shared-pointer or locking cause from counts or samples alone.

## Evidence and workspace upkeep

The [borrowed writer-page candidate](../../arrow-execution-research/notes/quixote-writer-borrow-20261025.md)
uses the existing row-group lease for contiguous required input during encoding.
It avoids raw scratch for those pages, while preserving nullable/crossing-page
storage, one-page invocations and publication order. A real 8192-row write now
fits 96 KiB where the unchanged writer fails; independent Arrow readback verifies
the values. This does not establish a twofold whole-writer memory reduction.

Linux and native M4 each pass 39 native/C/consumer and 39 sanitizer checks,
125 Python checks per installed plain/TBB wheel, and relocated static consumers.
All 440 original and follow-up benchmark executions validate. Required Zstd
plain-pool throughput improves 1.3%/4.7% with one worker and 2.0%/2.7% with four
on Linux/M4. Both still trail matched parallel Arrow on four plain workers.
Longer uncompressed runs retain mixed results, including a 7.2% M4 nullable/TBB
throughput loss; the original eight-write measurements remain preserved.

Do not integrate this candidate. An independent seven-block mixed repeat has
Linux plain-pool actual/scheduled p99 ratios of 1.588/1.159, despite lower CPU
and slightly higher writer throughput. M4 passes that repeat's latency screen.
Next isolate ready-task and caller-wakeup delays with both writer versions;
p99 alone does not establish a queue or scheduling cause. Full acceptance stays open.

The [frozen writer evidence](../../arrow-execution-research/results/quixote-writer-borrow-20261025/manifest.json)
verifies 3,212 archive members, 243 identical source files and all 440 runs,
plus the preserved original Arrow writer control. Index SHA256:
`f5ebb41891e47aa75972e6703bfc728d75d9f1beafabb3f30f19a1e4673e1ee2`.
Keep `build/writer-borrow` experimental. The note retains the initial Python
harness errors and one unclassified unchanged-baseline query-probe failure;
later passing runs do not establish that failure as fixed.

The [writer-latency investigation](../../arrow-execution-research/notes/quixote-writer-latency-20261025.md)
separates short-query work from caller delay. Recorded slow calls spend about
3–4 us awaiting dispatch and 13–15 us in the executor queue, versus 1.1–1.5 ms
end to end; recording itself materially perturbs tails. Separate per-thread
kernel counters put a conservative lower bound on runnable waiting. For the ten
slowest counter-only calls per writer, that bound is a median 82–91% of latency.

Two seven-block Linux series with the original accepted writer, the same four
allowed CPUs and four producer contexts, improve throughput 4–6% and reduce CPU
4–6% by using three CPU workers. Actual p99 improves in six of seven pairs in
each series. The borrowed writer has only five favorable latency pairs per
series; its original gate remains unmet. A new private runtime prototype keeps
four threads but caps in-flight CPU work at three. Native and sanitizer suites
pass with the cap on/off, but the focused screen shows no throughput gain and
actual-p99 ratios 2.328/1.114 for accepted/borrowed writers. Keep it experimental;
a task-count limit does not reproduce the smaller pool's benefit here.

[Frozen evidence](../../arrow-execution-research/results/quixote-writer-latency-20261025/manifest.json)
replays 124 executions, 1,792 traced callers and 1,536 runqueue bounds across
1,267 archive members. Index SHA256:
`6ee47b2291a3f8f70f7a94e889a1ea2e0242689cd1032786113e783ed28e3771`.
Next isolate worker handoff/completion activity before another scheduler change.
No accepted writer, scheduler or default changes; new evidence is Linux-only.

The follow-up [worker and I/O-wake investigation](../../arrow-execution-research/notes/quixote-writer-wakes-20261025.md)
implements a private writer candidate using the runtime's existing I/O completion
wake. It removes the I/O body's blanket wake and unused query capture. Both Linux
and native Apple pass 39 native/C and 39 sanitizer checks, plus a controlled
I/O-before-CPU-return test. The original fails the new Linux wake observation
after correct external roundtrips (14 calls); the candidate passes with zero.

Recorded CPU tasks fall about 9% and Waiting returns about 16%, but the 48-run
screen per host does not support adoption. Isolated throughput is roughly flat;
mixed Linux actual/scheduled p99 ratios are 1.102/1.635 on plain and 1.213/1.024
on TBB. Apple mixed throughput is about 1% lower. Same-executable controls retain
adverse tails too. Keep staged; fewer resumptions alone do not qualify a gain.

[Frozen evidence](../../arrow-execution-research/results/quixote-writer-wakes-20261025/manifest.json)
replays 142 executions, 24 worker recordings and 1,518 archive members; 243 writer
source files match across hosts. Index SHA256:
`68b7bd88748c56ca734b42d3e48be7595698728ee3410b1a19e17f61281ccefa`.
Next test carrying CPU wake requests in invocation results so completion applies
them under its existing lock/dispatch pass. Keep external/IO notifications,
quanta, errors, ownership and admission contracts. Return to the original memory
and Parquet workloads; no new installed-package or full performance acceptance.

The [CPU wake-result experiment](../../arrow-execution-research/notes/quixote-wake-results-20261025.md)
now implements that private result flag, preserving immediate external/I/O wakes
and the original executor interface, quantum and budgets. Native and sanitizer
suites pass 39 tests in both operator modes; 36 dedicated boundary checks cover
all result states, cancellation, first errors and outside-invocation wakes.
Lost-wake and lost-base-state mutations fail progress as intended.

Its 180-run Linux screen retains the original and same-executable controls on
memory/file workloads, both executors, compact/spread placement and Q512/R1024
saturation. Plain compact mixed file throughput improves 1.5%, but actual p99
worsens 22%; TBB throughput falls 3.7% with scheduled p99 1.505x. Same-executable
controls also retain adverse tails. Keep staged; no Apple/package promotion or
full performance acceptance follows. Final held bytes agree; no peak saving is
established. The [evidence index](../../arrow-execution-research/results/quixote-wake-results-20261025/manifest.json)
replays 729 members, 243 source files and three dependency references; SHA256:
`6def7aff75460c2d1d7860955918dd0ab3e2c1d8f5b391425ab016b349c775b0`.
Next investigate preserving predicate masks through execution instead of always
materializing row indices. This differs from the previously staged short-run
kernels; preserve their adverse results and the existing hydration contracts.

The [predicate-mask prototype](../../arrow-execution-research/notes/quixote-selection-masks-20261025.md)
implements that representation through projection/reduction and borrowed Parquet
columns, with lazy index expansion at compact decoding. Real queries now fit
Q32 KiB for sum and Q160 KiB for ordered projection where the original exhausts
both; this is budget progress, not a full-query peak-memory claim. Native and
sanitizer suites each pass 39 tests in both modes, plus 40 budget checks and
2,280 literal projection/reduction cases across original/candidate executors.

Its 216-run Linux screen improves one-worker file throughput 23.6% on plain and
7.4% on TBB against the original. Compact mixed file is 1.016x/0.992x; nullable
memory loses 5–10%, and adverse mixed/saturated tails remain. Keep staged.
Four profiles identify scalar nullable-mask construction, mixed-word expansion
and output writing as concrete work; they do not explain every latency loss.
Next test SIMD comparison plus word-wise validity intersection, with required
projection as a separate intervention. No Apple/package promotion or Acero/page
gate closes. [Frozen replay](../../arrow-execution-research/results/quixote-selection-masks-20261025/manifest.json)
verifies 790 members, 244 source files, three dependency references and all
216 runs/four profiles. Index SHA256:
`ca89dfd440ef91ac767089946ca3f6a6fce362fb06a501328f759b55de20279d`.

The [nullable mask revision](../../arrow-execution-research/notes/quixote-selection-mask-validity-20261025.md)
now reuses AVX2 comparison and intersects validity words. A real-call observer
detects the old zero-call nullable route after correct values, then observes one
call with the revision, on plain/TBB under native and sanitizers. Both modes
pass the 39-test suites, 32 budget checks and 1,824 literal cases; a wrong bit
offset is rejected. The 96-run focused screen improves nullable speed 8–11%
over original and 15–23% over first-mask, with lower CPU. Required file mixed
scheduled p99 remains 1.173x original. Keep staged; Q512/spread, Apple/Python/
package and full Acero/page gates remain open. Next target the profiled required
projection loop as a separate SIMD intervention. [Frozen replay](../../arrow-execution-research/results/quixote-selection-mask-validity-20261025/manifest.json)
verifies 666 members, 244 source files, three dependency references and all
96 runs. Index SHA256:
`5a7d7f1cdea86f26c91abd43e9d265b40d0356018ca17bd5cfc338b15d30eff6`.

The [masked projection candidate](../../arrow-execution-research/notes/quixote-mask-projection-20261026.md)
adds a private AVX2/NEON value kernel for required int64 column addition. Linux
and native M4 each pass 234 native/C/probe and sanitizer checks, 32 real budget
runs and 2,736 literal semantic cases. Real-call controls on Linux, bounded
leaf/mutation checks on both hosts and actual ARM64 loader records are retained.

All 336 Linux and 144 M4 screen runs are independently audited against original
and same-binary controls. Linux required one-worker projection gains 26–28%,
with about 9% compact mixed gains. M4 required isolated gains are 25%, but plain
mixed loses 3%; nullable isolated throughput loses 33% and nullable mixed loses
26–28%, with 36–48% more CPU. M4 isolated scattered projection loses 5–6%.
Current index mode also fails to recover the original M4 nullable performance;
the next diagnostic must separate shared consumer changes from mask production.
No specific cause is established. Linux saturated tails and spread TBB Parquet
remain adverse. The candidate stays staged; dense gains do not qualify promotion.

The [frozen evidence](../../arrow-execution-research/results/quixote-mask-projection-20261026/manifest.json)
verifies 1,501 members, 246 source files, three dependency references and both
hosts' raw records, including eight altered-result audit rejections. A generated
Python cache caused the first M4 capture to fail; all source hashes matched,
and capture resumed without repeating successful tests. Python/package, broader
Apple Parquet and full two-series Acero/page acceptance remain open. Index SHA256:
`e8fc42a568498c8824bbd88734fec10d88a81f07722a830a4f5be8f9d205a818`.

The [output-origin control](../../arrow-execution-research/notes/quixote-output-origin-20261026.md)
recovers indexed nullable performance without changing selection production.
Three native M4 profiles locate substantial work in validity reads/writes; they
include startup/validation and establish no unique compiler cause. Specializing
indexed output at origin zero brings M4 throughput to 0.995x original, versus
1.23x the pure mask-projection parent. The 1.40x same-binary disabled comparison
uses a slower control and is not the headline. Linux indexed speed is within 1%
of original. M4 masks still lose about 33% and use about 48% more CPU.

Both hosts pass 234 native/C/probe/sanitizer checks, 32 budget runs, 16 query
controls, 12 disabled-path checks and 3,648 semantic cases. Invalid mask-origin
mutations fail on both hosts under native and sanitizers. All 96 narrow timing
runs pass independent replay; eight altered result/work/identity records fail.
The [frozen evidence](../../arrow-execution-research/results/quixote-mask-output-origin-20261026/manifest.json)
verifies 1,652 members, 246 source files, three dependency references and all
three native profiles. Index SHA256:
`173542dc74febd413b7c619c3a21c70263f39b27056147c940ab1847785399c3`.
Keep staged; next consume nullable values and validity together directly from
masks. Full Acero/page, mixed/saturated, Python/package and platform gates remain
open, and accepted source is unchanged.

The [fused nullable consumer](../../arrow-execution-research/notes/quixote-nullable-mask-consumer-20261026.md)
now processes selected values and packed validity together. It retains no input
views and allocates no index array. Full mask words use AVX2/NEON; partial words
remain scalar. Each host passes 312 native/C/probe/sanitizer checks, 32 budget
runs, 3,648 semantic cases and 7,201 leaf cases per build. Real Linux call controls
and native Apple value checks cover nulls, offsets, aliases, tails and overflow;
both bitmap-offset and append-position mutations fail on each host.

All 384 screen runs pass independent replay. Against original Quixote, nullable
isolated throughput improves 76–79% on Linux and 53% on M4 with lower CPU;
scattered nullable gains are 85–95% and 51–52%. Nullable mixed gains are 36–48%
and 7–14%. These cases win all three pairs. Exact parent and same-binary controls
are retained; inherited required-column gains are separate.

Keep staged. Linux saturated Parquet/TBB loses 5.6% throughput and actual/
scheduled short-query p99 worsen 81%/47%. Mixed file/TBB actual p99 worsens 18%.
M4 saturated file/plain actual tails vary widely (median 1.843x original, 1.003x
parent); all ratios and absolute times remain recorded. Five Linux comparisons
have plus/minus 256-byte final metadata differences with equal held bytes.
No unique kernel or scheduler cause is established. Next verify actual reduction
dispatch and separate representation, binary and flag effects before changing
production. The [frozen evidence](../../arrow-execution-research/results/quixote-nullable-mask-consumer-20261026/manifest.json)
verifies 1,521 members, 247 source files, three dependency references and 12
altered-record rejections. Index SHA256:
`7c81265c33d87a0866655a594105996fc7085a9bc6adbce70876157135617dbd`.
Original Acero/page, two-series, memory and package/Python gates remain open.

A [focused file/TBB discriminator](../../arrow-execution-research/notes/quixote-mask-file-dispatch-20261026.md)
observes zero nullable-helper calls on the actual Parquet reduction, with working
positive controls. Two independently shuffled seven-block series preserve the
original Q512/R1024 workload and compare six binary/index/mask/flag cases.
All 84 runs pass independent replay. The earlier 6% throughput loss does not
repeat versus original: current-on is 1.015x/1.007x, winning 6/7 pairs per series.
Actual tails reverse; enabled scheduled p99 remains 26–38% worse versus the pure
masked parent, and disabled controls also regress. This identifies no unique cause
and does not clear latency or full acceptance. No scheduler change follows.
The [frozen diagnostic](../../arrow-execution-research/results/quixote-mask-file-dispatch-20261026/manifest.json)
verifies 126 members, exact binaries/input bytes and seven altered-record
rejections. Index SHA256:
`f88e642e29512325f372638bf1e78f6da93054d977f1150e82406c79a290e69f`.

Fresh [native M4 profiles](../../arrow-execution-research/notes/quixote-fused-nullable-profile-20261026.md)
place 0.624 of 1.256 resolved CPU seconds in the fused nullable-add helper (49.7%).
The null-every-seven predicate leaves no full 64-row selected words, so this
workload still uses its scalar partial-word arithmetic. Next test bounded
adjacent selected runs with NEON/AVX2, preserving the exact scalar parent and
sparse controls. Profiles include startup/validation and establish no speed or
latency acceptance. The [profile bundle](../../arrow-execution-research/results/quixote-fused-nullable-profile-20261026/manifest.json)
verifies 670 native and 15 driver members, actual arm64 profiles and exact binary
identities. Index SHA256:
`76bf6304b89f950ce6bea89006f18a58886f5f38f59bc32223a8c45fd0f205c1`.

The [adjacent-run SIMD experiment](../../arrow-execution-research/notes/quixote-mask-partial-runs-20261026.md)
passes Linux and native M4 qualification: 390 native/C/probe/sanitizer checks,
4,560 semantic cases and 7,202 leaf cases per flag/build. Real ordered queries
exercise partial runs; wrong vector arithmetic, validity packing and group
guards fail enabled and pass scalar. Added partial-overflow/alias gold catches
a sign-bit mutation missed by the earlier full-word overflow test.

All 384 screen records pass independent replay. Over the frozen fused parent,
M4 isolated nullable speed improves 5–6%, with no mixed gain. Linux scattered
nullable speed loses 9–11% and CPU rises 10–12%, losing all three pairs. The
disabled child is slower than pure parent; its relative gain is not the headline.
Keep staged. Mixed/saturated tails remain adverse, and no unique cause is
established. Next test input-descriptor snapshots from the pure fused parent;
GCC's current scalar loop reloads both input pointers per selected row, and two
local copies remove those loads in the object probe. There is no speed claim yet.
The [frozen evidence](../../arrow-execution-research/results/quixote-mask-partial-runs-20261026/manifest.json)
verifies 1,845 members, 247 source files, three dependency references and all
qualification/raw timing records. Index SHA256:
`4ddc44852b97d7b9a0949778b132bd39ee074c74da2e21550b07151a6fcaea93`.
Original acceptance, memory, Python/package and latency gates remain open.

The [descriptor-copy experiment](../../arrow-execution-research/notes/quixote-mask-input-snapshot-20261026.md)
removes two per-selected-row descriptor loads in both GCC and Apple Clang.
Each host passes 90 native/C/sanitizer checks, 3,648 semantic cases, budget and
real-query controls, and 7,202 leaf cases per build. Incorrect operand/offset
copies and bitmap mutations fail. All 384 screen runs pass independent replay;
controls include original, frozen fused parent and matched rebuilt parent.

Do not promote. Isolated nullable/scattered speed stays approximately flat
against the frozen parent. M4 mixed TBB speed loses 5.2% against that parent and
7.7% against the matched rebuild, with 6.5% more CPU in the latter comparison.
Original cumulative gains belong to earlier changes. Mixed/saturated tails
remain adverse; four Linux original comparisons have 256-byte metadata
differences with equal held bytes. No unique cause or memory saving is claimed.
The [frozen evidence](../../arrow-execution-research/results/quixote-mask-input-snapshot-20261026/manifest.json)
verifies 1,664 members, 247 sources, three dependency references and all raw
qualification/timing records. Index SHA256:
`0b94eb15e37e64be65246cdddd25c0024f6f219a18e862b37426935c30ff4f37`.

[Instruction-level analysis](../../arrow-execution-research/notes/quixote-mask-instruction-profile-20261026.md)
maps 25 existing native M4 sample PCs to the exact linked binary. The scalar
loop's mask-clear pair receives 0.390 of 0.624 helper sample seconds (62.5%).
Sample PCs do not establish instruction latency or a unique bottleneck.
Next test bounded compaction of selected lanes, including nonadjacent lanes,
from the frozen fused parent. Neither failed intervention enters that candidate.
The [analysis bundle](../../arrow-execution-research/results/quixote-mask-instruction-profile-20261026/manifest.json)
replays nine members and regenerates the result from the raw trace. Index SHA256:
`cae2c6cfb15e6aa5a2398f96349b567f7baae4ccb00290864e4d74390436d22f`.
Production source is unchanged; the full performance and package gates stay open.

The [four-row compaction prototype](../../arrow-execution-research/notes/quixote-mask-compact4-20261026.md)
handles nonadjacent selected lanes with AVX2/NEON and exact output stores.
Each host passes 90 native/C/sanitizer checks, 3,648 semantic cases, budget/query
controls and 7,271 leaf cases per build. Guard pages catch shortened-input
overreads; lane, arithmetic, validity and store mutations fail. Wrong lane and
validity mutations also fail through real queries on both executors.

All 384 screen records pass independent replay. Over the frozen fused parent,
regular nullable isolated throughput improves 6–14% on Linux and 13% on M4,
winning every pair. Scattered selections lose 10–13% at the paired median and
use 12–15% more CPU. Mixed gains are small; saturated Parquet tails remain adverse.
Keep staged. Next test a per-word density decision and the exact scalar loop
for words with at most half their rows selected, preserving this adverse control.
The [frozen evidence](../../arrow-execution-research/results/quixote-mask-compact4-20261026/manifest.json)
verifies 2,006 members, 247 sources, three dependency references, exact input bytes
and both hosts' qualification/raw timings. Index SHA256:
`267d9e8af40ebfcfdd1a788c65815f7d7733b31869a4808b5fcf2d537897bd70`.
Original Acero/page, two-series, memory, CPU/tail and package gates remain open.

The [density-dispatch candidate](../../arrow-execution-research/notes/quixote-mask-density-20261026.md)
chooses compaction once per source word, retaining the exact scalar loop at
half density or below. Native Linux/M4 boundary probes verify scalar/vector
dispatch through arithmetic faults; each host passes 90 native/C/sanitizer
checks, 3,648 semantic cases and 7,276 leaf cases per build, plus budget/query,
guard-page and mutation controls. All 480 screen records pass independent replay.

Against the frozen fused scalar parent, regular isolated nullable speed improves
5–11% on Linux and 11–12% on M4. Scattered medians are within 1.6% and 0.6% of
that parent; matched Linux scattered TBB loses 3.6%, and one frozen-parent pair
loses 7.2%. Mixed behavior remains unresolved: Linux plain actual/scheduled p99
worsen 11.9%/26.9%, and M4 TBB throughput loses 5.5% against frozen parent.
Keep staged. The [frozen evidence](../../arrow-execution-research/results/quixote-mask-density-20261026/manifest.json)
verifies 2,130 members, 247 sources, three dependency references, exact input
bytes and both hosts' qualification/raw timings. Index SHA256:
`4aec4d79410a2c28a12aca2129183d7860f1e7fb1bc7737d56e30403ff5de4c4`.

The separate [complete candidate](../../arrow-execution-research/notes/quixote-mask-default-20261026.md)
removes the four research switches before full qualification. Linux and native
M4 each pass 78 native/C/sanitizer checks, 912 semantic cases, 24 real budget
fit/exhaustion runs and required/nullable query controls. Both canonical uv
installation harnesses pass: relocated static SDKs, native consumers, wheels,
actual loaded-library checks, alternate TBB and import orders. Each host's three
Parquet Python configurations pass 125 tests; core configurations pass 74 with
51 Parquet skips. The initial system-Python header failure and documented
managed-interpreter correction are preserved.

The [complete-candidate evidence](../../arrow-execution-research/results/quixote-mask-default-20261026/manifest.json)
replays 531 Linux-native, 244 Apple-native and 353/362 package members, binding
247 sources and 30 registered package artifacts per host. Index SHA256:
`4868eca1c1b3c27d28ae3275364e67142ac7a983153d0edbe37c9379cb8bf051`.
The [full original/matched control gate](../../arrow-execution-research/notes/quixote-default-gate-20261026.md)
is complete and not accepted. Both platforms pass all 588 measured and 42
preflight processes. Two Linux series show 43–48% higher plain isolated-memory
throughput over original Acero and 49–50% higher file throughput over the original
page source, winning all 14 pairs per shape. M4 gains only 10–13% and 6–7%, below
the target. Saturated Linux file actual p99 is 22.33x/8.21x the matched page
control; M4 also misses saturated throughput and actual latency. TBB file CPU
exceeds the page control on both platforms. Keep all adverse pairs and ranges.

The [performance evidence](../../arrow-execution-research/results/quixote-default-gate-20261026/manifest.json)
independently replays 797 Linux and 744 Apple members, all 1,260 real processes
and 52 altered-record rejections. It binds exact qualified binaries, input bytes,
schedules and regenerated paired summaries. Index SHA256:
`0b8a17220e55888b5f9753a9da667cbd946581bb23655614ec64c1bac1e6814a`.
Production source/default executor remain unchanged. Comparable memory,
cancellation/admission timing and writer acceptance remain open.

The next isolated port applies the earlier prepared-reservation mechanism to the
complete mask candidate, adding bounds for mask and hydration-index scratch.
Both original pools fail the real blocked-read admission-progress assertion on
each host; the port passes 78 native/C/sanitizer checks, 912 semantic cases and
24 actual budget runs per host. The [port note](../../arrow-execution-research/notes/quixote-default-grants-20261026.md)
and [native evidence](../../arrow-execution-research/results/quixote-default-grants-20261026/manifest.json)
replay 549 Linux and 756 Apple members, including all four expected original
progress failures. Index SHA256:
`6d53422df43fbb380c71b0895eae65951306a71abeb570b8c732f068a1046fea`.
The [before/after screen](../../arrow-execution-research/results/quixote-default-grants-screen-20261026/manifest.json)
replays 144 records and 24 altered-record rejections; index SHA256:
`7fb1a967b446c3660980b095cee23b54ea0cc28722ce2009524509f13045ac6e`.
Q512 file speed improves 5–14% with lower CPU, but Linux isolated file/plain loses
16% and isolated memory/TBB loses 22%; M4 plain mixed-file actual p99 rises 11%.
The policy is inactive for memory. Preserve these controls; the query profiles
below do not establish a cause for the losses or acceptance of the port.
The port stays staged; package, memory, performance and integration gates remain
open, as do the broader M4 throughput and TBB CPU targets.

The [five-worker query profiles](../../arrow-execution-research/notes/quixote-grant-query-profile-20261026.md)
are complete for the exact parent, grant candidate and matched Acero/page
references. M4 plain memory assigns about 40% of Running leaf sample weight to
masked addition and 32% to NEON mask selection. About 85% of masked-add leaf
weight maps to the linked dense loop, which repeats loop control 32 times per
64-row word. The separate bounded-burst experiment below tests this observation
without prepared grants; file sum remains a non-targeted control.

Linux mask/add/selection executable object sections and symbolic relocation
targets are unchanged across the grant port. Single off/loader-only controls
reverse file rankings and do not reproduce the earlier inactive-memory loss.
They do not isolate the cause; keep the prior adverse screen. The
[profile evidence](../../arrow-execution-research/results/quixote-grant-query-profile-20261026/manifest.json)
replays 2,887 members, all 50 query contracts, ten native weight summaries and
four dense-loop PC maps. Index SHA256:
`61487a4ac64a9f5da34472ba0e1b8eff0f8087f7a652cb0077440243949e445a`.
CPU samples are diagnostic weights, not blocked time, instruction latency or
performance acceptance. Production source remains unchanged.

The [eight-row NEON burst](../../arrow-execution-research/notes/quixote-neon-dense-burst-20261026.md)
is rejected for integration. It changes only the two dense AArch64 loops in the
complete-mask parent. Linux/M4 each pass 78 native/C/sanitizer checks, 912 ordered
semantic cases and 24 real budget runs. Parent/candidate leaf builds pass 7,681
cases each, including 405 new guarded dense cases; all four native wrong-lane and
overstore mutations fail. Clang fully unrolls the required 64-row path, with
paired vector loads/stores and no stack operands in its native object.

All 144 whole-query screen runs validate, but M4 original five-worker projection
loses 9–10% throughput and all-selected projection loses about 16%, with more CPU.
One-worker queries are nearly unchanged; mixed throughput/actual p99 worsen.
An additional 80 direct-loop runs isolate the exact native kernel objects from
selection, allocation and query scheduling. All five M4 pairs per case lose:
five-worker filtered/all-selected throughput falls 13%/20%, and one-worker
all-selected falls 25%. The specific instruction/memory cause remains unknown.
Linux controls retain wide variation despite identical executable sections.

The [frozen burst evidence](../../arrow-execution-research/results/quixote-neon-dense-burst-20261026/manifest.json)
replays 2,080 members, both source/binary bindings, 144 queries and 80 direct-loop
cases. Index SHA256:
`a6eaa23cfa2c04c8e99d41d4ab14f8d64cfd58b40b14d25eb798481561c2ac72`.
Keep the parent and adverse results. The separate
[bounded-loop follow-up](../../arrow-execution-research/notes/quixote-neon-bounded-loop-20261026.md)
now suppresses full unrolling for the same arithmetic. Its 60 native direct runs
show 7% one-worker and 2% five-worker gains over the original kernel on filtered
input, with lower CPU. All-selected medians are nearly unchanged. All prior
unrolled-control losses repeat; recovering those losses alone is not acceptance.

The complete bounded candidate passes both hosts' 78 engine/C/sanitizer checks,
912 semantic cases, 24 real budget runs and all 144 query-screen runs. M4 original
one-worker throughput improves about 5%; mixed plain improves 6%. Isolated
five-worker throughput is slightly worse. M4 mixed TBB retains an actual-p99
pair of 1.113x; Linux file/plain loses 10% with 13% more CPU despite unchanged
executable sections. Keep staged, with package and original-engine gates open.

The [bounded-loop evidence](../../arrow-execution-research/results/quixote-neon-bounded-loop-20261026/manifest.json)
replays 2,425 members, exact prior-object/compiler provenance, 144 queries and
60 direct runs. Index SHA256:
`7f2c7726b7ffe69b4e7c62ca995810450a562d8f1d7d68541b98a08639589f0d`.
The [eight-row mask-packing experiment](../../arrow-execution-research/notes/quixote-mask-pack8-20261026.md)
now implements narrowing through byte flags, separately from bounded addition.
Parent and candidate each pass 19,008 guarded cases per linked variant on both
hosts; four native lane/weight/validity/bounds mutations fail. Both complete
qualifications pass 78 engine/C/sanitizer checks, 912 semantic cases and 24 budget
runs. All 216 original/dense/scattered/nullable/file query-screen runs validate.

Reject narrowing-based packing for integration: M4 main isolated throughput is
flat, mixed plain loses 5% and actual p99 rises 6%. Scattered mixed TBB actual
p99 rises 5%; Linux retains adverse controls despite unchanged executable
sections. The [frozen packet](../../arrow-execution-research/results/quixote-mask-pack8-20261026/manifest.json)
replays 1,897 members and all raw pair summaries. Index SHA256:
`a6af8decf91e8e73d569c570611ba6df1c91841becda99d556337341ca88ba0f`.

A separate table-lookup primitive passes all 256 compare-flag patterns in native
and sanitizer builds, with one native table instruction. Its
[15-member feasibility packet](../../arrow-execution-research/results/quixote-mask-pack8-table-probe-20261026/manifest.json)
has SHA256 `abc0ef19d175b4fdf0e650b3642a5667652441244ceaf4b1e349e2ee2688c704`.
That packet is primitive-only evidence. The separate
[engine experiment](../../arrow-execution-research/notes/quixote-mask-pack8-table-20261026.md)
now integrates the table graph into `SelectRows`. Each host passes 78 full
native/C/sanitizer checks, 912 semantic cases, 24 real budget runs and 36 matching
probe controls. Original and candidate each pass 19,008 guarded selection cases
per linked variant; four native lane/weight/validity/bounds mutations fail.

All 324 three-way query runs validate against exact original and narrowed
controls. M4 original isolated speed is 0.9914 plain / 1.0025 TBB; file speed
is 1.0008 / 1.0120. Mixed plain gains 5.4%, but that does not qualify a general
gain. Scattered mixed plain actual p99 worsens 5.2%; Linux retains adverse
controls despite identical executable sections. The native required-less
function has 254 instructions and eight table sites versus 285 in narrowing;
fewer narrowing instructions did not improve isolated throughput.

Reject both eight-row extractors for integration and return to architectural
work using the existing profiles and prior experiments. The
[table evidence](../../arrow-execution-research/results/quixote-mask-pack8-table-20261026/manifest.json)
replays 2,051 members, all raw three-way comparisons and both qualifications.
Index SHA256: `2f3686bc74d4ea5fabdf953e24a91e1986770da11ea14bf2faae730b87a6567d`.
Production source and all broader performance/package gates remain unchanged.

The [deferred-payload prototype](../../arrow-execution-research/notes/quixote-deferred-payload-20261026.md)
(#y3aa) now retains filters/selections across asynchronous hydration waits.
Checked required UNCOMPRESSED PLAIN pages can skip unread output bytes when no
rows survive. A real empty-filter query reads 98,459 output-column bytes versus
786,725 before, about 87.5% less. Unequal page boundaries, later survivors after
skipped prefixes, retained ordered output, read failure and cancellation/drain
pass on plain/TBB. Each host passes 78 native/C/sanitizer checks, 912 semantic
cases, 24 real PMR runs and four full-size file controls. Sixteen native eager,
offset, validation and lost-selection mutations fail their intended assertions.

All 216 measured queries and 72 preflights validate. Reject strict deferral as
the default: M4 empty files gain 13–25%, but original isolated file throughput
loses 25–35%, with more CPU. Linux ordinary-query regressions and both hosts'
adverse short-query tails remain. Final held/metadata equality is not a peak
memory result. The follow-up below coordinates read-ahead using prior selection
and reusable charged storage, keeping the exact original control. This strict
prototype does not carry the follow-up's Python/package qualification.

The [deferred-payload evidence](../../arrow-execution-research/results/quixote-deferred-payload-20261026/manifest.json)
replays 1,401 members, both complete source/binary qualifications, physical read
counts and every raw pair. Index SHA256:
`eba7bc08c8955c3fafce4a0d028a976538052c1fcb59630b41626d942da5bc74`.

The [reuse-only prefetch candidate](../../arrow-execution-research/notes/quixote-deferred-prefetch-20261027.md)
(#y3aa) now joins five warm input/output body reads in the same I/O phase.
It uses prior matches as a hint and can consume only existing exclusive,
unexported storage. Small-budget positive/empty groups, retained V1/V2 batches,
mixed/empty read counts, skipped offsets and refusal without losing cached bytes
pass on both pools. Linux/M4 each pass 78 native/C/sanitizer checks, 912 semantic
cases, 24 real PMR runs and 16 intended native fault failures.

Both canonical package gates qualify 30 artifacts per host, including relocated
consumers, rebuilt wheels and actual loader checks. Parquet Python passes 125
tests per plain/TBB/preloaded configuration; core passes 74 with 51 skips.
Another 36 installed cases per host cover the format matrix and retaining output
beyond both Q512 KiB and R1 MiB through Arrow and Polars. The initial probe's wrong
assumption about direct Polars import is characterized and preserved; no engine
change was needed for it. Native -O2 measurements do not establish wheel speed.

All 324 three-way measured processes and 108 preflights validate against exact
original and strict controls. Keep staged: M4 ordinary isolated speed remains
.9404 plain/.9559 TBB, with CPU 1.0591/1.0311. Clustered workloads gain 9–22%,
but M4 saturated plain actual p99 is 4.54x and clustered mixed TBB 1.21x.
Linux retains adverse throughput/CPU/tails too. Recovery from strict deferral
does not qualify integration or original Acero/page acceptance. Next observe
real read phases across row-group boundaries before changing buffer lifetime.
The [frozen packet](../../arrow-execution-research/results/quixote-deferred-prefetch-20261027/manifest.json)
replays 2,466 native/package members and all raw comparisons without live build
paths. Index SHA256:
`51a370403158a58fc1be9ba2e235c84c98ee6a386c91fa7f9f32fc16a68af46a`.

The [cross-group read observation](../../arrow-execution-research/notes/quixote-deferred-groups-20261027.md)
now confirms the next boundary on Linux/M4, V1/V2 and plain/TBB. Across three
groups, original joins all six body pairs per group, strict joins none and
reuse-only prefetch joins five: the first pair still separates at every group.
All 24 native runs return the literal result and drain working/reserved bytes.
This observation does not attribute the throughput loss. Tight budgets remain decisive
before retaining output capacity across groups; the older #vm6w uses a different
base. The [97-member packet](../../arrow-execution-research/results/quixote-deferred-groups-20261027/manifest.json)
replays all observations and their qualified archive bindings. Index SHA256:
`f063cfbc6b6e67f050829822123ce97261769edddedd499c2d2d3c6a38600ba4`.

The [budgeted row-group candidate](../../arrow-execution-research/notes/quixote-deferred-group-reuse-20261027.md)
(#y3aa/#vm6w) now joins all 12 later-group body pairs in the real V1/V2 fixture.
Scalar reductions enable reuse only when conservative budgeted-storage bounds
fit existing Q; admission and query limits are unchanged. Q768 KiB/Q2 MiB
changing-page fixtures, oversized-capacity release, second-group cancellation/
read failure and concurrent group consumption pass. Each host passes 78 native/
C/sanitizer checks, 912 semantics, 24 PMR runs and eight intended fault failures.
Both package gates qualify 30 artifacts. Additional public/format checks pass
96 installed and 64 native/sanitizer cases per host, with actual page inspection.

All 324 three-way measured processes and 108 preflights validate. M4 ordinary
isolated speed versus the exact original is .9912 plain/1.0013 TBB; clustered
cases retain 10–20% gains. Keep staged: Linux isolated TBB speed is .9337 with
CPU 1.0647, mixed plain .8879 with CPU 1.1259. M4 saturated TBB actual p99 loses
all three pairs, 5.88x at the paired median (roughly 3–5 ms versus .3–.8 ms).
Other adverse pairs and scheduled tails remain. No original Acero/page or peak
memory gate closes. Next separate short-query admission, CPU start, completion
and caller wake; the original memory-throughput target remains open too.
The [frozen packet](../../arrow-execution-research/results/quixote-deferred-group-reuse-20261027/manifest.json)
replays 2,915 native/package/format members and all comparisons. Index SHA256:
`0bbd44d5f9c1a4c1ad62d4b19c020c56cf7cd914c1a540bb4a99c5c19f0891c7`.

The [three-revision latency observer](../../arrow-execution-research/notes/quixote-group-latency-20261027.md)
(#4yt4) qualifies 234 native/C/sanitizer checks and 1,536 short-query lifecycles
per host, including four rejected trace corruptions each. All 27 native M4
pure/disabled/recording processes validate. Pure row-group/original saturated
speed is 1.0018 with CPU 1.0021; actual p99 still loses two pairs, median 1.224x.
This does not clear the earlier all-three-pair loss. Observer-disabled latency
changes sharply; recording reverses row-group versus prefetch's tail comparison.
The recorded maxima spend 74.6–97.6% between registration and admission, but these
perturbed traces cannot explain the pure regression. No scheduler rewrite or
integration is selected. The [2,327-member packet](../../arrow-execution-research/results/quixote-group-latency-20261027/manifest.json)
replays both hosts, exact controls, rejected traces and all measured lifecycles;
index `a5ec8ebe345f4554836e52d419ab76666b4850f85f08e7c54deef2c96c74c49a`.
Admission attribution remains open.

The [homogeneous NEON classifier](../../arrow-execution-research/notes/quixote-selection-homogeneous-20261027.md)
(#evdj) now passes Linux/M4 native/sanitizer, real-budget and guarded selection
qualification. Fault injection first exposed an inactive non-null test fixture;
the corrected fixture catches the faults. All eight native M4 fault runs reject
wrong counts/masks, lost validity or overreads. Separate real-query counters
confirm packing is skipped for homogeneous words and fallback is bounded.

All 80 preflights and 120 native M4 screen processes validate. Isolated original
memory gains only about 1%; plain mixed gains 7.5% with 7.2% less CPU, but saturated
plain actual p99 is 11.8% worse and mixed scattered plain is 6.2% worse. Held and
metadata endpoints are unchanged. Keep staged; no package or acceptance gate
closes. Stop mask tuning and inspect whole-query data movement/critical paths
before another pipeline change. No hardware or scheduling cause is established.
The [2,268-member packet](../../arrow-execution-research/results/quixote-selection-homogeneous-20261027/manifest.json)
replays source/control identities, the initial test gap, qualifications, routing
and every result; index
`f7934a74289ce3de50f7cd5d3c638ae7088b84990cd6eea567f53ea0fdaa0235`.

The [worker/context counter study](../../arrow-execution-research/notes/quixote-pipeline-counters-20261027.md)
keeps the exact original executable: 24 unprofiled M4 processes and eight native
captures. With one context, five workers cost 7.7% elapsed and 19.7% CPU over one
worker. Plain 5/8 gets 43% more throughput for 2.81x CPU. Native samples locate
both kernels and synchronization paths; processing stalls rise with concurrency,
but these counters do not establish a DRAM/cache cause. The parser reconciles
2,792,557 intervals, explicitly excludes one missing array and separates ten
background-process switch events. Failed tool/parser attempts remain preserved.
The [3,786-member packet](../../arrow-execution-research/results/quixote-pipeline-counters-20261027/manifest.json)
replays completely; index
`a459022d5b31cda23920c874fd8a7cb4cb31d6dcb7cbf6a0afc76e58a7e93bc9`.

The [retained collector](../../arrow-execution-research/notes/quixote-collect-progress-20261027.md)
(#sqjr) separates materialized collection from streaming's ordered slots. A real
delayed-group test reproduces the original progress stall on both hosts/pools;
the prototype advances later groups, preserves order and drains accepted I/O on
failure/cancellation. Each host passes 39 native/C/probe and 39 sanitizer checks,
plus canonical package/consumer qualification and 125 Python tests per Parquet
configuration. Production core source remains unchanged; this candidate is staged.

All 368 native records replay: 192 screen timings, 64 preflights and 112 short-only
timings. Isolated Parquet projection gains 3.14x/3.27x plain/TBB on Linux and 2.67x
on M4 over the exact Quixote parent, with lower CPU. Memory gains remain small.
M4 mixed projection actual p99 worsens 14.1%/6.7%; TBB mixed sum worsens 16.4%.
Linux also has adverse CPU/tail results. Five-worker short-only M4 p99 is near
neutral (0.997/1.004), which does not establish the mixed regression's cause.
Held-descriptor savings are only 512 bytes per file-projection caller, not a peak
memory gain. Next test progress/yielding at decoded-batch boundaries while keeping
the row ceiling, accounting and original controls. Full Acero/page, CPU/tail and
writer gates remain open. The [1,995-member packet](../../arrow-execution-research/results/quixote-collect-progress-20261027/manifest.json)
preserves sources, raw pairs and installed artifacts; index
`6420a98bc08c67930b1d9b2b30c52fa8a4ae9fe62da8b6b6cca275003edc8f01`.

The [decoded-batch yield trial](../../arrow-execution-research/notes/quixote-collect-batch-yield-20261027.md)
is rejected. Both hosts pass the new one-worker fairness behavior on plain/TBB:
an admitted short query runs after 1000 source rows rather than 32768. Each host
also completes 39 native/C/probe and 39 sanitizer checks. Linux first records
another Acero scalar-control SIGSEGV; the later pass and eight debugger successes
do not fix #mpp9. No package qualification is claimed for this variant.

All 384 screen/preflight records replay. Against the retained collector, M4
isolated Parquet projection loses 18.1% plain / 12.1% TBB, with 23.3% / 6.2% more
CPU. Mixed plain actual p99 improves 19.4%, but TBB's is unchanged; both lose
throughput. Untimed real-file observers preserve 224 output batches and physical
reads while one-worker dispatches rise 258→482. Other adverse results remain,
including Linux saturated-TBB and mixed-plain-sum tails. Keep coalescing for
isolated scans and investigate yielding only on newly admitted competition.
This hypothesis does not diagnose the existing mixed regression. Production
core source and all original acceptance gates remain unchanged. The
[1,547-member packet](../../arrow-execution-research/results/quixote-collect-batch-yield-20261027/manifest.json)
preserves both hosts and failed attempts; index
`4e2f525ed7eb9aa0d0b6fa380e516ceaa797cdb8bdb132d81645662827d4dd7f`.

The [admission-triggered variant](../../arrow-execution-research/notes/quixote-collect-admission-yield-20261027.md)
preserves isolated coalescing and remains staged. Real one-worker tests distinguish
admitted, budget-queued and rejected peers; each host passes 39 native/C/probe
and 39 sanitizer checks. All 384 screen/preflight records replay. M4 isolated
file projection stays near the collector (1.007/0.997 plain/TBB), while mixed TBB
actual p99 worsens 21.2% versus collector and 15.7% versus original. Linux also
has adverse CPU and tail results. No package or original gate closes. Stop
yield-hint tuning and profile the remaining complete query paths before another
change. The [1,414-member packet](../../arrow-execution-research/results/quixote-collect-admission-yield-20261027/manifest.json)
has index `997ada183564b4d5b819753d0838ccbd7f3ebb1789c0fcb32988fc942212bc73`.

The [Acero probe lifetime fix](../../arrow-execution-research/notes/quixote-acero-pool-lifetime-20261027.md)
is in the benchmark source. The real retained pool receives a 64-byte free after
its former destruction point; the unchanged original image SIGSEGVs in 3/64
separate processes. The pool now outlives executor teardown. Both hosts pass
39 native/C/probe and 39 sanitizer checks, then 64 native and 64 boundary-observed
scalar processes each with no late pool operation. All 448 initial/fixed records
and [1,254 members](../../arrow-execution-research/results/quixote-acero-pool-lifetime-20261027/manifest.json)
replay; index `cba9978c3a6180136533e116a9a793e24c93f89db1349b69c80c2862b1c1db4f`.
This fixes a confirmed caller lifetime defect; #mpp9 remains open because no
stack ties every historical signal to it. Engine core and frozen controls stay
unchanged, and the rebuilt probe does not establish a new performance result.

The [required-validity compiler candidate](../../arrow-execution-research/notes/quixote-jit-validity-20261025.md)
fills required output validity after the value loop, preserving optional
bitmaps, partial-byte appends and nullable outputs. Actual required dense
projection now uses AVX2 on Linux and NEON on M4. Both hosts pass 55 native/C/
consumer and 55 sanitizer checks, Python contracts/cancellation, probe controls,
seven captured kernels and four count/prefix/end/nullability mutations.

All 402 benchmark executions validate, but dense SIMD does not improve the
original filtered-memory workload. Against the metadata compiler, isolated
memory speed is 0.980x/1.001x on Linux/M4; mixed speed is 0.976x/1.010x. Linux
mixed memory loses every throughput pair and has 7.8% worse actual p99.
Preparation rises 23.35→26.19 ms on Linux and 7.34→11.65 ms on M4. Retained bytes
are unchanged. Keep adverse CPU/tail and compound-reduction results in the note.

The harness uses required columns, but filtered projection consumes an index
list. The dense vector loop therefore does not establish a gain for that path.
Future compiler work should isolate selection/count costs and contiguous-run
execution; neither is a proven explanation of the entire gap to interpretation.
The writer candidate above tests borrowing contiguous required input pages
through the existing row-group lease, avoiding the copy into compression scratch
while preserving one-page invocations and all write/lifetime contracts.

The [frozen evidence](../../arrow-execution-research/results/quixote-jit-validity-20261025/manifest.json)
verifies 2,286 members, 84 references and 267 identical source files; index SHA256
`66af4a8bf109583e7c5f24fec62f40293f690e1c24ccf28c96d82a499a62be5e`.
Keep `build/jit-validity` experimental. Accepted engine source is unchanged;
full performance, compiler heap/package and broader engine milestones remain open.

The [invocation-metadata compiler candidate](../../arrow-execution-research/notes/quixote-jit-metadata-20261025.md)
loads reachable column descriptors and parameters before generated row loops,
passing them as SSA values without new aliasing assumptions. Captured Linux/M4
objects confirm the loads moved; required projection remains scalar. Linux/M4
each pass 54 native/C/consumer and 54 sanitizer checks, Python contracts and
cancellation, probe controls and offset/parameter mutations. Initial structural
mutation expectations were inconclusive across hosts and remain preserved.

All 210 original-workload and 192 compound runs validate. Against the preceding
output compiler, one-worker memory throughput improves 19.7%/27.2% on Linux/M4,
with 16.5%/21.4% less CPU; mixed-memory gains are 4.8%/5.6%. Every memory pair wins
against that compiler and the earlier row-mode compiler. Reused interpretation
remains faster: one-worker speed ratios are 0.826/0.693. Linux preparation rises
from 18.92 to 23.33 ms; M4 stays near 7.3 ms. Charged retained bytes are unchanged.

Keep the adverse results: Linux raw actual/scheduled p99 rises 18.6%/7.5% against
prior output, and mixed-memory scheduled p99 rises 6.9%. M4 nullable/TBB actual
p99 rises 18.3% against prior output, while other controls disagree. Required
compound-predicate reduction loses 6.4%/5.3% against row-mode on Linux/M4.
The same-split ordinary Acero memory comparison is 1.304x/1.082x; full tuned and
two-seven-block acceptance remains open. The required-validity candidate above
tests the next lowering step while retaining supplied bitmaps and append prefixes.

The [frozen evidence](../../arrow-execution-research/results/quixote-jit-metadata-20261025/manifest.json)
verifies 2,293 members, 84 references and 266 identical source files; index SHA256
`23eed3ffa77bc7cf359b08148b5de14bdb2baed10ebc83e55aba1d466b009c86`.
Keep `build/jit-metadata` experimental. Compiler heap/package qualification and
broader engine milestones remain open; accepted engine source is unchanged.

The [coalesced compiled-output candidate](../../arrow-execution-research/notes/quixote-jit-output-20261025.md)
keeps complex predicates compiled and uses bounded selection windows to fill one
exact-sized collection output. Streaming retains small outputs for tight budgets.
Private output offsets preserve numeric/Boolean values and validity across window
boundaries. New tests reproduce the old complex-predicate budget failure and lost
Boolean append prefix. Linux/M4 each pass 53 native/C/consumer and 53 sanitizer
checks, Python contracts/cancellation, probe controls and offset mutations.

All 192 original-workload and 192 compound runs validate. Mixed-memory throughput
recovers to 1.305x/2.137x the preceding small-output candidate on Linux/M4, but is
only 1.005x/0.993x the faster row-mode compiler. One-worker gains against row-mode
are 8.7% on Linux and negligible on M4; both remain slower than reused
interpretation. M4 nullable compound projection loses 6.6%. Linux raw scheduled
p99 rises 57.9% against row-mode; M4 nullable/TBB actual p99 rises 15.7%.
Keep these adverse results and the unchanged original controls.

Actual ORC captures show scalar required projection and repeated input-view
pointer/offset loads inside the row loop on both hosts. The invocation-metadata
candidate above moves those loads while preserving input aliasing and offsets.
Its measured gains do not explain the full remaining gap to interpretation.

The [frozen evidence](../../arrow-execution-research/results/quixote-jit-output-20261025/manifest.json)
verifies 2,222 members, 75 references and 265 identical source files; index SHA256
`2b4967c157505893c3314ac4711265e1538b060b228d0f459c879bcacbbac752`.
Keep `build/jit-output` staged. Full acceptance, compiler package/heap qualification
and broader engine milestones remain open; accepted engine source is unchanged.

The [retained-filter compiler candidate](../../arrow-execution-research/notes/quixote-jit-filter-20261025.md)
filters memory input before compiled output. The naive full-batch selection
failed the unchanged 64 KiB reduction and 192 KiB projection contracts. Bounded
8K-row selection windows within the 32K-row invocation pass those limits and
a one-worker stream retaining output beyond the runtime admission limit.
Linux/M4 each pass 52 native/C/consumer and 52 sanitizer checks, Python
contracts/cancellation, probe controls and selection/offset mutation checks.

All 180 original-workload and 192 compound-control executions validate.
One-worker simple memory throughput improves 17.3% on Linux and 15.3% on M4
against the prior compiler, but remains slower than reused interpretation.
Mixed Q512 throughput loses 25.2%/53.5%, with 31.7%/82.5% more CPU. Every mixed
throughput pair loses; M4 actual p99 worsens 16.3% at the paired median.
Compound predicates also regress: nullable reduction reaches only 0.424x/0.556x
the prior compiler's collection throughput. Smaller windows increase held
output/metadata, and lower preparation cost does not recover the execution loss.

The [frozen evidence](../../arrow-execution-research/results/quixote-jit-filter-20261025/manifest.json)
verifies 2,404 archive members, 56 references and 264 identical source files;
index SHA256 `722f9fb17dd8399ddee9c336dadb225e4411500d18ce8b427f4a308f0912f61f`.
Keep `build/jit-filter` staged. The coalesced-output candidate above preserves
compiled compound predicates and separates collection output from selection
scratch windows. Output-batch and wakeup frequency remain unproven causes of
the mixed regression. Full acceptance and compiler package/heap qualification
remain open; accepted engine source is unchanged.

The [row-mode compiler candidate](../../arrow-execution-research/notes/quixote-jit-row-mode-20261025.md)
selects dense or indexed loops once per invocation. Actual ORC objects now show
AVX2/NEON required count and reduction; projection remains scalar. Expanded
baseline/candidate checks exercise both modes on the same code, reversed order,
empty input, one-row tails and Boolean output. Both hosts pass 52 native, C and
consumer checks and 52 sanitizer tests, Python contracts/cancellation, mutations
and the complete probe harness.

All 180 screen runs validate. One-worker memory throughput improves 37% on Linux
and 25% on M4 against the previous required-column compiler, but execution still
takes 1.50x/1.83x as long as reused interpretation. M4 one-worker raw improves 28%
and reaches 1.285x the original page control; mixed raw reaches only 1.054x.
Linux mixed raw actual/scheduled p99 worsens 29.9%/12.7% against the compiler
baseline, nullable/TBB worsens 47.2%/46.5%, and M4 Q512 actual p99 worsens 13.4%.
Preparation costs also rise: one-worker memory takes 35.2/14.8 ms versus
21.7/7.0 ms before. These are three-block results, not full acceptance.

The [frozen evidence](../../arrow-execution-research/results/quixote-jit-row-mode-20261025/manifest.json)
verifies 1,888 members, 62 references and 264 identical source files; index SHA256
`7566c7b9055cbfd85f168aaefa1188db2f09c0ad3c892f81fe7a18a69e1bb2a8`.
The candidate stays in `build/jit-row-mode`; accepted source is unchanged.
The retained-filter follow-up above tests the existing SIMD filter before
compiled memory projection, including compound-expression controls.

The [required-column compiler specialization](../../arrow-execution-research/notes/quixote-jit-required-20261025.md)
uses validated schema nullability to omit redundant input validity checks.
Actual ORC captures and literal-output checks cover both variants on Linux/M4;
mutations dropping null handling or offsets fail. Both hosts pass 52 native, C
and consumer checks and 52 sanitizer tests, Python contracts/cancellation, and
the complete query/file probe harness. The accepted engine remains unchanged.

All 180 three-block screen runs validate. Against the frozen compiler,
one-worker memory throughput improves 30% on Linux and 39% on M4; required raw
improves 32%/13%. Memory takes 2.00x/2.30x as long as reused interpretation,
and reaches only 0.759x/0.664x original Acero throughput. M4 raw reaches only
1.015x the original page control with one worker. Q512 memory actual p99 worsens
10.4%/9.6% against the frozen compiler; Linux nullable/TBB actual/scheduled p99
worsens 30.3%/9.7%. Keep every adverse pair and the original Q512/R1024 boundary.
This is a research improvement, not compiler adoption or full acceptance.

The [frozen evidence](../../arrow-execution-research/results/quixote-jit-required-20261025/manifest.json)
verifies 1,928 archive members, 59 prior references and 264 identical source files;
index SHA256 `6e2db0d1fb6029d5200462ec3378965ee796f9f8b04d00be0ee50f5b44dc95de`.
The candidate stays in `build/jit-required`. Its scalar captures motivated the
row-mode experiment above. Existing SIMD filter reuse remains to be tested.

The [prepared-kernel cost screen](../../arrow-execution-research/notes/quixote-compiled-scan-cost-20261025.md)
rejects adopting the current compiler for the original simple workloads. All 264
Linux/M4 runs validate, but one-worker memory projection takes 2.76x/3.41x as long
as reused interpreted queries. One-worker raw throughput is only 0.721x/0.689x.
Mixed plain raw gains about 1%/2% throughput while using 16.6%/5.9% more CPU;
Linux actual/scheduled short p99 worsens 40.4%/68.1%. Preparation adds 15.7–21.0 ms
on Linux and 6.2–8.3 ms on M4. Charged code remains in admission accounting,
including original Q512/R1024 cases. The first Apple harness's missing-field
failure is retained; old terminal counters are unavailable, not invented zeros.
All 298 [archive members](../../arrow-execution-research/results/quixote-compiled-scan-cost-20261025/manifest.json)
and 182 prior-manifest references are verified; index SHA256
`401a0543747e52ff78ae1e612c24b2ecc0f71b41c1f176e87aea506a38dad4b6`.
That screen led to the specialization above. Existing SIMD filter reuse remains
to be tested. The compiler stays staged; all full-goal gates remain.

The [optional compiler exception correction](../../arrow-execution-research/notes/quixote-jit-exception-20261025.md)
fixes an Apple embedding failure discovered while qualifying the performance
harness: the staged no-RTTI adapter made a host's `std::exception` handler miss
standard exceptions. The candidate enables RTTI in the adapter and uses the same
LLVM 21.1.8 source rebuilt with RTTI. A real JIT compilation followed by a host
catch fails against the old archives and passes with this candidate. Linux and
native M4 each pass 52 native/C/consumer and 52 sanitizer tests, the Python
contract/cancellation checks, and original/fresh/reused/prepared harness modes.
Apple loader records confirm the new LLVM library in both native and sanitizer
tests. The failed first fix and LLVM metadata-query failures are retained.
All 2,546 [archived members](../../arrow-execution-research/results/quixote-jit-exception-20261025/manifest.json)
are verified, including 264 identical source files; index SHA256
`400926bdcdb3c9bd96f4784d9a7c43200ba56dcd6a1ec52196a6bb36dbe7fdfa`.
The corrected compiler remains staged in `build/jit-exception`. Its timing
results are above; compiler packaging and the original performance gates remain open.

The [compiled Parquet candidate](../../arrow-execution-research/notes/quixote-compiled-scan-20261025.md)
extends the optional compiler to projection/reduction after predicate-first
hydration. Compilation uses the scan's pruned output-column numbering; execution
passes explicit indices when hydration borrows source rows. Linux and native M4
each pass 51 native/C/consumer and 51 sanitizer tests plus the expanded Python
contract/cancellation checks. Real-file tests cover sparse/all/empty selections,
nullable payloads, page boundaries, retained streams and compiler-owner lifetime.
Python also exercises 32 independent PyArrow writer configurations per host.
Old-source replays reject scans; four selection/remapping mutations fail. Two
Python harness mistakes and all baseline failures are retained. All 1,920
[archived members](../../arrow-execution-research/results/quixote-compiled-scan-20261025/manifest.json)
are verified, with 263 identical source files between hosts; index SHA256
`dcd782f06ce741f9433ba51708d0f60edc478d9d9a40ee32c6a61dc8e979e1e5`.
The candidate remains staged in `build/compiled-scan`; it inherits unaccepted
compiler/completion changes. Next measure throughput, preparation cost, CPU,
memory and mixed tails against the preserved controls. No speed, wheel or
production-integration claim is made from this correctness qualification.

The [whole-call teardown diagnostic](../../arrow-execution-research/notes/quixote-collection-teardown-20261025.md)
closes the previous observer's post-Finish gap: its `collect_return` marker was
inside private `Collection::Finish()`, before public `Query::Collect()` destroyed
the execution. Linux passes 49 native/C/consumer and 49 sanitizer tests plus
focused Python checks. All 30 unchanged-work runs validate; nine recordings hold
1,152 callers and 70,656 events, with 768 new whole-call CPU partitions reconciled.
Median teardown is about 10 us. Among each completion mode's ten slowest callers,
it is 1.5–1.7% of total latency, while whole-call CPU accounts for 14–17%.
Some individual close checks have large elapsed delays but little thread CPU;
their cause remains unknown. Recording worsens actual p99 by 69–86%, and pure
same-executable completion worsens actual/scheduled p99 by 29/34% in this screen.
No teardown rewrite is selected; the prior drained-close result still applies.
All 788 [archived members](../../arrow-execution-research/results/quixote-collection-teardown-20261025/manifest.json)
and raw timing summaries are verified; index SHA256
`8d767d8507e9a073d0ef377a18e5c2a7bdeb671f6f00ab99da1c486b94e09842`.

The [Linux CPU/wall diagnostic](../../arrow-execution-research/notes/quixote-completion-cpu-20261025.md)
adds per-thread CPU, exact publication and caller Pump boundaries to the combined
candidate's short-query trace. It passes 49 native/C/consumer and 49 sanitizer
tests, focused Python checks and busy/sleep clock calibration. All 27 control
runs validate; six recordings reconcile 768 callers and 45,464 events.
Recorded slow callers spend about 10–12% of their Start-to-private-Finish
interval on CPU. Delays occur at locks, output observation, drain and surrounding
caller code; no unrelated cleanup occurs in the 384 completion-enabled callers'
observed Start/FinishOutput pumps. That does not cover callbacks outside those
spans or establish a root cause. Recording worsens actual p99 by 33–45%, and pure
controls reverse the prior regression in this screen. Keep the earlier losses.
The whole-call diagnostic above measures the remaining teardown interval,
retaining the previous drained-close result rather than repeating it.
No production change is selected. All 802 archived files and raw timing summaries
are verified in the [frozen diagnostic](../../arrow-execution-research/results/quixote-completion-cpu-20261025/manifest.json),
SHA256 `f8f57735c88843615cb4bb81c2884bb7a72fbd0b56e320c2cc4142a8fbaff975`.

The staged `build/compiler-completion` combines phased preparation with
collection-only finite-table completion. A short collection now publishes
between compiler phases: eight real-executor traces observe output after the
second invocation, compared with the phased-only control's sixth. Streams keep
their EOF invocation, input work stays bounded at 32K rows, and output ownership,
grouped merging and accepted-work drain retain their contracts.

Linux and M4 each pass 49 native/C/consumer and 49 ASan/UBSan tests, focused
Python checks and two concurrent-preparation sanitizer cases. Both old executor
binaries fail the new collection-readiness test. The 120-run contention screen
reduces one-worker actual p99 from about 21 to 11 ms on Linux and 10 to 5–6 ms
on M4. Adverse cells remain: with four workers and one preparer, plain CPU rises
8.8%/28.1% on Linux/M4, and Linux TBB actual/scheduled p99 rises 22.5%/9.9%.

All 75 Linux regression runs preserve the original executable, workload, CPU
placement, arrivals and Q512/R1024 boundary, alongside phased-only and
same-executable completion controls. Compact memory actual p99 is approximately
halved, but raw Parquet/TBB actual p99 is 17.2% worse than the original and
28.6% worse in the same-executable control. Saturated results vary, with adverse
individual pairs and a 4.5% median later-arrival throughput loss in that control.
Keep the candidate staged; these screens do not clear the earlier losses or
replace the original Acero/page acceptance series. The diagnostic above narrows
the raw/TBB investigation; spare-worker compiler CPU remains unresolved.

The [completion note](../../arrow-execution-research/notes/quixote-compiler-completion-20261025.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-compiler-completion-20261025/manifest.json)
preserve the implementation, intended failures, commands and all 195 timings.
All 1,742 decompressed members were verified locally, with identical 262-file
source trees and independently replayed timing summaries. Index SHA256:
`b09774cd5a03f57df698bb0c15befba65012747f7959f1e1574556413bb85341`.
The [preceding phase note](../../arrow-execution-research/notes/quixote-compiler-phases-20261025.md)
retains its separate results and the reason yielding alone missed one-worker
latency. Public APIs, accepted engine sources and the default executor are unchanged.

The preceding transient-target-machine experiment reduced Linux requested heap
per retained prepared query from about 759 KB to 97 KB, with an 88.5% reduction
in native M4 allocator endpoints. Single-query peaks did not improve. Its
[resource note](../../arrow-execution-research/notes/quixote-compiler-resources-20261025.md)
and [verified evidence](../../arrow-execution-research/results/quixote-compiler-resources-20261025/manifest.json)
retain all 176 contention runs and adverse pairs. That index SHA256 is
`5535344f7cc3bc53218d2e353b5b742de0cc7877e102cddb6cd26e3bd9e9695d`.
LLVM heap enforcement, compiler packages, fresh whole-query JITLink performance
and original Acero/page/mixed/saturated acceptance remain open.

Prepared-query code/data mappings now share the preparation working budget in
`build/jit-memory`. A narrow JITLink allocator wrapper reserves page-rounded
storage before mapping, releases temporary/failing allocations, and exports the
surviving pages only after all lookups finish. The last code lease releases those
pages. Quota failures preserve the ResourceLimit exception through LLVM callbacks.
LLVM's compiler heap remains outside this limit; accepted engine sources are
unchanged. The switch from RuntimeDyld to JITLink requires fresh performance data.

Linux and native M4 each pass 41 native/C/consumer and 41 ASan/UBSan tests, plus
focused Python prepared-query, retained-stream, quota and cancellation checks.
OS queries establish actual last-lease unmapping. Removing finalization-failure
cleanup makes its test fail on both hosts. Four required/nullable project/sum
queries retain 4,264 bytes on Linux and 16,560 on M4, including one native page
plus frontend state; those bytes return to zero after release. These observations
are not peak compiler memory or throughput results. Core consumers still have no
LLVM loader dependency. Failed builds, the corrected Apple mapping-test assumption
and all diagnostics are retained in the
[mapping note](../../arrow-execution-research/notes/quixote-jit-memory-20261025.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-jit-memory-20261025/manifest.json).
All 7,676 decompressed members were verified locally; index SHA256 is
`56f24794bb2ccce6409f2baa56f684d60f536b7927b0d94522d369ee1955a743`.
The resource and contention follow-up above extends this checkpoint. Original
performance targets remain open.

The preceding prepared-query checkpoint reuses generated code with RuntimeDyld.
Preparation uses one scheduled CPU context with its own session/reservation;
executions hold immutable code leases and allocate their own scratch. Plan edits
clear the lease. The optional compiler component owns LLVM; actual core consumers
have no LLVM dependency on Linux or M4. Accepted engine sources remain unchanged.

That checkpoint passes 39 native/C/consumer and 39 sanitizer tests per host, plus
focused Python queries, retained streams, source cancellation and Ctrl-C during
queued preparation.
The prepared and bound tests compile explicitly; ordinary query tests cover the
evaluator. The original one-worker 4 KiB execution case now retains all 16 output
batches, while collect still exhausts its budget. Preparation has a separate
reservation. Tests also drop a query and close its compiler runtime during accepted
source I/O, then validate results and release all held code state.

All 144 runs in the three-block reuse screen validate. On million-row cases,
prepared whole-query speed ratios against the accepted Quixote evaluator are
1.551–2.958 on Linux and 1.358–2.549 on M4; CPU ratios are 0.338–0.644 and
0.393–0.736. All those pairs win. Preparation takes about 22–25 ms / 10 ms and
amortizes after approximately 4–10 executions, including final code release.
Small-query estimates need hundreds to thousands of repetitions; one M4 required
projection pair loses despite its positive median. Preserve that adverse result.

That checkpoint reports only 168–176 frontend held bytes, excluding LLVM heap and
executable pages.
Total compiler memory enforcement, mixed-load preparation, original Acero/page
acceptance, Parquet lowering, MLIR and installed compiler packages remain open.
Prepared plans retain their existing inputs/literals; there is no cross-query
cache or input rebinding. Imported streams remain one-shot. Timed generated
objects still need capture before final acceptance. Details and recovery evidence
are in the [prepared-code note](../../arrow-execution-research/notes/quixote-orc-prepared-20261025.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-orc-prepared-20261025/manifest.json).
All 3,203 decompressed members were verified locally; index SHA256 is
`3d2203b881ad70d89752dcbb0d13c9384beb2e0beb83c27e59aa87e76bd85ddc`.

The earlier three-block cold-compilation screen preserves all 96 validated runs.
Compiling every collection loses every wall-time pair, including one-million-row
queries. Relative to the accepted evaluator, their median speed ratios are
0.359–0.456 on Linux and 0.406–0.600 on M4, with higher CPU use. Raw compilation
costs about 17–23 ms and 5–7 ms respectively. Repeated raw kernel calls are much
cheaper, but exclude engine scheduling and output allocation. Its original
per-execution pipeline passed 35/37 native and sanitizer tests on each host;
compiler IR exceeded the preserved 4 KiB budget. The explicit preparation above
resolves that execution-budget failure while leaving LLVM memory accounting open.

The research copy preserves borrowed column-only results and avoids compiling
known-empty tables. It also completes the allocation-failure fixture's aligned
nothrow replacements after LLVM exposed an ASan mismatch. M4 uses a local
LLVM/Clang/compiler-rt build with the exact upstream fix for a sanitizer startup
deadlock. Original failures, the live sample, code, emitted IR/objects and all
cost measurements are retained in the [ORC note](../../arrow-execution-research/notes/quixote-orc-20261025.md)
and [frozen evidence](../../arrow-execution-research/results/quixote-orc-20261025/manifest.json).
All 5,000 archived members were verified locally; index SHA256 is
`e855362b35a9a07b8d50614fbfe7e549fb6f46d4b7c992e895408e949f683811`.
Compiler adoption and the original performance gates remain open.

Generalized bound-plan lowering now executes through a research copy of the
real pipeline. A private AOT catalog matches typed expression graphs, with
runtime parameters and column mappings; DAG preparation and invocation scratch
use query PMR. Linux/M4 each pass 37 native/C/consumer and 37 sanitizer tests,
plus focused Python query, source cancellation and retained-stream contracts.
All seven catalog shapes fail their empty-kernel mutations in regular and
instrumented queries. Independent 192 KiB projection and 64 KiB reduction
examples pass where the original evaluator exhausts the budget. Actual PMR
exhaustion and release are checked. Generated symbols are now hidden on both
platforms after the first extension exposed them.

That checkpoint used a finite offline-compiled catalog, with catalog misses,
grouped plans and Parquet scans retaining the evaluator. It established no
throughput, installed-package or original acceptance result. The later ORC and
prepared-code checkpoints above add runtime compilation, scheduled preparation
and reuse measurements. Parquet lowering and full compiler memory accounting
remain open; the accepted engine and prior execution controls are unchanged.
[Pipeline note](../../arrow-execution-research/notes/quixote-bound-execution-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-bound-execution-20261025/manifest.json):
2,023 members verified locally, SHA256
`2c93e7bd67b8f5b9f728773939e07fd5c1839504b626be70410d9182dae72ec2`.
After preservation, 1.83 GB of generated CMake intermediates were pruned; retained
artifacts were rehashed and focused query/exception tests passed again.

The preceding raw frontend checkpoint covers seven real bound plans with
multiple filters, nullable integer/Boolean outputs and scalar aggregates.
Linux/M4 each have 73 command records, including eight intended failures.
Process-launched Clang object stages take 30.1–48.9 ms and 25.3–40.3 ms respectively;
these one-shot diagnostics do not establish JIT cost or execution performance.
[Frontend note](../../arrow-execution-research/notes/quixote-bound-kernel-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-bound-kernel-20261025/manifest.json):
672 members verified locally, SHA256
`fb68de41d76a4484557f5e1ab452d2deb7622c087a97ad58214603f51348280f`.

Disabling unrolling on the generated required writer exposes an M4 tradeoff:
mixed plain/TBB projection gains 10.8%/8.1% over shared-counter LLVM, while
one-worker projection loses 6.0%. Each direction repeats in all three pairs.
Both hosts pass the 37 native/C/consumer and 37 sanitizer checks, query/raw
contracts, budgets and mutations. All 120 screen runs validate. Linux's adverse
mixed measurements remain recorded, but both candidates have byte-identical
kernel and full-probe instruction sections and probe read-only constants.
Those differences cannot establish an x86 unrolling effect. M4 changes code;
its remaining handwritten-control tail losses and one-worker tradeoff prevent
a general policy change. Keep both variants staged as execution controls for
the generalized lowering above.
[Unrolling note](../../arrow-execution-research/notes/quixote-llvm-projection-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-llvm-projection-20261025/manifest.json):
2,116 decompressed members verified locally; SHA256
`3421f8470cceb3c340494cead5c1732faf7055ca1b70da1059a58a07f37a0506`.

Direct LLVM now executes through the experimental compound pipeline. Linux/M4
each pass 37 native/C/consumer and 37 sanitizer checks, raw contracts, query
mutations and independent budget checks. All 192 four-policy screen runs are
audited. Gains over the original evaluator largely reflect fusion: M4 LLVM
required sum is 11% slower than frozen handwritten fusion, and required mixed
plain/TBB projection loses 16%/12%. Linux required mixed plain actual/scheduled
p99 worsen 13%/12%. Adding explicit C++ target attributes produces identical
instruction bytes on both hosts. Keep staged.
[Execution note](../../arrow-execution-research/notes/quixote-llvm-execution-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-llvm-execution-20261025/manifest.json):
2,220 decompressed members verified locally; SHA256
`b382c09dd5213e6b069be631818f5e1e58cdbec36e6aaffc6efda353440e1c2d`.

The next lowering shares matched-row/non-null count on required dense reduction,
removing redundant vector accumulation. Both hosts repeat the native/sanitizer,
probe and budget checks; wrong non-null counts fail regular/instrumented raw
contracts. All 96 focused screen runs validate. M4 required sum improves 11.1%
over prior LLVM with 10.0% lower CPU, winning all three pairs and coming within
1.2% of frozen handwritten speed. Linux required sum is mixed; mixed plain
projection loses 6.3% against prior LLVM with 6.7% more CPU. M4 mixed projection
still trails handwritten fusion, with adverse p99 pairs retained. Keep staged;
the unrolling follow-up above compares the required writer with a scalar loop.
This is AOT research: package integration, JIT/MLIR, compiler
admission/cache costs and original Acero/page acceptance remain open.
[Reduction note](../../arrow-execution-research/notes/quixote-llvm-reduction-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-llvm-reduction-20261025/manifest.json):
2,048 decompressed members verified locally; SHA256
`dd435b306167182acb1d899740a5ad20d134e15f164e0fc88bc317b8d01d4f6a`.

The direct LLVM compound-kernel control now passes regular and instrumented
contracts on Linux/M4. Its final 54 command records include 12 semantic mutation
failures and two emitted-kernel overread calibrations caught by ASan. Linux uses
Clang-generated instrumentation with the existing GCC sanitizer runtime; the
earlier driver-mode and missing compiler-rt link failures are retained. Explicit
masked reduction enables -O2 vector loops for dense count and reduction on both
hosts. Projection remains scalar; that first checkpoint had no whole-query timings.
This is ahead-of-time object generation for the same private borrowed ABI,
without a production dependency. The execution comparison above connects it
to the research pipeline. ORC/JIT, MLIR, compiler admission/cache memory and original
acceptance remain open.
[LLVM control note](../../arrow-execution-research/notes/quixote-compound-llvm-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-compound-llvm-20261025/manifest.json):
309 decompressed members verified locally; manifest SHA256
`6ee40a9529f7a168ccd661938c824754bf188b7a9f41340417bfc2e1efd5a82d`.

Compound fusion now runs inside a research copy of the existing pipeline,
preserving its context quantum, budgets and output ownership. Linux/M4 each
pass 37 native/C/consumer and 37 sanitizer checks, plus probe and mutation
qualification. The 64 KiB reduction and independent 192 KiB projection tests
pass with fusion and fail on the original evaluator on both executors/hosts.
The initial combined red test stopped at reduction; the separate projection
test supplies the evidence missing from an earlier tracker comment.

All 150 compound-workload screen runs are audited. Version 1 loses required
one-worker projection (throughput ratios 0.874 Linux, 0.739 M4), while nullable
projection and reductions gain. A dense-writer revision reverses that case:
1.374 Linux and 1.534 M4 at the paired median, winning all three new pairs and
using less CPU. Required mixed-TBB throughput reaches 1.618/2.167, with lower
median actual/scheduled p99. Keep the tradeoffs: nullable projection loses 4.5%
Linux and 1.0% M4 relative to version 1; the first Linux required-TBB screen
contains an actual-p99 ratio of 2.096 despite its favorable median.

This exact-shape matcher is a handwritten compiler control, not integrated
production behavior. Parquet hydration is unchanged. M4 reports vectorized
dense count/reduction; GCC remains scalar at -O2. Compiler integration and MLIR,
compile/cache costs, comparable peak memory, package qualification and the
original Acero/page acceptance remain open. The direct LLVM control above uses
the same borrowed ABI; do not repeat handwritten timing matrices without a
specific implementation decision or unresolved hypothesis.
[Experiment note](../../arrow-execution-research/notes/quixote-compound-execution-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-compound-execution-20261025/manifest.json):
2,125 decompressed members verified locally, including 436 completed
qualification records and 32 intended failures; manifest SHA256
`abd2a9f1997160d56f0bf0b13253ea7158dd7bf7d1414f13951c4d78aa8056f7`.

The first handwritten compound-kernel control is implemented in research. It
fuses the proposed numeric predicate/expression for count, reduction and bounded
projection with borrowed buffers. Linux and native M4 pass native/sanitizer
contracts and comparisons with the unchanged accepted engine on plain/TBB,
including nulls, wrapping arithmetic, offsets, tails and output-capacity failure.
The 58 completed command records include 16 intended mutation failures; earlier
Linux driver/build failures are retained. Its original loops were scalar; the
later specialization and execution experiment above retains this control.
This first step has no timings, LLVM/MLIR dependencies or production changes.
[Control note](../../arrow-execution-research/notes/quixote-compound-kernel-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-compound-kernel-20261025/manifest.json):
716 decompressed members verified locally;
manifest SHA256 `7f0cea661c94d497362a38a46cc7e45a22e0147433433bcd88529c7fca96516b`.

The completed-close experiment removes two redundant waits after successful
drain. Both executors pass the new worker-close behavior and reject unfinished
worker closes; Linux and M4 each pass 35 native/C/consumer and 35 sanitizer
checks. All 476 screen/confirmation runs validate, but throughput gains do not
hold across hosts and executors. Linux plain mixed memory gains 2.3–2.6%, while
TBB mixed memory loses 2.2–3.0%; M4 TBB file loses 2.0–2.35%. Tail effects reverse
between series. The candidate remains staged without package qualification or
integration. Fewer waits alone do not establish an end-to-end gain or explain
the packed-selection latency results.
[Experiment note](../../arrow-execution-research/notes/quixote-drained-close-20261025.md),
[frozen evidence](../../arrow-execution-research/results/quixote-drained-close-20261025/manifest.json):
1,940 decompressed members verified locally, including the 12 intended failures;
manifest SHA256 `e9420c8cd75712e86872db21f51afad70175d2f93e6240f3f621ef296f99d6c4`.

The initial Git baseline tracks the accepted source, tests, fixtures, dependency
provenance and documentation on `feature/slice1`. Builds, local environments and
staged research candidates stay ignored. Earlier qualification still refers to
its frozen source hashes; creating the baseline does not integrate experiments
or establish new performance results. Subsequent completed work is committed
under the repository policy.

The complete earlier narrative is preserved in the research workspace:

- [Development history through 2026-10-24](../../arrow-execution-research/notes/quixote-development-history-through-20261024.md), SHA256 `8d8900fbd6a32679aafed340b641e2bb1be382c0eda11f7fb2c76365f99b7f93`.
- [Earlier agent guidance](../../arrow-execution-research/notes/quixote-agent-guidance-through-20261024.md), SHA256 `b648f9c049880e563c54b65101641c1aa1ed71088c05b4256e09a5b73ada4450`.

Keep this page about current status, open constraints and evidence locations.
Put operational instructions in their owning docs; put detailed runs in research
notes and Kata. Preserve logs, sources, final artifacts, failed/adverse results and
manifests. Recreate disposable test environments through the canonical uv-based
installation harness instead of retaining another copy indefinitely.

Workspace cleanup (#ewkw) reduced allocated checkout size from 178.30 to
166.14 GiB, reclaiming 12.16 GiB. It pruned 173 disposable environments from
34 completed package runs, 3,533 object files verified against retained static
archives, 3,858 compiler preprocessor copies and two verified transport archives.
All 668 recorded package artifacts remain byte-identical at their original paths.
Current builds, prefixes, controls, failed runs, staged experiments and frozen
research evidence are retained. The [development runbook](development.md#workspace-upkeep)
describes what remains runnable and how to recreate package environments.
The [cleanup record](../../arrow-execution-research/notes/quixote-workspace-cleanup-20261024.md)
and [manifest](../../arrow-execution-research/results/quixote-workspace-cleanup-20261024/manifest.json)
preserve the inventory and verification. Current native tests pass 39/39, retained
installed core/Parquet consumers pass 5/5 and 6/6, and the documented Python
query passes. #ewkw is complete; the development goal remains active.

A follow-up cleanup reduced allocated checkout size from 260.96 to 257.63 GiB.
It removed 48 disposable package-test environments, 1,164 object files verified
against retained static archives, and 1,200 generated preprocessor files.
All 844 recorded package artifacts and 5,140 source, binary and hook hashes
match after cleanup. Development tests pass 17/17, retained installed consumers
pass 11/11, and the documented Python example passes. The active compiler
workspaces and frozen research evidence remain intact. The
[follow-up record](../../arrow-execution-research/notes/quixote-workspace-cleanup-20261025.md)
contains the inventory, verification and recovery limits. This is checkout
allocated usage; hard links into external caches prevent equating it with global
filesystem space recovered.

## Wave 30A selective Parquet scans

At scale factor 100, Q17 reads the same lineitem keys and quantities twice.
The second scan can now reuse the first scan's selected positions and values
when both runtime filters accept exactly the same keys and the file is unchanged.
The join still checks every candidate. In five alternating Linux runs against
`0822692b`, median Q17 wall time fell from 3.58 s to 2.49 s. The scan profile
recorded 4,569 MiB read, down from 7,120 MiB, and 18,297 fewer data pages
visited. All 9,149 lineitem row groups lacked page indexes. Both versions
reported zero pages pruned on this input.

On indexed files, the scan can use payload offsets after the row filter finds
a gap, including after it has already read the first payload page. It can skip
the compressed bytes without reading the page header. For a gap within a
decoded dictionary page, the reader advances past unneeded IDs in the encoded
stream. The existing scan context supplies the budgeted Zstandard decoder.
Row-group statistics and page bounds already prune disjoint runtime key ranges.

| Linux workload | Base median wall | Wave 30A median wall | Median paired change |
| --- | ---: | ---: | ---: |
| SF 1, all 22 queries | 681.53 ms | 686.58 ms | -2.36% |
| SF 10, all 22 queries | 6,031.64 ms | 5,669.31 ms | -3.73% |
| SF 100, seven queries | 28,494.17 ms | 26,685.05 ms | -4.19% |

Each build matched 110/110 DuckDB reference results at SF 1 and SF 10 and
35/35 at SF 100. Times are medians of block totals. The last column takes
the median percentage difference within each pair. At SF 100, paired wall
time changed by -0.03% for Q01, -0.40% for Q06 and +1.06% for Q09.

A seven-pair repeat on fixed cores put SF 100 Q01 at -1.07% and Q06 at
+0.34%. At SF 10, Q07 was slower in both series (+8.12% and +9.75%).
Q06 moved from +0.34% to +7.28% with fixed placement. The measurements do
not establish zero regression across queries.
In a six-block SF 10 repeat that ran the baseline twice per block and balanced
the execution order, Q06 was +0.02% and Q07 was +1.61% relative to the mean
of both baseline runs.

The indexed sparse-read fixture returned both expected rows and reduced reads
from 35 calls and 531,416 bytes to 21 calls and 289,023 bytes. Linux passed
45 native tests, six GCC ASan/UBSan tests and 1,717 Python tests with no skips
using DuckDB 2.0.1 and PyArrow 26.0.0. The SIMD audit found 12 AVX2 objects,
zero baseline leaks and zero NEON symmetry gaps. Apple Clang compiled the
five changed C++ translation units for arm64 with a macOS 15.0 minimum.
The Linux capsule preserves the measured engine at `998d9de`, operator
comparisons, CPU samples, timing blocks, memory counters and input manifests.

## Wave 31A hash join probe and gather

In the SF 100 Q09 baseline at 8 GiB, widening narrow decimal payloads
accounted for 1.28 sampled CPU seconds. Checking the leading key in a short
composite run took another 1.00 second. The build row map already indexed
64 rows at a time. The same-batch gather now checks one range, and a
multi-batch gather keeps the compact decimal width when the batches agree.
Adjacent slots bound each ordered composite run. Large integer lookups
prefetch candidate keys before comparing them. The Grace spill writer
reads each integer key batch through one set of data and validity pointers.

The Linux comparison used baseline `41af857` and engine `60c513d`, both
at `-O2`. SF 100 used four alternating pairs with eight CPU and eight I/O
threads. SF 1 and SF 10 each used five pairs with eight CPU and two I/O
threads. Wall times are medians. Percentages are medians of the within-pair
changes.

| Scale | Workload | Base wall ms | Candidate wall ms | Paired wall | Paired CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 100 | Q07, 8 GiB | 3,512.7 | 3,355.1 | -1.64% | -1.76% |
| 100 | Q09, 8 GiB | 7,068.3 | 6,738.4 | -5.25% | -2.75% |
| 100 | Q14, 8 GiB | 2,362.4 | 2,320.3 | -2.07% | -1.17% |
| 100 | Q21, 8 GiB | 6,320.4 | 6,293.6 | -1.62% | -1.16% |
| 100 | Q09, 2 GiB | 10,503.0 | 10,786.1 | +2.63% | -0.58% |
| 100 | Q21, 2 GiB | 21,405.0 | 21,137.1 | -1.24% | -1.03% |
| 1 | all 22 queries | 600.5 | 600.9 | +1.07% | +0.52% |
| 10 | all 22 queries | 5,071.6 | 5,065.4 | -0.51% | +0.38% |

In separate counter profiles, Q09 join 18 went from 9.69 to 6.27 CPU seconds
at 8 GiB. Q07 join 19 went from 2.63 to 1.62 seconds and Q14 join 5 from
1.63 to 1.17. At 2 GiB, Q09 join 20 went from 11.21 to 9.08 seconds
and Q21 join 17 from 5.93 to 5.30. The two joins wrote 1,428.1 and
718.1 MiB respectively on both builds. Q21 also spilled during grouping. Both
builds stayed within the 2 GiB reservation cap and released their working
and spill storage.

For Q09 at 2 GiB, reversing the starting order for four more pairs brought
the eight-pair wall change to -0.08% and process CPU to -1.49%. Six further
blocks ran all 22 queries at each smaller scale, with the candidate and two
copies of the baseline in balanced order. Relative to the mean of both
controls, total wall time fell 1.24% at SF 1 and 0.29% at SF 10. SF 10
Q07 was slower in both series (+3.02% and +3.69%). The largest increase
in the repeat was SF 10 Q21 (+5.34%). The per-query zero-regression gate
remains open.

Each build matched 110/110 DuckDB results per smaller scale and 24/24 in
the SF 100 primary series. Linux passed 45 native tests, the GCC ASan/UBSan
join and query tests, and 1,726 Python tests with zero skips using DuckDB
2.0.1 and PyArrow 26.0.0. All seven public join kinds matched DuckDB across
the 16 scalar types, including both timestamp variants. The disabled profiler
made zero clock reads in the Q09 clock check. The SIMD audit found 12 AVX2
objects, zero baseline leaks and zero NEON gaps. Apple Clang compiled both
changed C++ translation units for arm64 with a macOS 15.0 minimum.
