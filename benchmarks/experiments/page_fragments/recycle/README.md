# Bounded page-buffer recycling

Retain one spare backing allocation inside the segmented page cursor. Reclaim it
through MutableBuffer::TryReuse, which requires exclusive ownership, the same
active budget and unexported storage. Alternate buffers within a column, clear
the spare at column end, and charge all retained capacity. Do not add a global
cache or retain consumed columns/row groups.

First run the lease/allocator tests against the unchanged fragmented source:
nine pages require ten allocations, and the new bounded-reuse contract must
fail. Then implement spare reuse and qualify exact bytes, partial completion,
retained/exported pages, changing headers, one-byte budget boundaries and end
release, plus all existing component contracts. Both native and fatal sanitizer
checks run on Linux/M4 using the matching existing archives.

The real-read driver and allocation observer are reused unchanged. Preserve the
prior exact original/layout images; compare new contiguous-layout and recycled
fragment paths at fixed work before any ColumnReader port. A successful local
reuse test alone establishes no query throughput, p99 or memory advantage.

## Decision

Keep this prototype out of ColumnReader. Its 27 native and 27 fatal sanitizer
checks pass on Linux/M4, including three allocations for nine pages instead of
ten, retained/exported leases, growing headers and a one-byte budget boundary.
Real-read allocation volume falls substantially versus naive fragmentation but
remains 1.75x the contiguous reader, with the same larger fragmented payload peak.

The 112-process screen retains exact prior controls. Linux gains 20–25% over
naive fragments, but still loses 35–39% throughput against the original reader;
M4 is near parity. Correct bounded recycling does not justify the extra storage
or the larger reader port. See the
study.
