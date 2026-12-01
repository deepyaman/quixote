"""Strict binary operators across nullable numeric, boolean and date inputs."""
from datetime import date
from decimal import Decimal, ROUND_HALF_UP, localcontext
import math
import os

import pyarrow as pa
import pytest
import quixote as qe

from runtime_factory import make_runtime


@pytest.mark.parametrize("contexts", [1, 4])
def test_subtraction_and_inequality_with_slices_tails_and_reductions(contexts):
    low, high = -(2**63), 2**63 - 1
    pattern = pa.record_batch({
        "x": pa.array([low, high, 0, None, 7], pa.int64()),
        "y": pa.array([1, -1, low, 5, None], pa.int64()),
        "b": pa.array([True, False, None, True, False]),
        "d": pa.array([-1, 0, 1, None, 2], pa.date32()),
    })
    # A sliced input crosses the 32K morsel boundary and ends on a partial bitmap.
    batch = pa.concat_batches([pattern] * 6555).slice(3)
    with make_runtime(cpu_threads=4, memory_limit="32 MiB") as runtime, qe.Session(
        runtime, query_memory_limit="16 MiB"
    ) as session:
        query = session.from_arrow(batch)
        expressions = [
            (qe.col("x") - qe.col("y")).alias("difference"),
            (10 - qe.col("x")).alias("reverse"),
            (qe.col("x") != qe.col("y")).alias("different"),
            (qe.col("b") != True).alias("flag"),
            (qe.col("d") != date(1970, 1, 1)).alias("day"),
        ]
        projected = query.select(*expressions)
        expected = {
            "difference": ([high, low, low, None, None] * 6555)[3:],
            "reverse": ([low + 10, 11 - 2**63, 10, None, 3] * 6555)[3:],
            "different": ([True, True, True, None, None] * 6555)[3:],
            "flag": ([False, True, None, False, True] * 6555)[3:],
            "day": ([True, False, True, None, True] * 6555)[3:],
        }
        assert pa.table(projected.collect(max_contexts=contexts)).to_pydict() == expected
        with projected.stream(max_contexts=contexts) as stream:
            held = list(stream)
        assert pa.Table.from_batches([pa.record_batch(b) for b in held]).to_pydict() == expected
        summary = query.filter(qe.col("x") != qe.col("y")).select(
            (qe.col("x") - qe.col("y")).count().alias("n"), qe.count_rows().alias("rows")
        ).collect(max_contexts=contexts)
        assert pa.table(summary).to_pydict() == {"n": [19662], "rows": [19662]}


def test_decimal_subtraction_precision_scale_and_cancellation():
    batch = pa.record_batch({"d": pa.array(
        [Decimal("1.23"), Decimal("-2.34"), None, Decimal("0.00")], pa.decimal128(7, 2)
    )})
    with make_runtime() as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(batch)
        projected = query.select(
            (qe.col("d") - Decimal("0.23")).alias("same"),
            (qe.col("d") - Decimal("0.001")).alias("scaled"),
            (Decimal("2.0") - qe.col("d")).alias("reverse"),
            (qe.col("d") != Decimal("1.230")).alias("different"),
        )
        assert projected.schema.fields[0].type == qe.Type.decimal128(8, 2)
        assert projected.schema.fields[1].type == qe.Type.decimal128(9, 3)
        assert pa.table(projected.collect()).to_pydict() == {
            "same": [Decimal("1.00"), Decimal("-2.57"), None, Decimal("-0.23")],
            "scaled": [Decimal("1.229"), Decimal("-2.341"), None, Decimal("-0.001")],
            "reverse": [Decimal("0.77"), Decimal("4.34"), None, Decimal("2.00")],
            "different": [False, True, None, True],
        }
        large = qe.lit(Decimal("18000000000000000000000000000000000000"))
        smaller = qe.lit(Decimal("9000000000000000000000000000000000000.0"))
        answer = query.select((large - smaller).alias("value")).collect()
        assert pa.table(answer).to_pydict() == {"value": [
            Decimal("9000000000000000000000000000000000000.0")
        ] * 4}


