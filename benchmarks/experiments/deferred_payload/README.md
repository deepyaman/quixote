# Deferred Parquet payload I/O

Implements the approved engine design's predicate-first hydration boundary.
The allocator study (`650239e`) leaves the small-window arena parent active;
larger windows still cost more read/reduction CPU. Work inline in its existing
staging/native/sanitizer trees. Preserve all four existing root edits.

## Implementation plan

- [x] Add real File-boundary guards. A required-PLAIN all-rejected query must
  return a null scalar sum while requesting less than half the payload column.
  Preserve selected values, malformed-size rejection, payload I/O failure and
  cancellation/drain. Observe the parent fail the byte-saving guard first.
- [x] Separate header preparation from required uncompressed PLAIN payload
  loading. Validate header sizes/counts before skipping a complete rejected
  page. Other encodings retain their existing decode validation. Preserve page
  leases, remaining-byte bounds and the 16 KiB lookahead.
- [x] Make the private hydration operation resumable. Carry rows and selection
  across waits, retain ordered output reservations, and keep each CPU turn
  within its row/byte budget. Never call Next while hydration is pending.
  Retain the existing borrowed masked-reduction path whenever values are ready.
- [x] Qualify native/public, malformed/corpus, cancellation, one-worker streaming,
  retained output and fatal sanitizers. Test native Apple before adoption.
  Compare exact controls with original work/resources and keep adverse results.
  Freeze sources/images/commands, update the development status and remove duplicates.

Private scan, page and column interfaces may change. No public query API,
runtime admission, executor, dependency, allocator or default policy changes.
No arbitrary seeking through nullable/dictionary/compressed values is promised.
The original Acero/page performance gate remains binding.

Decision: reject both readers for adoption. The final variant passes all 122
native and 122 fatal ASan/UBSan checks on Linux and Apple Silicon, plus public
C++ probes with queued/borrowed I/O and actual shared-library checks. Its real
File-boundary guards avoid 87.5% of payload reads for fully rejected PLAIN data;
this is requested byte traffic, not a physical-disk or whole-query gain.

The final original-shape screens validate 36 Linux and 24 Apple processes.
Against each backend's exact arena parent, mixed throughput ratios are
0.832/0.898 (Linux plain/TBB) and 0.662/0.561 (Apple). Apple isolated ratios are
0.666/0.526. Held capacities match. The earlier Linux reader also retains an
adverse 24-process screen. Keep all results and the original Acero/page targets.

Separate matched profiles locate the earlier row-index selection pass; the
all/none follow-up removes it without recovering mixed throughput. Apple samples
retain much more synchronization work with similar read and filter/sum samples.
This does not identify a particular mutex as the cause. The exact parent is
restored; no new installed-package or performance-acceptance claim is made.
See the research note `notes/quixote-deferred-payload-20261105.md` and its verified
results capsules in the sibling research workspace.

Fresh reproduction uses `build setup.toml`, `qualify red.toml` on the parent,
then `build stage.toml` and `qualify qualify.toml`. Run full suites with `ctest
all-native.toml`; configure the fatal tree with `build configure-sanitize.toml`
before `ctest all-sanitize.toml`. `qualify probe.toml` builds untraced public
probes. Preserve exact images and use the original work/resources in paired runs.

Negative controls change source identity: use `build truncation-fault.toml`,
then `check truncation-fault-check.toml`, then `build restore-truncation.toml`.
The CPU-size-check control uses `build size-io-fault.toml`, `qualify
size-io-red.toml`, then `build restore-size-io.toml`. Requalify after restoration.
Keep mutation/build and post-mutation checks separate so pinned input validation
can reject changed sources at each phase.
