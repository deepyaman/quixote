# Finite scalar completion

This experiment isolates publication of a collected scalar aggregate in the last
data invocation. It uses the normal pipeline without masked/context projection
overlays. Streaming, scans and grouped aggregation retain their completion paths.
The pre-change engine is `177d109`; the
study
records the exact guard-only tree and archived source identities.

1. Export a staged Git tree containing the new query guard and the unmodified
   pipeline to `$work/finite-base-source.tar`. Preserve unrelated checkout edits.
2. `qualify base.toml` reuses the existing native SDK. Plain/TBB guards must fail
   `snapshot.has_value()`, while the public probe still passes. Preserve this
   source archive, images and receipts before changing the pipeline.
3. Stage only the changed `src/pipeline.cc`, then `qualify qualify.toml`.
4. Freeze/prune completed native test images. `qualify sanitize.toml` reuses the
   matching sanitizer configuration with fatal ASan/UBSan.
5. Preserve source, exact images, dependencies and qualification before
   `run screen.toml`. Use the same explicit seed for `report`, which compares
   every variant with the selected original or matched control.
   Confirmation uses `--blocks 7` with two independent seeds; pass the same
   block count and seed when replaying each series.
6. If the completion change passes the performance screen, `check installed.toml`
   runs the existing full package harness. Reuse `$installed_work`, supply the
   qualified alternative TBB library and cap build concurrency in the host file.
   Preserve packages, relocated consumers and logs before pruning temporary
   environments and build output.

Set `normal_control` in the host paths to the selected normal-engine control.
Use `finite-default-control` for the original study and `finite-review-control`
to isolate the later input-release correction. The screen also retains the
original committed-engine image. Both controls use the normal engine.
The projection prototype saved as
`finite-projection-parent` is recovery evidence, not a replacement baseline.
Keep exact held-capacity checks and the original Q512/R1024 saturated boundary.
These comparisons do not replace the original Acero/page acceptance gates.

No build, profiler or transfer may overlap unprofiled timing. Use the same
workspace lock and bounded ccache. A successful publication guard or reduced
task count does not establish a throughput, CPU or latency improvement.
