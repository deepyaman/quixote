"""TPC-H expression and key contracts through Arrow inputs and outputs."""
from datetime import date
from decimal import Decimal
import re
import struct

import pyarrow as pa
import pytest

import quixote as qe
from runtime_factory import make_runtime


def test_composite_join_canonical_keys():
    nan = float("nan")
    other_nan = struct.unpack(">d", bytes.fromhex("7ff8000000000037"))[0]
    left = pa.table({"s": ["雪", "", None, "a"], "f": [-0., nan, nan, None],
                     "i": pa.array([1] * 4, pa.int32())})
    right = pa.table({"s": ["", None, "雪", "a"], "f": [other_nan, nan, 0., None],
                      "i": pa.array([1] * 4, pa.int32()), "id": range(4)})
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(left).join(session.from_arrow(right), ["s", "f", "i"], how="left")
        assert pa.table(q.collect())["id"].to_pylist() == [2, 0, None, None]
        assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0


def test_distinct_key_tuples():
    batch = pa.record_batch({"a": [None, None, "x"], "b": [1, 2, None]})
    data = pa.Table.from_batches([batch] * 120)
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(data)
        result = pa.table(q.group_by("a", "b").agg().collect())
        assert set(zip(result["a"].to_pylist(), result["b"].to_pylist())) == {(None, 1), (None, 2), ("x", None)}
        assert result.num_rows == 3
        counts = session.from_arrow(data).group_by("a", "b").agg().group_by("a").agg(qe.col("b").count().alias("n"))
        assert {tuple(row.values()) for row in pa.table(counts.collect()).to_pylist()} == {(None, 2), ("x", 0)}
        assert session.from_arrow(batch).filter(qe.lit(False)).group_by("a", "b").agg().collect().num_rows == 0


def test_conditional_date_membership():
    table = pa.table({"p": [True, False, None, True], "i": pa.array([2, 4, None, 3], pa.int32()),
                      "d": [date(1899, 12, 31), date(2000, 2, 29), None, date(1970, 1, 1)],
                      "s": ["xx", None, "", "火"], "m": pa.array(
                          [Decimal("1.23"), None, Decimal("3.21"), None], pa.decimal128(8, 2))})
    p, s, i = qe.col("p"), qe.col("s"), qe.col("i")
    with make_runtime(cpu_threads=2) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(table).select(
            qe.if_else(p, qe.col("m"), 0).alias("money"), qe.col("d").year().alias("year"),
            qe.if_else(p, s, "z").alias("case"), i.is_in([2, None]).alias("nullable"),
            i.is_in([]).alias("empty"), s.is_in(["", "火"]).alias("strings"))
        assert pa.table(q.collect()).to_pydict() == {
            "money": [Decimal("1.23"), 0, 0, None], "year": [1899, 2000, None, 1970],
            "case": ["xx", "z", "z", "火"], "nullable": [True, None, None, None],
            "empty": [False, False, None, False], "strings": [False, None, True, True]}


def test_string_boundaries_and_codepoints():
    values = [None, "", "a雪b", "🔥", "é𝄞é"]
    for n in range(1, 129):
        values.extend(["a" * n, "a" * (n - 1) + "x", "ax" + "a" * n + "xy"])
    data = pa.table({"s": ["skip", *values]}).slice(1)
    s = qe.col("s")
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(data).select(s.starts_with("a").alias("start"), s.ends_with("xy").alias("end"),
                s.contains("xy").alias("contains"), s.like("%_x%y").alias("like"), s.substr(2, 2).alias("sub"))
        out = pa.table(q.collect()).to_pydict()
        for name, predicate in [("start", lambda x: x.startswith("a")), ("end", lambda x: x.endswith("xy")),
                                ("contains", lambda x: "xy" in x), ("like", lambda x: bool(re.fullmatch(".*.x.*y", x))),
                                ("sub", lambda x: x[1:3])]:
            assert out[name] == [None if x is None else predicate(x) for x in values]


def test_join_build_string_key_budget():
    # No output pairs. The only large allocation belongs to the build key.
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        probe = session.from_arrow(pa.record_batch({"s": ["missing"]}))
        build = session.from_arrow(pa.record_batch({"s": ["x" * 1024**2]}))
        assert probe.join(probe, "s", how="semi").collect(memory_limit="512 KiB").num_rows == 1
        with pytest.raises(qe.ResourceLimitError):
            probe.join(build, "s", how="semi").collect(memory_limit="512 KiB")
        assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0
        assert probe.join(build, "s").collect().num_rows == 0


