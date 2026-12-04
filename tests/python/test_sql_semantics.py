"""SQL results on small inputs where a planner shortcut would change the answer."""
import gc
import weakref

import pyarrow as pa
import pytest
import quixote as qe
from runtime_factory import make_runtime


@pytest.fixture
def session():
    with make_runtime(cpu_threads=2, io_threads=1) as runtime, qe.Session(runtime) as s:
        s.register("o", pa.table({"k": [1, 2], "val": [10, 20]}))
        s.register("i", pa.table({"k": [1], "j": [1], "v": [7], "val": [5]}))
        s.register("dup", pa.table({"k": [1, 1], "v": [7, 7]}))
        yield s


def rows(session, sql):
    return pa.table(session.sql(sql).collect()).to_pylist()


CASES = [
    # WHERE applies without FROM.
    ("SELECT 1 AS a WHERE FALSE", []),
    ("SELECT (SELECT 1 WHERE FALSE) AS a", [{"a": None}]),
    # An ungrouped aggregate yields one row for every outer key, matched or not.
    ("SELECT k FROM o WHERE EXISTS (SELECT count(*) FROM i WHERE i.k = o.k) ORDER BY k", [{"k": 1}, {"k": 2}]),
    ("SELECT k FROM o WHERE NOT EXISTS (SELECT count(*) FROM i WHERE i.k = o.k)", []),
    # HAVING without GROUP BY forms one group per correlated key, including absent keys.
    ("SELECT k, (SELECT 1 FROM i WHERE i.k = o.k HAVING FALSE) AS r FROM o ORDER BY k",
     [{"k": 1, "r": None}, {"k": 2, "r": None}]),
    ("SELECT k, (SELECT 1 FROM i WHERE i.k = o.k HAVING count(*) = 0) AS r FROM o ORDER BY k",
     [{"k": 1, "r": None}, {"k": 2, "r": 1}]),
    # A cast changes the value; a later cast must not re-read the source literal.
    ("SELECT CAST(CAST('1.25' AS DECIMAL(3,0)) AS DOUBLE) AS r", [{"r": 1.0}]),
    # SELECT * follows FROM order even when joins are reordered.
    ("SELECT * FROM (VALUES (1)) a(x), (VALUES (2)) b(y), (VALUES (1)) c(z) WHERE a.x = c.z",
     [{"x": 1, "y": 2, "z": 1}]),
    # Window specifications distinguish otherwise identical calls.
    ("SELECT x FROM (VALUES (1), (2)) t(x) ORDER BY row_number() OVER (ORDER BY x DESC)", [{"x": 2}, {"x": 1}]),
    # A parenthesized query keeps its own LIMIT and CTEs.
    ("(SELECT x FROM (VALUES (1), (2)) t(x) ORDER BY x LIMIT 1) LIMIT 2", [{"x": 1}]),
    ("(WITH a AS (SELECT 1 AS x) SELECT * FROM a)", [{"x": 1}]),
    # Decimals that differ beyond float precision compare exactly.
    ("SELECT CAST('9007199254740993' AS DECIMAL(38,0)) = CAST('9007199254740992.0' AS DECIMAL(38,1)) AS r",
     [{"r": False}]),
    # DISTINCT applies before the scalar cardinality check.
    ("SELECT k, (SELECT DISTINCT v FROM dup WHERE dup.k = o.k) AS r FROM o ORDER BY k",
     [{"k": 1, "r": 7}, {"k": 2, "r": None}]),
    # EXISTS reads only existence, not the select list.
    ("SELECT 1 AS a WHERE EXISTS (SELECT CAST(x AS INT) FROM (VALUES ('bad')) t(x))", [{"a": 1}]),
    # Unqualified names in a correlated subquery belong to the inner table.
    ("SELECT k FROM o WHERE EXISTS (SELECT 1 FROM i WHERE i.j = o.k AND val > 1) ORDER BY k", [{"k": 1}]),
    # Inner joins can follow an outer join; semi joins return the left input.
    ("SELECT * FROM (VALUES (1)) a(x) LEFT JOIN (VALUES (1)) b(y) ON a.x = b.y CROSS JOIN (VALUES (3)) c(z)",
     [{"x": 1, "y": 1, "z": 3}]),
    ("SELECT * FROM (VALUES (1), (2)) a(x) SEMI JOIN (VALUES (1)) b(y) ON a.x = b.y", [{"x": 1}]),
    # alias.* keeps that input's USING key.
    ("SELECT a.* FROM (VALUES (1, 2)) a(x, y) JOIN (VALUES (1)) b(x) USING (x)", [{"x": 1, "y": 2}]),
    # ORDER BY names an output alias before an input column.
    ("SELECT x AS y, count(*) AS n FROM (VALUES (1, 1), (2, 0)) t(x, y) GROUP BY x, y ORDER BY y",
     [{"y": 1, "n": 1}, {"y": 2, "n": 1}]),
    ("SELECT * FROM (VALUES (1)) t(x) GROUP BY x", [{"x": 1}]),
    # A bare NULL takes its type from the other operands.
    ("SELECT 'a' AS c UNION ALL SELECT NULL", [{"c": "a"}, {"c": None}]),
    ("SELECT NULL BETWEEN NULL AND DATE '2000-01-01' AS r", [{"r": None}]),
    # IN matches the equivalent = / OR chain: a NULL probe masks candidate errors.
    ("SELECT NULL::BIGINT IN (CAST(x AS BIGINT), 0) AS r FROM (VALUES ('bad')) t(x)", [{"r": None}]),
    ("SELECT 'Ä' ILIKE 'ä' AS u, 'abc' ILIKE 'A_C' AS a, 'abc' ILIKE 'a.c' AS dot", [{"u": True, "a": True, "dot": False}]),
]


