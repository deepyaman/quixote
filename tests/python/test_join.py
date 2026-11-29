"""Hash join contracts through the Arrow and query APIs."""
import pyarrow as pa
import pytest

import quixote as qe
from runtime_factory import make_runtime


@pytest.mark.parametrize("workers", [1, 4])
@pytest.mark.parametrize(("how", "expected"), [
    ("inner", [(10, 11), (10, 12), (40, 11), (40, 12)]),
    ("left", [(10, 11), (10, 12), (20, None), (30, None), (40, 11), (40, 12)]),
    ("semi", [(10,), (40,)]), ("anti", [(20,), (30,)]),
])
def test_composite_join(workers, how, expected):
    with make_runtime(cpu_threads=workers) as runtime, qe.Session(runtime) as session:
        left = session.from_arrow(pa.record_batch({"k": [1, 1, None, 1], "b": [True, False, True, True],
                                                  "v": [10, 20, 30, 40]}))
        right = session.from_arrow(pa.record_batch({"id": [1, None, 1], "b": [True] * 3,
                                                   "v": [11, 13, 12]}))
        result = pa.table(left.join(right, left_on=["k", "b"], right_on=["id", "b"], how=how).collect())
        names = ["v", "v_right"] if how in ("inner", "left") else ["v"]
        assert sorted(zip(*(result[name].to_pylist() for name in names))) == expected


@pytest.mark.parametrize("how", ["inner", "left", "semi", "anti", "cross"])
def test_empty_inputs(how):
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        full = session.from_arrow(pa.record_batch({"k": [1, 2]}))
        empty = full.filter(qe.lit(False))
        on = None if how == "cross" else "k"
        assert empty.join(full, on=on, how=how).collect().num_rows == 0
        result = pa.table(full.join(empty, on=on, how=how).collect())
        assert result.num_rows == (2 if how in ("left", "anti") else 0)
        if how == "left":
            assert result["k_right"].to_pylist() == [None, None]


@pytest.mark.parametrize(("how", "left_rows", "right_rows"), [
    ("inner", [0, 0, 1], [1, 2, 0]),
    ("left", [0, 0, 1, 2], [1, 2, 0, None]),
    ("semi", [0, 1], None),
    ("anti", [2], None),
    ("cross", [0, 0, 0, 1, 1, 1, 2, 2, 2], [0, 1, 2] * 3),
])
def test_sliced_utf8_join_payloads(how, left_rows, right_rows):
    left = pa.table({"k": [99, 1, 2, 3], "label": ["skip", "é", None, ""]}).slice(1)
    right = pa.Table.from_batches([
        pa.record_batch({"id": [99, 2, 1], "name": ["skip", "", None]}).slice(1),
        pa.record_batch({"id": [99, 1], "name": ["skip", "雪"]}).slice(1),
    ])
    keys = {} if how == "cross" else {"left_on": "k", "right_on": "id"}
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(left).join(session.from_arrow(right), how=how, **keys)
        result = pa.table(query.collect())

    expected = left.take(left_rows)
    if right_rows is not None:
        matched = right.take(pa.array(right_rows, type=pa.int64()))
        for name in matched.column_names:
            expected = expected.append_column(name, matched[name])
    assert result.equals(expected)


def test_q21_residual_and_downstream_stages():
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        orders = session.from_arrow(pa.record_batch({"k": [1, 2, 3], "supplier": [10, 20, 30]}))
        lines = session.from_arrow(pa.record_batch({"k": [1, 1, 2, 3], "supplier": [10, 11, 20, None]}))
        other = qe.col("supplier") != qe.col("supplier_right")
        assert pa.table(orders.join(lines, "k", how="anti", filter=other).collect())["k"].to_pylist() == [2, 3]
        semi = orders.join(lines, "k", how="semi", filter=other)
        query = semi.join(lines, "k").filter(qe.col("supplier_right") > 9).group_by("k").agg(
            qe.count_rows().alias("n")).sort("n").limit(1)
        assert pa.table(query.collect()).to_pydict() == {"k": [1], "n": [2]}


def test_bind_before_pull_and_suffix_collisions():
    schema = pa.schema([("k", pa.int64()), ("b", pa.bool_())])
    calls = []

    def batches():
        calls.append(1)
        yield pa.record_batch([[1], [True]], schema=schema)

    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session, qe.Session(runtime) as other:
        left = session.from_arrow(pa.RecordBatchReader.from_batches(schema, batches()))
        right = session.from_arrow(pa.record_batch([[1], [True]], schema=schema))
        for kwargs in [{}, {"on": "missing"}, {"on": "k", "how": "cross"},
                       {"on": "k", "left_on": "k"}, {"left_on": ["k", "b"], "right_on": "k"},
                       {"left_on": "k", "right_on": "b"}, {"on": "k", "suffix": ""},
                       {"on": "k", "how": "unknown"}, {"on": "k", "filter": qe.col("missing")}]:
            with pytest.raises(ValueError):
                left.join(right, **kwargs)
        with pytest.raises(ValueError):
            left.join(other.from_arrow(pa.record_batch({"k": [1]})), "k")
        with pytest.raises(TypeError):
            left.join(right, "k", filter=qe.col("k"))
        assert left.join(right, "k").limit(0).collect().num_rows == 0
        assert calls == []
        assert left.join(right, "k", how="semi", suffix="").collect().num_rows == 1