@pytest.mark.parametrize("how", ["inner", "left", "semi", "anti", "cross"])
@pytest.mark.parametrize("dtype,values", [
    (pa.int32(), [3, -5]), (pa.int64(), [2**40, -5]), (pa.bool_(), [True, False]),
    (pa.date32(), [date(2000, 1, 1), date(1969, 12, 31)]),
    (pa.float64(), [2.5, -3.25]), (pa.string(), ["雪\x00", ""]),
    (pa.decimal128(30, 2), [Decimal("123456789012345678901.00"), Decimal("-0.03")]),
])
def test_join_scalar_keys_and_payloads(how, dtype, values):
    key = pa.array([None, values[0], None, values[1]], dtype).slice(1)
    left = pa.record_batch({"k": key, "payload": key, "n": [1, 2, 3]})
    right = pa.record_batch({"k": key, "payload": key, "n": [2, 3, 1]})
    with make_runtime(cpu_threads=2) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(left).join(session.from_arrow(right), how=how,
            on=None if how == "cross" else "k", filter=qe.col("n") < qe.col("n_right"))
        out = pa.table(q.collect())
        pairs = {"inner": [(0, 0)], "left": [(0, 0), (1, None), (2, None)],
                 "semi": [(0, None)], "anti": [(1, None), (2, None)],
                 "cross": [(0, 0), (0, 1), (1, 1)]}[how]
        assert out["n"].to_pylist() == [left["n"][i].as_py() for i, _ in pairs]
        assert out["payload"].to_pylist() == [key[i].as_py() for i, _ in pairs]
        if how not in ("semi", "anti"):
            assert out["payload_right"].to_pylist() == [key[j].as_py() if j is not None else None for _, j in pairs]
        assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0


def test_nested_string_filter_and_decimal_branch_errors():
    batch = pa.record_batch({"s": ["zz", "雪🔥", "🔥", "", None], "i": [1, 2, 3, 4, 5]})
    s = qe.col("s")
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(batch)
        assert pa.table(q.filter(s.like("_")).select(s.substr(0, 2)).collect())[0].to_pylist() == ["🔥"]
        assert pa.table(q.filter(s.like("%")).filter(s.substr(2, 1).is_in(["🔥", "z"]))
                        .select(qe.col("i")).collect())[0].to_pylist() == [1, 2]
        with pytest.raises(ValueError):
            s.substr(1, -1)
        with pytest.raises(TypeError):
            q.filter(s.is_in([1]))
        with pytest.raises(TypeError):
            q.select(qe.if_else(s, 1, 0))
        with pytest.raises(TypeError):
            q.select(s.year())
        bad = qe.lit(Decimal("9" * 38)) + Decimal(1)
        assert pa.table(q.select(qe.if_else(False, bad, 0)).collect())[0].to_pylist() == [0] * 5
        with pytest.raises(ValueError):
            q.select(qe.if_else(True, bad, 0)).collect()


def test_case_preserves_selected_types_and_values():
    arrays = [
        pa.array([None, 1, 2], pa.int32()), pa.array([None, -1, 3], pa.int64()),
        pa.array([None, True, False]), pa.array([None, -2.5, 0.0]),
        pa.array([None, date(2000, 1, 1), date(1991, 1, 1)]),
        pa.array([None, "火", ""]), pa.array([None, Decimal("1.50"), Decimal("0.42")]),
    ]
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        for values in arrays:
            table = pa.record_batch({"flag": [True, False, None], "a": values, "b": values.take([1, 2, 1])})
            out = pa.table(session.from_arrow(table).select(qe.if_else(qe.col("flag"), qe.col("a"), qe.col("b"))).collect())[0]
            assert out.type == values.type
            assert out.to_pylist() == values.take([0, 2, 1]).to_pylist()
        q = session.from_arrow(pa.record_batch({"p": [True, False]}))
        out = pa.table(q.select(qe.if_else(qe.col("p"), Decimal("0.022"), Decimal("-10.5"))).collect())[0]
        assert out.type == pa.decimal128(5, 3)
        assert out.to_pylist() == [Decimal("0.022"), Decimal("-10.500")]


def test_date32_year_across_gregorian_eras():
    leap_day = (date(2000, 2, 29) - date(1970, 1, 1)).days
    offsets = [leap_day + era * 146097 for era in (-1000, -5, 0, 1000)]
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        days = pa.array(offsets, pa.int32()).cast(pa.date32())
        result = session.from_arrow(pa.record_batch({"d": days})).select(qe.col("d").year()).collect()
        assert pa.table(result)[0].to_pylist() == [-398000, 0, 2000, 402000]


def test_decimal_case_checks_only_the_selected_value():
    table = pa.record_batch({
        "p": [True, False],
        "whole": pa.array([Decimal(1), Decimal("9" * 38)], pa.decimal128(38, 0)),
        "fraction": pa.array([Decimal(".25"), Decimal(".75")], pa.decimal128(38, 2)),
    })
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        source = session.from_arrow(table)
        a, b = qe.col("whole"), qe.col("fraction")
        result = pa.table(source.select(qe.if_else(qe.col("p"), a, b)).collect())[0]
        assert result.type == pa.decimal128(38, 2)
        assert result.to_pylist() == [Decimal("1.00"), Decimal("0.75")]
        with pytest.raises(ValueError):
            source.select(qe.if_else(~qe.col("p"), a, b)).collect()


def test_distinct_budget_failure_releases_group_state():
    values = pa.record_batch({"k": [str(i) for i in range(16000)]})
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(values).group_by("k").agg()
        with pytest.raises(qe.ResourceLimitError):
            q.collect(memory_limit="128 KiB")
        assert runtime.stats()["active_reserved_bytes"] == runtime.stats()["working_live_bytes"] == 0
        assert q.collect().num_rows == values.num_rows


