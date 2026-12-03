# Cached reads with competing-query yield

Staged work. The fixed 128 KiB reader trades throughput for
latency. This experiment allows 512 KiB per invocation, then yields at a reader
boundary after 128 KiB when another active query has a runnable CPU context.
The hint excludes admission, terminal and I/O-dependent work. The existing 32K
row bound and explicit scan-yield path remain.

The hint reads actual runtime state under its existing mutex. It adds no
priority queue or derived readiness counter. It is advisory: another query can
arrive during an individual larger read. It does not establish a 128 KiB or
wall-time limit under contention. Attempted reads remain bounded by 512 KiB.

Use the [shared runner](../../../docs/experiments.md) and fixed build trees.
Start on the qualified yield128 source, preserving its exact probe as
`$work/cached-read-yield128-control`. Keep the original and cached512 images.
The cached controls and candidate are now frozen; recover them before replay.

1. Build test-stage.toml, then qualify red-small.toml. Both executors must fail
   the larger uncontended-turn requirement.
2. Build large-stage.toml, then qualify red-large.toml. Both executors must fail
   the one-worker competing-query service requirement.
3. Build policy-stage.toml. Qualify cached_read/qualify.toml and sanitize.toml;
   check cached_read/observe-linux.toml before timing.
4. Run screen.toml with no own build/profile/archive/transfer active, then report
   against original, cached and yield128. These are implementation screens.
5. To restore yield128, build unwind.toml and qualify cached_read/qualify.toml.
   Compare the resulting probe with its preserved exact control.

Both expected failures reproduce. The complete version passes 43 native/C,
public probes and 20 fatal sanitizer checks. Real cached-reader tests exercise
larger uncontended turns, admission of a competitor during a read, service
before the next read, literal results, partial/unavailable/error cases, zero
blocking reads for cached input and drained accounting. Runtime tests exclude
I/O- and admission-blocked work, recognize ready work, then cancel it and
recheck the hint. No test replaces the real query or runtime scheduler.

Independent read observations preserve bytes/ranges with no errors or short
transfers. The complete observed process uses 39 pread plus 1,152 preadv2 calls,
versus 1,063 pread originally and 2,087 calls for yield128. The measured image is
`3b4c6d7f407d118ad10f488f1e600b3ffa93aa5bf1ab2d83414959260c517bf4`.

All 48 uninstrumented processes validate at the original CPU5/I/O3/C8, four
callers, Q128/R1024 MiB and short-arrival schedule. The paired medians are:

| Adaptive / original | Speed | Faster pairs | CPU | Actual p99 | Scheduled p99 |
| --- | ---: | ---: | ---: | ---: | ---: |
| File, plain | 1.355 | 3/3 | 0.744 | 1.985 | 1.647 |
| File, TBB | 1.285 | 3/3 | 0.503 | 1.742 | 1.537 |
| Memory, plain | 1.030 | 2/3 | 0.970 | 0.877 | 0.888 |
| Memory, TBB | 0.987 | 1/3 | 1.006 | 0.878 | 0.913 |

File speed against cached512 is 0.865 plain / 0.878 TBB, with actual p99
0.767 / 0.735. Against yield128, speed is 1.178 / 1.183 and p99 1.508 / 1.370.
The hint recovers throughput over the fixed small allowance while surrendering
latency. Neither comparison meets the original tail gate; keep all losses.
This policy remains experimental and does not proceed to Apple qualification.
The exact original reader is restored for subsequent work.

The study
records the decision and evidence under
`results/quixote-adaptive-cached-reads-20261102`. Production and Apple are
unchanged; original Acero/page and package gates remain open.
