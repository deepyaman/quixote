# Qualify the current numeric baseline

Goal: qualify one coherent normal-runtime reader snapshot through native,
sanitizer, installed C++/Python and memory-performance gates. This executes the
existing engine design and development goal; it adds no scheduling policy or
public API. Work inline, preserve the four existing root edits and keep AOT
secondary.

The pool-notification trial restores the exact normal-reader images on Linux
and M4. This checkpoint qualifies that composition and confirms its memory
comparison against all required Acero worker counts. The original Parquet gate
remains required regardless of the memory result.

- [x] Pin the restored runtime, reader, executor and close-guard source. Keep
  original normal/page/Acero images. Verify native probe bytes against the
  preserved normal-reader image before timing.
- [x] Run `native.toml` and `sanitize.toml` through bounded `ctest` qualification
  on each host. Require all 115 registered checks, fatal ASan/UBSan, first-error
  cleanup, retained streams, portable/native kernels and downstream C/C++
  exception catches. Freeze and prune each image before the next link.
- [x] Check `installed.toml` on each host using the existing installation
  harness. Verify relocated PIC archives, optional Arrow/TBB components, Python
  wheels, real library loading, both TBB load orders and retained-stream/large-page
  cases. Use the existing temporary `installed` directory; freeze artifacts and
  remove SDK build trees/environments after verification.
- [x] Run `memory.toml` twice with explicit seeds `202611055001` and
  `202611055002`, seven blocks each. Retain required materialized output, 512
  queries, original Q128/Q512/R1024, eight contexts and all 128 overlapping short
  arrivals. Compare plain/TBB CPU5/IO3 against ordinary Acero CPU5/6/7/8; its
  reported IO value does not create workers for memory input. Preserve every
  control rather than selecting a slower CPU count after observing results.
- [x] Replay each series with its exact seed and report each applicable control.
  Require the original median target, at least six favorable pairs, and no
  repeatable >5% CPU/query or actual/scheduled p99 loss. Check absolute samples
  and ranges. Acero's unavailable allocation ledger cannot establish a memory
  saving. Retain failures and misses; do not change resources or declare the
  whole performance goal achieved from memory-only results.

Use the existing source/native/sanitizer configurations, Ninja, bounded shared
ccache, Linux mold and native Apple linker. Run workspace preflight before
builds. No build, profile or transfer overlaps unprofiled timing. Keep commands,
source/images, dependencies, loader observations, reports and recovery proofs in
the research workspace; update the development status.

## Verified result

Linux and native M4 each pass 115 native and 115 fatal ASan/UBSan checks across
79 targets per suite. Relocated C++ consumers and SDK/wheel qualification pass;
reader wheels pass 278 Python checks in each plain, TBB and preloaded-TBB
configuration. All 144 qualified package artifacts per host verify before
temporary installation trees are removed.

All 504 memory processes validate. Each throughput comparison wins 7/7 pairs in
each independent series. The table takes the least favorable paired median
across both series, all three cases and all four Acero CPU counts:

| Host | Plain throughput | TBB throughput | Largest plain/TBB CPU ratios |
| --- | ---: | ---: | ---: |
| Linux | 1.310x | 1.255x | 0.574 / 0.584 |
| M4 | 1.355x | 1.323x | 0.680 / 0.722 |

Every median CPU/query and actual/scheduled short-query p99 comparison favors
Quixote. This confirms the non-null materialized-memory throughput/CPU/p99
portion of the goal. It does not establish a peak-memory saving, general nullable
performance, admission/ready-delay or cancellation-latency acceptance. Parquet,
writer and the overall goal remain open; the plain executor stays default.

Source recovery, exact image identities, full commands, raw data, reports and
package evidence are indexed in the research workspace's
`results/quixote-baseline-qualification-20261105/manifest.json`. The
research note
records the scope and remaining work. Root production sources are unchanged.
