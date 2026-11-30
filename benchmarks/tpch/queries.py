"""Quixote TPC-H Q01-Q22 query registry.

Every implemented query must return a lazy `quixote.Query` constructed from
`session.scan_parquet(...)`. Execution happens entirely inside Quixote.
"""
from __future__ import annotations

from collections.abc import Callable
import datetime as dt
from decimal import Decimal
from pathlib import Path

import quixote as qe

from benchmarks.tpch.queries_q02_q12 import q02, q03, q04, q05, q07, q08, q09, q10, q11, q12

QueryBuilder = Callable[[qe.Session, Path], qe.Query]


def _unimplemented(query_id: int, missing: str) -> QueryBuilder:
    def builder(session: qe.Session, tables_dir: Path) -> qe.Query:
        raise NotImplementedError(f"Requires: {missing}")

    return builder


def q01(session: qe.Session, tables_dir: Path) -> qe.Query:
    scan = session.scan_parquet(tables_dir / "lineitem.parquet", columns=[
        "l_shipdate", "l_returnflag", "l_linestatus", "l_quantity",
        "l_extendedprice", "l_discount", "l_tax",
    ])
    quantity = qe.col("l_quantity")
    price = qe.col("l_extendedprice")
    discount = qe.col("l_discount")
    discounted = price * (Decimal("1") - discount)
    charge = discounted * (Decimal("1") + qe.col("l_tax"))
    return (scan.filter(qe.col("l_shipdate") <= dt.date(1998, 9, 2))
            .group_by("l_returnflag", "l_linestatus")
            .agg(quantity.sum().alias("sum_qty"), price.sum().alias("sum_base_price"),
                 discounted.sum().alias("sum_disc_price"), charge.sum().alias("sum_charge"),
                 quantity.avg().alias("avg_qty"), price.avg().alias("avg_price"),
                 discount.avg().alias("avg_disc"), qe.count_rows().alias("count_order"))
            .sort("l_returnflag", "l_linestatus"))


def q06(session: qe.Session, tables_dir: Path) -> qe.Query:
    scan = session.scan_parquet(
        tables_dir / "lineitem.parquet",
        columns=["l_shipdate", "l_quantity", "l_extendedprice", "l_discount"],
    )
    selected = (
        scan.filter(qe.col("l_shipdate") >= dt.date(1994, 1, 1))
        .filter(qe.col("l_shipdate") < dt.date(1995, 1, 1))
        .filter(qe.col("l_discount") >= Decimal("0.05"))
        .filter(qe.col("l_discount") <= Decimal("0.07"))
        .filter(qe.col("l_quantity") < Decimal("24"))
    )
    return selected.select(
        (qe.col("l_extendedprice") * qe.col("l_discount")).sum().alias("revenue")
    )


TPCH_QUERIES: dict[int, QueryBuilder] = {
    1: q01,
    2: q02,
    3: q03,
    4: q04,
    5: q05,
    6: q06,
    7: q07,
    8: q08,
    9: q09,
    10: q10,
    11: q11,
    12: q12,
    13: _unimplemented(13, "Utf8, HashJoin (Left), string like"),
    14: _unimplemented(14, "Utf8, Float64, HashJoin (Inner), case_when, string starts_with/like, division"),
    15: _unimplemented(15, "Utf8, HashJoin (Inner/Cross), max()"),
    16: _unimplemented(16, "Int32, Utf8, HashJoin (Inner/LeftAnti), distinct/count_distinct, like, is_in"),
    17: _unimplemented(17, "Utf8, Float64, HashJoin (Inner), avg(), division"),
    18: _unimplemented(18, "Utf8, HashJoin (Inner/LeftSemi), Utf8 grouping"),
    19: _unimplemented(19, "Int32, Utf8, HashJoin (Inner), is_in"),
    20: _unimplemented(20, "Int32, Utf8, HashJoin (Inner/LeftSemi), string starts_with/like"),
    21: _unimplemented(21, "Int32, Utf8, HashJoin (Inner/LeftSemi/LeftAnti with residual filter)"),
    22: _unimplemented(22, "Utf8, Float64, HashJoin (LeftAnti/Cross), substr(), avg(), is_in"),
}