@pytest.mark.parametrize("finish", ["all", "close", "cancel"])
def test_stream_large_cartesian_product(finish):
    batch = pa.record_batch({"k": range(512)})
    with make_runtime(cpu_threads=4, memory_limit="2 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="2 MiB") as session:
            left = session.from_arrow(batch)
            query = left.join(left, how="cross")
            with query.stream() as stream:
                first = next(stream)
                if finish == "cancel":
                    session.cancel()
                    with pytest.raises(qe.CancelledError):
                        next(stream)
                elif finish == "all":
                    retained = [first, *stream]
                    assert all(b.num_rows <= 32768 for b in retained)
                    assert sum(b.num_rows for b in retained) == 512**2
                    assert runtime.stats()["held_bytes"] > 2 * 1024**2
            assert runtime.stats()["active_reserved_bytes"] == 0
            assert runtime.stats()["working_live_bytes"] == 0
            assert pa.record_batch(first)["k_right"][:4].to_pylist() == [0, 1, 2, 3]


def test_build_budget_failure_then_reuse_session():
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.record_batch({"k": range(20000)}))
        join = q.join(q, "k")
        with pytest.raises(qe.ResourceLimitError):
            join.collect(memory_limit="256 KiB")
        assert runtime.stats()["active_reserved_bytes"] == 0
        assert runtime.stats()["working_live_bytes"] == 0
        assert pa.table(join.select(qe.col("k_right").sum()).collect())[0][0].as_py() == 199990000


@pytest.mark.parametrize("how", ["inner", "left", "semi", "anti"])
def test_residual_spans_duplicate_chain(how):
    count = 10001
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        left = session.from_arrow(pa.record_batch({"k": [1, 2, 1], "v": [9999, 0, 10000]}))
        right = session.from_arrow(pa.record_batch({"k": [1] * count, "v": range(count)}))
        query = left.join(right, "k", how=how, filter=qe.col("v") < qe.col("v_right"))
        result = pa.table(query.collect())
        assert result["v"].to_pylist() == {
            "inner": [9999], "left": [9999, 0, 10000],
            "semi": [9999], "anti": [0, 10000],
        }[how]
        if how == "left":
            assert result["v_right"].to_pylist() == [10000, None, None]


def test_nested_right_build_and_parallel_probe_order():
    # More than one SwissTable minibatch and one upstream batch. Nulls appear
    # in the probe while the right child builds another join.
    n = 37001
    probe = pa.record_batch({"k": [None if i % 13 == 0 else i for i in range(n)], "i": range(n)})
    dim = pa.record_batch({"k": range(n), "j": range(n)})
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        left = session.from_arrow(probe)
        right = session.from_arrow(dim).join(session.from_arrow(pa.record_batch({"j": [7, 2048, 36000]})), "j")
        rows = pa.table(left.join(right, "k").collect()).to_pydict()
        assert rows["i"] == [7, 2048, 36000]
        assert rows["j_right"] == [7, 2048, 36000]


def test_source_failure_after_build_drains():
    schema = pa.schema([("k", pa.int64())])

    def broken():
        yield pa.record_batch([[1]], schema=schema)
        raise ValueError("probe read failed")

    with make_runtime(cpu_threads=1, io_threads=1) as runtime, qe.Session(runtime) as session:
        left = session.from_arrow(pa.RecordBatchReader.from_batches(schema, broken()))
        right = session.from_arrow(pa.record_batch({"k": [1]}))
        with pytest.raises(ValueError, match="probe read failed"):
            left.join(right, "k").collect()
        assert runtime.stats()["working_live_bytes"] == 0
        assert runtime.stats()["active_reserved_bytes"] == 0


def test_decimal_and_date_key_payloads_and_arrow_metadata():
    from datetime import date
    from decimal import Decimal

    schema = pa.schema([
        pa.field("d", pa.decimal128(32, 2)),
        pa.field("day", pa.date32()),
        pa.field("v", pa.bool_(), nullable=False, metadata={b"flag": b"payload"}),
    ], metadata={b"source": b"left"})
    batch = pa.record_batch([[Decimal("-123456789012345678901.23"), Decimal("1.00"), None],
                             [date(1970, 1, 1), date(1969, 1, 1), date(2000, 1, 1)],
                             [True, False, True]], schema=schema)
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(batch)
        result = pa.table(q.join(q, ["d", "day"], how="left", suffix="_r").collect())
    assert result.schema.metadata == schema.metadata
    assert result.schema.field("v_r").metadata == schema.field("v").metadata
    assert result.schema.field("v_r").nullable
    assert result["v_r"].to_pylist() == [True, False, None]
    assert result["d_r"].to_pylist() == batch["d"].to_pylist()


def test_parquet_narrow_decimal_join_and_sink(tmp_path):
    import os
    from decimal import Decimal
    import pyarrow.parquet as pq

    if not os.environ.get("QUIXOTE_TEST_PARQUET"):
        pytest.skip("Parquet component")
    data = pa.table({"k": pa.array([Decimal("-2.50"), None, Decimal("3.25")], pa.decimal128(9, 2)),
                     "id": [1, 2, 3]})
    source, dest = tmp_path / "values.parquet", tmp_path / "pairs.parquet"
    pq.write_table(data, source, store_decimal_as_integer=True, use_dictionary=False, compression="zstd")
    with make_runtime(cpu_threads=4, io_threads=1) as runtime, qe.Session(runtime) as session:
        scan = session.scan_parquet(source)
        query = scan.join(scan, "k", how="left")
        query.sink_parquet(dest)
        with query.stream() as stream:
            streamed = pa.RecordBatchReader.from_stream(stream).read_all()
    assert streamed.equals(pq.read_table(dest))
    assert streamed["id_right"].to_pylist() == [1, None, 3]
    assert streamed["k_right"].to_pylist() == data["k"].to_pylist()
