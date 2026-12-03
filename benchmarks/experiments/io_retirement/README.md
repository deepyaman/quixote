# Retire I/O after cleanup

The completion-handoff prototype performs a full queue pump after releasing an
I/O slot. That pump can claim foreign cleanup while a read is already assigned
to the same physical worker. A second I/O worker can then borrow CPU because the
read no longer appears in the unassigned queue. Test this before changing the
number of pumps on ordinary read completion.

The progress guard pauses after a real executor returns from one borrowed CPU
turn. A public session cancellation makes two other queries terminal; its caller
holds the first foreign cleanup. The completing I/O worker claims the second
cleanup while another read waits. The remaining I/O worker must service that
read when its own read completes. All controlled callbacks are released before
the test reports a failure. Plain and TBB use their actual executors.

Keep the current probe as an exact control. First demonstrate the new guard
failing against the pinned continuation source on both hosts. Then make the I/O
finisher process cleanup while it owns its slot. At the final locked transition,
release the slot and dispatch at most one replacement read, without running
cleanup afterward. If that submission fails, reclaim the slot before unlocking
and process the failed query through normal cleanup. Ordinary I/O completion
defers its pump to this finisher; CPU completion keeps its existing pump.

The callback also releases its query capture before entering the finisher,
keeping a separate runtime reference alive. A stored exception can own foreign
state even after the query leaves the registry. A second guard drops the caller's
query handle and holds the exception's final release on the I/O worker; the next
read must still progress through the other worker. `capture-fault.toml` restores
the failing ownership order, and `capture-release.toml` corrects it.

The allocation guard reuses the existing thread-local `failing_new` fixture on
the retiring I/O worker. The replacement read's task allocation fails, its query
must report `bad_alloc`, and a subsequent query must still perform I/O. Omitting
the slot reclaim must fail this guard. No new executor API or allocator shim is
needed.

Qualify progress, cancellation, first error, rejection and drain with native and
fatal sanitizer checks on Linux/M4. Reuse the fixed build trees and bounded
sanitizer runner. Preserve failed and qualified images before relinking.
Measure exact previous and fused controls alongside matched queued/continued
modes; retain the memory controls and original work, budgets and arrivals.
Performance gains, original-control confirmations and installed consumers remain
separate gates. Keep the four protected Root source edits unchanged.

The final source passes all 79 native and 79 fatal-sanitizer checks on Linux/M4.
The 342-process three-block screen still does not justify adopting continuation:
small gains over the previous prototype do not carry consistently to the fused
control, and CPU/short-query regressions remain. The memory controls also show no
consistent gain. No defaults change. Read the
results and recovery index
before repeating qualification or timing. Next record why continuation is rejected
and whether the actual read completes before its CPU context suspends.
