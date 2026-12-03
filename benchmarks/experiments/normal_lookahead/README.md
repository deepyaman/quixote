# Payload lookahead with the normal runtime

The qualified reader in `payload_lookahead` is still staged on an experimental
dispatcher. Its Apple recovery and Linux mixed medians do not establish a gain
over the faster normal runtime. Compose the same reader with that runtime before
another scheduler change.

## Plan

- [x] Restore the normal source from the verified read-handoff capsule into the
  existing source directory. Preserve the exact normal and arena-reader probes.
  Rebuild the untraced normal probe in the existing native tree; compare its
  identity and behavior with the frozen original, keeping both if they differ.
- [x] Restore only the qualified reader/pipeline files and their behavioral tests
  from the payload-lookahead source capsule. Keep normal runtime/executor files
  unchanged. Port the test observer to the separate CPU and I/O pools: compare
  the scanner invocation that scheduled each body read, rather than requiring
  the shared dispatcher's private role interface.
- [x] Qualify deferred reads, coalescing, later matches, page boundaries, ready
  values, cancellation, size/truncation checks, native public APIs and actual
  loaders on Linux and Apple. Use fatal ASan/UBSan for the changed composition.
- [x] Screen plain/TBB against the exact normal runtime and preserved matched
  Acero/page
  controls at the original work, budgets and short-query arrivals. Include
  isolated, mixed and saturated cases; retain CPU, both p99 measures and held
  capacity. Keep a slower relink as a diagnostic, never as a replacement control.
- [ ] If the composition meets the targets without repeatable regressions,
  complete full native/sanitizer, installed-consumer and both independently
  ordered seven-block acceptance series. Otherwise use the measured cost to
  choose the next implementation change. Keep the full goal active.

Use the existing source/native/sanitizer trees, Ninja, the shared 8 GiB ccache
and Linux mold. Run storage preflight before builds. Freeze exact sources,
commands, images and failures, verify recovery, then prune disposable output.
Preserve the four pre-existing root edits. Work inline without delegation.

## Result

Both normal probes rebuild byte-for-byte identically to their frozen originals.
The eleven reader/pipeline files match the qualified reader; the five runtime
and executor files remain unchanged. The adapted coalescing guard fails on the
older reader on both backends. Linux and native M4 each pass 42 focused native
and 42 fatal ASan/UBSan checks, queued/borrowed public C++ probes and actual-library
checks. This composition has no new installed SDK/wheel qualification.

All 126 three-block screen processes validate. Speed ratios are control elapsed
divided by candidate elapsed; these are screening results, not acceptance.

| Host/backend | Mixed vs normal | Saturated vs normal | Isolated vs normal | Saturated vs Acero page |
| --- | ---: | ---: | ---: | ---: |
| Linux plain | 1.101 | 1.051 | 1.028 | 2.011 |
| Linux TBB | 1.146 | 1.023 | 1.019 | 2.050 |
| M4 plain | 1.001 | 1.004 | 0.995 | 0.887 |
| M4 TBB | 1.011 | 0.990 | 1.001 | 0.906 |

Keep this composition staged. M4 misses the page-source throughput target;
TBB uses 14–26% more CPU than that control across the three cases. Linux mixed
TBB actual/scheduled p99 worsens 51%/28% against its normal control, and adverse
saturated tails remain. Held capacities match, which establishes no peak-memory
saving. Direct legacy-protocol controls, full qualification and the independent
seven-block confirmation series remain outstanding.

Sources, exact images, failed controls, raw records and reports are frozen under
`quixote-normal-lookahead-20261105` in the research evidence root. Completed
qualification executables are pruned only after archive verification. The
research note
records the comparisons and recovery references.

The normal source is in `quixote-read-handoff-20261104` and the qualified reader
is in `quixote-payload-lookahead-20261105`, under the research evidence root.
Host paths and archive identities belong in ignored local configuration.

## Reproduction order

Use `experiment.py restore` to recover the normal capsule's `source` subtree
with `--replace`, then qualify `baseline.toml`. Recover exactly these fifteen
files from `payload-lookahead-source-v2-linux.tar.zst`, using one
`--include <path>` per file and the existing source directory as `--root`:

- `src/kernels.h`, `src/selection.h`, `src/scan.h`, `src/pipeline.cc`;
- `src/expression.h`, `src/expression.cc`;
- `src/parquet/column.h`, `src/parquet/column.cc`, `src/parquet/page.h`,
  `src/parquet/page.cc`, `src/parquet/scan.cc`;
- `tests/native/grouping_test.cc`, `tests/native/scan_test.cc`;
- `benchmarks/experiments/deferred_payload/test.cc`,
  `benchmarks/experiments/deferred_payload/tests.cmake`.

Run the build phase of `stage.toml` to adapt/register the tests. The observer
negative control uses `observer-control.toml`, then `red.toml`. Freeze that
source and its two failing executables, then run the build phase of
`restore-reader.toml`. It reapplies the full pinned integration patch, including
the expression, page and column interfaces, and keeps the adapted tests.
Qualify `qualify.toml`,
`sanitize.toml` and `probe.toml`; check `observe.toml` and `loaders.toml` before
`screen.toml`. Recovery must advance input timestamps as the shared runner does.

The canonical positive source capsule can also restore the entire qualified
composition directly. Use recorded commands and manifests to recover the
wrapper/probe, dependency identities and host-specific build configuration.
