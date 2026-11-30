"""Compare SQL results with DuckDB. The TPC-H files come from tpch_queries() in 2.0.1."""
from datetime import date
import json
import os
from pathlib import Path

import duckdb
import pyarrow as pa
import pytest

import quixote as qe
from runtime_factory import make_runtime


@pytest.fixture
def tables():
    return {
        "t": pa.record_batch({"id": [1, 1, 2, 3], "v": [1, 3, 4, None],
                              "s": ["A", "b", None, "z"], "d": [date(2020, 2, 29)] * 4}),
        "u": pa.record_batch({"id": pa.array([1, 2, 4], pa.int32()), "w": [2, 4, 8]}),
    }


@pytest.mark.parametrize("sql", [
    "select * from t where id between 1 and 2 and v not in (3, 5) order by id, v limit 2",
    "select distinct t.id from t order by 1 desc",
    "with x as (select id, v from t), y as (select * from x where v > 2) "
    "select id, sum(v * 2) / sum(id) as ratio from y group by 1 having count(*) > 0 order by id",
    "select case when s like 'A%' then lower(s) else coalesce(s, 'na') end as label, "
    "cast(v as double) as n, extract(month from d) as m from t order by label, n",
    "select row_number() over(partition by id order by v) as rn, "
    "lag(s,1,'?') over(partition by id order by v) as prev, "
    "sum(v) over(order by id) as total from t order by id, v",
    "select a.id, b.w from t a cross join u b order by a.id,b.w",
    "select a.id, b.w from t a, u b where a.id=b.id and a.v<=b.w order by 1,2",
    "select t.* from t left semi join u on u.id=t.id order by id,v",
    "select t.* from t left anti join u on u.id=t.id order by id,v",
    "select cast(null as bigint) as n, cast(null as varchar) as s, coalesce(null, 'x') as x",
    "select case when v>1 then s end as label, s || '!' as strict, "
    "concat(s,'!') as joined, length(trim(s)) as n from t order by id,v",
    "select extract(year from date '2000-02-29') as y, cast(12.25 as decimal(6,2)) as d",
    "select id, rank() over(order by id) as r, dense_rank() over(order by id) as dr, "
    "lead(v) over(order by id,v) as next, count(*) over() as n from t order by id,v",
    "select x.id, y.v from (select * from t where id=2) x join "
    "(select * from t where v=4) y on x.id=y.id",
    "with x as (select * from t where id=2) select a.v, b.v as w from x a join x b on a.id=b.id",
    "select id, sum(v) as total from t group by id having total >= 4 order by total desc, id",
    "select case when 2.5 in (1.5, 2.5, null) then 1 else 0 end as member",
    "select cast(2.5 as integer) as d, cast(cast(2.5 as double) as integer) as f, "
    "cast(-1.55 as decimal(4,1)) as m",
    "select distinct cast(v as decimal(30,2)) as d from t order by d",
    "select cast(v as decimal(30,2)) as d, count(*) as n from t group by 1 order by d",
    "select starts_with(s,'A') as a, ends_with(s,'z') as z, contains(s,'b') as b, "
    "substr(upper(trim(s)),1,2) as head, char_length(ltrim(rtrim(s))) as n "
    "from t where s is not null and s not like 'zz%' order by id desc,v nulls first",
    "select avg(v) over(partition by id) as a, min(v) over() as lo, "
    "max(v) over(order by id) as hi, count(v) over() as n from t order by id,v",
    *[f"select a.id as i, b.id as j, v,w from t a {how} join u b "
      "on a.id=b.id and a.v=b.w and a.s <> 'z' order by i,j,v,w"
      for how in ("inner", "left", "right", "full outer")],
])
def test_duckdb_parity(sql, tables):
    with duckdb.connect() as db, make_runtime() as rt, qe.Session(rt) as session:
        for name, source in tables.items():
            db.register(name, source)
        reference = sql.replace("left semi join", "semi join").replace("left anti join", "anti join")
        expected = db.sql(reference).to_arrow_table()
        actual = pa.table(session.sql(sql, tables=tables).collect())
        assert actual.schema.types == expected.schema.types
        assert actual.column_names == expected.column_names
        assert actual.to_pylist() == expected.to_pylist()


