# Borrowed finite scalar input

Retired experiment, not integrated. Base: `bf873bc`. The candidate reuses the core
TableInputLease for finite,
collected scalar queries, whose output buffers are newly allocated. It reads
the original immutable batch descriptors instead of making imported BatchData
copies. There is no expression-shape matcher or new public option.

The lease registers each foreign allocation's full declared extent once per
batch. Repeated batches are separate logical imports; same-ledger buffers keep
their existing accounting. The entire finite input is already retained by the
query. Logical-import counters are not physical memory measurements.
Projections that alias input, streaming, grouped execution and scans use their
existing paths. The input window and completion policy are unchanged.

1. Export the clean base and copy this experiment directory into it. Run the
   build phase of `guards.toml` once, then `qualify red.toml`
   with the shared runner. Both backends must fail the real 64 KiB query budget.
   This preserves the unchanged probe as `$work/scalar-input-control`.
2. Preserve and verify the red images before replacing them. Run the build phase
   of `integration.toml` once, then use `finite_completion/qualify.toml`.
3. Freeze/prune completed native executables, then use
   `finite_completion/sanitize.toml` with the host's matching sanitizer compiler,
   runtime and archives. The new tests cover nullable offsets, repeated/aliased
   storage, same/foreign ledgers, rollback, cancellation and retained outputs.
4. Set `normal_control` to `$work/scalar-input-control` and reuse
   `finite_completion/screen.toml`. Keep the original Quixote control, exact held
   capacities and original saturated admission case. Record adverse costs.
5. Use this directory's `installed.toml` for fresh-wheel and relocated-consumer
   qualification, including the public 64 KiB RecordBatch/Result cases. Preserve
   artifacts and remove temporary SDK/wheel trees and uv
   environments after verification. Full Acero/page acceptance remains separate.
   `restore.toml` reverses both patches before rebuilding the default engine;
   preserve candidate images first.

The 512-column query with two repeated aliased batches must fit 64 KiB and return
sum 22, count 4 and six rows. A real 8 KiB failure must drain. A paused data
invocation retains the source owner, counts 66 bytes for foreign logical imports
or leaves the same-ledger baseline at 33, and releases the owner once after
cancellation. Retained output survives runtime close. The older 128 KiB wide
reduction and first-data-invocation publication guards remain in the suite.

All 1,122 screen/confirmation processes validate on Linux/M4. The wide-input
budget improvement is real, but the two seven-block Linux series repeat a mixed
TBB scheduled-p99 regression (1.063x and 1.059x) and a mixed file/plain actual-p99
regression (1.050086x and 1.186x) against the exact base. Keep the unrounded
first file ratio: it exceeds the 5% gate. The cause is unresolved; changing input
ownership does not establish why latency changed. Reject default adoption.

M4 scalar throughput medians improve 3.6% against the base, while Linux's
4.4–5.5% medians win only four of seven pairs in each series. Retained capacities
match; logical counters and a smaller working budget do not establish the
original Acero/page memory or throughput targets. See the
study
for qualification, exact images and preserved adverse results.