def test_checked_subtraction_ignores_null_and_filtered_rows():
    maximum = Decimal("99999999999999999999999999999999999999")
    with make_runtime() as runtime, qe.Session(runtime) as session:
        batch = pa.record_batch({"d": pa.array([maximum, Decimal("1")], pa.decimal128(38, 0)),
                                 "x": [0, 1]})
        query = session.from_arrow(batch)
        with pytest.raises(ValueError, match="overflow"):
            query.select(qe.col("d") - Decimal("-1")).collect()
        result = query.filter(qe.col("x") != 0).select(qe.col("d") - Decimal("-1")).collect()
        assert pa.table(result).column(0).to_pylist() == [Decimal("2")]
        nulls = session.from_arrow(pa.record_batch({
            "d": pa.array([None, None], pa.decimal128(38, 0))}))
        overflow = qe.lit(maximum) - Decimal("-1")
        output = nulls.select(
            (overflow - qe.col("d")).alias("left"),
            (qe.col("d") - overflow).alias("right"),
            (overflow != qe.col("d")).alias("different"),
        ).collect()
        assert pa.table(output).to_pydict() == {
            "left": [None, None], "right": [None, None], "different": [None, None]}
        assert runtime.stats()["working_live_bytes"] == 0
        assert runtime.stats()["active_reserved_bytes"] == 0


def test_binding_rejects_implicit_casts_and_truth_testing():
    with make_runtime() as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(pa.record_batch({"x": [1], "b": [True],
            "d": pa.array([0], pa.date32())}))
        for expression in [qe.col("b") - True, qe.col("d") - date(1970, 1, 1),
                           qe.col("x") - Decimal("1"), qe.col("x") != True]:
            with pytest.raises(TypeError):
                query.select(expression)
        with pytest.raises(TypeError, match="truth value"):
            bool(qe.col("x") != 0)


def test_empty_and_all_null_subtraction():
    with make_runtime() as runtime, qe.Session(runtime) as session:
        for values, expected in [([], []), ([None, None], [None, None])]:
            query = session.from_arrow(pa.record_batch({"x": pa.array(values, pa.int64())}))
            result = query.select((qe.col("x") - 1).alias("x"),
                                  (qe.col("x") != 1).alias("b")).collect()
            assert pa.table(result).to_pydict() == {"x": expected, "b": expected}


def test_subtraction_composes_with_grouping_and_inequality_filter():
    batch = pa.record_batch({"key": [1, 1, 2, 2, None, None],
                             "x": [3, None, 10, 11, 4, 5], "y": [1, 9, 2, None, 4, 6]})
    with make_runtime() as runtime, qe.Session(runtime) as session:
        result = session.from_arrow(batch).filter(qe.col("x") != qe.col("y")).group_by("key").agg(
            (qe.col("x") - qe.col("y")).sum().alias("total"), qe.count_rows().alias("rows")
        ).collect()
    rows = {row["key"]: (row["total"], row["rows"]) for row in pa.table(result).to_pylist()}
    assert rows == {1: (2, 1), 2: (8, 1), None: (-1, 1)}


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="Parquet component")
def test_parquet_narrow_decimal_subtraction_and_inequality(tmp_path):
    import pyarrow.parquet as pq

    path = tmp_path / "decimals.parquet"
    table = pa.table({"x": pa.array([Decimal("1.23"), None, Decimal("-4.56")], pa.decimal128(7, 2)),
                      "y": pa.array([Decimal("0.123"), Decimal("2.000"), Decimal("-4.560")], pa.decimal128(16, 3))})
    pq.write_table(table, path, compression="zstd", use_dictionary=True)
    with make_runtime() as runtime, qe.Session(runtime) as session:
        query = session.scan_parquet(path).filter(qe.col("x") != qe.col("y")).select(
            (qe.col("x") - qe.col("y")).alias("difference"))
        assert pa.table(query.collect()).to_pydict() == {"difference": [Decimal("1.107")]}


