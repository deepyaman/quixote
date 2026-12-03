# Immutable Parquet page fragments

Prototype one storage change: retain initialized page-prefix bytes in their
original immutable allocation and read the suffix into another allocation.
Keep two byte spans instead of copying the prefix into a larger buffer. Preserve
the 16 KiB lookahead, framing, column-range bounds, exact-read/error contract,
allocation accounting and output leases. Alignment is relative to payload words;
re-read at most one partial word at the boundary. This is not a larger window,
retained buffer cache, mmap policy, executor change or public API.

Existing read-window, smaller-lookahead, page-reuse, page-header and I/O-allocation
studies do not implement segmented page storage. The owning repository has no
open pull requests, and development remains inline on feature/slice1.

## Component plan

1. Extend the existing private page interface in this experiment only:
   `bool PageInput::PrepareFragments(uint8_t value_width)`, with widths 4/8/16,
   and `Page::continuation`. The concatenated spans contain exactly the framed
   payload; both remain immutable until their last consumer releases them.
2. First run `red.toml`: link must fail at the missing method. Then implement
   prefix retention, word-aligned suffix reads and fragment-aware handoff/skip.
3. Qualify literal values, original-prefix identity, partial completions,
   multiple retained pages, small payloads, incomplete headers, malformed ranges,
   invalid widths and real budget exhaustion. Run the same checks natively and
   with fatal sanitizers on Linux/M4, using matching existing engine archives.
4. Only a useful mechanism result warrants adapting ColumnReader and the scan
   path. This component alone establishes no query speed, public API, codec or
   whole-engine qualification. Do not construct a full package/build matrix.

Keep source, commands, focused results and required images in a small verified
capsule. Remove temporary sidecars/tools after capture. Preserve all original
engine sources, archives, controls and pre-existing owning edits.

## Component result

All 12 native and 12 fatal ASan/UBSan checks pass on Linux and M4. The expected
missing-method link failure precedes implementation on both hosts. A Linux
copy mutation preserves values but fails the prefix-identity check; its exact
source/image is retained. M4 loading identifies the qualified LLVM 21 sanitizer.
Original engine inputs remain unchanged.

The component is not wired into ColumnReader. First measure the mechanism on
real positional reads: retaining the old prefix can prevent the parent's in-place
buffer reuse, so removing a copy may increase allocation and retained capacity.
A useful result must precede rebuilding the reader and scan against the changed
by-value Page layout. Limit ordinary
borrowed batches to contiguous fragments, and handle selected reads that cross
the boundary. Preserve deferred hydration and all supported encoding/error
contracts before whole-query comparison. Pointer identity proves removal of the
payload-prefix copy in this component; it does not establish query performance.
See the study.

The subsequent [real-read mechanism comparison](mechanism/README.md) rejects
this allocation policy: Linux throughput roughly halves, and payload allocation
traffic rises 5.44x. Keep it out of ColumnReader. Removing a copy needs a bounded
reuse strategy as well as correct immutable spans.
