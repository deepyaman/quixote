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
    2: _unimplemented(2, "Int32, Utf8, HashJoin (Inner), min(), string ends_with/like"),
    3: _unimplemented(3, "Int32, Utf8, HashJoin (Inner), multi-key grouping"),
    4: _unimplemented(4, "Utf8, HashJoin (LeftSemi)"),
    5: _unimplemented(5, "Int32, Utf8, HashJoin (Inner)"),
    6: q06,
    7: _unimplemented(7, "Int32, Utf8, HashJoin (Inner), year(date)"),
    8: _unimplemented(8, "Int32, Utf8, Float64, HashJoin (Inner), year(date), case_when, division"),
    9: _unimplemented(9, "Int32, Utf8, HashJoin (Inner), string contains/like, year(date)"),
    10: _unimplemented(10, "Int32, Utf8, HashJoin (Inner), Utf8 grouping"),
    11: _unimplemented(11, "Int32, Utf8, HashJoin (Inner/Cross), scalar broadcast"),
    12: _unimplemented(12, "Utf8, HashJoin (Inner), case_when, is_in"),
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
