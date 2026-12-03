# /// script
# requires-python = ">=3.11"
# dependencies = [
#   "pyarrow==26.0.0",
# ]
# ///
"""Benchmark Apache Arrow C++ Acero on Quixote's generated TPC-H Parquet datasets.

Usage:
  uv run --no-project benchmarks/tpch/bench_acero.py \\
    --data-dir build/tpch-data/sf1.0 --threads 8 --runs 5 --out acero-sf1.json

Acero has no SQL frontend, so Q01-Q22 are hand-written Acero plans, built with
`pyarrow.acero` declarations the same way Quixote's plans are hand-written.
Every node runs inside Arrow C++; Python only assembles the plan. Acero has no
cross join, so Q11, Q15 and Q22 run one Acero plan to compute a scalar and pass
it into the next plan as a literal. Q02, Q15, Q17 and Q22 reuse an intermediate
result; it is materialized as an Arrow table and read back through
`table_source` rather than recomputed. Acero does not expose a fetch/top-k node
from Python, so LIMIT slices the sorted result. All of these steps are timed.

`--threads` sets Arrow's CPU thread pool; the I/O pool stays at Arrow's default
of 8 threads, matching Quixote's `io_threads=8` at SF 100.
"""
from __future__ import annotations

import argparse
from collections.abc import Callable
from dataclasses import dataclass
from datetime import date
from decimal import ROUND_FLOOR, Decimal
from pathlib import Path
import sys

import pyarrow as pa
import pyarrow.acero as ac
import pyarrow.compute as pc
import pyarrow.dataset as ds

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from benchmarks.tpch import harness
from benchmarks.tpch.spec import TPCH_TABLES

F = pc.field
FLOAT = pa.float64()
# 1 - l_discount and 1 + l_tax are at most 1.10. Narrowing them keeps the
# three-way decimal products within Arrow's 38-digit decimal128 limit.
FACTOR = pa.decimal128(3, 2)
# Precision of l_extendedprice (15, 2) times a FACTOR: the revenue type.
REVENUE = pa.decimal128(19, 4)


def dec(text: str) -> pc.Expression:
    return pc.scalar(Decimal(text))


def revenue() -> pc.Expression:
    return F("l_extendedprice") * (dec("1") - F("l_discount")).cast(FACTOR)


def during(column: str, start: date, end: date) -> pc.Expression:
    return (F(column) >= pc.scalar(start)) & (F(column) < pc.scalar(end))


@dataclass(frozen=True)
class Rel:
    """An Acero declaration plus its output column names."""

    decl: ac.Declaration
    cols: tuple[str, ...]

    def filter(self, predicate: pc.Expression) -> Rel:
        return Rel(ac.Declaration("filter", ac.FilterNodeOptions(predicate), inputs=[self.decl]), self.cols)

    def select(self, *keep: str, **exprs: pc.Expression) -> Rel:
        names = [*keep, *exprs]
        values = [F(name) for name in keep] + list(exprs.values())
        return Rel(ac.Declaration("project", ac.ProjectNodeOptions(values, names), inputs=[self.decl]), tuple(names))

    def join(self, build: Rel, left_on, right_on=None, how: str = "inner") -> Rel:
        """Hash join with `build` (the right input) as Acero's build side."""
        left_keys = [left_on] if isinstance(left_on, str) else list(left_on)
        right_on = right_on or left_on
        right_keys = [right_on] if isinstance(right_on, str) else list(right_on)
        if how in ("left semi", "left anti"):
            opts, cols = ac.HashJoinNodeOptions(how, left_keys, right_keys), self.cols
        elif how in ("right semi", "right anti"):
            opts, cols = ac.HashJoinNodeOptions(how, left_keys, right_keys), build.cols
        else:
            right_out = [c for c in build.cols if c not in right_keys]
            opts = ac.HashJoinNodeOptions(
                how, left_keys, right_keys, left_output=list(self.cols), right_output=right_out
            )
            cols = (*self.cols, *right_out)
        if len(set(cols)) != len(cols):
            raise ValueError(f"duplicate join output columns: {cols}")
        return Rel(ac.Declaration("hashjoin", opts, inputs=[self.decl, build.decl]), tuple(cols))

    def agg(self, keys: list[str], **aggs: tuple) -> Rel:
        """Aggregate `name=(target, function)`; grouped functions get the hash_ prefix."""
        specs = [(target, f"hash_{fn}" if keys else fn, None, name) for name, (target, fn) in aggs.items()]
        opts = ac.AggregateNodeOptions(specs, keys=keys)
        return Rel(ac.Declaration("aggregate", opts, inputs=[self.decl]), (*keys, *aggs))

    def sort(self, *keys: str, descending: tuple[bool, ...] = ()) -> Rel:
        flags = descending or (False,) * len(keys)
        order = [(k, "descending" if d else "ascending") for k, d in zip(keys, flags, strict=True)]
        return Rel(ac.Declaration("order_by", ac.OrderByNodeOptions(order), inputs=[self.decl]), self.cols)

    def run(self, limit: int | None = None) -> pa.Table:
        table = self.decl.to_table(use_threads=True)
        return table.slice(0, limit) if limit is not None else table

    def materialize(self) -> Rel:
        return source(self.run())

    def scalar(self, column: str):
        return self.run().column(column)[0].as_py()


