# Demand-read allocation placement

Rejected Linux experiment. Moving page-input allocation, exclusive reuse and
prefix copying onto the accepted I/O task does not improve the original mixed
file workload. The default reader is restored; no Apple or package speed claim.

The patch changes only private PageInput preparation/materialization. Read ranges,
capacities, 64-byte alignment, cursor layout, CPU quanta and scheduler stay fixed.
Admission reservations remain active; real storage is charged before allocation
on the I/O worker. Framing, decode and operators remain on CPU workers.

Use `scripts/experiment.py` and an ignored host paths file as described in
[the runner documentation](../../../docs/experiments.md). Reuse existing builds
and ccache. The source must match the pinned parent hashes checked by stage.toml.

1. Before staging, build contract.toml into
   `$work/io-allocation-red-linux/build`, then check red.toml with fresh output.
   It requires the parent's real `CPU preparation allocated read storage` failure.
2. Build stage.toml, then qualify qualify.toml. The latter rebuilds all native
   dependents, the literal-page test and the public query-probe checks.
3. Qualify sanitize.toml with the host's complete sanitizer toolchain. Check
   observe-linux.toml for equal source reads and independent strace counts.
4. After all build/profile/archive/transfer processes finish, run screen.toml.
   Report it with `--runs` pointing to the recorded run directory. This is a
   three-block screen; original Acero/page acceptance gates still apply.
5. Qualify restore.toml to reverse the patch, rebuild, compare the probe with
   the frozen original and check native/C/public consumers again.

The literal fixture checks both complete 160,000-byte page payloads after
cursor/file destruction, prefix preservation, full-capacity charging, export
and drain. A single-worker executor materializes the destination. A 16,383-byte
budget accepts CPU preparation but fails the initial 16 KiB I/O allocation.
The parent fails before submission, so the test distinguishes the two policies.

Linux passes 43 native/C checks, public probes, 18 fatal sanitizer checks and the
literal contract under native and sanitizer builds. Independent traces match:
512 data reads / 67,119,168 bytes per execution, with equal request sizes.
All 24 timed processes validate with the original mixed-query resource limits
and 128 short arrivals during long work.

| Workload | Speed | Faster pairs | CPU | Actual p99 | Scheduled p99 |
| --- | ---: | ---: | ---: | ---: | ---: |
| File, plain | 0.947 | 1/3 | 0.996 | 1.017 | 0.974 |
| File, TBB | 0.970 | 1/3 | 1.027 | 0.877 | 0.896 |
| Memory, plain | 0.990 | 1/3 | 1.013 | 1.069 | 1.046 |
| Memory, TBB | 0.991 | 1/3 | 1.008 | 0.944 | 0.955 |

Speed above one favors the candidate; CPU/p99 below one favor it. These paired
medians establish no gain or cause for the differences. The original source
hashes and probe reproduce exactly after restoration, with fresh native/public
checks. Only the experiment and evidence remain.

The study
records hashes, limitations and verified capsules under
`results/quixote-io-allocation-20261102`. No production dependency is added.
