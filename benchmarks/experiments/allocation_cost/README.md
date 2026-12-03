# Linux CPU attribution

`collect-metadata.toml` builds a caller-allocation probe in the existing
`writer_compose/owning_probe` helper tree. It calibrates thread-local tracking
with concurrent allocations, then checks collected and streamed values and
metadata for one-field and 64-field inputs. The counts cover unaligned C++
`operator new` calls and requested bytes on the caller, not total heap use or
retained memory. `check_collect_metadata.py` requires collection to avoid the
schema allocations that streams still need. Keep the exact parent image when
relinking against another SDK.

`collect-contracts.toml` and `collect-san-contracts.toml` use the complete native
and fatal-sanitizer CTest mappings with bounded image retirement. Set
`collection_build`, `collection_query_sha256`, and the normal host tool paths.
The package recipes qualify actual installed wheels in an isolated uv environment;
they reuse the existing wheel build slot. `collect-short.toml` compares the
prepared short-query parent and candidate with both executors. Its warm serial
calls do not replace the original mixed-arrival latency gates.

Use calibrated per-thread sampling and matching ELF symbols before choosing an
engine change from a CPU profile. The old process timer strongly favored some
workers: five equal 500 ms CPU tasks received 31/30/21/138/29 samples. Registered
per-thread timers give 49 samples to each. A one-busy-worker check missed this.

This workflow uses the existing gperftools/Go pprof installation and shared
[runner](../../../docs/experiments.md). The adapter is a diagnostic preload;
engine sources and binaries stay unchanged. Use it with the qualified engine,
which does not register its own profiler threads. Do not register twice.

## Host configuration

Start from the existing ignored paths file, retaining its explicit shared
build directory. Add `profiler_include`, `profiler_directory`, `profiler_threads`
and `symbol_directory`. Pin `libc_runtime`, `libc_build_id`,
`libc_debug_package`, `libc_debug_deb`, `libc_debug_sha256`,
`libc_debug_relative`, `libc_debug_name` and a known symbol/address pair as
`libc_calibration_symbol` / `libc_calibration_address`. Set
`environment.PPROF_BINARY_PATH` to `symbol_directory`.

## Run

1. `check symbols-linux.toml`, with `--output` equal to `symbol_directory`,
   downloads the pinned debug package into the workspace, checks its hash and
   both ELF build IDs, and copies the runtime with its adjacent GNU debug-link
   companion. The known-address lookup must pass. A debug-only ELF renamed as
   libc is insufficient for pprof's mapping calculation. No system install.
2. `build calibrate-linux.toml` compiles the CPU probe through the shared ccache.
   `qualify calibrate-registered-linux.toml` builds the preload and verifies
   CPU/sample balance for five busy and three sleeping threads, plus argument/
   return forwarding. The signal callback uses static TLS and lock-free atomics.
3. `check calibrate-timers-only-linux.toml` reproduces the missing-registration
   failure at the pinned tool version. `qualify return-fault-linux.toml` proves
   that discarding the user's thread return value fails the forwarding check.
   Retain failures and exact binaries. The global-timer `check` in
   `calibrate-linux.toml` is a separate diagnostic, not a required passing gate.
4. `check profile-linux.toml` preloads the registration adapter plus profiler,
   enables per-thread CPU timers, replays the recorded default memory/file
   commands and validates work/results. Recover the referenced control records
   from evidence when needed. Runtime copies before/after must match the
   symbolization image, and loader diagnostics must identify all preloads.
5. `check resource-linux.toml` runs an independent whole-process GNU time
   diagnostic without the profiler. Its setup/validation and memory scope
   differ from the query interval; it is not an engine memory measurement.
6. `check reads-linux.toml` uses installed strace to count actual positional
   reads on the selected fixture. It compares one/two executions and one/eight
   contexts before the original mixed shape. Each process includes Arrow setup
   and one validation execution: differencing removes that fixed work. Request
   sizes and totals validate independently against earlier direct counters.
   `scripts/io_trace.py PREFIX` consumes the per-thread capture. Use the exact
   recipe format and one `-P FILE` filter, with a completed process receipt and
   every trace file; timestamps, raw arguments and other syscalls are rejected.
   Reported bytes are transfers and the union of returned file ranges, not
   physical disk traffic. Trace overhead invalidates performance/tail comparisons.

Freeze and verify profiles, tool images, sources, package, runtime/symbol files,
commands and failures. Remove temporary extraction and duplicate bootstrap
files afterward; keep the small active profiler adapter and symbol lookup.

The study
records calibration, corrected attribution and limitations. Profile-mode changes
are not speedups. Keep original unprofiled performance evidence and acceptance
gates. The corrected file profile redirects investigation toward read/system
CPU; it does not prove a copy, page-fault, storage or mutex cause.
