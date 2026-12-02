"""Regex expressions through Arrow, the query binder and the Parquet reader."""
import os
import time

import duckdb
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

import quixote as qe
from runtime_factory import make_runtime


@pytest.mark.parametrize("dtype", [pa.string(), pa.large_string()])
@pytest.mark.parametrize("pattern,group,rewrite", [
    ("(a|aa)+", 1, r"<\0:\1>"),
    (r"([a-z\d]{1,3}?)(\W*)", 2, r"\\\2$1\1"),
    (r"(?:[^雪\S]|[\w-])+", 0, r"\0"),
    (r"[\D_][\s\S]??", 0, "#"),
    ("(?i:é|k|σ|[a-c])+", 0, "_"),
    ("(?m)^([^0-9]*?)$", 1, r"<\1>"),
    ("(?m)(^a)+$", 1, r"<\1>"),
    ("(?s)(.+?)雪", 1, r"\1"),
    (r"\.\+\*\\\n\r\t", 0, "escaped"),
    ("(a)?b", 1, r"\1!"),
    ("(a)?b", 9, r"\0"),
    ("(?:a?)*", 0, "-"),
    ("(a*)*", 1, r"(\1)"),
    ("ab{0,2}?|b{1,}", 0, "!"),
    ("", 0, "-"),
    ("a*", 0, "X"),
    ("(a.*z)|(a)", 2, r"<\1:\2>"),
])
def test_regex_duckdb(dtype, pattern, group, rewrite):
    values = ["skip", None, "", "aaab", "abbb", "a\nb", "a雪😀", "12_! \t",
              "ÉKςC", "😀雪", ".+*\\\n\r\t", "a\0b", "ax\na", "a" * 126 + "😀" + "a" * 130 + "\n" + "aaaz"]
    batch = pa.record_batch({"s": pa.array(values, dtype)}).slice(1)
    with duckdb.connect(config={"threads": 1}) as db:
        db.register("src", batch)
        expected = db.execute(
            "select regexp_matches(s, ?), regexp_extract(s, ?, ?), "
            "regexp_replace(s, ?, ?), regexp_replace(s, ?, ?, 'g') from src",
            [pattern, pattern, group, pattern, rewrite, pattern, rewrite]).fetchall()
    s = qe.col("s")
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        q = session.from_arrow(batch)
        result = pa.table(q.select(s.regexp_like(pattern).alias("m"),
                                  s.regexp_extract(pattern, group).alias("e"),
                                  s.regexp_replace(pattern, rewrite).alias("r"),
                                  s.regexp_replace(pattern, rewrite, replace_all=True).alias("g")).collect())
        assert result.schema.types == [pa.bool_(), dtype, dtype, dtype]
        assert list(zip(*(c.to_pylist() for c in result.columns))) == expected


def test_bind_before_execution():
    s = qe.col("s")
    with make_runtime() as rt, qe.Session(rt) as session:
        q = session.from_arrow(pa.record_batch({"s": pa.array([], pa.string()), "n": pa.array([], pa.int64())}))
        for pattern in ("(", "[", "a{9,1}", r"(a)\1", "(?=a)", "(?<=a)", "x{1000000}",
                        "(" * 1000 + "x" + ")" * 1000, "(?:a{1000}){1000}", r"\p{L}"):
            with pytest.raises(ValueError):
                q.select(s.regexp_like(pattern))
        for index in [-1, 10]:
            with pytest.raises(ValueError):
                q.select(s.regexp_extract("(a)", index))
        for rewrite in [r"\2", r"\x", "\\"]:
            with pytest.raises(ValueError):
                q.select(s.regexp_replace("(a)", rewrite))
        with pytest.raises(TypeError):
            q.filter(qe.col("n").regexp_like(""))
        with pytest.raises(TypeError):
            s.regexp_extract("", True)
        with pytest.raises(TypeError):
            s.regexp_replace("", "", replace_all=1)
        assert pa.table(q.select(s.regexp_extract("x")).collect()).num_rows == 0


