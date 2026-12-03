# Count and fused finite-table projection experiment

This optional physical operator handles the same required-int64 literal
comparison and column-plus-column addition as `context_projection`. It is not
part of the default core. Nullable/general expressions, scalar reductions,
Parquet and streaming retain their existing paths.

The operator and contract tests start from the fixed-range Quixote `9c6b72d`
component. Keeping them separate preserves the dynamic-window experiment and
isolates dataflow from scheduling. Borrowed table ownership, nonblocking
construction, fixed ranges, 64K-row invocations, ordered results and
exception/drain boundaries remain in place.

`CountInt64` counts matches with vector accumulators, without packing masks.
`FilterAddInt64` then repeats the predicate while adding and compacting directly
into exact-sized immutable output. Predicate values can supply either arithmetic
operand. AVX2 and NEON bodies handle four output rows at a time; sparse final
stores copy only the remaining selected prefix. Inputs may alias and be
unaligned. Output cannot alias input or exceed its declared capacity.

Contexts retain batch descriptors, not masks or mutable value scratch. Chunk
descriptors hold counts for the second pass. This removes the first variant's
scratch allocation and result copy but compares the predicate again. Neither
fewer intermediates nor SIMD code generation establishes a speedup.

## Reproduce

Restore the historical source and recipes from the
count/fuse study
with the qualified SDK wrapper. Do not copy unaccepted runtime/scan edits.
That snapshot applies `masked_projection/integration.toml`, then
`context_projection/integration.toml`, then this directory's `integration.toml`
once each, in that order. The fused integration adds kernels/tests and routes
eligible finite collection to the new operator. `route.toml` is only for a
snapshot where the first kernel patch is already applied.

The current context rebase applies mask/context patches together. Do not run
the historical sequence with the new recipes. This rejected fused operator has
not been qualified on the rebased current core.

Run `qualify` with `qualify.toml`, then `sanitize.toml` using the host's qualified
sanitizer closure. The native suite includes both executors, public query probes,
the existing 200 KiB collect/stream guard, foreign-owner lifetimes, initialization
failure/cancellation, independent offsets and output across several windows.
The new component's failing ownership budget is 16 KiB: its pointer bindings and
chunk descriptors alone exceed that budget. The unchanged context component
retains its separate 32 KiB failure guard.

`kernel-check.toml` compares counts and output with independent expected values
at guarded boundaries, including signed extrema, wrapping sums, all input-alias
combinations and every sixteen-row selection pattern. Output ends at the exact
selected-capacity boundary. `capacity-red.toml` applies to the preserved unbounded
SIMD stores; `count-red.toml` applies to the preserved missing-count stub.
`kernel-red.toml` applies only to the initial scratch variant's stub. These red
recipes require their matching frozen source/images, not the current kernels.
`inspect-linux.toml` and `inspect-apple.toml` record object disassembly; they
supplement behavioral checks and do not establish a speedup.

Freeze and prune qualification images, and finish all builds, profiles and
transfers before running `count-screen.toml`. Its `control` is the exact
fixed-range borrowed-input probe, `scratch` is the exact rejected `5ceb430`
probe, and `candidate` is the current count/fuse operator. Resources, arrivals,
work and exact held-output capacities remain matched. A favorable three-block
screen does not replace the original-Acero series or installed qualification.

The initial scratch/copy implementation is preserved at `5ceb430`. Its
`screen.toml` validates all 108 processes, but every memory-throughput pair loses
to the fixed-range parent on both hosts. Replay it with that revision's recipe
and frozen images. The current operator is a separate dataflow trial; the
default core remains unchanged.

The direct count/fuse screen also rejects promotion: all 162 processes validate,
but every memory-throughput median loses to the original masked parent. It
improves the scratch variant in most multi-worker cases, which does not establish
an improvement over the working control. Linux CPU profiles retain most samples
in count and fused-output kernels. Keep the masked dataflow for the next trial;
neither this screen nor the profiles close the original performance gate.
