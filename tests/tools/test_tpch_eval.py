"""Soundness tests for the TPC-H correctness, anti-cheat, and SIMD audit eval."""
from __future__ import annotations

import datetime as dt
from decimal import Decimal
import json
from pathlib import Path
import sys

import pyarrow as pa
import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from benchmarks.tpch.compare import compare_tables
from benchmarks.tpch.eval import _execute_query, verify_manifest
from benchmarks.tpch.simd_audit import audit_build_simd, audit_source_symmetry
from benchmarks.tpch.spec import QuerySpec, TPCH_SPECS


def test_all_22_specs_present():
    assert set(TPCH_SPECS.keys()) == set(range(1, 23))
    for qid, spec in TPCH_SPECS.items():
        assert spec.query_id == qid
        assert len(spec.tables) >= 1


def test_compare_exact_decimal_and_scalar_mutations():
    spec = TPCH_SPECS[6]
    golden = pa.table({"revenue": pa.array([Decimal("19.0000")], type=pa.decimal128(38, 4))})
    assert compare_tables(golden, golden, spec).ok

    # Same numeric value with wider precision still matches exact decimal equality.
    same_val = pa.table({"revenue": pa.array([Decimal("19.0000")], type=pa.decimal128(38, 4))})
    assert compare_tables(same_val, golden, spec).ok

    # Off by 0.0001 MUST fail (no float tolerance on decimals!).
    wrong_dec = pa.table({"revenue": pa.array([Decimal("19.0001")], type=pa.decimal128(38, 4))})
    res = compare_tables(wrong_dec, golden, spec)
    assert not res.ok

    # Float masquerading as decimal MUST fail!
    wrong_type = pa.table({"revenue": pa.array([19.0], type=pa.float64())})
    res = compare_tables(wrong_type, golden, spec)
    assert not res.ok and "type family mismatch" in (res.error or "")

    # NULL vs non-NULL MUST fail!
    null_val = pa.table({"revenue": pa.array([None], type=pa.decimal128(38, 4))})
    assert not compare_tables(null_val, golden, spec).ok

    # Wrong column name MUST fail!
    wrong_col = pa.table({"rev": pa.array([Decimal("19.0000")], type=pa.decimal128(38, 4))})
    assert not compare_tables(wrong_col, golden, spec).ok

    # Extra row MUST fail!
    extra_row = pa.table(
        {"revenue": pa.array([Decimal("19.0000"), Decimal("19.0000")], type=pa.decimal128(38, 4))}
    )
    assert not compare_tables(extra_row, golden, spec).ok


def test_compare_float_tolerance_and_strict_rejection():
    spec = TPCH_SPECS[14]
    golden = pa.table({"promo_revenue": pa.array([16.3807786264], type=pa.float64())})

    within = pa.table({"promo_revenue": pa.array([16.3807786265], type=pa.float64())})
    assert compare_tables(within, golden, spec).ok

    outside = pa.table({"promo_revenue": pa.array([16.3808], type=pa.float64())})
    assert not compare_tables(outside, golden, spec).ok

    nan_table = pa.table({"promo_revenue": pa.array([float("nan")], type=pa.float64())})
    assert not compare_tables(nan_table, golden, spec).ok


def test_compare_order_by_and_tie_groups():
    spec = QuerySpec(
        query_id=3,
        tables=("orders",),
        order_by=(("revenue", True), ("o_orderdate", False)),
        limit=10,
    )
    golden = pa.table(
        {
            "l_orderkey": pa.array([1, 2, 3], type=pa.int64()),
            "revenue": pa.array([Decimal("200.00"), Decimal("100.00"), Decimal("100.00")], type=pa.decimal128(15, 2)),
            "o_orderdate": pa.array([dt.date(1995, 1, 1), dt.date(1995, 1, 2), dt.date(1995, 1, 2)], type=pa.date32()),
        }
    )
    assert compare_tables(golden, golden, spec).ok

    # Swapping tied rows (same revenue & o_orderdate) MUST pass.
    swapped_tie = pa.table(
        {
            "l_orderkey": pa.array([1, 3, 2], type=pa.int64()),
            "revenue": pa.array([Decimal("200.00"), Decimal("100.00"), Decimal("100.00")], type=pa.decimal128(15, 2)),
            "o_orderdate": pa.array([dt.date(1995, 1, 1), dt.date(1995, 1, 2), dt.date(1995, 1, 2)], type=pa.date32()),
        }
    )
    assert compare_tables(swapped_tie, golden, spec).ok

    # Violating DESC order MUST fail.
    bad_order = pa.table(
        {
            "l_orderkey": pa.array([2, 1, 3], type=pa.int64()),
            "revenue": pa.array([Decimal("100.00"), Decimal("200.00"), Decimal("100.00")], type=pa.decimal128(15, 2)),
            "o_orderdate": pa.array([dt.date(1995, 1, 2), dt.date(1995, 1, 1), dt.date(1995, 1, 2)], type=pa.date32()),
        }
    )
    res = compare_tables(bad_order, golden, spec)
    assert not res.ok and "order violation" in (res.error or "")


