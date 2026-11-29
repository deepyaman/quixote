"""The shipped example runs a real wide file through the query API."""
import os
from pathlib import Path
from decimal import Decimal

import pyarrow as pa
import pytest
import quixote as qe
from runtime_factory import make_runtime
from tpch_fixture import Q6_COLUMNS, q6_filtered


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires the optional Parquet component")
def test_installed_q6_example():
    path = Path(__file__).resolve().parents[1] / "fixtures/tpch_q6.parquet"
    with make_runtime(cpu_threads=1, io_threads=1) as runtime, qe.Session(runtime) as session:
        selected = q6_filtered(session.scan_parquet(str(path), columns=Q6_COLUMNS))
        revenue = (qe.col("l_extendedprice") * qe.col("l_discount")).sum().alias("revenue")
        table = pa.table(selected.select(revenue).collect())
    assert table.schema == pa.schema([pa.field("revenue", pa.decimal128(38, 4))])
    assert table.to_pydict() == {"revenue": [Decimal("19.0000")]}


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
@pytest.mark.parametrize("precision", [9, 15])
@pytest.mark.parametrize("complement", [False, True])
@pytest.mark.parametrize("nullable", [False, True])
def test_filtered_decimal_product(tmp_path, precision, complement, nullable):
    import pyarrow.parquet as pq

    # Exercise full vectors, mixed validity, the wide fallback and an empty range.
    values = [None, "-999.99", "0", "17.29", "1.00", "29.00", "14.98"] * 37
    prices = [None if v is None else Decimal(v) for v in values]
    prices[32:48] = [Decimal("1.87")] * 16
    if precision == 15:
        prices[31] = Decimal("7890123456.00")
    rates = [Decimal("0.03") if i % 23 else None for i in range(len(prices))]
    flags = [None if i % 13 == 0 else Decimal(i % 6) for i in range(len(prices))]
    if not nullable:
        prices = [Decimal("2.10") if p is None else p for p in prices]
        rates = [Decimal("0.37") if r is None else r for r in rates]
    typ = pa.decimal128(precision, 2)
    source = pa.table({name: pa.array(column, typ) for name, column in
                       [("p", prices), ("r", rates), ("f", flags)]})
    path = tmp_path / "product.parquet"
    pq.write_table(source, path, store_decimal_as_integer=True, use_dictionary=False, compression=None)
    with make_runtime(cpu_threads=1, io_threads=1) as runtime, qe.Session(runtime) as session:
        scan = session.scan_parquet(str(path))
        factor = qe.lit(Decimal("1")) - qe.col("r") if complement else qe.col("r")
        agg = (qe.col("p") * factor).sum().alias("s")
        for hi in [Decimal("7"), Decimal("2"), Decimal("-1")]:
            lower = qe.col("f") >= Decimal("0")
            upper = qe.col("f") < hi
            selected = scan.filter(lower & upper) if nullable else scan.filter(lower).filter(upper)
            expected = [p * (1-r if complement else r) for p, r, f in zip(prices, rates, flags)
                        if p is not None and r is not None and f is not None and 0 <= f < hi]
            assert pa.table(selected.select(agg).collect()).to_pydict() == {
                "s": [sum(expected) if expected else None]}


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
@pytest.mark.parametrize(("id_type", "price_precision", "extra_kib"), [
    pytest.param(pa.int64(), 15, 288, id="int64-predicate"),
    pytest.param(pa.decimal128(9, 0), 22, 288, id="wide-factor"),
    pytest.param(pa.decimal128(9, 0), 15, 288, id="narrow-factors"),
    pytest.param(pa.decimal128(9, 0), 15, 540, id="narrow-factors-and-levels"),
])
def test_sparse_decimal_product_with_limited_memory(tmp_path, id_type, price_precision, extra_kib):
    import pyarrow.parquet as pq

    rows = 32768
    schema = pa.schema([pa.field("id", id_type, nullable=False),
                        pa.field("p", pa.decimal128(price_precision, 2)),
                        pa.field("r", pa.decimal128(15, 2))])
    table = pa.table({"id": list(range(rows)),
                      "p": [Decimal("2.25")] + [None] * (rows - 1),
                      "r": [Decimal("0.40")] + [None] * (rows - 1)}, schema=schema)
    path = tmp_path / "sparse-product.parquet"
    pq.write_table(table, path, store_decimal_as_integer=True, use_dictionary=False,
                   compression=None, max_rows_per_page=rows, data_page_size=1 << 20)
    # Selected hydration fits both budgets. Full narrow factors need 512 KiB
    # for values, 8 KiB for validity and 64 KiB for shared definition levels.
    budget = path.stat().st_size + (extra_kib << 10)
    with make_runtime(cpu_threads=1, io_threads=1) as runtime, qe.Session(runtime) as session:
        zero = 0 if id_type == pa.int64() else Decimal("0")
        scan = session.scan_parquet(str(path)).filter(qe.col("id") == zero)
        result = scan.select((qe.col("p") * qe.col("r")).sum().alias("s"))
        assert pa.table(result.collect(memory_limit=budget, max_contexts=1)).to_pydict() == {
            "s": [Decimal("0.9000")]}
