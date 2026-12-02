from datetime import date

import pyarrow as pa
import pytest

import quixote as qe
from runtime_factory import make_runtime


def test_date32_calendar_across_two_gregorian_cycles():
    duckdb = pytest.importorskip("duckdb")
    epoch = date(1970, 1, 1)
    first = (date(1600, 1, 1) - epoch).days
    end = (date(2401, 1, 1) - epoch).days
    days = pa.array(range(first - 1, end), pa.int32()).view(pa.date32()).slice(1)
    dates = pa.table({"d": days})
    with duckdb.connect(config={"threads": 1}) as db:
        db.register("dates", dates)
        expected = db.sql("""
            select year(d)::bigint, month(d)::integer, day(d)::integer,
                   date_trunc('year', d)::date, date_trunc('month', d)::date,
                   date_trunc('day', d)::date from dates
        """).to_arrow_table()
    d = qe.col("d")
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        parts = session.from_arrow(dates).select(
            d.year(), d.month(), d.day(), *(d.date_trunc(unit) for unit in ("year", "month", "day")))
        actual = pa.table(parts.collect())
    assert actual.rename_columns(expected.column_names).equals(expected)
