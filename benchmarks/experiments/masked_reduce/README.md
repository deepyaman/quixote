# Masked integer reduction

Experiment under the approved engine design and #n7jr. The current required
PLAIN scan borrows payload bytes but builds row indices and gathers each value
for scalar accumulation. Native M4 profiles put about 12% of CPU in selection
and 10% in the accumulation visitor. The original page target remains open.

Use comparison masks in SIMD registers for required int64
`sum(add(column, column))` with one column/literal less-than or equality filter.
Scalar output has fixed size: fuse predicate, unsigned addition, valid count
and reduction in one pass, with no selection or mask array. Preserve modular
arithmetic, null-on-empty sum, unaligned/aliased inputs, independent column
offsets and bounded CPU turns.
Physical validity bitmaps exclude this route even when schema fields are
required. Other expression/type combinations use their existing algorithms.

For scans, add a private `ScanState::BorrowOutput(context, rows)` operation.
It either consumes all rows and returns immutable source-positioned output
views, or returns nullopt without changing reader state. Check every payload
reader before consuming any. Non-borrowable encodings retain predicate-first
selected hydration. This is algorithm selection inside the closed engine, with
no public option, legacy signature adapter or new dependency. All concrete scan
implementations adopt the new private method explicitly.

Alternatives considered: vectorizing selected-index gathers would retain index
traffic; fusing decoding with aggregation would couple storage to expression
evaluation. Test the mask representation and borrowed view first. Keep the
automatic TBB policy, plain default, worker counts, row quantum and memory rules.

1. Register `budget_test.cc` in the fixed source/build trees. `qualify red.toml`
   must report the real working-memory error on both executors: 32,769 required,
   unaligned, sliced rows under a 64 KiB query budget.
2. Add guarded native/portable leaf tests for selection, tails, unsigned wrap and
   exact input bounds before implementing `masked_reduce.cc` and its AVX2 leaf.
3. Route eligible table reductions and borrowable scan output through masks.
   Qualify public queries, borrowed/non-borrowed scans, native/portable results,
   cancellation and fatal sanitizers on Linux and M4. Freeze/prune executable
   groups before more links. Smaller working budgets are not a peak-memory win.
4. Screen original file cases and inactive materialized-memory controls against
   exact automatic-policy parents. Preserve every CPU and tail sample. Useful
   results proceed to original Acero/page confirmations and installed consumers;
   the two independent seven-block acceptance criteria remain unchanged.

Use the shared runner, complete managed tool bundles, host-local paths and the
existing native/sanitizer configurations. The seven-row fixture has three row
groups: p/x/z use required PLAIN pages, y uses a required dictionary and n is
nullable. `generate_fixture.py` regenerates it with the locked PyArrow. It uses
uncompressed pages because the reader's borrowed path rejects compression.
Real queries test a predicate outside the output, a borrow miss after a
borrowable column, nullable hydration, aliases, overflow and empty-stream EOF.
The large budget guard also exercises independent column offsets and an empty
first CPU turn followed by a selected tail.

The materialized long-query operator has no algorithm change in this trial.
Its concurrent short scalar queries use the new reduction; do not call their
latency an inactive-path control. No build, profile or transfer runs
during unprofiled timing. Keep the protected Root runtime/scan/corpus edits intact.

Both hosts pass 73 native checks and 14 focused fatal sanitizer checks. Object
inspection confirms AVX2/NEON, and a native M4 CPU profile samples the actual
file reduction. All 144 screen processes validate. File CPU falls, but M4
throughput stays near parity and saturated tails regress on several shapes.
Keep the implementation staged; the screen does not justify adoption or the
larger acceptance/package matrix. See the
study.
