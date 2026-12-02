"""Small Parquet inputs with hand-calculated answers for the registered TPC-H plans."""
from datetime import date
from decimal import Decimal
import os
from pathlib import Path

import pytest


@pytest.fixture
def run_query(tmp_path, monkeypatch):
    pa = pytest.importorskip("pyarrow")
    pytest.importorskip("quixote")
    if not os.getenv("QUIXOTE_TEST_PARQUET"):
        pytest.skip("requires Parquet")
    import pyarrow.parquet as pq

    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2]))
    from benchmarks.tpch.eval import _execute_query
    from benchmarks.tpch.queries import TPCH_QUERIES

    money_or_quantity = pa.decimal128(15, 2)
    types = {
        "l_extendedprice": money_or_quantity, "l_discount": money_or_quantity,
        "l_quantity": money_or_quantity, "o_totalprice": money_or_quantity,
        "c_acctbal": money_or_quantity, "p_size": pa.int32(),
        "n_nationkey": pa.int32(), "s_nationkey": pa.int32(),
    }

    def run(query_id, **tables):
        paths = set()
        for name, (header, rows) in tables.items():
            columns = {
                field: pa.array(values, type=types.get(field))
                for field, values in zip(header.split(), zip(*rows, strict=True), strict=True)
            }
            path = tmp_path / f"{name}.parquet"
            pq.write_table(pa.table(columns), path, compression="zstd")
            paths.add(path)
        result, _ = _execute_query(TPCH_QUERIES[query_id], tmp_path, paths, cpu_threads=1,
                                   io_threads=1, memory_limit="64 MiB", query_memory_limit="32 MiB")
        return result.to_pydict()

    return run


def test_q13_customer_distribution_includes_zero_orders(run_query):
    result = run_query(13,
        customer=("c_custkey", [(1,), (2,), (3,), (4,)]),
        orders=("o_custkey o_orderkey o_comment", [
            (1, 10, "ordinary"), (1, 11, "requests before special"),
            (2, 12, "ordinary"), (3, 13, "special delivery requests"),
        ]))
    assert result == {"c_count": [0, 2, 1], "custdist": [2, 1, 1]}


def test_q14_discounted_promo_share_in_september(run_query):
    result = run_query(14,
        part=("p_partkey p_type", [(1, "PROMO STEEL"), (2, "STEEL")]),
        lineitem=("l_partkey l_shipdate l_extendedprice l_discount", [
            (1, date(1995, 9, 1), 100, Decimal("0.10")),
            (2, date(1995, 9, 30), 30, 0),
            (1, date(1995, 10, 1), 500, 0),
        ]))
    assert result == {"promo_revenue": [75.0]}


def test_q15_keeps_both_suppliers_tied_for_maximum_revenue(run_query):
    start, end = date(1996, 1, 1), date(1996, 4, 1)
    result = run_query(15,
        supplier=("s_suppkey s_name s_address s_phone", [
            (3, "Elm", "E3", "03"), (2, "Oak", "O2", "02"), (1, "Ash", "A1", "01"),
        ]),
        lineitem=("l_suppkey l_shipdate l_extendedprice l_discount", [
            (1, start, 40, 0), (1, start, 50, 0), (2, start, 100, Decimal("0.10")),
            (3, start, 85, 0), (3, end, 100, 0),
        ]))
    assert result == {"s_suppkey": [1, 2], "s_name": ["Ash", "Oak"], "s_address": ["A1", "O2"],
                      "s_phone": ["01", "02"], "total_revenue": [Decimal("90.0000"), Decimal("90.0000")]}


def test_q16_counts_distinct_eligible_suppliers_across_parts(run_query):
    result = run_query(16,
        part=("p_partkey p_brand p_type p_size", [
            (1, "Brand#12", "TIN", 3), (2, "Brand#12", "TIN", 3), (3, "Brand#23", "STEEL", 9),
            (4, "Brand#45", "TIN", 3), (5, "Brand#12", "MEDIUM POLISHED TIN", 3), (6, "Brand#12", "TIN", 1),
        ]),
        supplier=("s_suppkey s_comment", [(10, "ok"), (20, "ok"), (30, "Customer filed Complaints")]),
        partsupp=("ps_partkey ps_suppkey", [
            (1, 10), (2, 10), (2, 20), (2, 30), (3, 20), (4, 20), (5, 10), (6, 20),
        ]))
    assert result == {"p_brand": ["Brand#12", "Brand#23"], "p_type": ["TIN", "STEEL"],
                      "p_size": [3, 9], "supplier_cnt": [2, 1]}


