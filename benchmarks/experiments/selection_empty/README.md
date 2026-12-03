# Empty four-row selection groups

Rejected trial from production parent `8fa7f165ca892b5dce7d28303ada599d8b0c967c`.
`integration.patch` skips compaction for an empty group in the existing AVX2
and NEON selectors. It changes no public contract, allocation, scheduling,
generic predicate or tail handling. Isolated memory gains are only 1–3%; Linux
mixed-file plain loses all three throughput pairs (.922 speed, 1.085 CPU versus
the exact default). Several mixed-query tails also regress. Keep it experimental.

The existing query tests cover every eight-row selection pattern, signed
less/equality, nulls, independent offsets, unaligned input, exact tails and
selection scratch reused across empty/sparse batches. Both parent suites and
public probes pass before editing. The candidate passes 43 native/C checks,
public probes and 15 fatal ASan/UBSan checks on each of Linux and M4. Object
disassembly confirms that zero masks bypass table reads and index stores.

Use the [shared runner](../../../docs/experiments.md) with existing qualified
native/sanitizer configurations and an ignored host paths file:

1. Start from the clean parent in the reused staging tree, preserving frozen
   default/original controls. Copy this directory into that tree.
2. `check baseline.toml` runs the parent query and public-probe contracts.
3. `build integration.toml` applies the two-line patch. Reuse
   `page_header/qualify.toml` for native/C and public checks; run
   `qualify sanitize.toml` for the relevant fatal sanitizer checks and
   `check page_header/loader.toml` for actual native library loading.
4. Reuse `finite_completion/screen.toml` unchanged with seed `202611020201`.
   Bind `normal_control` to the exact current default; keep the older
   `work/committed-root-query_probe` control and the candidate at
   `native_build/query_probe`. Do not build, profile or transfer during timing.
5. Preserve adverse results. A useful screen needs independent seven-block,
   original Acero/page and installed-consumer qualification. A miss stays
   experimental: `build restore.toml` reverses only this patch.
6. Freeze/verify before pruning completed test images and duplicate transports.

The study
owns exact images, results and disposition. Fewer stores and generated branches
alone establish no performance or memory saving.
