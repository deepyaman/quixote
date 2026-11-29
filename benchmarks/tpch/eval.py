"""Run the Quixote TPC-H correctness, performance, and SIMD eval suite.

Usage:
  uv run --no-sync python benchmarks/tpch/eval.py \\
    --data-dir build/tpch-data/sf0.01 --mode correctness --build-dir build/dev
  uv run --no-sync python benchmarks/tpch/eval.py \\
    --data-dir build/tpch-data/sf0.1 --mode benchmark --runs 5 --threads 4 --build-dir build/dev
"""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import hashlib
import json
from pathlib import Path
import statistics
import sys
import time

import pyarrow as pa
import pyarrow.parquet as pq

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

import quixote as qe
from benchmarks.tpch.compare import compare_tables
from benchmarks.tpch.queries import TPCH_QUERIES
from benchmarks.tpch.simd_audit import audit_build_simd
from benchmarks.tpch.spec import TPCH_SPECS


@dataclass
class QueryEvalRecord:
    query: str
    status: str  # "pass" | "fail" | "unimplemented"
    rows: int | None = None
    median_ms: float | None = None
    min_ms: float | None = None
    cpu_ms: float | None = None
    duckdb_ms: float | None = None
    duckdb_threads: int | None = None
    ratio_vs_duckdb: float | None = None
    error: str | None = None


def _sha256_file(path: Path) -> str:
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def verify_manifest(data_dir: Path) -> dict:
    manifest_path = data_dir / "manifest.json"
    if not manifest_path.exists():
        raise FileNotFoundError(f"missing manifest.json in {data_dir}")
    manifest = json.loads(manifest_path.read_text())
    for name, info in manifest["tables"].items():
        path = data_dir / info["file"]
        if not path.exists():
            raise FileNotFoundError(f"missing table {name}")
        digest = _sha256_file(path)
        if digest != info["sha256"]:
            raise ValueError(f"corrupt table {name}")
    for qname, info in manifest["queries"].items():
        path = data_dir / info["file"]
        if not path.exists():
            raise FileNotFoundError(f"missing reference result {qname}")
        digest = _sha256_file(path)
        if digest != info["sha256"]:
            raise ValueError(f"corrupt reference result {qname}")
    return manifest


class _TrackedGroupedQuery:
    def __init__(self, inner: qe.GroupedQuery, session: _AuditedSession) -> None:
        self._inner = inner
        self._session = session

    def agg(self, *expressions) -> _TrackedQuery:
        return _TrackedQuery(self._inner.agg(*expressions), self._session)


class _TrackedQuery:
    """Preserves provenance from an _AuditedSession.scan_parquet() call through query transforms."""

    def __init__(self, inner: qe.Query, session: _AuditedSession) -> None:
        self._inner = inner
        self._session = session

    @property
    def schema(self):
        return self._inner.schema

    def filter(self, predicate) -> _TrackedQuery:
        return _TrackedQuery(self._inner.filter(predicate), self._session)

    def select(self, *expressions) -> _TrackedQuery:
        return _TrackedQuery(self._inner.select(*expressions), self._session)

    def group_by(self, *keys) -> _TrackedGroupedQuery:
        return _TrackedGroupedQuery(self._inner.group_by(*keys), self._session)

    def limit(self, n: int) -> _TrackedQuery:
        return _TrackedQuery(self._inner.limit(n), self._session)

    def sort(self, *by, descending=False, nulls_first=False) -> _TrackedQuery:
        return _TrackedQuery(
            self._inner.sort(*by, descending=descending, nulls_first=nulls_first),
            self._session,
        )

    def join(self, other, *args, **kwargs) -> _TrackedQuery:
        if not isinstance(other, _TrackedQuery) or other._session is not self._session:
            raise PermissionError(
                "join right-hand query must originate from the same audited session"
            )
        return _TrackedQuery(self._inner.join(other._inner, *args, **kwargs), self._session)

    def explain(self) -> str:
        return self._inner.explain()


class _AuditedSession:
    """Restricts query builders to scanning verified input tables for the query spec."""

    def __init__(self, inner: qe.Session, allowed_tables: set[Path]) -> None:
        self._inner = inner
        self._allowed = allowed_tables
        self.scanned: list[Path] = []

    def scan_parquet(self, path: str | Path, *, columns=None) -> _TrackedQuery:
        resolved = Path(path).resolve()
        if resolved not in self._allowed:
            raise PermissionError(
                f"disallowed scan path {resolved}; expected one of "
                f"{sorted(p.name for p in self._allowed)} in the verified tables directory"
            )
        self.scanned.append(resolved)
        return _TrackedQuery(self._inner.scan_parquet(resolved, columns=columns), self)

    def from_arrow(self, *_args, **_kwargs):
        raise PermissionError(
            "session.from_arrow() is forbidden in TPC-H eval queries; scan the Parquet tables"
        )


