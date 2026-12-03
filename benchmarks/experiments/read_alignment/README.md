# Read destination alignment

Two experiments use the real positional-read path and ordinary query budgets.
Neither is accepted for production.

The full scheme shifts the destination by its file offset within a 4096-byte
block, using existing allocation capacity and reducing only speculative
look-ahead. Mandatory/tail reads keep their full span. The same image runs with
64- or 4096-byte allocation alignment, isolating that choice from padding.
The allocation-only scheme restores the original cursor, spans and private
layout and changes only the allocation alignment argument to 4096.

The study
records Linux controls, all adverse results and the decision to retire both.
The M4 baseline was inspected but not modified; its OS pages are 16 KiB, so
the experimental 4 KiB block is not described as its physical page size.

Use the existing [runner](../../../docs/experiments.md) and ignored host paths:

1. `build stage.toml` checks the exact parent hashes and applies the full patch
   with zero fuzz. `qualify qualify.toml` rebuilds private-header dependents and
   runs native/public probes. `check matched.toml` checks its 64-byte mode.
2. `qualify contract.toml` checks actual pread destinations, two literal page
   payloads, retained aliases and full-capacity handoff at an exact budget.
   `qualify sanitize.toml` rebuilds matching instrumented archives before
   checking the reader/query/cancellation cases and both literal modes.
3. `check observe-linux.toml` independently verifies real values, data operations
   and syscall bytes with the maintained wrappers and read-trace analyzer.
   Run `screen.toml` and report with both original/matched baselines. Keep short
   arrivals/tails and both independent orderings; these screens are not acceptance.
4. After verified capture, reverse `integration.patch` to remove the full scheme.
   `build allocation-stage.toml` applies the one-line alternative; qualify it
   with `qualify.toml` and `allocation-contract.toml`. The literal test's
   `allocation` mode requires allocation alignment instead of file congruence.
   It deliberately fails the still-padded image in `allocation-red.toml`.
5. `allocation-screen.toml` compares the one-line image, exact original and saved
   full-scheme control. Recover the latter at `read-alignment-congruent-control`
   from frozen evidence when needed. Finish with `qualify restore.toml`.

The sanitizer archives from the padded private layout cannot be linked into
current-header sidecars after reverting it. Rebuild with CMake or clean retired
outputs after freezing. Prune qualification images after verified capture; keep
the fixed configurations, source and shared ccache. No new full build tree.
`clean-retired.toml` removes retired sanitizer outputs after their images are
frozen, preserving the configuration for a fresh build with the current headers.
