"""Run the TPC-H comparison across engines and thread counts.

Usage:
  uv run --no-sync python benchmarks/tpch/suite.py \\
    --data-dir build/tpch-data/sf100 --out-dir build/tpch-results/sf100 \\
    --engines quixote,duckdb,acero,datafusion --threads 64,32,16,8,4,2,1 --runs 3

Each (thread count, engine) pair runs in a fresh process and writes
`<engine>-<threads>t.json` in the harness report format. On Linux with
`numactl`, `--pin physical` (the default there) binds each run to the first N
physical cores of `--numa-node` and to that node's memory, so N threads means N
cores. `suite.json` records the commands, source revision, host and the load
average around every run. Rerunning with the same output directory skips
completed runs.

Quixote runs through `eval.py` in the project environment, so build and install
the package first (see docs/development.md). The other engines run as uv
scripts with pinned versions.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from benchmarks.tpch import harness

ENGINES = ("quixote", "duckdb", "acero", "datafusion")
SYSFS = Path("/sys/devices/system")


def _cpu_list(text: str) -> list[int]:
    cpus: list[int] = []
    for part in text.strip().split(","):
        if "-" in part:
            lo, hi = part.split("-")
            cpus.extend(range(int(lo), int(hi) + 1))
        elif part:
            cpus.append(int(part))
    return cpus


def physical_cores(node: int) -> list[int]:
    """One logical CPU per physical core on a NUMA node, in CPU order."""
    cores = []
    for cpu in _cpu_list((SYSFS / "node" / f"node{node}" / "cpulist").read_text()):
        siblings = _cpu_list((SYSFS / "cpu" / f"cpu{cpu}" / "topology" / "thread_siblings_list").read_text())
        if cpu == min(siblings):
            cores.append(cpu)
    return cores


def _shown(path: Path) -> str:
    """A path relative to the checkout when inside it, so records hold no home directory."""
    path = path.resolve()
    return str(path.relative_to(REPO_ROOT)) if path.is_relative_to(REPO_ROOT) else str(path)


def engine_command(engine: str, args: argparse.Namespace, threads: int, out: Path) -> tuple[list[str], dict]:
    data = _shown(args.data_dir)
    common = ["--data-dir", data, "--threads", str(threads), "--runs", str(args.runs), "--out", _shown(out)]
    env: dict[str, str] = {}
    if engine == "quixote":
        cmd = [
            "uv", "run", "--no-sync", "python", "benchmarks/tpch/eval.py",
            "--data-dir", data, "--mode", "benchmark", "--require-all",
            "--threads", str(threads), "--io-threads", str(args.io_threads), "--runs", str(args.runs),
            "--memory-limit", args.memory_limit, "--query-memory-limit", args.query_memory_limit,
            "--build-dir", _shown(args.build_dir), "--json-out", _shown(out),
        ]
    elif engine == "duckdb":
        cmd = ["uv", "run", "--no-project", "benchmarks/tpch/bench_duckdb.py", *common]
    elif engine == "acero":
        cmd = ["uv", "run", "--no-project", "benchmarks/tpch/bench_acero.py", *common]
    elif engine == "datafusion":
        cmd = ["uv", "run", "--no-project", "benchmarks/tpch/bench_datafusion.py", *common]
        env["TOKIO_WORKER_THREADS"] = str(threads)
    else:
        raise ValueError(f"unknown engine {engine}")
    return cmd, env


def normalize_quixote(out: Path, args: argparse.Namespace, cpus: int | None) -> None:
    """Add the harness report fields to eval.py's output, keeping its own fields."""
    report = json.loads(out.read_text())
    import quixote

    report.update(
        engine="quixote",
        version=quixote.__version__,
        runs=args.runs,
        host={**harness.host_info(), **({"visible_cpus": cpus} if cpus else {})},
        total_median_ms=round(sum(q["median_ms"] for q in report["queries"]), 3),
        settings={
            "io_threads": args.io_threads,
            "memory_limit": args.memory_limit,
            "query_memory_limit": args.query_memory_limit,
        },
    )
    out.write_text(json.dumps(report, indent=2) + "\n")