def test_q17_small_quantity_threshold_is_strict_and_per_part(run_query):
    result = run_query(17,
        part=("p_partkey p_brand p_container", [
            (1, "Brand#23", "MED BOX"), (2, "Brand#23", "MED BOX"), (3, "Brand#23", "SM BOX"),
        ]),
        lineitem=("l_partkey l_quantity l_extendedprice", [
            (1, 1, 70), (1, 2, 500), (1, 27, 500),  # threshold 2
            (2, 4, 35), (2, 46, 500),               # threshold 5
            (3, 1, 500), (3, 49, 500),
        ]))
    assert result == {"avg_yearly": [15.0]}


def test_q18_keeps_the_qualifying_orders_full_quantity(run_query):
    placed = date(1996, 5, 1)
    result = run_query(18,
        customer=("c_custkey c_name", [(7, "Ash")]),
        orders=("o_orderkey o_custkey o_orderdate o_totalprice", [(10, 7, placed, 99), (11, 7, placed, 500)]),
        lineitem=("l_orderkey l_quantity", [(10, 50)] * 6 + [(10, 3)] + [(11, 50)] * 6))
    assert result == {"c_name": ["Ash"], "c_custkey": [7], "o_orderkey": [10], "o_orderdate": [placed],
                      "o_totalprice": [Decimal("99.00")], "sum(l_quantity)": [Decimal("303.00")]}


def test_q19_all_three_brand_quantity_ranges(run_query):
    deliver = "DELIVER IN PERSON"
    result = run_query(19,
        part=("p_partkey p_brand p_container p_size", [
            (1, "Brand#12", "SM BOX", 5), (2, "Brand#23", "MED BAG", 10), (3, "Brand#34", "LG PKG", 15),
        ]),
        lineitem=("l_partkey l_quantity l_extendedprice l_discount l_shipmode l_shipinstruct", [
            (1, 11, 100, Decimal("0.10"), "AIR", deliver), (2, 10, 20, 0, "AIR REG", deliver),
            (3, 30, 30, 0, "AIR", deliver), (1, 12, 400, 0, "AIR", deliver),
            (3, 30, 500, 0, "SHIP", deliver), (2, 20, 600, 0, "AIR", "TAKE BACK RETURN"),
        ]))
    assert result == {"revenue": [Decimal("140.0000")]}


def test_q20_compares_stock_per_part_and_supplier(run_query):
    shipped = date(1994, 1, 1)
    result = run_query(20,
        nation=("n_nationkey n_name", [(1, "CANADA"), (2, "GERMANY")]),
        supplier=("s_suppkey s_nationkey s_name s_address", [
            (10, 1, "Ash", "A1"), (20, 1, "Oak", "O2"), (30, 2, "Elm", "E3"),
        ]),
        part=("p_partkey p_name", [(1, "forest green"), (2, "forest red"), (3, "blue")]),
        partsupp=("ps_partkey ps_suppkey ps_availqty", [
            (1, 10, 6), (2, 10, 6), (1, 20, 5), (3, 20, 99), (1, 30, 99),
        ]),
        lineitem=("l_partkey l_suppkey l_shipdate l_quantity", [
            (1, 10, shipped, 10), (2, 10, shipped, 10),
            (1, 10, date(1995, 1, 1), 100), (2, 10, date(1995, 1, 1), 100),
            (1, 20, shipped, 6), (1, 20, shipped, 4), (3, 20, shipped, 2), (1, 30, shipped, 2),
        ]))
    assert result == {"s_name": ["Ash"], "s_address": ["A1"]}


