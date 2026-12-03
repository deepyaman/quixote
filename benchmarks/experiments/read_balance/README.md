# CPU/I/O balance after fused reduction

The fused scalar reduction lowers file CPU but leaves M4 throughput near parity.
Its native profile spends more CPU in positional reads than in the new kernel.
Test whether the fixed five-CPU/three-I/O split limits throughput before changing
read windows, borrowing workers or adding a shared scheduling facility.

Use the exact qualified fused image. Keep eight physical workers, eight contexts,
the original 242/744-query cases, Q512/R1024 saturated boundary, four concurrent
callers and original short-query arrivals. Compare CPU5/IO3 with CPU4/IO4,
CPU3/IO5 and CPU2/IO6 on the plain pool. These are diagnostic resource choices,
not a new default, an Acero comparison or acceptance evidence.

1. Run `geometry.toml` on Linux/M4. The existing diagnostic File/Executor wrappers
   record actual requested data bytes, request sizes and thread/task geometry at
   CPU5/IO3 and CPU3/IO5. Validate scalar output, completion and drained storage.
   Observer durations are not throughput measurements or blocked-time evidence.
2. Finish all captures/transfers before `screen.toml`. Three paired blocks use
   the unchanged image without observers. Retain absolute CPU, throughput and
   actual/scheduled tails, including adverse pairs. Replay with the shared runner.
3. Use the screen to choose the next engine investigation. A different useful
   split motivates examining worker role coordination; no gain rules out this
   simple explanation. It does not by itself establish a scheduler root cause.
   Keep original resources and controls for subsequent acceptance.
4. Freeze exact images, recipes/configurations, commands and raw captures into
   verified evidence. Prune duplicate transports and launch images. Update the
   development status; the full goal remains active.

No engine rebuild, dependency, public option or reservation change is needed.
Larger-window, allocator-retention and borrowed-continuation trials already have
adverse results; this isolates a different question at the existing read size.

Both hosts validate all 36 screen processes. M4 CPU2/IO6 wins every throughput
pair, with medians +11% isolated, +25% mixed and +15% saturated. Linux loses all
throughput pairs at every alternative split. A separate nine-process M4
`isolated-boundary.toml` check gives CPU1/IO7 +19% speed / -28% CPU against 5/3.
These results motivate a bounded completion-continuation experiment with the
current kernels and queues. Preserve actual CPU/I/O limits and queued controls;
no default or original acceptance gate changes. See the
study.
