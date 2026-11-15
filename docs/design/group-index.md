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

Implement and review a dependent stack:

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
