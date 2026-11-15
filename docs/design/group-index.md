# Group lookup on x86 and Apple Silicon

Quixote copied Arrow's integer hash primitives, not Acero's SwissTable or row
encoder. Its original numeric grouping uses scalar linear probing. Keep the
dense group IDs, keys and accumulators and replace only the private index.

The index stores a seven-bit hash fingerprint beside each uint32 group ID.
Probe aligned groups of 16 control bytes; candidate fingerprints still require
exact key/validity equality. Empty slots use a distinct high-bit marker. Linear
group probing wraps at a power-of-two capacity. No deletion or tombstones are
needed. Keep the existing maximum 50% occupancy for the first implementation.
Allocation and rehashing use the query's PMR resource. Commit an index entry only
after its payload exists; failure leaves the context destructible.

Porting the complete Acero map would bring row encoding, callback and memory
interfaces that this numeric engine does not need. A general third-party map
would add a dependency and a second allocation contract. The small fingerprint
index preserves the current dense payloads and leaves variable-width keys for
the Q1 work that follows.

The dependent PRs separate these components:

1. `src/group_index.{h,cc}` and GroupState integration. Test collision chains,
   wraparound, tag collisions, growth, reuse, exact equality and PMR failures.
   Existing public grouping tests retain null, tuple, merge and lifetime gates.
2. Native SSE2 and AArch64 NEON control-byte matching. Scalar matching remains
   the portable implementation and test oracle. Check every tag, lane and empty
   position, bounded loads, native instruction generation and actual Mac runs.
3. Reusable public-API grouping benchmark and runner recipes. Compare the
   original scalar index and fingerprint variants on cardinality, skew, tuples
   and nulls, including complete grouped queries and context merging. Qualify
   installed Python/C++ artifacts. Keep exact measured images and raw output.
4. Preserve a direct home-slot hit and use SIMD for displaced candidates. IDs
   use zero for empty and ID+1 for occupied slots. With no erasure, an empty home
   cannot hide an equal key later in the probe. Rotate empty-lane selection from
   the home lane, including wraparound. Keep the common GroupState hit small
   enough to inline; collision lookup and insertion use an out-of-line method.

No public API, executor or output-order changes. No new speed claim until native
measurements support it; these grouping checks do not replace the original
Acero/page throughput and mixed-query latency gates.

Control matching uses baseline SSE2 on x86-64 and NEON on AArch64, with bounded
16-byte loads and no optional ISA flags. NEON compares all lanes and reduces
weighted low/high halves to masks; every bit position agrees with the scalar
oracle. The [Arm intrinsic reference](https://arm-software.github.io/acle/neon_intrinsics/advsimd.html)
specifies these baseline operations. Tests also exercise every mask pattern and
unaligned loads, including a final group immediately before a guard page.

## Owning-query measurements

The first fingerprint table and the home-probe revision both pass functional
checks, but neither clears the performance target. Keep the stack in draft.
The original linear table remains the comparison, including cases where it wins.

Median throughput relative to that original, with values above 1 faster:

| Shape | Linux SIMD | M4 SIMD | Linux home | M4 home |
| --- | ---: | ---: | ---: | ---: |
| 1024 groups, one worker | 0.699 | 1.231 | 0.776 | 0.921 |
| 1024 groups, four workers | 0.755 | 1.252 | 0.798 | 0.900 |
| 262144 groups, four workers | 0.782 | 0.889 | 0.787 | 0.870 |
| Skew, four workers | 0.824 | 0.961 | 0.992 | 1.119 |
| Null keys, four workers | 0.832 | 1.166 | 0.779 | 0.996 |
| Two keys, four workers | 0.924 | 1.107 | 1.009 | 0.991 |
| Two nullable keys, four workers | 0.886 | 1.025 | 0.977 | 1.021 |

Each host runs randomized seven-block screens with 1048576 input rows and four
measured queries per process, plus a validated warmup. The initial screen has
147 processes; the home screen retains all four versions in 196 processes.
An ordered-map oracle checks every returned key, sum and count outside timing.
The frontend and compiler optimization flags match across each host's versions.

The initial GCC image outlines FindOne; the home revision removes that call.
The home revision still loses to the original despite removing that call.
Home placement and the smaller hot path changed together, so the screen does
not isolate their individual costs. Profile hashing, key
lookup and merge before the next change, then investigate batching row lookup
as Acero's map does. Scope here is in-memory numeric grouping. The original
Acero/page, mixed-query latency and full Q1 gates remain open.
