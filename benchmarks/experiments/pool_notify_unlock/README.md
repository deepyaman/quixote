# Condition-variable notification after queue publication

The current normal pool publishes a task and signals its condition variable
while holding the pool mutex. Test moving that signal after the critical section.
Keep the same CV, FIFO, queue/worker capacities, callback/capture settlement,
runtime mutex, admission, I/O handoff, kernels and public API. This changes no
executor interface, arena policy or allocation model. The semaphore experiment
changed the notification primitive as well; it does not isolate this scope.

Characterize the unchanged parent's real executor capacity, capture settlement,
queued close and recursive-submission checks first. Then link one replacement
pool object against immutable normal-engine archives and qualify the existing
runtime/query/cancellation/read-handoff contracts with native and fatal
sanitizer builds on Linux/M4. This performance experiment does not invent a
functional failure in the parent; its existing contracts must remain valid.

Preserve the untouched query image and an unchanged-parent relink. If correctness
passes, screen fixed mixed Parquet and materialized-memory work on both backends,
with original resources, budgets, arrivals, placement and every output check.
CPU and actual/scheduled tails remain part of the decision. A small screen is
not original Acero/page acceptance. No package matrix follows an adverse result.

Use the shared runner, current experiment workspace, Ninja, bounded ccache and
Linux mold. Retire ordinary passing-test images only after complete success;
retain measured/control/failure images and exact flags. Freeze and prune the
temporary sidecars; preserve the four owning source edits and canonical archives.

## Decision

Do not integrate this change. All 18 native and 18 fatal sanitizer checks pass
on each host, but the three-block mixed screen offers no compelling gain.
Against the relinked parent, Parquet speed is 1.007x plain / 0.992x TBB on Linux
and 1.022x / 1.009x on M4. M4 plain actual short-query p99 rises 7% for Parquet
and 19% for memory; inactive controls and original-image comparisons also vary.
The 72 processes validate all outputs, held bytes and 9,216 short queries.
No full acceptance, profiling or package matrix follows this result.

The study
records paired original/parent comparisons and recovery information. Engine
sources, original probes and imported archives remain unchanged.
