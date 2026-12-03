# Bounded first CPU dispatch

This experiment gives a newly admitted query one preferred CPU dispatch.
An ordinary round-robin CPU dispatch must follow before another preference.
Only the first CPU task qualifies; later contexts and I/O resumptions retain
the existing rotation. State belongs to the runtime/query, under its mutex.
Admission limits, kernels, output windows and query/interchange APIs stay fixed.

This policy is not accepted for integration. Two independent seven-block
series preserve M4 mixed-query latency gains, but the complete candidate repeats
Linux scalar CPU and mixed-file TBB latency losses against the default engine.
The qualified unsplit source is restored. Keep this reproducer and the adverse
results; no original Acero/page gate is cleared.

Start from clean `227c430` engine source with the mask/context integration
described in `../context_projection/README.md`. Use the experiment files from
the same revision as these recipes. Preserve the original and matched controls.

1. Run the shared runner's `build` action with `integration.toml` to add the
   plain/TBB behavioral targets. Run `qualify` with `red.toml` before changing
   the runtime. The order assertion must fail after all accepted work drains.
2. Run `build` with `candidate.toml`, then `qualify` with
   `../context_projection/qualify.toml`. Reuse the existing native configuration.
3. Run `qualify` with `sanitize.toml`, using the qualified sanitizer compiler,
   runtime and instrumented dependency closure together. The runtime and new
   behavioral targets join the existing query/context/cancellation checks.
4. Freeze and prune completed test images. Run
   `../context_projection/phase-screen.toml` with an explicit fresh seed. Its
   three images are the exact default (`probe`), unsplit context parent
   (`$work/context-rebase-control`) and candidate (`native_build/query_probe`).
   Work, output capacities, original Q512/R1024 boundary and arrivals match.
   Finish all builds, profiling and transfers before timing.

Use `build` with `restore.toml` to remove the policy and its experimental targets,
then run the existing context native and sanitizer qualification recipes.

The real one-worker guard starts two older queries, pauses one while the other
is ready to resume, and admits two newcomers. It checks the literal service
order: newcomer, older continuation, newcomer. It also checks accepted work and
drained accounting. The preference is useful only if whole-query CPU, throughput
and actual/scheduled p99 pass the existing gates. A successful screen still
requires independent confirmations, original Acero/page controls and installed
C++/Python/consumer qualification before acceptance.

The study
records implementation status, exact images and adverse evidence. The proposed
NEON nibble-count trial was dropped before editing because the agreed workload
bypasses that compaction path.
