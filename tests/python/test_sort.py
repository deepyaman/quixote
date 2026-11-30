"""Ordering through the public query and Arrow stream APIs."""
from datetime import date
from decimal import Decimal
import os

import pyarrow as pa
import pytest

import quixote as qe
from runtime_factory import make_runtime


@pytest.mark.parametrize("workers", [1, 4])
def test_sort_multiple_keys_offsets_and_stable_ties(workers):
    schema = pa.schema([pa.field("k", pa.int64(), metadata={b"key": b"keep"}),
        pa.field("day", pa.date32()), pa.field("id", pa.int64())],
        metadata={b"source": b"ordering"})
    first = pa.record_batch([[99, 2, None, 1], [date(2000, 1, 1)] * 2 +
        [date(2000, 1, 6), date(2000, 1, 3)], [99, 0, 1, 2]], schema=schema).slice(1)
    second = pa.record_batch([[2, None, 1], [date(2000, 1, 4), date(2000, 1, 2),
        date(2000, 1, 3)], [3, 4, 5]], schema=schema)
    with make_runtime(cpu_threads=workers) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(pa.Table.from_batches([first, second])).sort(
            "k", "day", descending=[False, True])
        assert query.schema.fields[0].metadata == ((b"key", b"keep"),)
        assert query.schema.metadata == ((b"source", b"ordering"),)
        assert pa.table(query.collect()).column("id").to_pylist() == [2, 5, 3, 0, 1, 4]
        stream_query = session.from_arrow(pa.Table.from_batches([first, second])).sort(
            "k", "day", descending=[False, True])
        assert pa.RecordBatchReader.from_stream(stream_query.stream()).read_all().column("id").to_pylist() == [2, 5, 3, 0, 1, 4]


@pytest.mark.parametrize("values,type_", [
    ([2**63 - 1, None, -(2**63), 2**63 - 1], pa.int64()),
    ([True, None, False, True], pa.bool_()),
    ([date(2000, 1, 2), None, date(1999, 1, 1), date(2000, 1, 2)], pa.date32()),
    ([Decimal("999999999999999999999999999999999999.99"), None,
      Decimal("-999999999999999999999999999999999999.99"),
      Decimal("999999999999999999999999999999999999.99")], pa.decimal128(38, 2)),
])
@pytest.mark.parametrize("descending,first,expected", [
    (False, False, [2, 0, 3, 1]), (False, True, [1, 2, 0, 3]),
    (True, False, [0, 3, 2, 1]), (True, True, [1, 0, 3, 2]),
])
def test_sort_types_null_placement_and_payload(values, type_, descending, first, expected):
    table = pa.table({"key": pa.array(values, type_), "id": range(4)})
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        result = pa.table(session.from_arrow(table).sort("key", descending=descending,
            nulls_first=first).collect())
    assert result.column("id").to_pylist() == expected
    assert result.column("key").to_pylist() == [values[i] for i in expected]


def test_sort_boundaries_groups_and_empty_input():
    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.record_batch({"x": [4, 3, 2, 1]}))
        assert pa.table(q.sort("x").limit(2).filter(qe.col("x") > 1).collect()).to_pydict() == {"x": [2]}
        assert pa.table(q.limit(2).sort("x").collect()).to_pydict() == {"x": [3, 4]}
        assert pa.table(q.sort("x").select(qe.col("x").sum()).collect()).to_pydict() == {"sum(x)": [10]}
        grouped = session.from_arrow(pa.table({"k": [3, 1, 3, 2], "v": [2, 8, 3, 6]})).group_by("k").agg(
            qe.col("v").sum().alias("total")).sort("total", descending=True).select("k")
        assert pa.table(grouped.collect()).to_pydict() == {"k": [1, 2, 3]}
        empty = q.filter(qe.lit(False)).sort("x").collect()
        assert empty.num_rows == 0
        assert empty.schema == q.schema
        assert pa.table(q.sort("x").sort("x", descending=True).collect()).column("x").to_pylist() == [4, 3, 2, 1]


def test_sort_validates_before_pulling_and_zero_limit_skips_source():
    pulls = []
    schema = pa.schema([("x", pa.int64())])

    def batches():
        pulls.append(True)
        yield pa.record_batch([[3, 1]], schema=schema)

    with make_runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.RecordBatchReader.from_batches(schema, batches()))
        for keys, kwargs, error in [
            ((), {}, ValueError), (("missing",), {}, ValueError),
            ((1,), {}, TypeError), ((qe.col("x"),), {}, TypeError),
            (("x",), {"descending": []}, ValueError),
            (("x",), {"descending": [1]}, TypeError),
            (("x",), {"descending": 1}, TypeError),
        ]:
            with pytest.raises(error):
                q.sort(*keys, **kwargs)
        assert q.sort("x").limit(0).collect().num_rows == 0
        assert pulls == []
        assert pa.table(q.sort("x").collect()).column("x").to_pylist() == [1, 3]


def test_sort_budget_failure_drains_and_can_retry():
    with make_runtime(cpu_threads=1, memory_limit="16 MiB") as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.record_batch({"x": range(10000)})).sort("x", descending=True)
        with pytest.raises(qe.ResourceLimitError):
            q.collect(memory_limit="64 KiB", max_contexts=1)
        assert runtime.stats()["working_live_bytes"] == 0
        assert runtime.stats()["active_reserved_bytes"] == 0
        assert pa.table(q.limit(2).collect(memory_limit="4 MiB")).column("x").to_pylist() == [9999, 9998]