@pytest.mark.skipif(not os.getenv("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
@pytest.mark.parametrize("dtype", [pa.string(), pa.large_string()])
def test_parquet_regex(tmp_path, dtype):
    path = tmp_path / "regex.parquet"
    pq.write_table(pa.table({"s": pa.array([None, "item-23", "x", "item-4"], dtype)}), path, row_group_size=2)
    with make_runtime() as rt, qe.Session(rt) as session:
        s = qe.col("s")
        match = s.regexp_like(r"^item-\d+$")
        q = session.scan_parquet(path).filter(qe.coalesce(match, False) & ~s.regexp_like("x"))
        col = pa.table(q.select(qe.if_else(match | s.is_null(), s.regexp_extract(r"(\d+)", 1), s)).collect())[0]
        assert col.type == dtype
        assert col.to_pylist() == ["23", "4"]


def test_regex_bounded_work():
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        q = session.from_arrow(pa.record_batch({"s": ["a" * 32000]}))
        s = qe.col("s")
        start = time.monotonic()
        short = session.from_arrow(pa.record_batch({"s": ["a" * 24, "a" * 25]}))
        assert pa.table(short.select(s.regexp_like("(a?){25}a{25}")).collect())[0].to_pylist() == [False, True]
        result = pa.table(q.select(s.regexp_like("(a?){25}a{25}"),
                                   s.regexp_like("(a+)+b"), s.regexp_like("(a|aa)+b"),
                                   s.regexp_replace("a.*z|a", "x", replace_all=True)).collect())
        assert [c[0].as_py() for c in result.columns] == [True, False, False, "x" * 32000]
        assert time.monotonic() - start < 2


def test_regex_output_offset_and_budget():
    # The logical output is 2 GiB. Reject it during sizing, before allocation.
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        q = session.from_arrow(pa.record_batch({"s": ["a" * 65536]}))
        overflow = qe.col("s").regexp_replace("a", "b" * 32768, replace_all=True)
        with pytest.raises(ValueError, match="overflow"):
            q.select(overflow).collect(memory_limit="16 MiB")
        assert pa.table(q.select(qe.if_else(qe.lit(False), overflow, qe.lit("ok"))).collect())[0].to_pylist() == ["ok"]
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0
        with pytest.raises(qe.ResourceLimitError):
            q.select(qe.col("s").regexp_replace("a", "b" * 128, replace_all=True)).collect(memory_limit="4 MiB")
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0


@pytest.mark.parametrize("dtype", [pa.string(), pa.large_string()])
def test_relational_regex(dtype):
    source = pa.record_batch({"id": [1, 2, 3, 4], "s": pa.array(["b2", "a7", None, "b1"], dtype)})
    s = qe.col("s")
    key = s.regexp_extract("^[a-z]")
    with make_runtime(cpu_threads=2) as rt, qe.Session(rt) as session:
        q = session.from_arrow(source)
        groups = q.group_by(key.alias("k")).agg(qe.count_rows().alias("n")).sort("k")
        assert pa.table(groups.collect()).to_pydict() == {"k": ["a", "b", None], "n": [1, 2, 1]}
        win = q.window(s.regexp_replace("[0-9]", "!").lag().alias("prev"), order_by="id")
        assert pa.table(win.sort("id").select("prev").collect())[0].to_pylist() == [None, "b!", "a!", None]
        rhs = session.from_arrow(pa.table({"id": [1, 2, 3, 4], "v": ["Y", "Y", "Y", "N"]}))
        joined = q.join(rhs, on="id", filter=s.concat(qe.col("v")).regexp_like("^b[0-9]Y$"))
        assert pa.table(joined.select("id").collect())[0].to_pylist() == [1]


def test_matcher_workspace_uses_query_budget():
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        q = session.from_arrow(pa.record_batch({"s": ["ab"]}))
        # The boolean output fits. Hundreds of simultaneous alternatives need
        # more scratch than this reservation permits.
        match = qe.col("s").regexp_like("(a?){700}b")
        with pytest.raises(qe.ResourceLimitError):
            q.select(match).collect(memory_limit="32 KiB")
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0
        assert pa.table(q.select(match).collect())[0].to_pylist() == [True]
        assert rt.stats()["working_live_bytes"] == rt.stats()["held_bytes"] == 0
