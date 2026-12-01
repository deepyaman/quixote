"""Compare SQL results with DuckDB."""
from datetime import date
import gc
import locale
from time import thread_time_ns
import weakref

import duckdb
import pyarrow as pa
import pytest

import quixote as qe
from runtime_factory import make_runtime


class ArraySource:
    def __init__(self, session):
        self.session = session

    def __arrow_c_array__(self):
        return pa.record_batch({"v": [7]}).__arrow_c_array__()


class StreamSource:
    def __init__(self, session):
        self.session = session

    def __arrow_c_stream__(self):
        return pa.table({"v": [7]}).__arrow_c_stream__()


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
    "select coalesce(v>2,false) as b, coalesce(cast(v as decimal(8,2)),-1.25) as d, "
    "coalesce(s, 'x') as label, coalesce(id,cast(2147483647+1 as bigint)) as n "
    "from t order by id,v",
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
    "select 1 as x from t having true",
    "select 1 as x from t where id < 0 having true",
    "select 1 as x from t having false",
    "select t.id from t group by id order by id",
    "select id from t group by t.id order by id",
    "select t.id + 1 as n from t group by id + 1 order by n",
    "select id + 1 as n from t group by t.id + 1 order by n",
    "select distinct id from t order by t.id",
    "select distinct id + 1 as n from t order by t.id + 1",
    "select lower(null) as l, length(null) as n, starts_with(null, 'x') as p, "
    "substr(null,1,2) as s, starts_with('abc',null) as c, 'a' like null as m, "
    "upper(trim(null)) as u, substr('abc', null, 2) as i, substr('abc', 1, null) as j, "
    "ends_with('abc', cast(null as varchar)) as e",
    "select cast(null as varchar) as s from t group by null",
    "select cast(null as varchar) as s from t where id < 0 group by null",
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


def test_scientific_literals():
    original_locale = locale.setlocale(locale.LC_NUMERIC)
    try:
        # Minimal wheel images may only provide the C locale.
        for candidate in ("de_DE.UTF-8", "fr_FR.UTF-8", "C"):
            try:
                locale.setlocale(locale.LC_NUMERIC, candidate)
                break
            except locale.Error:
                continue
        with make_runtime() as rt, qe.Session(rt) as session:
            query = session.sql("select 1.25e+2 as a, -2.5E-1 as b, "
                                "5e-324 as tiny, 0.0e-9999 as zero")
            result = pa.table(query.collect())
            assert result.schema.types == [pa.float64()] * 4
            assert result.to_pylist() == [{"a": 125.0, "b": -0.25, "tiny": 5e-324, "zero": 0.0}]
            for literal in ("1e9999", "1e-9999"):
                with pytest.raises(ValueError, match=rf"line 2, column 3: invalid number {literal}$"):
                    session.sql(f"select\n  {literal}")
    finally:
        locale.setlocale(locale.LC_NUMERIC, original_locale)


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


@pytest.mark.parametrize("kind", ["producer", "query", "derived", "group", "join", "sql", "stream"])
def test_registered_producer_can_release_its_session(kind):
    with make_runtime() as runtime:
        session = qe.Session(runtime)
        source = StreamSource(session) if kind == "stream" else ArraySource(session)
        if kind == "producer":
            session.register("input", source)
        elif kind in ("query", "stream"):
            session.register("input", session.from_arrow(source))
        elif kind == "derived":
            session.register("input", session.from_arrow(source).select("v").limit(1))
        elif kind == "group":
            session.register("input", session.from_arrow(source).group_by("v").agg())
        elif kind == "join":
            left = session.from_arrow(pa.record_batch({"id": [7]}))
            session.register("input", left.join(session.from_arrow(source), left_on="id", right_on="v"))
        else:
            session.register("input", session.sql("select v from t", tables={"t": source}))
        assert pa.table(session.sql("select v from input").collect())["v"].to_pylist() == [7]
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


@pytest.mark.parametrize("sql", [
    "select id from t having true",
    "select 1 from t having id = 1",
    "select a.id+1 from t a join t b on a.id=b.id group by b.id+1",
    "select id+1 from t a join t b on a.id=b.id group by a.id+1",
    "select lower(cast(null as integer))",
    "select starts_with(42, null)",
])
def test_invalid_group_and_function_operands(sql, tables):
    with make_runtime() as rt, qe.Session(rt) as session:
        with pytest.raises(ValueError, match="SQL line"):
            session.sql(sql, tables=tables)


def test_contextual_date_nulls():
    with duckdb.connect() as db, make_runtime() as rt, qe.Session(rt) as session:
        actual = pa.table(session.sql(
            "select date_add_days(null, 2) as shifted, "
            "date_diff_days(date '2020-01-01', null) as days, extract(year from null) as y"
        ).collect())
        expected = db.sql(
            "select cast(null as date) + 2 as shifted, "
            "date '2020-01-01' - cast(null as date) as days, year(cast(null as date)) as y"
        ).to_arrow_table()
        assert actual.equals(expected)


