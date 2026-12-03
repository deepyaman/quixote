# Cached-read scheduling and CPU yield

Staged Linux work. Task recordings locate longer CPU service
and short-query ready delay. A private CPU-yield result plus a 128 KiB read
allowance roughly halves short-query p99 versus the 512 KiB cached reader, but
sacrifices throughput and still misses the original latency gate. Neither
candidate is adopted. Apple and installed-package qualification remain open.

The existing recorder captures full worker wall/CPU lifetime, readiness,
dispatch, admission, output and caller boundaries. Both source versions pass
six native clock/lifetime/overflow checks and the existing replay tests. Normal
builds contain no recorder code; restoring tracing off reproduces the pure
512 KiB image exactly and passes native/C/public checks.

Use [the shared runner](../../../docs/experiments.md), fixed build trees and an
ignored host paths file. Preserve the current pure 512 KiB candidate as
`$work/cached-read-pure-control`. Build trace-build.toml on that source and save
its probe as `$work/cached-read-traced-candidate`. Unwind the cached_read patches,
build trace-build.toml again and save `$work/cached-read-traced-original`.
Restage cached_read and qualify trace-off.toml. Build observer.toml to prepare
its directory, then run it with no own build/profile/archive/transfer active.
replay.toml validates all twelve recordings against their process receipts;
summary.toml reports medians of per-run p99 values without adding overlapping
intervals. Recover exact historical images from the verified capsules.

All 24 observer-matrix processes validate. Recording changes timings: combined
compile/record overhead raises original plain CPU about 21%, while original TBB
actual p99 improves 35%. These traces do not uniquely explain unrecorded tails.
All twelve replays reconcile 640 queries/callers and 128 short queries each.

| Recorded p99 (us) | Original plain | Cached plain | Original TBB | Cached TBB |
| --- | ---: | ---: | ---: | ---: |
| Full CPU-worker service | 86.253 | 197.083 | 84.139 | 200.269 |
| Full CPU-worker CPU | 64.261 | 190.918 | 65.894 | 191.930 |
| Short ready-to-submit | 40.908 | 380.189 | 64.472 | 409.443 |
| Short admission | 7.755 | 8.767 | 7.855 | 8.376 |

The yield experiment changes only the three private execution files plus its
reader contracts. ScanStatus::Yield means runnable input work with no batch or
child dependency. Pending buffers retain partial prefixes across CPU turns.
Each invocation attempts at most 128 KiB of available reads; short/unavailable
reads still use the I/O facility. The 32K row bound remains. A copy-only turn
preserves the row remainder, preventing a false row-progress wake. This limits
attempted read bytes, not all prefix-copy, decode or wall time.

On the correctly bounded cached_read parent, build yield-test-stage.toml and
qualify yield-red.toml: both executors fail the tighter real request bound.
Build yield-stage.toml, then qualify cached_read/qualify.toml and
cached_read/sanitize.toml. Check cached_read/observe-linux.toml. Run
yield-screen.toml and report against both original and cached. To restore the
512 KiB parent, build yield-unwind.toml and qualify cached_read/qualify.toml;
compare the probe with the preserved pure control.

The yield version passes 43 native/C tests, public probes and 18 fatal sanitizer
checks. Cached large/cross-page cases complete with one CPU worker and no blocking
data reads. Independent transfers have unchanged bytes/ranges but 1,024 data
transfers per execution, versus 512 originally. The measured image is
`0ccbaa4bfc224c494988b4e5e09349fd860841142831af1fe77cb89207aa0923`.

All 36 yield-screen processes validate at the original CPU5/I/O3/C8, four callers,
Q128/R1024 MiB and short-arrival schedule. Costs below one favor the candidate.

| Yield / original | Speed | Faster pairs | CPU | Actual p99 | Scheduled p99 |
| --- | ---: | ---: | ---: | ---: | ---: |
| File, plain | 1.232 | 2/3 | 0.815 | 1.213 | 1.226 |
| File, TBB | 1.175 | 3/3 | 0.536 | 1.205 | 1.116 |
| Memory, plain | 0.973 | 1/3 | 1.032 | 0.886 | 0.884 |
| Memory, TBB | 0.990 | 1/3 | 1.008 | 0.899 | 0.916 |

Versus the 512 KiB cached control, file speed is 0.760 plain / 0.836 TBB and
actual p99 is 0.529 / 0.589. Keep these throughput losses. Both pure controls
and all original Acero/page gates remain required. The yield candidate is frozen;
the subsequent adaptive_cached_read experiment restores the original reader.
Production and Apple remain unchanged.

The study
records observer effects, caught failures, limitations and verified evidence
under `results/quixote-cached-read-latency-20261102`.