def test_retained_sorted_stream_larger_than_admission_limit():
    with make_runtime(cpu_threads=1, io_threads=1, memory_limit="32 MiB") as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.table({"x": range(99999, -1, -1)})).sort("x").select(
            *[(qe.col("x") + i).alias(f"v{i}") for i in range(64)])
        with q.stream(memory_limit="32 MiB", max_contexts=1) as stream:
            retained = list(stream)
        assert sum(batch.num_rows for batch in retained) == 100000
        assert runtime.stats()["held_bytes"] > 32 * 1024**2
        assert runtime.stats()["working_live_bytes"] == 0
        assert runtime.stats()["active_reserved_bytes"] == 0
    result = pa.Table.from_batches([pa.record_batch(batch) for batch in retained])
    assert result.column("v0").to_pylist() == list(range(100000))
    assert result.column("v63")[-1].as_py() == 100062


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="Parquet component")
def test_sort_parquet_narrow_decimals_and_sink(tmp_path):
    import pyarrow.parquet as pq

    source, destination = tmp_path / "input.parquet", tmp_path / "sorted.parquet"
    data = pa.table({"amount": pa.array([Decimal("3.25"), None, Decimal("-2.50"),
        Decimal("1.00")], pa.decimal128(9, 2)), "id": [0, 1, 2, 3]})
    pq.write_table(data, source, use_dictionary=False, compression="zstd", store_decimal_as_integer=True)
    with make_runtime(cpu_threads=1, io_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.scan_parquet(source).sort("amount")
        assert pa.table(q.collect()).column("id").to_pylist() == [2, 3, 0, 1]
        q.sink_parquet(destination)
    assert pq.read_table(destination).to_pydict() == {
        "amount": [Decimal("-2.50"), Decimal("1.00"), Decimal("3.25"), None], "id": [2, 3, 0, 1]}


def test_sort_does_not_publish_partial_results_before_source_error():
    schema = pa.schema([("x", pa.int64())])

    def batches():
        yield pa.record_batch([[3, 1]], schema=schema)
        raise ValueError("sort input failed")

    with make_runtime(cpu_threads=1, io_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.RecordBatchReader.from_batches(schema, batches())).sort("x")
        with q.stream() as stream:
            reader = pa.RecordBatchReader.from_stream(stream)
            with pytest.raises(pa.ArrowInvalid, match="sort input failed"):
                reader.read_next_batch()
        assert runtime.stats()["working_live_bytes"] == 0
        assert runtime.stats()["active_reserved_bytes"] == 0


def test_sort_stable_ties_across_runs_and_partial_merge_quanta():
    count = 70001
    keys = [None if i % 11 == 0 else i % 5 for i in range(count)]
    batch = pa.record_batch({"key": pa.array(keys, pa.int64()), "id": range(count)})
    batches = [batch.slice(0, 30001), batch.slice(30001)]
    expected = sorted(range(count), key=lambda i: (keys[i] is None, keys[i] or 0))
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(pa.Table.from_batches(batches)).sort("key")
        assert pa.table(query.collect()).column("id").to_pylist() == expected


@pytest.mark.parametrize("cardinality", [11, 301])
def test_compound_string_order_with_ties_and_late_keys(cardinality):
    size = 5001
    values = ["", "a", "a\0", "a\0b", "á", None] + [f"type-{i}" for i in range(cardinality)]
    keys = [(i % 4, values[(i // 4) % len(values)], i % 3) for i in range(size)]
    source = pa.table(dict(zip(("x", "s", "z"), zip(*keys)), ordinal=range(size)))
    expected = sorted(range(size), key=lambda i: (-keys[i][0], keys[i][1] is not None,
                                                  keys[i][1] or "", -keys[i][2]))
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(pa.Table.from_batches(source.to_batches(max_chunksize=1001)))
        result = pa.table(query.sort("x", "s", "z", descending=[True, False, True],
                                     nulls_first=True).collect())
        assert result["ordinal"].to_pylist() == expected


@pytest.mark.parametrize("descending", [False, True])
@pytest.mark.parametrize("first", [False, True])
def test_topk_stable_cutoff_and_budget(descending, first):
    keys = [None if i % 11 == 0 else (i % 13) - 6 for i in range(8193)]
    data = pa.table({"k": keys, "row": range(len(keys))})
    data = pa.Table.from_batches(data.slice(1).to_batches(max_chunksize=251))
    expected = sorted(range(1, len(keys)), key=lambda i: (
        (keys[i] is not None) if first else (keys[i] is None),
        -(keys[i] or 0) if descending else (keys[i] or 0)))
    with make_runtime(cpu_threads=4) as rt, qe.Session(rt) as session:
        def query():
            return session.from_arrow(data).sort("k", descending=descending, nulls_first=first)
        for k in (0, 23, 2048, 2049, len(keys)):
            assert pa.table(query().limit(k).collect())["row"].to_pylist() == expected[:k]
        with pytest.raises(qe.ResourceLimitError):
            query().limit(2048).collect(memory_limit="32 KiB")
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0


def test_topk_above_one_run_fits_working_budget():
    # The full row index alone would need 2 MiB.
    data = pa.record_batch({"k": range(131072)})
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        q = session.from_arrow(data).sort("k", descending=True)
        result = pa.table(q.limit(2049).collect(memory_limit="1 MiB", max_contexts=1))
        assert result["k"].to_pylist() == list(range(131071, 129022, -1))