@pytest.mark.parametrize("dtype,first,second", [
    (pa.int32(), 1, -2), (pa.int64(), -3, 4), (pa.float64(), 1.25, -0.5),
    (pa.bool_(), False, True), (pa.date32(), -1, 1),
    (pa.decimal128(9, 2), Decimal("-3.10"), Decimal("2.99")),
    (pa.string(), "", "雪"), (pa.binary(), b"", b"\xff\x00"),
    (pa.timestamp("us"), -1, 5), (pa.timestamp("us", "UTC"), 7, -8),
])
def test_coalesce_strict_types_nullability_and_order(dtype, first, second):
    schema = pa.schema([pa.field("a", dtype), pa.field("b", dtype),
                        pa.field("c", dtype, nullable=False)])
    data = pa.record_batch([[None, first, None, None], [None, second, second, None],
                            [first, first, first, first]], schema=schema).slice(1)
    a, b, c = (qe.col(name) for name in schema.names)
    with make_runtime() as rt, qe.Session(rt) as s:
        query = s.from_arrow(data).select(qe.coalesce(a, b).alias("ab"), qe.coalesce(a, b, c).alias("abc"))
        assert [field.nullable for field in query.schema.fields] == [True, False]
        result = pa.table(query.collect())
        assert result[0].combine_chunks().equals(pa.array([first, second, None], dtype))
        assert result[1].combine_chunks().equals(pa.array([first, second, first], dtype))


def test_coalesce_rejects_mixed_types_and_ignores_unused_errors():
    with make_runtime() as rt, qe.Session(rt) as s:
        q = s.from_arrow(pa.record_batch({"x": [-(1 << 63), 9], "b": [1, None]}))
        x, b = qe.col("x"), qe.col("b")
        assert pa.table(q.select(qe.coalesce(b, x.abs())).collect())[0].to_pylist() == [1, 9]
        for args in [(), (x,)]:
            with pytest.raises(ValueError):
                qe.coalesce(*args)
        assert pa.table(q.select(qe.coalesce(x, x.cast(qe.Type.int32))).collect())[0].type == pa.int64()
        assert pa.table(q.select(qe.coalesce(x, 1.0)).collect())[0].type == pa.float64()
        for expr in [qe.coalesce(Decimal("1.10"), Decimal("1.1")),
                     qe.coalesce(x.cast(qe.Type.timestamp("us")), x.cast(qe.Type.timestamp("us", tz="UTC")))]:
            with pytest.raises(TypeError):
                q.select(expr)


@pytest.mark.parametrize("dtype", [pa.float64(), pa.decimal128(7, 3)])
def test_scalar_math_matches_duckdb(dtype):
    import duckdb

    numbers = ["-125.500", "-1.250", "-0.500", "0.000", "0.500", "1.250", "125.500"]
    values = [Decimal(n) for n in numbers] if pa.types.is_decimal(dtype) else [float(n) for n in numbers]
    batch = pa.record_batch({"v": pa.array([None, *values, None], dtype)}).slice(1)
    with make_runtime() as rt, qe.Session(rt) as s, duckdb.connect() as db:
        db.register("numbers", batch)
        v = qe.col("v")
        exprs = [v.abs(), v.floor(), v.ceil(), v.round()]
        sql = ["abs(v)", "floor(v)", "ceil(v)", "round(v)"]
        precisions = [-100, -2, -1, 1, 6]
        if pa.types.is_decimal(dtype):
            precisions.append(100)  # DuckDB 2.0.1 changes the Float64 value 125.5 here.
        for digits in precisions:
            exprs.append(v.round(digits=digits))
            sql.append(f"round(v, {digits})")
        actual = pa.table(s.from_arrow(batch).select(*exprs).collect())
        expected = db.sql("select " + ", ".join(sql) + " from numbers").to_arrow_table()
        for a, b in zip(actual.columns, expected.columns, strict=True):
            assert a.to_pylist() == b.to_pylist()
            if pa.types.is_decimal(dtype):
                assert a.type.scale == b.type.scale


@pytest.mark.parametrize("dtype,bits", [(pa.int32(), 32), (pa.int64(), 64)])
def test_checked_abs_boundary_and_selected_rows(dtype, bits):
    minimum = -(1 << (bits - 1))
    with make_runtime() as rt, qe.Session(rt) as s:
        q = s.from_arrow(pa.record_batch({"v": pa.array([minimum, minimum + 1, None], dtype)}))
        v = qe.col("v")
        with pytest.raises(ValueError, match="overflow"):
            q.select(v.abs()).collect()
        assert pa.table(q.limit(2, 1).select(v.abs()).collect())[0].to_pylist() == [-minimum - 1, None]
        with pytest.raises(TypeError):
            q.select(v.is_null().abs())