@pytest.mark.parametrize("suppress_overflow", [False, True])
def test_string_comparison_propagates_only_selected_errors(suppress_overflow):
    schema = pa.schema([("n", pa.int64()), ("s", pa.string()), ("use_comparison", pa.bool_())])

    def batches():
        yield pa.record_batch([[1], ["first"], [True]], schema=schema)
        yield pa.record_batch([[2**40], ["second"], [not suppress_overflow]], schema=schema)

    checked = qe.col("n").cast(qe.Type.int32).is_not_null()
    matches = qe.if_else(checked, "match", qe.col("s")) == "match"
    reader = pa.RecordBatchReader.from_batches(schema, batches())
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(reader).select(qe.if_else(qe.col("use_comparison"), matches, False))
        if suppress_overflow:
            assert pa.table(q.collect(max_contexts=1))[0].to_pylist() == [True, False]
        else:
            with pytest.raises(ValueError, match="overflow"):
                q.collect(max_contexts=1)


@pytest.mark.parametrize("threads", [1, 8])
def test_ordered_like_literals_and_conditional_prefix(threads):
    values = [None, "", "aba", "ababa", "abaaba", "雪aba雪aba", "aba\\aba",
              "xxaba\x00aba", "aba%aba", "PR", "PROMO", "PROMOTION"]
    data = pa.table({"s": ["ignored", *values]}).slice(1)
    s = qe.col("s")
    patterns = ["", "%", "%aba%aba%", "%雪%aba%", "%aba%%aba%", "%aba%_%aba%",
                r"%aba%\%aba%", "%\x00%aba%", "%a%b%a%", "aba%aba"]
    with make_runtime(cpu_threads=threads) as runtime, qe.Session(runtime) as session:
        src = session.from_arrow(data)
        query = src.select(*(s.like(p).alias(str(i)) for i, p in enumerate(patterns)),
                           qe.if_else(s.starts_with("PROMO"), 17, 2).alias("amount"))
        out = pa.table(query.collect(memory_limit="1 MiB"))
        for i, pattern in enumerate(patterns):
            regexp = "".join(".*" if c == "%" else "." if c == "_" else re.escape(c) for c in pattern)
            assert out[str(i)].to_pylist() == [
                None if v is None else bool(re.fullmatch(regexp, v, re.DOTALL)) for v in values]
        assert out["amount"].to_pylist() == [17 if v and v.startswith("PROMO") else 2 for v in values]
        assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0


def test_short_string_membership_lengths_and_nulls():
    values = ["", "\x00", "x", "xx", "xxx", "abcd", "abcdd", "abcddd", "abcdddd",
              "abcddddd", "abcdddddd", "abcdZZZZ", "abcdZ", "雪", None]
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        src = session.from_arrow(pa.table({"s": ["ignored", *values]}).slice(1))
        lists = [values[:4], values[4:8], values[6:10], values[8:12], ["abcddddd", "abcdd", "雪", None]]
        out = pa.table(src.select(*(qe.col("s").is_in(m).alias(str(i))
                                    for i, m in enumerate(lists))).collect())
        for i, members in enumerate(lists):
            assert out[str(i)].to_pylist() == [
                None if v is None else True if v in members else None if None in members else False
                for v in values]


@pytest.mark.parametrize("swapped", [False, True])
def test_conditional_and_total_decimal_sums(swapped):
    dtype = pa.decimal128(12, 2)
    table = pa.table({"x": pa.array([None, Decimal("1.20"), None, Decimal("3.50"), None], dtype),
                      "k": [None, "part", "part", None, "other"]}).slice(1)
    value = qe.col("x") * Decimal("2")
    conditional = qe.if_else(qe.col("k").starts_with("pa"), value, 0).sum().alias("some")
    total = value.sum().alias("total")
    sums = (total, conditional) if swapped else (conditional, total)
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        for batch, some, all_values in [(table, Decimal("2.40"), Decimal("9.40")),
                                        (table.slice(1, 1), None, None),
                                        (table.slice(3, 1), Decimal(0), None),
                                        (table.slice(0, 0), None, None)]:
            out = pa.table(session.from_arrow(batch).select(*sums).collect())
            assert out.to_pydict() == {"some": [some], "total": [all_values]}


def test_conditional_sum_with_an_independent_total_keeps_overflow():
    batch = pa.table({"flag": [False], "x": pa.array([Decimal("9" * 38)], pa.decimal128(38, 0))})
    x = qe.col("x")
    overflow = x + Decimal(1)
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        cond = qe.if_else(qe.col("flag"), overflow, 0).sum().alias("some")
        ok = session.from_arrow(batch).select(cond, x.sum().alias("total"))
        assert pa.table(ok.collect()).to_pydict() == {"some": [0], "total": [Decimal("9" * 38)]}
        bad = session.from_arrow(batch).select(cond, overflow.sum().alias("total"))
        with pytest.raises(ValueError, match="overflow"):
            bad.collect()
