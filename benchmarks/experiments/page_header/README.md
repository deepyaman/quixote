# Stack-only Parquet page headers

Rejected for production. The three-block whole-query screen found no useful
M4 gain; Linux mixed-file plain throughput fell to .839 of the current default
and CPU rose to 1.178. All three throughput pairs lost. Keep the generated
Thrift page reader. Metadata parsing is unchanged in this experiment.

The independent parser and its tests remain here for replay. Its limits are
16 MiB per header/binary field, one million container entries and nesting 64.
It reads V1/V2/dictionary fields, skips unknown fields and accepts valid
non-minimal ten-byte varints. Incomplete prefixes return a value rather than
throwing. This is experimental code, not an installed component.

The production test in `tests/native/parquet_test.cc` retains the useful
compatibility case: a literal column page with that varint must decode through
both Arrow and Quixote. Injecting the five-byte limit fails both Quixote reader
suites after Arrow accepts the same bytes.

## Replay

Use the [shared experiment runner](../../../docs/experiments.md) and the
qualified native/sanitizer toolchains from the evidence. Host paths belong in
an ignored paths file. Reuse the current build trees and check storage first.

1. Stage clean parent `26c87b69cd2840d734948e745d42a1b0ef9127cf` with
   `stage.toml`, or transfer that exact source archive and use
   `stage-archive.toml`. Both advance extraction timestamps. Copy this experiment
   directory into the staged tree after extraction; it is absent from the parent.
   Start from that parent: `contract.patch` adds the test already present in
   later commits.
2. Run `build integration.toml`, then `qualify qualify.toml`,
   `qualify sanitize.toml` and `check loader.toml`. The integration copies the
   private sources and applies the two patches. Keep native and fatal sanitizer
   configurations separate.
3. Use `finite_completion/screen.toml` unchanged with seed `202611020101` for
   the original three-block screen. Bind `normal_control` to the exact current
   default; retain `work/committed-root-query_probe` as the older original and
   `native_build/query_probe` as the candidate.
   Preserve all variants and do not build, profile or transfer during timing.
4. `qualify required-fault.toml` omits mandatory-field validation;
   `build restore-required.toml` restores it. Separately,
   `qualify contract-fault.toml` injects the short-varint bug; reverse
   `short-varint-fault.patch` before any positive qualification.
5. `build restore.toml` restores the production reader and leaves the new
   compatibility test. Requalify with `qualify.toml` and
   `restore-sanitize.toml`. Freeze/verify before pruning duplicate executables.

`profile-linux.toml` replays the recorded mixed-file commands under the existing
CPU profiler. That diagnostic reversed the unprofiled loss; it is not acceptance
or evidence of a scheduling cause.

The study
records exact images, faults, qualifications, all adverse measurements and the
25 verified evidence capsules. No seven-block or original Acero/page acceptance
is claimed. The parser follows the
[Thrift compact protocol](https://github.com/apache/thrift/blob/v0.23.0/doc/specs/thrift-compact-protocol.md)
and the Parquet schema generated at the clean Arrow pin; it copies no new
third-party implementation.