@pytest.mark.parametrize(("sql", "expected"), CASES)
def test_result(session, sql, expected):
    assert rows(session, sql) == expected


def test_scalar_subquery_sees_only_rows_that_pass_other_conjuncts(session):
    # Key 2 has two inner rows, but j.k = 1 removes it before the cardinality check.
    session.register("inner_rows", pa.table({"k": [1, 2, 2], "v": [1, 6, 7]}))
    sql = ("SELECT o.k FROM o LEFT JOIN (VALUES (1)) j(k) ON o.k = j.k "
           "WHERE j.k = 1 AND (SELECT v FROM inner_rows WHERE inner_rows.k = o.k) = 1")
    assert rows(session, sql) == [{"k": 1}]


def test_output_names_keep_explicit_names(session):
    assert [f.name for f in session.sql("SELECT 1 AS x, 2 AS x, 3 AS x_1").schema.fields] == ["x", "x_2", "x_1"]


@pytest.mark.parametrize(("sql", "error"), [
    ("SELECT 1 WHERE missing_identifier > 0", ValueError),
    ("SELECT x LIKE x AS r FROM (VALUES ('a')) t(x)", NotImplementedError),
    ("SELECT first(v) FROM (VALUES (1)) t(v)", NotImplementedError),
    ("SELECT " + "NOT " * 129 + "TRUE", ValueError),
    ("SELECT " + " OR ".join(["TRUE"] * 1002), ValueError),
], ids=["unknown-column", "nonliteral-like", "first", "not-depth", "or-chain"])
def test_rejected(session, sql, error):
    with pytest.raises(error):
        session.sql(sql)


def test_ddl_rejects_unknown_catalog_and_schema_without_changes(session):
    session.execute("CREATE TABLE t AS SELECT 1 AS x")
    for statement in ["DROP TABLE absent.main.t", "DROP TABLE absent_schema.t", "CREATE TABLE absent.main.u AS SELECT 1"]:
        with pytest.raises(ValueError, match="unknown"):
            session.execute(statement)
    assert rows(session, "SELECT * FROM t") == [{"x": 1}]
    session.execute("DROP TABLE quixote.main.t")
    assert "t" not in session.tables()


def test_view_ignores_caller_ctes(session):
    session.register("base", pa.table({"x": [1]}))
    session.execute("CREATE VIEW v AS SELECT * FROM base")
    assert rows(session, "WITH base AS (SELECT 2 AS x) SELECT * FROM v") == [{"x": 1}]


def test_register_replaces_visible_name_across_kinds(session):
    session.register("r", session.from_arrow(pa.record_batch({"x": [1]})))
    session.register("r", pa.table({"x": [2]}))
    assert [n for n in session.tables() if n == "r"] == ["r"]
    assert rows(session, "SELECT x FROM r") == [{"x": 2}]
    session.register("q", session.from_arrow(pa.record_batch({"x": [3]})))
    assert rows(session, "SELECT x FROM temp.q") == [{"x": 3}]
    session.execute("DROP TABLE q")
    assert "q" not in session.tables()


def test_close_rejects_registration_and_releases_entries():
    class Producer:
        def __init__(self, table):
            self.table = table

        def __arrow_c_array__(self, requested_schema=None):
            return self.table.to_batches()[0].__arrow_c_array__(requested_schema)

    producer = Producer(pa.table({"x": [1]}))
    alive = weakref.ref(producer)
    with make_runtime() as runtime:
        s = qe.Session(runtime)
        bound = s.from_arrow(pa.record_batch({"x": [1]}))
        s.register("p", producer)
        del producer
        s.close()
        gc.collect()
        assert alive() is None
        with pytest.raises(ValueError, match="closed"):
            s.register("new", bound)
        assert s.tables() == []