def default_build_dir() -> Path:
    """The build tree of `uv pip install .` (build/wheel/<tag>) when there is exactly one."""
    wheel_builds = sorted(p.parent for p in (REPO_ROOT / "build" / "wheel").glob("*/CMakeCache.txt"))
    return wheel_builds[0] if len(wheel_builds) == 1 else REPO_ROOT / "build" / "dev"


def source_revision() -> dict:
    def git(*cmd: str) -> str:
        return subprocess.run(["git", *cmd], cwd=REPO_ROOT, capture_output=True, text=True, check=True).stdout.strip()

    return {"commit": git("rev-parse", "HEAD"), "dirty": bool(git("status", "--porcelain", "--untracked-files=no"))}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data-dir", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--engines", default=",".join(ENGINES))
    parser.add_argument("--threads", default="8", help="Comma-separated thread counts, run in this order")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--io-threads", type=int, default=8, help="Quixote I/O threads")
    parser.add_argument("--memory-limit", default="16 GiB", help="Quixote runtime memory limit")
    parser.add_argument("--query-memory-limit", default="8 GiB", help="Quixote per-query budget")
    parser.add_argument("--build-dir", type=Path, default=None,
                        help="Quixote build tree for eval.py's SIMD audit (default: the package build "
                             "under build/wheel, else build/dev)")
    has_numactl = sys.platform == "linux" and shutil.which("numactl") is not None
    parser.add_argument("--pin", choices=("physical", "none"), default="physical" if has_numactl else "none")
    parser.add_argument("--numa-node", type=int, default=0)
    args = parser.parse_args()

    args.data_dir = args.data_dir.resolve()
    if args.build_dir is None:
        args.build_dir = default_build_dir()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    engines = [e.strip() for e in args.engines.split(",") if e.strip()]
    thread_counts = [int(t) for t in args.threads.split(",") if t.strip()]
    cores = physical_cores(args.numa_node) if args.pin == "physical" else []
    if cores and max(thread_counts) > len(cores):
        parser.error(f"NUMA node {args.numa_node} has {len(cores)} physical cores")

    manifest_path = args.out_dir / "suite.json"
    manifest = json.loads(manifest_path.read_text()) if manifest_path.exists() else {"runs": []}
    manifest.update(
        data_scale=harness.load_manifest(args.data_dir)["scale"],
        source=source_revision(),
        host=harness.host_info(),
        pin=args.pin,
        numa_node=args.numa_node if args.pin == "physical" else None,
        timed_runs=args.runs,
    )

    for threads in thread_counts:
        for engine in engines:
            out = args.out_dir / f"{engine}-{threads}t.json"
            if out.exists():
                print(f"skip {out.name} (exists)", flush=True)
                continue
            cmd, extra_env = engine_command(engine, args, threads, out)
            pinned = cores[:threads] if args.pin == "physical" else []
            if pinned:
                cpus = ",".join(str(c) for c in pinned)
                cmd = ["numactl", f"--physcpubind={cpus}", f"--membind={args.numa_node}", *cmd]
            print(f"== {engine} {threads}t: {' '.join(cmd)}", flush=True)
            load_before = os.getloadavg()
            started = time.time()
            subprocess.run(cmd, cwd=REPO_ROOT, env={**os.environ, **extra_env}, check=True)
            if engine == "quixote":
                normalize_quixote(out, args, len(pinned) or None)
            manifest["runs"].append(
                {
                    "engine": engine,
                    "threads": threads,
                    "command": cmd,
                    "env": extra_env,
                    "cpus": pinned,
                    "result": out.name,
                    "wall_s": round(time.time() - started, 1),
                    "loadavg_before": [round(x, 2) for x in load_before],
                    "loadavg_after": [round(x, 2) for x in os.getloadavg()],
                }
            )
            tmp = manifest_path.with_suffix(".json.tmp")
            tmp.write_text(json.dumps(manifest, indent=2) + "\n")
            tmp.replace(manifest_path)


if __name__ == "__main__":
    main()
