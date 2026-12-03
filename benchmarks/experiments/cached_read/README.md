# Bounded cached reads

Staged Linux prototype. The first three-block screen improves mixed-file
throughput 39% plain / 38% TBB over the exact original Quixote image, with lower
CPU. Short-query p99 worsens in every file pair, so this is not adopted. It has
no Apple, installed-package or original Acero/page performance acceptance.
Follow-up latency work is tracked.

The private File interface adds a nonblocking prefix read. Linux uses
preadv2(RWF_NOWAIT); a miss, interruption or unsupported operation leaves the
remaining read for the bounded I/O facility. Real errors still fail the query.
PageInput advances partial prefixes without rereading them. No mapped storage,
signal handler, input cache, new dependency or public API is introduced.

The pipeline owns one 512 KiB read allowance per CPU invocation, shared across
every scan batch in that invocation. Requests consume allowance even on a miss.
The original 32K row bound, page requests, alignment, capacities and ownership
checks remain. I/O finishes pending suffixes after CPU work yields.

Use [the experiment runner](../../../docs/experiments.md) with ignored host paths
and the existing fixed native/sanitizer builds. The pinned input is the agreed
4,194,304-row Parquet file. Preserve the original control; the tested candidate
image is `4bf89166da2ea0986bdb5af6d5219ae9f4254381d36d04202ffd56019ef6c898`.

1. Build red-stage.toml on the exact parent, then qualify red.toml. Both pools
   must fail because the old reader never attempts a cached read.
2. Build stage.toml, then qualify qualify.toml. All private scan implementations
   adopt the shared allowance directly. Qualify probes.toml for the public probe
   and tooling suites, and sanitize.toml with the complete sanitizer toolchain.
3. Check observe-linux.toml. Verbose strace structs are required to retain vector
   lengths with payload strings suppressed. The analyzer rejects abbreviated
   vectors rather than guessing requested bytes.
4. With all own build/profile/archive/transfer handles terminal, run screen.toml
   and report with `--runs`. Original Acero/page gates remain separate.
5. To return to the original engine, qualify restore.toml. It removes both
   patches, rebuilds and requires the original probe bytes and native/public
   checks. The current research snapshot remains on the staged candidate.

The strengthened reader cases cover complete cached reads, seven-byte prefixes,
unavailable bytes, injected I/O failure/drain, an 800 KiB page and two columns
crossing a page boundary. An executor-boundary counter catches resetting the
allowance for each returned scan batch. That initial defect fails on both pools;
the exact failed images/source are recoverable from the quota-red capsule.
quota-red.toml applies only to that preserved earlier prototype.

The corrected version passes 43 native/C checks, public probes and 18 fatal
ASan/UBSan checks. Tooling passes 87 checks, followed by all 11 analyzer checks
after an additional truncated-vector case. Independent observations preserve
512 data transfers / 67,119,168 bytes per execution. One complete process has
151 pread + 912 preadv2 calls versus 1,063 pread calls originally, with identical
201,445,344 transferred bytes, ranges and no errors/short reads.

All 24 screen processes validate, preserving CPU5/I/O3, eight contexts, four
callers, Q128/R1024 MiB and 128 short arrivals during long work.

| Workload | Speed | Faster pairs | CPU | Actual p99 | Scheduled p99 |
| --- | ---: | ---: | ---: | ---: | ---: |
| File, plain | 1.392 | 3/3 | 0.862 | 2.416 | 1.977 |
| File, TBB | 1.380 | 3/3 | 0.539 | 1.865 | 1.838 |
| Memory, plain | 1.012 | 2/3 | 0.991 | 0.908 | 0.934 |
| Memory, TBB | 0.994 | 1/3 | 1.007 | 0.821 | 0.835 |

Speed above one favors the candidate; CPU/p99 below one favor it. These ratios
do not establish a cause for the latency loss. Next inspect invocation duration
and short-query ready/dispatch delay before changing the work/yield policy.
The complete target and both seven-block series remain required.

The study
records capability probes, failures, source/image identities and verified evidence
under `results/quixote-cached-read-20261102`. The original control remains active
beside the candidate; production and Apple are unchanged.