@pytest.mark.parametrize("retain", [
    lambda query: query.limit(1),
    lambda query: query.collect(),
    lambda query: next(query.collect().iter_batches()),
    lambda query: query.stream(),
    lambda query: pa.table(query.collect()).column("v"),
    lambda query: pa.table(query.stream()).column("v"),
], ids=["query", "result", "batch", "stream", "exported-result", "exported-stream"])
def test_live_output_keeps_registered_source_reachable(retain):
    with make_runtime() as runtime:
        source = ArraySource(qe.Session(runtime))
        query = source.session.from_arrow(source)
        source.session.register("q", query)
        source.session.register("alias", query.select("v"))
        output = retain(query)
        ref = weakref.ref(source)
        del source, query
        gc.collect()
        assert ref() is not None
        assert pa.table(ref().session.sql("select v from alias").collect())["v"].to_pylist() == [7]
        del output
        gc.collect()
        assert ref() is None


@pytest.mark.parametrize("close_cursor", [lambda cursor: cursor.close(), pa.table],
                         ids=["closed", "exported"])
def test_closed_or_exported_cursor_releases_registered_source(close_cursor):
    with make_runtime() as runtime:
        source = ArraySource(qe.Session(runtime))
        query = source.session.from_arrow(source)
        source.session.register("q", query)
        cursor = query.stream()
        close_cursor(cursor)
        ref = weakref.ref(source)
        del source, query
        gc.collect()
        assert ref() is None


@pytest.mark.parametrize("empty", [True, False])
def test_explicit_join_binds_before_comma(empty):
    with make_runtime() as rt, qe.Session(rt) as session:
        a = "select 7 as n" + (" where false" if empty else "")
        result = pa.table(session.sql(
            f"select a.n,b.id,c.id as k from ({a}) a, (select 1 as id) b "
            "right join (select 2 as id) c on b.id=c.id"
        ).collect())
        assert result.to_pylist() == ([] if empty else [{"n": 7, "id": None, "k": 2}])
        with pytest.raises(ValueError, match="unknown column"):
            session.sql("select * from (select 1 as k) a, (select 2 as i) b "
                        "join (select 3 as j) c on a.k=c.j")


def test_anonymous_star_preserves_both_inputs():
    with make_runtime() as rt, qe.Session(rt) as session:
        q = session.sql("select * from (select 1 as x), (select 2 as x) order by 2")
        assert pa.table(q.collect()).to_pylist() == [{"x": 1, "x_1": 2}]
        with pytest.raises(ValueError, match="ambiguous"):
            session.sql("select x from (select 1 as x), (select 2 as x)")


def test_window_default_coercion(tables):
    sql = """select lag(cast(v as double),1,0) over(order by id,v) as a,
                    lead(cast(v as decimal(5,1)),1,-1.25) over(order by id,v) as b,
                    lag(v,2,-3.5) over(order by id,v) as c,
                    lead(v,1,1+2) over(order by id,v) as d
             from t order by id,v"""
    with duckdb.connect() as db, make_runtime() as rt, qe.Session(rt) as session:
        db.register("t", tables["t"])
        assert pa.table(session.sql(sql, tables=tables).collect()).equals(db.sql(sql).to_arrow_table())


def test_nested_coalesce_and_concat(tables):
    value, label = "v", "s"
    for _ in range(28):
        value = f"coalesce({value}, 0)"
        label = f"concat({label}, '!')"
    sql = f"select {value} as n, {label} as label from t order by id,v"
    with make_runtime() as rt, qe.Session(rt) as session:
        result = pa.table(session.sql(sql, tables=tables).collect())
        assert result["n"].to_pylist() == [1, 3, 4, 0]
        assert result["label"].to_pylist() == [s + "!" * 28 for s in ("A", "b", "", "z")]


def test_nested_case(tables):
    value = "v"
    for _ in range(28):
        value = f"case when id < 3 then {value} else -1 end"
    with make_runtime() as rt, qe.Session(rt) as session:
        q = session.sql(f"select {value} as n from t order by id,v", tables=tables)
        assert pa.table(q.collect())["n"].to_pylist() == [1, 3, 4, -1]