def test_decimal_round_extreme_digits_and_precision():
    high = Decimal("9" * 38)
    with make_runtime() as rt, qe.Session(rt) as s:
        q = s.from_arrow(pa.record_batch({"v": pa.array([high, high.copy_negate(), None], pa.decimal128(38, 0))}))
        v = qe.col("v")
        for digits in [-1, -38]:
            with pytest.raises(ValueError, match="overflow"):
                q.select(v.round(digits)).collect()
        out = pa.table(q.select(v.round(-(1 << 31)).alias("zero"), v.round((1 << 31) - 1).alias("same"),
                                v.abs().alias("magnitude")).collect())
        assert out.to_pydict() == {"zero": [0, 0, None], "same": [high, high.copy_negate(), None],
                                   "magnitude": [high, high, None]}


def test_round_requires_signed_integer_digits():
    for bad in [True, False, 1.5, "1", 1 << 31, -(1 << 31) - 1]:
        with pytest.raises((TypeError, OverflowError)):
            qe.col("v").round(bad)


@pytest.mark.parametrize("digits", [309, 314, 323])
def test_round_subnormal_float64(digits):
    # Construct each input directly from decimal text, including subnormals.
    small = max(float(f"1e-{digits + 1}"), math.ulp(0.0))
    halfway = float(f"8e-{digits + 1}")
    unit = float(f"1e-{digits}")
    values = [small, -small, halfway, -halfway, 1.0, 1e308, float("inf"), float("-inf"), float("nan"), None]
    with make_runtime() as rt, qe.Session(rt) as session:
        query = session.from_arrow(pa.record_batch({"x": pa.array(values, pa.float64())}))
        actual = pa.table(query.select(qe.col("x").round(digits)).collect())[0].to_pylist()
    assert actual[:8] == [0.0, -0.0, unit, -unit, 1.0, 1e308, float("inf"), float("-inf")]
    assert math.copysign(1.0, actual[1]) == -1.0
    assert math.isnan(actual[8]) and actual[9] is None



@pytest.mark.parametrize("digits,value,expected", [
    (309, 1.6044497325619615e-294, 1.604449732561961e-294),
    (314, 3.717224755468287e-299, 3.717224755468287e-299),
    (323, 4.3052648789141413e-308, 4.305264878914141e-308),
])
def test_round_preserves_precision_near_float64_decimal_boundary(digits, value, expected):
    with make_runtime() as rt, qe.Session(rt) as session:
        q = session.from_arrow(pa.record_batch({"x": [value, -value]}))
        assert pa.table(q.select(qe.col("x").round(digits)).collect())[0].to_pylist() == [expected, -expected]


@pytest.mark.parametrize("digits", [-309, -308, -17, -2, -1, 0, 1, 2, 15, 22, 23, 100, 308])
def test_round_float64_exact_value_and_neighbors(digits):
    magnitudes = [
        9007199254740991.0, 4503599627370495.5, 2251799813685247.75,
        562949953421312.125, 70368744177664.0625,
        math.nextafter(450359962737049.25, 0.0), 450359962737049.25,
        math.nextafter(450359962737049.25, math.inf),
        math.nextafter(1.25, 0.0), 1.25, math.nextafter(1.25, math.inf),
        2.675, 0.15, 0.0, 99.5, 125.5, 995.0, 150.0, 1.25e17,
        math.nextafter(1e308, 0.0), math.nextafter(math.inf, 0.0),
    ]
    values = [signed for x in magnitudes for signed in (x, -x)]
    with localcontext() as ctx:
        ctx.prec = 1000
        quantum = Decimal(1).scaleb(-digits)
        expected = [float(Decimal.from_float(x).quantize(quantum, rounding=ROUND_HALF_UP))
                    for x in values]
    with make_runtime() as rt, qe.Session(rt) as session:
        q = session.from_arrow(pa.record_batch({"x": values + [math.inf, -math.inf, math.nan, None]}))
        actual = pa.table(q.select(qe.col("x").round(digits)).collect())[0].to_pylist()
    for x, result, want in zip(values, actual[:-4], expected, strict=True):
        assert result.hex() == want.hex(), (x, digits, result, want)
    assert actual[-4:-2] == [math.inf, -math.inf]
    assert math.isnan(actual[-2]) and actual[-1] is None
