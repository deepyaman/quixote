# Fragmented-page read mechanism

Compare the untouched page-input source, the new layout in contiguous mode and
the fragmented path. Read the agreed file's x/y chunks with actual positional
reads; use Linux's available-read syscall with blocking fallback and ordinary
pread on M4. Validate every value independently of framing before timing.
Keep total scans fixed with one/four worker threads. This isolates page storage;
it has no query operators, admission, async handoff or short-query workload.

Timing images have no allocation observer. Separate observed images change only
the payload allocator argument, using the same upstream system resource. Count
successful requested payload bytes and their active lifetime, excluding page
descriptors, metadata, allocator rounding/caches and process memory. Calibrate
real 64 KiB buffers, aliases, transient overlap and concurrent allocation before
using those numbers. Observer durations are not speed evidence.

Use the existing shared runner, current workspace, Ninja/ccache, Linux mold and
matching native/sanitizer archives. Small native/sanitizer and real-file checks
precede a fixed three-variant screen. Retain original/layout controls and adverse
results; only a useful mechanism result warrants the larger reader integration.
Do not construct another full engine or package matrix.

## Decision

Reject the current allocation policy before the ColumnReader port. All 13 native
and 13 fatal sanitizer checks pass per host, but the 84-process real-read screen
shows roughly half the Linux throughput and twice the CPU. M4's one-worker
gain does not carry to four workers. The observer records four times as many
payload allocations, 5.44x cumulative allocated bytes and a 66% larger
single-worker payload peak. The original reader reuses backing storage that
this prototype keeps immutable while allocating each new tail.

Retain the component as an experiment. Any further segmented reader must first
show bounded backing-buffer reuse without mutating retained pages or increasing
unaccounted storage. No engine source, default, package or acceptance gate changes.
See the study.