def test_sql_errors(tables):
    with make_runtime() as rt, qe.Session(rt) as session:
        for sql, message in [
            ("select id from t join u on t.id=u.id", "ambiguous"),
            ("select v from missing", "unknown table"),
            ("select\n missing from t", "unknown column"),
            ("select id from", "expected"),
            ("select " + "(" * 512 + "1" + ")" * 512, "nesting"),
            ("select " + "+".join(["1"] * 1000), "nesting"),
        ]:
            with pytest.raises(ValueError, match=rf"line \d+, column \d+.*{message}"):
                session.sql(sql, tables=tables)


@pytest.mark.parametrize("qid", [1, 3, 5, 6, 10, 12, 14, 19])
def test_tpch_sql(qid):
    data = os.environ.get("QUIXOTE_SQL_TPCH_DATA")
    if not data:
        pytest.skip("set QUIXOTE_SQL_TPCH_DATA to a generated TPC-H dataset")
    import pyarrow.parquet as pq
    root = Path(data)
    assert json.loads((root / "manifest.json").read_text())["duckdb_package"] == duckdb.__version__
    sources = {p.stem: p for p in (root / "tables").glob("*.parquet")}
    sql = (Path(__file__).parent.parent / "fixtures" / "sql" / f"q{qid:02}.sql").read_text()
    with make_runtime(memory_limit="3 GiB") as rt, qe.Session(rt, query_memory_limit="2 GiB") as session:
        result = pa.table(session.sql(sql, tables=sources).collect())
        expected = pq.read_table(root / "golden" / f"q{qid:02}.parquet")
        assert result.column_names == expected.column_names
        assert result.to_pylist() == expected.to_pylist()
        with duckdb.connect(config={"threads": 1}) as db:
            for name, path in sources.items():
                db.read_parquet(str(path)).create_view(name)
            direct = db.sql(sql).to_arrow_table()
            assert result.schema.types == direct.schema.types
            assert result.to_pylist() == direct.to_pylist()


def test_registered_sources_and_budget(tables):
    with make_runtime() as rt, qe.Session(rt) as session:
        session.register("t", tables["t"])
        query = session.sql("select count(*) as n from t")
        assert pa.table(query.collect())["n"].to_pylist() == [4]
        override = session.from_arrow(tables["u"])
        assert pa.table(session.sql("select count(*) as n from t", tables={"t": override}).collect())["n"].to_pylist() == [3]
        with pytest.raises(qe.ResourceLimitError):
            session.sql("select * from t order by v").collect(memory_limit=1)
        assert pa.table(query.collect())["n"].to_pylist() == [4]


def test_catalog_only_opens_referenced_sources(tables):
    with make_runtime() as rt, qe.Session(rt) as session:
        session.register("unrelated", object())
        session.register("Sales", tables["t"])
        result = session.sql("select count(*) as n from SALES", tables={"sales": tables["u"]})
        assert pa.table(result.collect())["n"].to_pylist() == [3]


def test_untyped_null():
    with make_runtime() as rt, qe.Session(rt) as session:
        result = pa.table(session.sql("select null as n").collect())
        assert result.schema.types == [pa.int32()]
        assert result.to_pylist() == [{"n": None}]


def test_registered_producer_can_release_its_session():
    import gc
    import weakref

    class Source:
        def __init__(self, session):
            self.session = session

        def __arrow_c_array__(self):
            return pa.record_batch({"v": [7]}).__arrow_c_array__()

    with make_runtime() as runtime:
        session = qe.Session(runtime)
        source = Source(session)
        session.register("input", source)
        assert pa.table(session.sql("select * from input").collect())["v"].to_pylist() == [7]
        ref = weakref.ref(source)
        del source, session
        gc.collect()
        assert ref() is None


def test_date_arithmetic_and_byte_length(tables):
    with duckdb.connect() as db, make_runtime() as rt, qe.Session(rt) as session:
        db.register("t", tables["t"])
        expected = db.sql("""
            select d + 2 as shifted, d - date '2020-01-01' as days,
                   octet_length(encode('雪')) as bytes from t
        """).to_arrow_table()
        result = pa.table(session.sql("""
            select date_add_days(d, 2) as shifted,
                   date_diff_days(d, date '2020-01-01') as days,
                   byte_length('雪') as bytes from t
        """, tables=tables).collect())
        assert result.to_pylist() == expected.to_pylist()