def test_all_null_coalesce():
    sql = """select lower(coalesce(null, null)) as s,
                    coalesce(coalesce(null, null), 'x') as fallback,
                    case when true then coalesce(null, null) else 'y' end as arm,
                    coalesce(null, null) as n"""
    with make_runtime() as rt, qe.Session(rt) as session:
        result = pa.table(session.sql(sql).collect())
        assert result.schema.types == [pa.string(), pa.string(), pa.string(), pa.int32()]
        assert result.schema.field("n").nullable
        assert result.to_pylist() == [{"s": None, "fallback": "x", "arm": None, "n": None}]
        with pytest.raises(ValueError, match="incompatible operand types"):
            session.sql("select coalesce(cast(null as int), 'x')")


def test_contextual_null_case(tables):
    inner = "case when id = 1 then null end"
    sql = (f"select case when id = 1 then {inner} else 'x' end as s, "
           f"case when id = 2 then 1.25 else {inner} end as d, "
           f"lower({inner}) as lowered, {inner} as n, "
           f"coalesce({inner}, 'fallback') as c, {inner} = 'x' as eq, "
           f"(id > 0) in ({inner}, false) as member from t order by id, v")
    with make_runtime() as rt, qe.Session(rt) as session, duckdb.connect() as db:
        db.register("t", tables["t"])
        result = pa.table(session.sql(sql, tables=tables).collect())
        assert result.schema.types == [
            pa.string(), pa.decimal128(3, 2), pa.string(), pa.int32(), pa.string(), pa.bool_(), pa.bool_(),
        ]
        assert result.schema.field("n").nullable
        assert result.to_pylist() == db.sql(sql).to_arrow_table().to_pylist()


def test_null_case_evaluates_selected_conditions():
    inner = "case when cast(1e100 as integer) = 0 then null end"
    with make_runtime() as rt, qe.Session(rt) as session:
        guarded = f"case when false then {inner} else 'ok' end"
        assert pa.table(session.sql(f"select {guarded} as s").collect()).to_pydict() == {"s": ["ok"]}
        with pytest.raises(ValueError, match="overflow"):
            session.sql(f"select lower({inner})").collect()


@pytest.mark.parametrize("cte", [False, True])
@pytest.mark.parametrize("limit", ["", " limit 3"])
def test_shared_one_shot_stream(cte, limit):
    batch = pa.record_batch({"v": [2, 1, 2, None]})
    reads = []

    def batches():
        reads.append(1)
        yield batch

    with make_runtime() as rt, qe.Session(rt) as session:
        reader = pa.RecordBatchReader.from_batches(batch.schema, batches())
        session.register("t", session.from_arrow(reader))
        source = "x" if cte else "t"
        sql = ("with x as (select v from t) " if cte else "") + (
            f"select a.v as l,b.v as r from {source} a join {source} b on a.v=b.v"
        )
        assert session.sql(sql + " limit 0").collect().num_rows == 0
        query = session.sql(sql + limit)
        assert reads == []
        result = pa.table(query.collect()).to_pylist()
        assert len(result) == (3 if limit else 5)
        assert all(row["l"] == row["r"] for row in result)
        if not limit:
            assert sorted(row["l"] for row in result) == [1, 2, 2, 2, 2]
        assert reads == [1]


@pytest.mark.parametrize("filtered", [False, True])
def test_shared_stream_with_bounded_readers(filtered):
    schema = pa.schema([("v", pa.int64())])
    reads = []

    def batches():
        for i in range(100):
            reads.append(i)
            yield pa.record_batch([[i]], schema=schema)

    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        reader = pa.RecordBatchReader.from_batches(schema, batches())
        session.register("t", session.from_arrow(reader))
        cte = "with x as (select v from t) "
        where = "where v + 1 >= 11" if filtered else ""
        sql = (cte + f"select a.v,b.v as r from (select v from x {where} limit 2) a "
               f"join (select v from x {where} limit 3) b on a.v=b.v order by a.v")
        result = pa.table(session.sql(sql).collect())
        expected = [10, 11] if filtered else [0, 1]
        assert result.to_pydict() == {"v": expected, "r": expected}
        assert reads == list(range(expected[0] + 3))


def test_shared_stream_count_cte_fits_query_budget():
    batch = pa.record_batch({"v": range(4096)})
    stream = pa.RecordBatchReader.from_batches(batch.schema, [batch] * 128)
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        session.register("t", session.from_arrow(stream))
        query = session.sql("with c as (select count(*) as n from t) "
                            "select a.n, b.n as m from c a join c b on a.n = b.n")
        assert query.limit(0).collect(memory_limit="1 MiB").num_rows == 0
        assert pa.table(query.collect(memory_limit="1 MiB")).to_pydict() == {
            "n": [524288], "m": [524288],
        }


def test_shared_stream_window_needs_whole_partition():
    data = pa.table({"v": [1, 2, 3, 4]})
    with make_runtime() as rt, qe.Session(rt) as session:
        session.register("t", session.from_arrow(data.to_reader(max_chunksize=1)))
        q = session.sql(
            "select a.v, a.total from (select v, sum(v) over () as total from t limit 2) a "
            "join (select v from t limit 3) b on a.v=b.v order by a.v"
        )
        assert pa.table(q.collect()).to_pydict() == {"v": [1, 2], "total": [10, 10]}


