"""Compute TPC-H Q6 revenue from a lineitem Parquet file."""
import argparse
import datetime as dt
from decimal import Decimal

import pyarrow as pa
import quixote as qe


def q6(session, path):
    scan = session.scan_parquet(path, columns=[
        "l_shipdate", "l_quantity", "l_extendedprice", "l_discount",
    ])
    shipdate = qe.col("l_shipdate")
    discount = qe.col("l_discount")
    selected = (
        scan.filter(shipdate >= dt.date(1994, 1, 1))
        .filter(shipdate < dt.date(1995, 1, 1))
        .filter(discount >= Decimal("0.05"))
        .filter(discount <= Decimal("0.07"))
        .filter(qe.col("l_quantity") < Decimal("24"))
    )
    revenue = (qe.col("l_extendedprice") * discount).sum().alias("revenue")
    return selected.select(revenue)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lineitem")
    parser.add_argument("--cpu-executor", choices=("thread_pool", "tbb"), default="thread_pool")
    args = parser.parse_args()
    with qe.Runtime(cpu_threads=4, io_threads=2, cpu_executor=args.cpu_executor) as runtime:
        with qe.Session(runtime) as session:
            print(pa.table(q6(session, args.lineitem).collect()))