def _execute_query(
    builder,
    tables_dir: Path,
    allowed_tables: tuple[str, ...],
    *,
    cpu_threads: int,
    io_threads: int,
    memory_limit: str,
    query_memory_limit: str,
) -> tuple[pa.Table, float, float]:
    allowed_paths = {(tables_dir / f"{name}.parquet").resolve() for name in allowed_tables}
    with (
        qe.Runtime(
            cpu_threads=cpu_threads,
            io_threads=io_threads,
            memory_limit=memory_limit,
        ) as runtime,
        qe.Session(runtime, query_memory_limit=query_memory_limit) as session,
    ):
        audited = _AuditedSession(session, allowed_paths)
        t0 = time.perf_counter()
        c0 = time.process_time()
        tracked = builder(audited, tables_dir)
        if not isinstance(tracked, _TrackedQuery) or tracked._session is not audited:
            raise PermissionError(
                "query builder must return a query constructed from the audited session's scan_parquet()"
            )
        if not audited.scanned:
            raise PermissionError("query builder did not scan any verified input table")
        inner = tracked._inner
        if not isinstance(inner, qe.Query):
            raise TypeError(f"expected quixote.Query, got {type(inner).__name__}")
        result = inner.collect()
        table = pa.table(result)
        cpu_ms = (time.process_time() - c0) * 1000.0
        wall_ms = (time.perf_counter() - t0) * 1000.0
        del result
        stats = runtime.stats()
        if stats["active_reserved_bytes"] != 0 or stats["working_live_bytes"] != 0:
            raise RuntimeError(
                f"memory accounting leak after collect: active_reserved={stats['active_reserved_bytes']} "
                f"working_live={stats['working_live_bytes']}"
            )
    return table, wall_ms, cpu_ms


def run_eval(
    data_dir: Path,
    *,
    mode: str = "correctness",
    query_ids: list[int] | None = None,
    threads: int = 4,
    io_threads: int = 2,
    runs: int = 3,
    memory_limit: str = "2 GiB",
    query_memory_limit: str = "1 GiB",
    build_dir: Path | None = None,
    skip_hash_check: bool = False,
) -> dict:
    data_dir = data_dir.resolve()
    manifest = (
        json.loads((data_dir / "manifest.json").read_text())
        if skip_hash_check
        else verify_manifest(data_dir)
    )
    tables_dir = data_dir / "tables"
    duckdb_threads = manifest.get("threads")
    selected = query_ids if query_ids is not None else sorted(TPCH_SPECS)

    records: list[QueryEvalRecord] = []
    for qid in selected:
        qname = f"Q{qid:02d}"
        spec = TPCH_SPECS[qid]
        builder = TPCH_QUERIES[qid]
        golden_info = manifest["queries"][qname]
        golden_table = pq.read_table(data_dir / golden_info["file"])
        duckdb_ms = golden_info.get("duckdb_median_ms")

        try:
            table, wall_ms, cpu_ms = _execute_query(
                builder,
                tables_dir,
                spec.tables,
                cpu_threads=threads,
                io_threads=io_threads,
                memory_limit=memory_limit,
                query_memory_limit=query_memory_limit,
            )
            cmp_res = compare_tables(table, golden_table, spec)
            if not cmp_res.ok:
                records.append(
                    QueryEvalRecord(
                        query=qname,
                        status="fail",
                        rows=cmp_res.rows,
                        duckdb_ms=duckdb_ms,
                        duckdb_threads=duckdb_threads,
                        error=cmp_res.error,
                    )
                )
                continue

            if mode == "correctness" and threads > 1:
                table_1t, _, _ = _execute_query(
                    builder,
                    tables_dir,
                    spec.tables,
                    cpu_threads=1,
                    io_threads=1,
                    memory_limit=memory_limit,
                    query_memory_limit=query_memory_limit,
                )
                cmp_1t = compare_tables(table_1t, golden_table, spec)
                if not cmp_1t.ok:
                    records.append(
                        QueryEvalRecord(
                            query=qname,
                            status="fail",
                            rows=cmp_1t.rows,
                            duckdb_ms=duckdb_ms,
                            duckdb_threads=duckdb_threads,
                            error=f"1-thread mismatch: {cmp_1t.error}",
                        )
                    )
                    continue

            wall_samples = [wall_ms]
            cpu_samples = [cpu_ms]
            if mode == "benchmark":
                wall_samples = []
                cpu_samples = []
                for _ in range(runs):
                    t_res, w_ms, c_ms = _execute_query(
                        builder,
                        tables_dir,
                        spec.tables,
                        cpu_threads=threads,
                        io_threads=io_threads,
                        memory_limit=memory_limit,
                        query_memory_limit=query_memory_limit,
                    )
                    c_chk = compare_tables(t_res, golden_table, spec)
                    if not c_chk.ok:
                        raise RuntimeError(f"non-deterministic failure on timed run: {c_chk.error}")
                    wall_samples.append(w_ms)
                    cpu_samples.append(c_ms)

            med_ms = round(statistics.median(wall_samples), 3)
            min_ms = round(min(wall_samples), 3)
            med_cpu = round(statistics.median(cpu_samples), 3)
            # Only report a Quixote/DuckDB ratio when thread counts match.
            ratio = (
                round(med_ms / duckdb_ms, 3)
                if (duckdb_ms and duckdb_ms > 0 and duckdb_threads == threads)
                else None
            )
            records.append(
                QueryEvalRecord(
                    query=qname,
                    status="pass",
                    rows=cmp_res.rows,
                    median_ms=med_ms,
                    min_ms=min_ms,
                    cpu_ms=med_cpu,
                    duckdb_ms=duckdb_ms,
                    duckdb_threads=duckdb_threads,
                    ratio_vs_duckdb=ratio,
                )
            )
        except NotImplementedError as exc:
            records.append(
                QueryEvalRecord(
                    query=qname,
                    status="unimplemented",
                    duckdb_ms=duckdb_ms,
                    duckdb_threads=duckdb_threads,
                    error=str(exc),
                )
            )
        except Exception as exc:
            records.append(
                QueryEvalRecord(
                    query=qname,
                    status="fail",
                    duckdb_ms=duckdb_ms,
                    duckdb_threads=duckdb_threads,
                    error=f"{type(exc).__name__}: {exc}",
                )
            )

    simd_report = asdict(audit_build_simd(REPO_ROOT, build_dir))
    passed = sum(1 for r in records if r.status == "pass")
    failed = sum(1 for r in records if r.status == "fail")
    unimpl = sum(1 for r in records if r.status == "unimplemented")
    return {
        "scale": manifest["scale"],
        "mode": mode,
        "threads": threads,
        "duckdb_threads": duckdb_threads,
        "summary": {
            "passed": passed,
            "failed": failed,
            "unimplemented": unimpl,
            "total": len(records),
            "simd_ok": simd_report["ok"],
            "simd_status": simd_report["status"],
        },
        "simd": simd_report,
        "queries": [asdict(r) for r in records],
    }


