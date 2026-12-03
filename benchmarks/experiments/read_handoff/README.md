# Read handoff eligibility

The qualified retirement correction is still experimental. Geometry captures
show nine M4 handoffs at CPU5/IO3 and one at CPU1/IO7, without identifying which
eligibility checks reject other completions. Linux uses available reads instead.

Keep the corrected runtime and its exact images as controls. Add compile-time
diagnostics to the staged runtime without changing its scheduling decisions.
After admission, record every eligibility condition under the runtime lock:
terminal query, context not ready, CPU capacity, pending reads, query priority
and context order. The low six bits are those blockers; bit six identifies a
still-running context. Higher bytes identify the context. Record borrowed,
fallback and error outcomes separately. Simultaneous blockers are not additive;
report the first blocker in the actual check order as well.

Use the existing query-only task recorder and shared replay tool. This avoids
per-task CPU clock reads and inclusive nested-worker timing. Test replay with
literal flags, then qualify the real progress guards with instrumentation on.
Capture isolated/mixed plain/TBB file queries on Linux/M4 using the fixed trees,
plus uninstrumented and recorder-disabled controls. Observer counts describe
the observed run; qualify perturbation before inferring the normal path.

Use the observed limiting condition to choose the next scheduling change.
Preserve original budgets, ordering, CPU limits, pending-read progress and all
existing failure/drain contracts. No new dependency, public API or build tree.

The 108-process three-block screen validates all work. M4's counted path loses
1–4% throughput against the recorder-disabled image and perturbs some actual
short-query tails. Its mixed runs reject 78–79% of completions first for queued
reads; early completion stays below 1%. Keep the counts as diagnostics. The
recorder also preallocates 384 MiB outside query accounting, so these captures
cannot establish a memory improvement.

Next test shared dispatch with separate CPU, I/O-operation and physical callback
limits. Keep physical ownership through callback return, capture release and
cleanup. A worker blocked in another read is not available for queued I/O;
an unborrowed-worker count alone does not prove progress. See the
study
for source/image identities, observer effects and recovery evidence.
