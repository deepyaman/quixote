# Parquet byte-transfer control

This experiment compares positional reads with copies from an owned immutable
fixture snapshot at the private LocalFile boundary. It keeps page requests,
query-owned destinations, kernels and scheduling policy unchanged. Faster reads
can still change the number of resumed invocations; whole-query differences
are not a measurement of syscall overhead alone.

Both enabled modes retain the complete snapshot outside query accounting.
For the agreed fixture that is 100,713,895 additional owned bytes. This is a
mechanism control, not a production cache or memory improvement. The actual
file must remain unchanged. Only the exact configured path is intercepted;
other files use ordinary reads. Mode and path stay fixed for each process.
The snapshot is initialized during the probe's untimed validation query.

Use the existing [runner](../../../docs/experiments.md) and ignored host paths:

1. `qualify contract.toml` checks literal bytes, snapshot ownership, bounds and
   inode matching. `qualify sanitize.toml` checks that helper with fatal GCC
   ASan/UBSan. These are helper checks, not enabled-engine sanitizer qualification.
2. `qualify integration.toml` preserves the clean staging reader, copies this
   experiment to staging and applies the patch with zero fuzz. It rebuilds the
   existing native configuration and runs native/public probes with no mode set.
3. `check observe-linux.toml` verifies both enabled paths on real query results.
   Independent syscall counts distinguish reads from copies; existing source
   wrappers check that both still transfer 512 data ranges / 67,119,168 bytes.
4. `check facts-linux.toml` records images, actual loaded SDK libraries and
   runtime hashes. Then `run screen.toml` and `report screen.toml` compare the
   matched modes and the unchanged original image, with both executors and a
   memory-source negative control. Keep both control comparisons and tails.
5. After unprofiled work has finished, `check profile-linux.toml` uses calibrated
   registered per-thread sampling and an independent GNU time diagnostic.
   Whole-process resource counters include setup; profiles cover the query window.

Freeze exact sources, tested/measured images, commands, raw evidence and failures
before restoring staging with `qualify restore.toml`. The frozen measurement
image capsule preserves the diagnostic probe. Prune duplicate qualification
images only after verified capture. No new full build tree or dependency.

The study
records the Linux-only result and limitations. Its three-block screen does not
replace the Acero/page performance gates or qualify a production policy.
