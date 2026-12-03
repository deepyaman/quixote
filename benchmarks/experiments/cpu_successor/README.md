# Local CPU successors

The shared-dispatch screen
finds extra synchronization work and M4 CPU-only cost from unused I/O capacity.
Test local CPU dispatch after complete callback cleanup, preserving the runtime's
query/context selection and CPU/I/O/physical grants. Main engine source and
defaults remain unchanged while this composition is staged.

The private executor method TrySubmitNext takes a mutable function reference.
Acceptance consumes it without entering it; rejection leaves it intact. The
successor starts on the current worker only after its previous body and captures
are destroyed. Queued work in the plain pool, or queued CPU work in the TBB arena,
prevents this shortcut. TBB's blocking I/O workers remain independent. A native
dispatch executes at most eight callbacks, then yields so another TBB arena can progress.
The runtime requests a successor only at its final CPU retirement transition;
I/O callbacks keep their existing bounded continuation path.

Implementation and checks proceed inline:

1. Register real-backend cleanup, queued-work, runtime and cross-arena guards.
   Add the explicit private interface with inactive backend methods; watch the
   acceptance and runtime-use guards fail before enabling it. Freeze this state.
2. Implement bounded backend dispatch and runtime selection. Forward the method
   through every active wrapper, preserving observations and ownership on refusal.
   Check cleanup before entry, unchanged rejected functions, queued-work order,
   constrained TBB progress, I/O isolation and another arena's progress.
3. Qualify public probes, existing lifetime/failure/cancellation guards, native
   and fatal sanitizer suites on Linux/M4. Freeze/prune images through the shared
   runner. Installed C++/Python packages remain a required gate for the revision.
4. Screen original work, budgets and arrivals against both the exact pre-change
   shared image and previous normal runtime, retaining Acero/page controls.
   A disabled local-dispatch path is diagnostic, not a substitute for those
   preserved controls. Keep CPU, tails and actual memory alongside throughput.

Use the fixed native/sanitizer build trees, Ninja/ccache and mold on Linux.
No build, profile or transfer may overlap unprofiled timing. Keep engine changes
in the staged source and preserve the original Arrow checkout and frozen controls.

## Reproduction

Start from the source frozen with the shared-dispatch screen. The setup recipe
checks all ten affected files before changing the private interface. Supply the
existing host configuration through `--paths`; its build directories and tools
are defined in [the runner documentation](../../../docs/experiments.md).

Run these recipes in order with `scripts/experiment.py` through uv, assigning a
new `--output` directory to every command:

| Command | Recipe | Result |
| --- | --- | --- |
| `build` | `setup.toml` | Register contracts and the inactive private method |
| `qualify` | `red.toml` | Four deliberate failures; queue/arena controls pass |
| `build` | `stage.toml` | Enable bounded backend and runtime dispatch |
| `qualify` | `qualify.toml` | Nine contracts and both public probe modes |
| `qualify` | `contracts.toml` | Existing read, cleanup and writer checks |
| `build` | `configure-native.toml` | Enable diagnostic trace checks |
| `ctest` | `all-native.toml` | Build, test, freeze and prune each native target |
| `build` | `configure-sanitize.toml` | Configure the existing sanitizer tree |
| `ctest` | `all-sanitize.toml` | Run the fatal ASan/UBSan suite with bounded links |

`backends.toml` records an intermediate check: apply only the `src/thread_pool.cc`
and `src/tbb/executor.cc` portions of `stage.patch` to the inactive state. Backend
contracts then pass while the runtime-use checks still fail. Apply the remaining
runtime hunk before the complete qualification.

`QUIXOTE_RESEARCH_CPU_NEXT=0` disables runtime requests for local successors in
this staged source. It is an experimental control. Native query images are built
with tracing off and preserved before the diagnostic trace configuration.
Installed-package qualification and performance acceptance remain separate gates.

## Corrected diagnostics and measurement

The original recipes above reproduce a3818a4. Its worker spans ended before
native settlement, and Chrome trace timestamps lost precision. Apply the
following sequence afterwards; the observation patch registers the additional
guards without changing the original recipe inputs.

1. `build trace-setup.toml`, then `qualify trace-red.toml`, demonstrates both
   backend span failures and rounded nested timestamps. Preserve the red images.
2. `build trace-stage.toml`, then `qualify trace-qualify.toml`, retains the final
   worker scope through settlement and writes exact nanosecond timestamps as
   decimal microseconds. The containment check parses those decimals exactly.
3. `check installed.toml` qualifies SDKs, relocated consumers and isolated wheels.
   Freeze the artifacts and remove the temporary installation workspace.
4. `qualify probe.toml` explicitly disables task tracing. Preserve its executable
   as `cpu-next-probe` before changing build flags. Bind `next_sha256` to that
   image, `shared_sha256` to `cpu-successor-control`, and retain the previous
   `dispatch_control_sha256` for `read-handoff-control` in the host configuration.
5. `check loader.toml` verifies actual loaded libraries outside timing.
6. `run memory-screen.toml` and `run file-screen.toml` retain both predecessors,
   disabled local dispatch, and the Acero controls. Replay against each applicable
   plain/TBB predecessor using `report --baseline`. These three-block screens
   do not replace the original isolated controls or independent confirmations.

The diagnostic corrections and paired screen
record qualifications, adverse results and remaining acceptance work.
