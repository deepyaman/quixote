# Bounded Linux asynchronous reads

Actual io_uring reads, completions and cancellation work on the qualified Linux
host. The warmed request replay does not justify an engine backend change.
The current engine and its dependencies remain unchanged. This experiment uses
liburing only in the ignored research workspace.

The probe uses liburing 2.15, commit
`d41bf9220ec39277ff235379e9089d9e0fd6c2a5`. fetch.toml and liburing.sha256 pin
the upstream source and transport hash. The native PIC archive uses GCC, ccache
and -O2. Sanitizers rebuild both the library and probe with the same qualified
GCC runtime. No library is installed globally or linked into Quixote.

Use [the shared runner](../../../docs/experiments.md) with the existing paths
configuration and workspace lock. All checks use uv for Python.

1. Build fetch.toml and library.toml, then qualify probe.toml.
2. Check export.toml. It exports the preserved original-reader syscall capture
   as offset/length TSV. Restore that capture from its earlier qualification
   capsule when needed. Duplicates and order within each thread file remain;
   no cross-thread temporal order is inferred.
3. Qualify sanitize.toml. It includes real completion contracts and every replay
   case with byte validation. Timing from sanitizer output is not evidence.
4. Preserve the sanitizer configuration/archive, then build library.toml again
   to restore native dependency state. The native archive reproduces exactly.
5. Check mechanism.toml only after all own builds, profiles, transfers and
   archives have finished, then check summary.toml. This is an in-process read
   mechanism measurement, not a mixed-query or resource acceptance workload.
6. Check tools.toml for the current repository's tooling suite. The separate
   export-contracts.toml works on Linux and Apple using the existing interpreter.

The completion tests use real file descriptors and buffers. They compare every
returned byte against independent pread data, wrap the rings repeatedly, test
short reads and EOF, and observe negative EBADF completions. A blocked pipe
forces a later file request to complete first. A second blocked read is cancelled
and both read/cancel completions are drained. Request identities are checked;
buffers outlive accepted work through exceptional exits. Native and fatal
ASan/UBSan checks pass. The actual ring syscalls are retained separately.

The request exporter first fails its new positive contract on the old CLI.
All 93 current tooling tests now pass on Linux. The 16 I/O trace/export checks
also pass on Apple Silicon with matching source hashes. These are parser/tool
checks on Apple, not an Apple asynchronous file backend or engine speed claim.

The replay contains 1,063 observed reads / 201,445,344 bytes per iteration,
including validation and Arrow setup, rather than just one engine execution.
One producer submits bounded batches and drains them before reuse. Ring setup,
allocation, buffer first touch, file warming and byte validation stay outside
the interval. Each case then runs 50 iterations. A fixed shuffle gives three
blocks of both modes at depths 1, 3 and 8: 18 samples in one process.

| Depth | Ring / pread speed | Process CPU ratio | Requested scratch bytes |
| --- | ---: | ---: | ---: |
| 1 | 1.016 | 0.985 | 2,097,474 |
| 3 | 0.940 | 1.064 | 6,292,422 |
| 8 | 1.004 | 0.996 | 16,779,792 |

Speed above one and CPU below one favor ring reads. Depth 3 loses every pair;
the other depths have reversals. Process CPU is not proof of total kernel-worker
cost. Scratch figures are requested buffer capacities, not process peak memory.
All cases also hold an unbudgeted 100,713,895-byte reference file image. This
isolates a warmed, reused-buffer mechanism; it excludes runtime handoffs, first
faults, query admission, mixed-query tails and cold storage. It establishes no
query throughput, memory, Apple or Acero/page performance gate.

The measured probe is
`10f9b11b909705f9790deb33587783af5d04a7f9ed36a33617e020bba4ab0af5`;
the native static dependency is
`1e3896947dbcaa6fc43093de28860fd109a5327e0a1a990aa1379bdcaf7b49b1`.
The study
and `results/quixote-uring-reads-20261102` retain sources, exact images, dependency
configuration, raw samples, read requests, failed export test and qualification.
No asynchronous engine API or default is introduced.
