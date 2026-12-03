# Completion-based I/O requests

This research control separates I/O submission and completion from opaque pool
tasks. It uses the existing pool and the same Parquet reads; it does not add an
io_uring backend or change the accepted engine. The purpose is a qualified,
measured pool control for testing a storage completion backend independently.
Core remains independent of Arrow, Parquet, Python, TBB and liburing. The request
bridge lives in core so the standalone thread-pool archive has no runtime dependency.

Use the [shared runner](../../../docs/experiments.md), one existing native and
sanitizer build, shared ccache and ignored host paths. The source parent is the
preserved original runtime (`a9c3d218…06a6c1`); the original probe is
`ed6476d4…b6e958` on Linux and `a3ed73bf…6bac0d` on Apple. Keep these controls.

1. Build `stage.toml` against that parent. It applies source and research-wrapper
   patches. Qualify `qualify.toml`, which copies the protocol test into the
   snapshot, builds all native targets, and checks native/C and public probes.
2. Qualify `external-wait-red.toml` to omit the completion-thread guard. Both
   executors must fail the focused assertion. Freeze its source and images,
   build `external-wait-restore.toml`, then qualify the complete candidate again.
   `red.toml` belongs to the earlier unimplemented-entry-point capsule only.
3. Qualify `sanitize.toml` with the existing fully instrumented compiler and
   archives. On Apple keep the qualified sanitizer runtime with those images.
4. On Linux, check `observe-linux.toml` for equal logical/physical reads and
   result values. With all build/profile/transfer handles terminal, run
   `screen.toml` and `report` with its recorded runs. This checks overhead;
   original Acero/page and two seven-block acceptance series remain separate.
5. Freeze candidate source, configuration, exact images, receipts and raw runs.
   Qualify `restore.toml` to rebuild and require the exact original probe plus
   native/public checks. Stage/requalify again to check reconstruction if needed.
   On Linux, preserve `completion-io-candidate-query_probe` and the relative
   `completion-io-candidate.sha256` manifest before unwinding; `replay-linux.toml`
   checks that reapplying reproduces the measured image and source exactly.

The runtime reserves the existing I/O grant before submission. A provider either
rejects without retaining anything or completes exactly once, asynchronously
with respect to submission. It takes and clears the callback before invoking it
and never accesses the request afterward: completion can destroy the request.
Request storage and buffers stay loaned until completion. Terminal cleanup also
returns pending, unsubmitted loans. Completion can precede the CPU invocation's
return but cannot invoke a context concurrently. Cancellation, output finish and
errors still drain accepted work and preserve the first failure.

The behavioral tests use real plain/TBB CPU executors. A manually completed I/O
provider controls the external boundary for deterministic races. Cases check
actual positional-read data, early completion with a spare CPU, I/O capacity,
pending-loan cancellation/reuse, rejection and submission exceptions, terminal
drain/first error, and waits from foreign-capture teardown. A zero-duration wait
makes the omitted-guard case fail without hanging. Existing Parquet tests cover
real read failure, retained arrays, budgets and cancellation. Additional request
and range storage is charged; this experiment claims no memory reduction.

Evidence and measured results belong in the
research note.

## Cost isolation

`profile-linux.toml` uses the existing calibrated per-thread sampler on the exact
original/request images. It retains runtime identity, actual loaded libraries,
validated work and pprof output. These diagnostics guide a cost hypothesis;
their timings remain separate from acceptance.

For a callable control retaining the request layout, build `stage.toml`, then
`opaque-stage.toml`, qualify `qualify.toml` and `opaque-sanitize.toml`, and measure
`matched-screen.toml`. Preserve the request image as
`completion-io-candidate-query_probe` before staging. For both handoffs in one
image, additionally build `modes-stage.toml`, qualify `qualify.toml`, check
`modes-check.toml` and `modes-negative-control.toml`, and qualify
`modes-sanitize.toml`. The research-only `QUIXOTE_IO_CONTROL` selects `requests`
(also the unset default) or `opaque`, once per process at the Parquet handoff.
Unknown explicit values fail. The memory path does not consult this setting.

`modes-screen.toml` measures those modes from identical bytes with the original
image still present. `modes-profile-linux.toml` observes the actual handoff stacks
after timing. CPU masks belong in local paths configuration; changing a mask is
a placement diagnostic and cannot replace the original resource gates. Inspect
absolute block samples and negative controls before attributing a mode ratio to
the handoff. No production affinity policy is selected by this experiment.
`placement-screen.toml` interleaves masks on the exact original image; set
`wide_cpus` and `local_cpus` in the local paths table to match its launcher.
`placement-profile-linux.toml` attributes CPU afterward, and `facts-linux.toml`
retains topology and tool identities. A compact mask must be checked against the
host's physical/core-cache topology. Keep the original mask and adverse tails.

Freeze qualification/measurement evidence and prune sanitizer output before
another image or timing series. Unwind `modes-unwind.toml`, then
`opaque-unwind.toml`, then qualify `restore.toml` to return to the exact original.
Before final unwind, `modes-replay.toml` can check a reconstructed image against
`completion-io-modes-query_probe` and `completion-cost-mode-source.sha256`.
`report-check.toml` checks the shared report owner. `report-red.toml` belongs to
its preserved pre-change runner only; likewise for `placement-red.toml`.
See the
cost study
for images, profiles, measurements and limitations.