def test_compare_hugeint_decimal38_0_matches_int64():
    spec = TPCH_SPECS[12]
    golden = pa.table(
        {
            "l_shipmode": pa.array(["MAIL", "SHIP"], type=pa.string()),
            "high_line_count": pa.array([Decimal(62), Decimal(66)], type=pa.decimal128(38, 0)),
            "low_line_count": pa.array([Decimal(94), Decimal(99)], type=pa.decimal128(38, 0)),
        }
    )
    actual = pa.table(
        {
            "l_shipmode": pa.array(["MAIL", "SHIP"], type=pa.string()),
            "high_line_count": pa.array([62, 66], type=pa.int64()),
            "low_line_count": pa.array([94, 99], type=pa.int64()),
        }
    )
    assert compare_tables(actual, golden, spec).ok

    wrong = pa.table(
        {
            "l_shipmode": pa.array(["MAIL", "SHIP"], type=pa.string()),
            "high_line_count": pa.array([62, 67], type=pa.int64()),
            "low_line_count": pa.array([94, 99], type=pa.int64()),
        }
    )
    assert not compare_tables(wrong, golden, spec).ok


def test_execute_query_rejects_non_quixote_bypass(tmp_path: Path):
    def cheating_builder(session, tables_dir):
        return pa.table({"revenue": [Decimal("19.0000")]})

    with pytest.raises(TypeError, match="must return quixote.Query"):
        _execute_query(
            cheating_builder,
            tmp_path,
            cpu_threads=1,
            io_threads=1,
            memory_limit="64 MiB",
            query_memory_limit="32 MiB",
        )


def test_verify_manifest_detects_tampering(tmp_path: Path):
    tables = tmp_path / "tables"
    golden = tmp_path / "golden"
    tables.mkdir()
    golden.mkdir()
    f = tables / "lineitem.parquet"
    f.write_bytes(b"original")
    manifest = {
        "scale": "0.01",
        "tables": {"lineitem": {"file": "tables/lineitem.parquet", "sha256": "0" * 64}},
        "queries": {},
    }
    (tmp_path / "manifest.json").write_text(json.dumps(manifest))
    with pytest.raises(ValueError, match="corrupt table"):
        verify_manifest(tmp_path)


def test_simd_source_symmetry_passes_on_repo():
    gaps, errors = audit_source_symmetry(REPO_ROOT)
    assert gaps == []
    assert errors == []


def test_simd_audit_detects_missing_neon_pair(tmp_path: Path):
    (tmp_path / "src").mkdir()
    (tmp_path / "src" / "fake_op_avx2.cc").write_text("#include <immintrin.h>\n")
    (tmp_path / "src" / "fake_op.cc").write_text("// scalar only, no NEON\n")
    gaps, errors = audit_source_symmetry(tmp_path)
    assert errors == []
    assert len(gaps) == 1
    assert "fake_op_avx2.cc" in gaps[0]


def test_simd_build_audit_when_dev_build_present():
    dev_build = REPO_ROOT / "build" / "dev"
    if not (dev_build / "CMakeFiles" / "quixote_core.dir" / "src").exists():
        pytest.skip("build/dev not present")
    report = audit_build_simd(REPO_ROOT, dev_build)
    assert report.ok, f"SIMD audit failed: gaps={report.symmetry_gaps} errors={report.errors}"
    assert report.baseline_leaks == {}
    if report.platform_arch in ("x86_64", "amd64"):
        assert len(report.avx2_objects) >= 3
        assert all(count > 0 for count in report.avx2_objects.values())
