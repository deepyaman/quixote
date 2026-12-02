"""Exercise the developer CLI through its Python entry point."""
import datetime
from decimal import Decimal
import json
from pathlib import Path
import subprocess
import sys

import pytest


CLI = Path(__file__).resolve().parents[2] / "benchmarks/tpch/profile.py"


def run(*args, check=True):
    return subprocess.run([sys.executable, str(CLI), *map(str, args)], text=True,
                          capture_output=True, check=check)


@pytest.fixture
def capture_modules():
    pa = pytest.importorskip("pyarrow")
    pq = pytest.importorskip("pyarrow.parquet")
    pytest.importorskip("quixote")
    return pa, pq


@pytest.mark.usefixtures("capture_modules")
def test_custom_script(tmp_path):
    script = tmp_path / "query.py"
    script.write_text("import pyarrow as pa\ndef query(session):\n"
                      "    return session.from_arrow(pa.table({'value': range(9)}))\n")
    out = tmp_path / "result"
    run("--script", script, "--threads", 2, "--io-threads", 1, "--out", out)
    profile = json.loads((out / "profile.json").read_text())
    assert profile["total_cpu_ns"] > 0
    assert profile["operators"][0]["rows_out"] == 9
    summary = (out / "summary.txt").read_text()
    ranking = summary.split("Top CPU operators (% of total query CPU)\n")[1]
    assert float(ranking.split()[0]) >= 0
    meta = json.loads((out / "metadata.json").read_text())
    assert (meta["threads"], meta["io_threads"], meta["rows"], meta["golden"]) == (2, 1, 9, None)
    assert meta["native_sha256"] and meta["git_sha"]
    assert meta["cpu_sampling"] is None
    assert json.loads((out / "otel.json").read_text())["resourceSpans"]
    assert json.loads((out / "trace.json").read_text())["traceEvents"]
    assert run("--script", script, "--out", out, check=False).returncode
    assert json.loads((out / "metadata.json").read_text()) == meta

    script.write_text("value = 1\n")
    result = run("--script", script, "--out", tmp_path / "bad", check=False)
    assert result.returncode and "query(session)" in result.stderr


def test_compare_saved_profiles(tmp_path):
    scan = {
        "id": 0, "name": "StreamScan", "detail": "", "parent_id": None,
        "wall_ns": 3_000_000, "cpu_ns": 1_000_000, "rows_in": 32, "rows_out": 16,
        "io_bytes": 0, "row_groups_pruned": 0, "pages_pruned": 0, "build_ns": 0,
        "probe_ns": 0, "spill_bytes_written": 0, "spill_bytes_read": 0, "spill_ns": 0,
        "peak_working_bytes": 128,
    }
    base, head = tmp_path / "base", tmp_path / "head"
    for path, op in [(base, scan), (head, dict(scan, cpu_ns=2_000_000, rows_out=23, io_bytes=2**20))]:
        path.mkdir()
        (path / "profile.json").write_text(json.dumps({"operators": [op]}))
    for fmt in ("text", "markdown"):
        diff = run("--compare", base, head, "--format", fmt).stdout
        assert "CPU delta %" in diff.splitlines()[0]
        cells = diff.splitlines()[-1].replace("|", " ").split()
        assert cells[:8] == ["0", "StreamScan", "+100.0", "+0.00", "+1.00", "+0", "+7", "+1.00"]
        assert ("|" in diff) == (fmt == "markdown")


def test_parquet_golden_and_mismatch(tmp_path, capture_modules):
    pa, pq = capture_modules
    tables = tmp_path / "tables"
    tables.mkdir()
    pq.write_table(pa.table({
        "l_shipdate": [datetime.date(1994, 6, 1), datetime.date(1995, 9, 5)],
        "l_quantity": [Decimal("3.00")] * 2, "l_partkey": [1, 1],
        "l_extendedprice": [Decimal("20.00")] * 2, "l_discount": [Decimal("0.06")] * 2,
    }), tables / "lineitem.parquet")
    pq.write_table(pa.table({"p_partkey": [1], "p_type": ["PROMO"]}), tables / "part.parquet")
    golden = tmp_path / "golden.parquet"
    pq.write_table(pa.table({"promo_revenue": [100.0]}), tmp_path / "q14.parquet")
    manifest = {"scale": "1.0", "tables": {t: {"file": f"tables/{t}.parquet"} for t in ("lineitem", "part")},
                "queries": {"Q06": {"file": golden.name, "rows": 1},
                            "Q14": {"file": "q14.parquet", "rows": 1}}}
    (tmp_path / "manifest.json").write_text(json.dumps(manifest))
    args = ("--scale", "1", "--query", "Q06", "--data-dir", tmp_path)
    pq.write_table(pa.table({"revenue": [Decimal("1.2000")]}), golden)
    out = tmp_path / "profile"
    run(*args, "--out", out)
    meta = json.loads((out / "metadata.json").read_text())
    assert meta["query"] == "Q06" and meta["golden"] == {"rows": 1, "matched": True}
    multi = tmp_path / "multi"
    run("--query", "Q06,Q14", "--scale", 1, "--data-dir", tmp_path, "--out", multi)
    assert {p.name for p in multi.iterdir()} == {"Q06", "Q14"}
    assert all(json.loads((p / "metadata.json").read_text())["golden"]["matched"] for p in multi.iterdir())
    pq.write_table(pa.table({"revenue": [Decimal("2.0000")]}), golden)
    failed = run(*args, "--out", tmp_path / "bad", check=False)
    assert failed.returncode and "golden" in failed.stderr
    assert not (tmp_path / "bad" / "metadata.json").exists()


@pytest.mark.parametrize("queries", ["Q23", "Q09,Q09"])
def test_rejects_invalid_query_list(tmp_path, queries):
    result = run("--query", queries, "--out", tmp_path / "out", check=False)
    assert result.returncode != 0
    assert result.stderr.rstrip().endswith("use distinct query names Q01 through Q22, or all")


@pytest.mark.parametrize("option", ["--threads", "--io-threads", "--memory-limit-gib"])
def test_rejects_nonpositive_resource_limit(tmp_path, option):
    result = run("--query", "Q06", option, "0", "--out", tmp_path / "out", check=False)
    assert result.returncode != 0
    assert result.stderr.strip() == "profile: thread counts and memory limit must be positive"


@pytest.mark.skipif(sys.platform != "linux", reason="Linux profiler lookup")
def test_missing_profiler_library(tmp_path, monkeypatch):
    monkeypatch.setenv("QUIXOTE_PROFILER_LIBRARY", str(tmp_path / "missing.so"))
    out = tmp_path / "report"
    result = run("--query", "Q09", "--out", out, "--cpu-profile", check=False)
    assert result.returncode and "QUIXOTE_PROFILER_LIBRARY" in result.stderr
    assert not out.exists()