def test_q21_counts_each_late_line_once_when_only_its_supplier_is_late(run_query):
    due, late = date(1995, 1, 1), date(1995, 1, 2)
    result = run_query(21,
        nation=("n_nationkey n_name", [(1, "SAUDI ARABIA"), (2, "GERMANY")]),
        supplier=("s_suppkey s_nationkey s_name", [
            (10, 1, "Ash"), (20, 2, "Oak"), (30, 2, "Elm"), (40, 2, "Fir"),
        ]),
        orders=("o_orderkey o_orderstatus", [(1, "F"), (2, "F"), (3, "F"), (4, "O")]),
        lineitem=("l_orderkey l_suppkey l_commitdate l_receiptdate", [
            (1, 10, due, late), (1, 10, due, late),  # two late lines, three other suppliers on time
            (1, 20, due, due), (1, 30, due, due), (1, 40, due, due),
            (2, 10, due, late), (2, 20, due, late), (2, 30, due, due),  # another supplier late
            (3, 10, due, late), (3, 10, due, due),                      # only one supplier
            (4, 10, due, late), (4, 20, due, due),                      # open order
        ]))
    assert result == {"s_name": ["Ash"], "numwait": [2]}


def test_q21_matches_correlated_exists_with_duplicate_dimensions(run_query, tmp_path):
    import duckdb

    due, late = date(1995, 1, 1), date(1995, 1, 2)
    result = run_query(21,
        nation=("n_nationkey n_name", [(1, "SAUDI ARABIA"), (1, "SAUDI ARABIA")]),
        supplier=("s_suppkey s_nationkey s_name", [
            (10, 1, "Ash"), (10, 1, "Ash"), (10, 1, "Elm"), (20, 1, "Oak"),
        ]),
        orders=("o_orderkey o_orderstatus", [(1, "F"), (1, "F"), (2, "F"), (3, "F")]),
        lineitem=("l_orderkey l_suppkey l_commitdate l_receiptdate", [
            (1, 10, due, late), (1, 10, due, late), (1, 20, due, None),
            (1, None, due, late),  # NULL cannot be a different supplier.
            (2, 10, due, late), (2, 20, due, late),  # both late, neither qualifies
            (3, 10, due, late), (3, None, due, due),  # no other known supplier
        ]))
    with duckdb.connect() as con:
        for name in ("orders", "lineitem", "nation", "supplier"):
            con.read_parquet(str(tmp_path / f"{name}.parquet")).create_view(name)
        expected = con.sql("""
            SELECT s_name, count(*) AS numwait
            FROM supplier, lineitem l, orders, nation
            WHERE s_suppkey = l.l_suppkey AND o_orderkey = l.l_orderkey AND o_orderstatus = 'F'
              AND s_nationkey = n_nationkey AND n_name = 'SAUDI ARABIA'
              AND l.l_receiptdate > l.l_commitdate
              AND EXISTS (SELECT 1 FROM lineitem z WHERE z.l_orderkey = l.l_orderkey
                          AND z.l_suppkey <> l.l_suppkey)
              AND NOT EXISTS (SELECT 1 FROM lineitem z WHERE z.l_orderkey = l.l_orderkey
                          AND z.l_suppkey <> l.l_suppkey AND z.l_receiptdate > z.l_commitdate)
            GROUP BY s_name ORDER BY numwait DESC, s_name LIMIT 100
        """).fetchall()
    assert list(zip(result["s_name"], result["numwait"], strict=True)) == expected


def test_q22_averages_positive_balances_before_excluding_customers_with_orders(run_query):
    result = run_query(22,
        customer=("c_custkey c_phone c_acctbal", [
            (1, "13-01", 10), (2, "13-02", 30), (3, "31-03", 65), (4, "31-04", 80),
            (5, "13-05", 90), (6, "13-06", 95), (7, "31-07", 180),
            (8, "13-08", -1000), (9, "99-09", 2000),
        ]),
        orders=("o_custkey", [(7,), (7,)]))
    assert result == {"cntrycode": ["13", "31"], "numcust": [2, 1],
                      "totacctbal": [Decimal("185.00"), Decimal("80.00")]}