def test_distinct_order_by_matching_window(tables):
    with make_runtime() as rt, qe.Session(rt) as session:
        result = session.sql("select distinct row_number() over () as r "
                             "order by row_number() over ()")
        assert pa.table(result.collect()).to_pydict() == {"r": [1]}
        window = "lag(v, 1, 0) over (partition by id order by s desc nulls first)"
        qualified = window.replace("id", "t.id").replace("by s ", "by t.s ")
        result = session.sql(f"select distinct {window} as prev from t order by {qualified}",
                             tables=tables)
        assert pa.table(result.collect()).to_pydict() == {"prev": [0, 3]}
        for original, replacement in [
            ("lag(", "lead("), ("v, 1", "v, 2"), ("1, 0", "1, 1"),
            ("partition by id", "partition by v"), ("desc", "asc"),
            ("nulls first", "nulls last"),
        ]:
            other = window.replace(original, replacement)
            with pytest.raises(ValueError, match="DISTINCT select list"):
                session.sql(f"select distinct {window} as prev from t order by {other}", tables=tables)


@pytest.mark.parametrize("predicate", [
    "between lo and hi", "in (0.5, 1e0, null)", "in (lo + 0.5, hi, null)",
])
def test_nested_numeric_predicate(predicate):
    # A match stays at 1, and a miss or unknown goes to -2 for the next layer.
    expr = "v"
    for _ in range(28):
        expr = f"case when {expr} {predicate} then 1 else -2 end"
    sql = f"select {expr} as nested, v {predicate} as direct, v not {predicate} as negated from t"
    batch = pa.record_batch({"v": [1.0, 0.5, None, -4.0], "lo": [0] * 4, "hi": [1.0] * 4})
    with make_runtime() as rt, qe.Session(rt) as session:
        session.register("t", session.from_arrow(batch))
        durations = []
        for _ in range(3):
            start = thread_time_ns()
            query = session.sql(sql)
            durations.append(thread_time_ns() - start)
        assert min(durations) < 10_000_000
        missing = None if predicate.startswith("in") else False
        assert pa.table(query.collect()).to_pydict() == {
            "nested": [1, 1, -2, -2], "direct": [True, True, None, missing],
            "negated": [False, False, None, None if missing is None else True],
        }


@pytest.mark.parametrize("predicate", ["between n and 5", "in (n, 5)"])
def test_comparison_probe_preserves_case_error_mask(predicate):
    with make_runtime() as rt, qe.Session(rt) as session:
        session.register("t", pa.record_batch({"v": [2.0, 1e100], "n": [1, 0]}))
        test = f"cast(v as integer) {predicate}"
        result = session.sql(f"select case when n = 1 then {test} end as b from t")
        assert pa.table(result.collect())["b"].to_pylist() == [predicate.startswith("between"), None]
        with pytest.raises(ValueError, match="overflow"):
            session.sql(f"select {test} from t").collect()


def test_computed_probes_with_nullable_bounds_and_candidates():
    batch = pa.record_batch({"v": [2, 2, 2, None, 2], "lo": [None, 3, None, 1, 1],
                             "hi": [1, None, 3, 2, 3], "s": ["Ab", "b", "C", None, ""]})
    sql = """
        select v + 0.25 not between lo and hi as outside,
               v + 0.25 in (lo + 0.25, hi + 0.25, 2.25e0) as member,
               lower(s) in (case when v between lo and hi then lower(s) end, 'b') as text_member
        from t
    """
    with duckdb.connect() as db, make_runtime() as rt, qe.Session(rt) as session:
        db.register("t", batch)
        expected = db.sql(sql).to_arrow_table()
        assert pa.table(session.sql(sql, tables={"t": batch}).collect()).equals(expected)


def test_deep_boolean_membership():
    probe = "b"
    dynamic = "b"
    for _ in range(28):
        probe = f"({probe} in (true, false))"
        dynamic = f"({dynamic} in (x, y))"
    with make_runtime() as rt, qe.Session(rt) as session:
        q = session.sql(f"select {probe} as member, b in (true, null) as nullable, "
                        f"b not in (false) as negated, {dynamic} as dynamic from t",
                        tables={"t": pa.record_batch({"b": [True, False, None],
                                                      "x": [True, None, True],
                                                      "y": [False, True, False]})})
        assert pa.table(q.collect()).to_pydict() == {
            "member": [True, True, None], "nullable": [True, None, None],
            "negated": [True, False, None], "dynamic": [True, None, None],
        }