def source(table: pa.Table) -> Rel:
    return Rel(ac.Declaration("table_source", ac.TableSourceNodeOptions(table)), tuple(table.column_names))


class Plans:
    def __init__(self, tables_dir: Path) -> None:
        self.datasets = {t: ds.dataset(tables_dir / f"{t}.parquet", format="parquet") for t in TPCH_TABLES}

    def scan(self, table: str, *columns: str, where: pc.Expression | None = None) -> Rel:
        """Scan with projection/filter pushdown, then apply the filter row by row."""
        opts = ac.ScanNodeOptions(self.datasets[table], columns=list(columns), filter=where)
        rel = Rel(ac.Declaration("scan", opts), ())
        if where is not None:
            rel = rel.filter(where)
        return rel.select(*columns)

    def region_nations(self, region: str) -> Rel:
        regions = self.scan("region", "r_regionkey", "r_name", where=F("r_name") == region)
        return (self.scan("nation", "n_nationkey", "n_regionkey", "n_name")
                .join(regions, "n_regionkey", "r_regionkey", how="left semi")
                .select("n_nationkey", "n_name"))

    def nation(self, name: str) -> Rel:
        return self.scan("nation", "n_nationkey", "n_name", where=F("n_name") == name).select("n_nationkey")

    def q01(self) -> pa.Table:
        disc_price = revenue()
        charge = disc_price * (dec("1") + F("l_tax")).cast(FACTOR)
        return (
            self.scan("lineitem", "l_returnflag", "l_linestatus", "l_quantity", "l_extendedprice",
                      "l_discount", "l_tax", "l_shipdate", where=F("l_shipdate") <= pc.scalar(date(1998, 9, 2)))
            .select("l_returnflag", "l_linestatus", "l_quantity", "l_extendedprice",
                    disc_price=disc_price, charge=charge, qty_f=F("l_quantity").cast(FLOAT),
                    price_f=F("l_extendedprice").cast(FLOAT), disc_f=F("l_discount").cast(FLOAT))
            .agg(["l_returnflag", "l_linestatus"],
                 sum_qty=("l_quantity", "sum"), sum_base_price=("l_extendedprice", "sum"),
                 sum_disc_price=("disc_price", "sum"), sum_charge=("charge", "sum"),
                 avg_qty=("qty_f", "mean"), avg_price=("price_f", "mean"), avg_disc=("disc_f", "mean"),
                 count_order=([], "count_all"))
            .sort("l_returnflag", "l_linestatus")
            .run()
        )

    def q02(self) -> pa.Table:
        parts = self.scan("part", "p_partkey", "p_mfgr", "p_size", "p_type",
                          where=(F("p_size") == 15) & pc.ends_with(F("p_type"), "BRASS"))
        suppliers = self.scan("supplier", "s_suppkey", "s_nationkey", "s_acctbal", "s_name", "s_address",
                              "s_phone", "s_comment").join(self.region_nations("EUROPE"), "s_nationkey", "n_nationkey")
        offers = (self.scan("partsupp", "ps_partkey", "ps_suppkey", "ps_supplycost")
                  .join(parts.select("p_partkey", "p_mfgr"), "ps_partkey", "p_partkey")
                  .join(suppliers, "ps_suppkey", "s_suppkey")
                  .materialize())
        cheapest = offers.agg(["ps_partkey"], min_cost=("ps_supplycost", "min"))
        return (offers.join(cheapest, ["ps_partkey", "ps_supplycost"], ["ps_partkey", "min_cost"], how="left semi")
                .select("s_acctbal", "s_name", "n_name", "s_address", "s_phone", "s_comment", "p_mfgr",
                        p_partkey=F("ps_partkey"))
                .select("s_acctbal", "s_name", "n_name", "p_partkey", "p_mfgr", "s_address", "s_phone", "s_comment")
                .sort("s_acctbal", "n_name", "s_name", "p_partkey", descending=(True, False, False, False))
                .run(limit=100))

    def q03(self) -> pa.Table:
        cutoff = pc.scalar(date(1995, 3, 15))
        customers = self.scan("customer", "c_custkey", "c_mktsegment", where=F("c_mktsegment") == "BUILDING")
        orders = (self.scan("orders", "o_orderkey", "o_custkey", "o_orderdate", "o_shippriority",
                            where=F("o_orderdate") < cutoff)
                  .join(customers, "o_custkey", "c_custkey", how="left semi")
                  .select("o_orderkey", "o_orderdate", "o_shippriority"))
        return (self.scan("lineitem", "l_orderkey", "l_shipdate", "l_extendedprice", "l_discount",
                          where=F("l_shipdate") > cutoff)
                .join(orders, "l_orderkey", "o_orderkey")
                .select("l_orderkey", "o_orderdate", "o_shippriority", volume=revenue())
                .agg(["l_orderkey", "o_orderdate", "o_shippriority"], revenue=("volume", "sum"))
                .select("l_orderkey", "revenue", "o_orderdate", "o_shippriority")
                .sort("revenue", "o_orderdate", descending=(True, False))
                .run(limit=10))

    def q04(self) -> pa.Table:
        orders = self.scan("orders", "o_orderkey", "o_orderpriority", "o_orderdate",
                           where=during("o_orderdate", date(1993, 7, 1), date(1993, 10, 1)))
        late = self.scan("lineitem", "l_orderkey", "l_commitdate", "l_receiptdate",
                         where=F("l_commitdate") < F("l_receiptdate"))
        return (late.join(orders, "l_orderkey", "o_orderkey", how="right semi")
                .agg(["o_orderpriority"], order_count=([], "count_all"))
                .sort("o_orderpriority")
                .run())

    def q05(self) -> pa.Table:
        nations = self.region_nations("ASIA")
        customers = (self.scan("customer", "c_custkey", "c_nationkey")
                     .join(nations, "c_nationkey", "n_nationkey", how="left semi"))
        orders = (self.scan("orders", "o_orderkey", "o_custkey", "o_orderdate",
                            where=during("o_orderdate", date(1994, 1, 1), date(1995, 1, 1)))
                  .join(customers, "o_custkey", "c_custkey")
                  .select("o_orderkey", "c_nationkey"))
        suppliers = (self.scan("supplier", "s_suppkey", "s_nationkey")
                     .join(nations, "s_nationkey", "n_nationkey", how="left semi"))
        return (self.scan("lineitem", "l_orderkey", "l_suppkey", "l_extendedprice", "l_discount")
                .join(orders, "l_orderkey", "o_orderkey")
                .join(suppliers, ["l_suppkey", "c_nationkey"], ["s_suppkey", "s_nationkey"])
                .join(nations, "c_nationkey", "n_nationkey")
                .select("n_name", volume=revenue())
                .agg(["n_name"], revenue=("volume", "sum"))
                .sort("revenue", descending=(True,))
                .run())

    def q06(self) -> pa.Table:
        where = (during("l_shipdate", date(1994, 1, 1), date(1995, 1, 1))
                 & (F("l_discount") >= dec("0.05")) & (F("l_discount") <= dec("0.07"))
                 & (F("l_quantity") < dec("24")))
        return (self.scan("lineitem", "l_shipdate", "l_discount", "l_quantity", "l_extendedprice", where=where)
                .select(volume=F("l_extendedprice") * F("l_discount"))
                .agg([], revenue=("volume", "sum"))
                .run())

    def q07(self) -> pa.Table:
        nations = self.scan("nation", "n_nationkey", "n_name", where=pc.is_in(F("n_name"), pa.array(["FRANCE", "GERMANY"])))
        suppliers = (self.scan("supplier", "s_suppkey", "s_nationkey")
                     .join(nations, "s_nationkey", "n_nationkey")
                     .select("s_suppkey", supp_nation=F("n_name")))
        customers = (self.scan("customer", "c_custkey", "c_nationkey")
                     .join(nations, "c_nationkey", "n_nationkey")
                     .select("c_custkey", cust_nation=F("n_name")))
        orders = (self.scan("orders", "o_orderkey", "o_custkey")
                  .join(customers, "o_custkey", "c_custkey")
                  .select("o_orderkey", "cust_nation"))
        return (self.scan("lineitem", "l_orderkey", "l_suppkey", "l_shipdate", "l_extendedprice", "l_discount",
                          where=during("l_shipdate", date(1995, 1, 1), date(1997, 1, 1)))
                .join(suppliers, "l_suppkey", "s_suppkey")
                .join(orders, "l_orderkey", "o_orderkey")
                .filter(F("supp_nation") != F("cust_nation"))
                .select("supp_nation", "cust_nation", l_year=pc.year(F("l_shipdate")), volume=revenue())
                .agg(["supp_nation", "cust_nation", "l_year"], revenue=("volume", "sum"))
                .sort("supp_nation", "cust_nation", "l_year")
                .run())

    def q08(self) -> pa.Table:
        parts = self.scan("part", "p_partkey", "p_type", where=F("p_type") == "ECONOMY ANODIZED STEEL")
        customers = (self.scan("customer", "c_custkey", "c_nationkey")
                     .join(self.region_nations("AMERICA"), "c_nationkey", "n_nationkey", how="left semi"))
        orders = (self.scan("orders", "o_orderkey", "o_custkey", "o_orderdate",
                            where=during("o_orderdate", date(1995, 1, 1), date(1997, 1, 1)))
                  .join(customers, "o_custkey", "c_custkey", how="left semi")
                  .select("o_orderkey", "o_orderdate"))
        suppliers = (self.scan("supplier", "s_suppkey", "s_nationkey")
                     .join(self.scan("nation", "n_nationkey", "n_name"), "s_nationkey", "n_nationkey")
                     .select("s_suppkey", "n_name"))
        volume = revenue()
        brazil = pc.if_else(F("n_name") == "BRAZIL", volume, dec("0").cast(REVENUE))
        return (self.scan("lineitem", "l_partkey", "l_orderkey", "l_suppkey", "l_extendedprice", "l_discount")
                .join(parts, "l_partkey", "p_partkey", how="left semi")
                .join(orders, "l_orderkey", "o_orderkey")
                .join(suppliers, "l_suppkey", "s_suppkey")
                .select(o_year=pc.year(F("o_orderdate")), brazil=brazil, volume=volume)
                .agg(["o_year"], brazil=("brazil", "sum"), total=("volume", "sum"))
                .select("o_year", mkt_share=F("brazil").cast(FLOAT) / F("total").cast(FLOAT))
                .sort("o_year")
                .run())

    def q09(self) -> pa.Table:
        parts = self.scan("part", "p_partkey", "p_name", where=pc.match_substring(F("p_name"), "green"))
        costs = (self.scan("partsupp", "ps_partkey", "ps_suppkey", "ps_supplycost")
                 .join(parts, "ps_partkey", "p_partkey", how="left semi")
                 .join(self.scan("supplier", "s_suppkey", "s_nationkey"), "ps_suppkey", "s_suppkey"))
        profit = (self.scan("lineitem", "l_partkey", "l_suppkey", "l_orderkey", "l_quantity",
                            "l_extendedprice", "l_discount")
                  .join(costs, ["l_partkey", "l_suppkey"], ["ps_partkey", "ps_suppkey"])
                  .select("l_orderkey", "s_nationkey",
                          amount=revenue() - F("ps_supplycost") * F("l_quantity")))
        return (self.scan("orders", "o_orderkey", "o_orderdate")
                .join(profit, "o_orderkey", "l_orderkey")
                .select("s_nationkey", o_year=pc.year(F("o_orderdate")), amount=F("amount"))
                .agg(["s_nationkey", "o_year"], sum_profit=("amount", "sum"))
                .join(self.scan("nation", "n_nationkey", "n_name"), "s_nationkey", "n_nationkey")
                .select("o_year", "sum_profit", nation=F("n_name"))
                .select("nation", "o_year", "sum_profit")
                .sort("nation", "o_year", descending=(False, True))
                .run())

    def q10(self) -> pa.Table:
        orders = self.scan("orders", "o_orderkey", "o_custkey", "o_orderdate",
                           where=during("o_orderdate", date(1993, 10, 1), date(1994, 1, 1)))
        by_customer = (self.scan("lineitem", "l_orderkey", "l_returnflag", "l_extendedprice", "l_discount",
                                 where=F("l_returnflag") == "R")
                       .join(orders.select("o_orderkey", "o_custkey"), "l_orderkey", "o_orderkey")
                       .select("o_custkey", volume=revenue())
                       .agg(["o_custkey"], revenue=("volume", "sum")))
        return (self.scan("customer", "c_custkey", "c_name", "c_acctbal", "c_address", "c_phone", "c_comment",
                          "c_nationkey")
                .join(by_customer, "c_custkey", "o_custkey")
                .join(self.scan("nation", "n_nationkey", "n_name"), "c_nationkey", "n_nationkey")
                .select("c_custkey", "c_name", "revenue", "c_acctbal", "n_name", "c_address", "c_phone", "c_comment")
                .sort("revenue", descending=(True,))
                .run(limit=20))

    def q11(self) -> pa.Table:
        suppliers = (self.scan("supplier", "s_suppkey", "s_nationkey")
                     .join(self.nation("GERMANY"), "s_nationkey", "n_nationkey", how="left semi"))
        values = (self.scan("partsupp", "ps_partkey", "ps_suppkey", "ps_availqty", "ps_supplycost")
                  .join(suppliers, "ps_suppkey", "s_suppkey", how="left semi")
                  .select("ps_partkey",
                          stock=F("ps_supplycost") * F("ps_availqty").cast(pa.decimal128(19, 0)))
                  .agg(["ps_partkey"], value=("stock", "sum"))
                  .materialize())
        total = values.agg([], total=("value", "sum")).scalar("total")
        # value has two decimal places, so value > t exactly when value > floor(t, 2).
        threshold = (total * Decimal("0.0001")).quantize(Decimal("0.01"), rounding=ROUND_FLOOR)
        return (values.filter(F("value") > pc.scalar(threshold))
                .sort("value", descending=(True,))
                .run())

    def q12(self) -> pa.Table:
        lines = self.scan("lineitem", "l_orderkey", "l_shipmode", "l_shipdate", "l_commitdate", "l_receiptdate",
                          where=(pc.is_in(F("l_shipmode"), pa.array(["MAIL", "SHIP"]))
                                 & during("l_receiptdate", date(1994, 1, 1), date(1995, 1, 1))
                                 & (F("l_commitdate") < F("l_receiptdate"))
                                 & (F("l_shipdate") < F("l_commitdate"))))
        high = pc.is_in(F("o_orderpriority"), pa.array(["1-URGENT", "2-HIGH"]))
        one, zero = pc.scalar(1), pc.scalar(0)
        return (self.scan("orders", "o_orderkey", "o_orderpriority")
                .join(lines.select("l_orderkey", "l_shipmode"), "o_orderkey", "l_orderkey")
                .select("l_shipmode", high=pc.if_else(high, one, zero), low=pc.if_else(high, zero, one))
                .agg(["l_shipmode"], high_line_count=("high", "sum"), low_line_count=("low", "sum"))
                # DuckDB writes the two HUGEINT sums as DOUBLE in the golden Parquet.
                .select("l_shipmode", high_line_count=F("high_line_count").cast(FLOAT),
                        low_line_count=F("low_line_count").cast(FLOAT))
                .sort("l_shipmode")
                .run())

    def q13(self) -> pa.Table:
        counts = (self.scan("orders", "o_custkey", "o_comment",
                            where=~pc.match_like(F("o_comment"), "%special%requests%"))
                  .agg(["o_custkey"], orders=([], "count_all")))
        return (self.scan("customer", "c_custkey")
                .join(counts, "c_custkey", "o_custkey", how="left outer")
                .select(c_count=pc.coalesce(F("orders"), pc.scalar(0)))
                .agg(["c_count"], custdist=([], "count_all"))
                .sort("custdist", "c_count", descending=(True, True))
                .run())

    def q14(self) -> pa.Table:
        lines = self.scan("lineitem", "l_partkey", "l_shipdate", "l_extendedprice", "l_discount",
                          where=during("l_shipdate", date(1995, 9, 1), date(1995, 10, 1)))
        volume = revenue()
        promo = pc.if_else(pc.starts_with(F("p_type"), "PROMO"), volume, dec("0").cast(REVENUE))
        return (self.scan("part", "p_partkey", "p_type")
                .join(lines, "p_partkey", "l_partkey")
                .select(promo=promo, volume=volume)
                .agg([], promo=("promo", "sum"), total=("volume", "sum"))
                .select(promo_revenue=pc.scalar(100.0) * F("promo").cast(FLOAT) / F("total").cast(FLOAT))
                .run())

    def q15(self) -> pa.Table:
        revenues = (self.scan("lineitem", "l_suppkey", "l_shipdate", "l_extendedprice", "l_discount",
                              where=during("l_shipdate", date(1996, 1, 1), date(1996, 4, 1)))
                    .select("l_suppkey", volume=revenue())
                    .agg(["l_suppkey"], total_revenue=("volume", "sum"))
                    .materialize())
        maximum = revenues.agg([], maximum=("total_revenue", "max")).scalar("maximum")
        leaders = revenues.filter(F("total_revenue") == pc.scalar(maximum))
        return (self.scan("supplier", "s_suppkey", "s_name", "s_address", "s_phone")
                .join(leaders, "s_suppkey", "l_suppkey")
                .sort("s_suppkey")
                .run())

    def q16(self) -> pa.Table:
        parts = self.scan("part", "p_partkey", "p_brand", "p_type", "p_size",
                          where=((F("p_brand") != "Brand#45")
                                 & ~pc.starts_with(F("p_type"), "MEDIUM POLISHED")
                                 & pc.is_in(F("p_size"), pa.array([49, 14, 23, 45, 19, 3, 36, 9], pa.int32()))))
        complaints = self.scan("supplier", "s_suppkey", "s_comment",
                               where=pc.match_like(F("s_comment"), "%Customer%Complaints%"))
        return (self.scan("partsupp", "ps_partkey", "ps_suppkey")
                .join(parts, "ps_partkey", "p_partkey")
                .join(complaints, "ps_suppkey", "s_suppkey", how="left anti")
                .agg(["p_brand", "p_type", "p_size"], supplier_cnt=("ps_suppkey", "count_distinct"))
                .sort("supplier_cnt", "p_brand", "p_type", "p_size", descending=(True, False, False, False))
                .run())

    def q17(self) -> pa.Table:
        parts = self.scan("part", "p_partkey", "p_brand", "p_container",
                          where=(F("p_brand") == "Brand#23") & (F("p_container") == "MED BOX"))
        lines = (self.scan("lineitem", "l_partkey", "l_quantity", "l_extendedprice")
                 .join(parts, "l_partkey", "p_partkey", how="left semi")
                 .select("l_partkey", "l_extendedprice", qty=F("l_quantity").cast(FLOAT))
                 .materialize())
        averages = lines.agg(["l_partkey"], avg_qty=("qty", "mean")).select(partkey=F("l_partkey"),
                                                                            avg_qty=F("avg_qty"))
        return (lines.join(averages, "l_partkey", "partkey")
                .filter(F("qty") < pc.scalar(0.2) * F("avg_qty"))
                .agg([], total=("l_extendedprice", "sum"))
                .select(avg_yearly=F("total").cast(FLOAT) / pc.scalar(7.0))
                .run())

    def q18(self) -> pa.Table:
        total = "sum(l_quantity)"
        large = (self.scan("lineitem", "l_orderkey", "l_quantity")
                 .agg(["l_orderkey"], **{total: ("l_quantity", "sum")})
                 .filter(F(total) > dec("300")))
        orders = (self.scan("orders", "o_orderkey", "o_custkey", "o_orderdate", "o_totalprice")
                  .join(large, "o_orderkey", "l_orderkey"))
        return (self.scan("customer", "c_custkey", "c_name")
                .join(orders, "c_custkey", "o_custkey")
                .select("c_name", "c_custkey", "o_orderkey", "o_orderdate", "o_totalprice", total)
                .sort("o_totalprice", "o_orderdate", descending=(True, False))
                .run(limit=100))

    def q19(self) -> pa.Table:
        brand, container, size = F("p_brand"), F("p_container"), F("p_size")

        def branch(name: str, max_size: int, containers: list[str]) -> pc.Expression:
            return ((brand == name) & (size <= max_size)
                    & pc.is_in(container, pa.array(containers)))

        parts = self.scan("part", "p_partkey", "p_brand", "p_container", "p_size",
                          where=(size >= 1) & (branch("Brand#12", 5, ["SM CASE", "SM BOX", "SM PACK", "SM PKG"])
                                               | branch("Brand#23", 10, ["MED BAG", "MED BOX", "MED PKG", "MED PACK"])
                                               | branch("Brand#34", 15, ["LG CASE", "LG BOX", "LG PACK", "LG PKG"])))
        qty = F("l_quantity")

        def between(lo: str, hi: str) -> pc.Expression:
            return (qty >= dec(lo)) & (qty <= dec(hi))

        lines = self.scan("lineitem", "l_partkey", "l_quantity", "l_extendedprice", "l_discount", "l_shipmode",
                          "l_shipinstruct",
                          where=(pc.is_in(F("l_shipmode"), pa.array(["AIR", "AIR REG"]))
                                 & (F("l_shipinstruct") == "DELIVER IN PERSON") & between("1", "30")))
        return (lines.join(parts.select("p_partkey", "p_brand"), "l_partkey", "p_partkey")
                .filter(((brand == "Brand#12") & between("1", "11"))
                        | ((brand == "Brand#23") & between("10", "20"))
                        | ((brand == "Brand#34") & between("20", "30")))
                .select(volume=revenue())
                .agg([], revenue=("volume", "sum"))
                .run())

    def q20(self) -> pa.Table:
        forest = self.scan("part", "p_partkey", "p_name", where=pc.starts_with(F("p_name"), "forest"))
        suppliers = (self.scan("supplier", "s_suppkey", "s_nationkey", "s_name", "s_address")
                     .join(self.nation("CANADA"), "s_nationkey", "n_nationkey", how="left semi"))
        supply = (self.scan("partsupp", "ps_partkey", "ps_suppkey", "ps_availqty")
                  .join(forest, "ps_partkey", "p_partkey", how="left semi")
                  .join(suppliers.select("s_suppkey"), "ps_suppkey", "s_suppkey", how="left semi"))
        shipped = (self.scan("lineitem", "l_partkey", "l_suppkey", "l_shipdate", "l_quantity",
                             where=during("l_shipdate", date(1994, 1, 1), date(1995, 1, 1)))
                   .join(forest, "l_partkey", "p_partkey", how="left semi")
                   .agg(["l_partkey", "l_suppkey"], qty=("l_quantity", "sum")))
        # ps_availqty > 0.5 * qty, kept exact as 2 * ps_availqty > qty.
        excess = (shipped.join(supply, ["l_partkey", "l_suppkey"], ["ps_partkey", "ps_suppkey"])
                  .filter(F("ps_availqty").cast(pa.decimal128(19, 0)) * dec("2") > F("qty")))
        return (suppliers.join(excess, "s_suppkey", "l_suppkey", how="left semi")
                .select("s_name", "s_address")
                .sort("s_name")
                .run())

    def q21(self) -> pa.Table:
        suppliers = (self.scan("supplier", "s_suppkey", "s_nationkey", "s_name")
                     .join(self.nation("SAUDI ARABIA"), "s_nationkey", "n_nationkey", how="left semi"))
        late = F("l_receiptdate") > F("l_commitdate")
        # Per order: does it have more than one supplier, and exactly one late supplier?
        # When it does, every late line on the order belongs to that supplier.
        per_order = (self.scan("lineitem", "l_orderkey", "l_suppkey", "l_receiptdate", "l_commitdate")
                     .select("l_orderkey", "l_suppkey",
                             late_supp=pc.if_else(late, F("l_suppkey"), pc.scalar(pa.scalar(None, pa.int64()))))
                     .agg(["l_orderkey"], min_supp=("l_suppkey", "min"), max_supp=("l_suppkey", "max"),
                          min_late=("late_supp", "min"), max_late=("late_supp", "max"),
                          late_lines=("late_supp", "count"))
                     .filter((F("min_supp") != F("max_supp")) & (F("min_late") == F("max_late")))
                     .select("l_orderkey", "late_lines", late_supp=F("min_late")))
        waiting = (per_order.join(suppliers.select("s_suppkey", "s_name"), "late_supp", "s_suppkey"))
        finished = self.scan("orders", "o_orderkey", "o_orderstatus", where=F("o_orderstatus") == "F")
        return (finished.join(waiting, "o_orderkey", "l_orderkey", how="right semi")
                .agg(["s_name"], numwait=("late_lines", "sum"))
                .sort("numwait", "s_name", descending=(True, False))
                .run(limit=100))

    def q22(self) -> pa.Table:
        codes = pa.array(["13", "31", "23", "29", "30", "18", "17"])
        customers = (self.scan("customer", "c_custkey", "c_phone", "c_acctbal")
                     .select("c_custkey", "c_acctbal", cntrycode=pc.utf8_slice_codeunits(F("c_phone"), 0, 2))
                     .filter(pc.is_in(F("cntrycode"), codes))
                     .materialize())
        average = (customers.filter(F("c_acctbal") > dec("0"))
                   .select(balance=F("c_acctbal").cast(FLOAT))
                   .agg([], avg_balance=("balance", "mean"))
                   .scalar("avg_balance"))
        rich = customers.filter(F("c_acctbal").cast(FLOAT) > pc.scalar(average))
        return (self.scan("orders", "o_custkey")
                .join(rich, "o_custkey", "c_custkey", how="right anti")
                .agg(["cntrycode"], numcust=([], "count_all"), totacctbal=("c_acctbal", "sum"))
                .sort("cntrycode")
                .run())

    def query(self, qid: int) -> Callable[[], pa.Table]:
        return getattr(self, f"q{qid:02d}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data-dir", type=Path, required=True)
    parser.add_argument("--threads", type=int, default=8)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--queries", help="Comma-separated query numbers, e.g. 1,6")
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    pa.set_cpu_count(args.threads)
    data_dir = args.data_dir.resolve()
    plans = Plans(data_dir / "tables")
    records = harness.time_queries(
        data_dir, lambda qid: plans.query(qid)(), runs=args.runs, queries=harness.parse_queries(args.queries)
    )
    report = harness.build_report(
        engine="acero",
        version=pa.__version__,
        data_dir=data_dir,
        threads=args.threads,
        runs=args.runs,
        records=records,
        settings={"cpu_threads": pa.cpu_count(), "io_threads": pa.io_thread_count()},
    )
    harness.write_report(report, args.out)


if __name__ == "__main__":
    main()