def _print_report(report: dict) -> None:
    s = report["summary"]
    simd_label = s["simd_status"].upper()
    ddb_t = report.get("duckdb_threads")
    thread_note = f", duckdb_threads={ddb_t}" if ddb_t is not None else ""
    print(
        f"TPC-H Eval (SF={report['scale']}, mode={report['mode']}, "
        f"threads={report['threads']}{thread_note}): "
        f"{s['passed']}/{s['total']} passed, {s['failed']} failed, {s['unimplemented']} unimplemented | "
        f"SIMD audit: {simd_label}"
    )
    print(f"{'Query':<6} {'Status':<14} {'Rows':>6} {'Med ms':>9} {'CPU ms':>9} {'DuckDB':>9} {'Ratio':>7}  Detail")
    for r in report["queries"]:
        rows = "-" if r["rows"] is None else str(r["rows"])
        med = "-" if r["median_ms"] is None else f"{r['median_ms']:.2f}"
        cpu = "-" if r["cpu_ms"] is None else f"{r['cpu_ms']:.2f}"
        ddb = "-" if r["duckdb_ms"] is None else f"{r['duckdb_ms']:.2f}"
        rat = "-" if r["ratio_vs_duckdb"] is None else f"{r['ratio_vs_duckdb']:.2f}x"
        detail = r["error"] or ""
        print(f"{r['query']:<6} {r['status']:<14} {rows:>6} {med:>9} {cpu:>9} {ddb:>9} {rat:>7}  {detail}")
    simd = report["simd"]
    if not simd["ok"]:
        print("\nSIMD audit issues:")
        for gap in simd["symmetry_gaps"]:
            print(f"  - symmetry: {gap}")
        for err in simd["errors"]:
            print(f"  - error: {err}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data-dir", type=Path, required=True)
    parser.add_argument("--mode", choices=("correctness", "benchmark"), default="correctness")
    parser.add_argument("--queries", type=str, default="", help="Comma-separated query numbers, e.g. 1,6")
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--io-threads", type=int, default=2)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--build-dir", type=Path, default=None)
    parser.add_argument("--skip-hash-check", action="store_true")
    parser.add_argument("--json-out", type=Path, default=None)
    parser.add_argument("--require-all", action="store_true", help="Exit nonzero unless all selected queries pass")
    args = parser.parse_args()

    qids = [int(x.strip()) for x in args.queries.split(",") if x.strip()] or None
    report = run_eval(
        args.data_dir,
        mode=args.mode,
        query_ids=qids,
        threads=args.threads,
        io_threads=args.io_threads,
        runs=args.runs,
        build_dir=args.build_dir,
        skip_hash_check=args.skip_hash_check,
    )
    _print_report(report)
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(report, indent=2) + "\n")
    s = report["summary"]
    if s["failed"] > 0 or not s["simd_ok"]:
        sys.exit(1)
    if args.require_all and s["passed"] != s["total"]:
        sys.exit(1)


if __name__ == "__main__":
    main()
