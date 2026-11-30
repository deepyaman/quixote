from collections import Counter
import gc
import os
import struct

import pyarrow as pa
import pyarrow.parquet as pq
import pytest
import quixote as qe
from runtime_factory import make_runtime


def rows(table):
    return Counter(tuple(row.values()) for row in table.to_pylist())


@pytest.mark.parametrize("contexts", [1, 4])
def test_grouped_nullable_tuples(contexts):
    data = pa.record_batch({
        "k": [1, 1, 2, None, None, 0, 1, 2] * 10001,
        "b": [True, True, False, False, False, None, False, False] * 10001,
        "v": [10, None, 7, 3, 4, 5, 20, None] * 10001,
    })
    with make_runtime(cpu_threads=4, memory_limit="64 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="32 MiB") as session:
            source = session.from_arrow(data)
            builder = source.group_by("k", qe.col("b"))
            del source
            gc.collect()
            query = builder.agg(qe.col("v").sum().alias("s"),
                                qe.col("v").count().alias("n"), qe.count_rows().alias("rows"))
            result = pa.table(query.collect(max_contexts=contexts))
            assert rows(result) == Counter({
                (None, False, 70007, 20002, 20002): 1,
                (0, None, 50005, 10001, 10001): 1,
                (1, False, 200020, 10001, 10001): 1,
                (1, True, 100010, 10001, 20002): 1,
                (2, False, 70007, 10001, 20002): 1,
            })
            with query.stream(max_contexts=contexts) as stream:
                retained = pa.RecordBatchReader.from_stream(stream).read_all()
            assert runtime.stats()["working_live_bytes"] == 0
    assert rows(retained) == rows(result)


def test_dirty_null_keys_and_overflow():
    key = pa.Array.from_buffers(pa.int64(), 3,
                                [pa.py_buffer(b"\x04"), pa.py_buffer(struct.pack("<qqq", 111, -222, 0))])
    with make_runtime() as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(pa.record_batch({"k": key, "v": [2**63 - 1, 1, None]}))
        result = q.group_by("k").agg(qe.col("v").sum().alias("s"),
                                    qe.col("v").count().alias("n"), qe.count_rows().alias("rows")).collect()
        assert rows(pa.table(result)) == Counter({(None, -(2**63), 2, 2): 1, (0, None, 0, 1): 1})
        assert rows(pa.table(q.group_by("k").agg().collect())) == Counter({(None,): 1, (0,): 1})
        empty = q.filter(qe.lit(False)).group_by("k").agg(qe.count_rows())
        assert pa.table(empty.collect()).num_rows == 0
        with empty.stream() as stream:
            assert pa.RecordBatchReader.from_stream(stream).read_all().num_rows == 0
        with pytest.raises(ValueError):
            q.group_by().agg(qe.count_rows())
        with pytest.raises(ValueError):
            q.group_by("missing").agg(qe.count_rows())
        with pytest.raises(ValueError):
            q.group_by("k").agg(qe.col("v"))
        with pytest.raises(ValueError):
            q.group_by("k").agg(qe.count_rows().alias("k"))


@pytest.mark.parametrize("codec", ["NONE", "zstd"])
@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
def test_parquet_grouping_prunes_and_hydrates(tmp_path, codec):
    path = tmp_path / "groups.parquet"
    table = pa.table({"filter": [0, 0, 1, None, 0, 1, 0, 1] * 20001,
                      "key": [1, 1, 2, 3, None, 2, 1, 2] * 20001,
                      "value": [10, None, 20, 30, 40, 50, 60, 70] * 20001,
                      "unused": [99] * 160008})
    pq.write_table(table, path, compression=codec, data_page_version="2.0",
                   row_group_size=4097, max_rows_per_page=257, dictionary_pagesize_limit=128)
    bad = pq.read_metadata(path).row_group(0).column(3)
    with path.open("r+b") as file:
        file.seek(bad.dictionary_page_offset)
        file.write(b"\xff" * bad.total_compressed_size)
    with make_runtime(cpu_threads=4, io_threads=2, memory_limit="32 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="16 MiB") as session:
            query = session.scan_parquet(str(path)).select(
                qe.col("filter").alias("f"), (qe.col("key") + 1).alias("k"), qe.col("value").alias("v"))
            query = query.filter(qe.col("f") < 1).group_by("k").agg(
                (qe.col("v") + 1).sum().alias("s"), qe.col("v").count().alias("n"), qe.count_rows().alias("rows"))
            for contexts in (1, 4):
                assert rows(pa.table(query.collect(max_contexts=contexts))) == Counter({
                    (2, 1440072, 40002, 60003): 1, (None, 820041, 20001, 20001): 1})
            assert runtime.stats()["working_live_bytes"] == 0
            assert runtime.stats()["active_reserved_bytes"] == 0


def test_grouped_stream_growth_budget_and_teardown():
    batch = pa.record_batch({"k": range(98305), "v": [1] * 98305})
    held = []
    with make_runtime(cpu_threads=1, memory_limit="32 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="24 MiB") as session:
            query = session.from_arrow(batch).group_by("k").agg(qe.col("v").sum().alias("s"))
            with pytest.raises(qe.ResourceLimitError):
                query.collect(memory_limit="128 KiB")
            assert runtime.stats()["working_live_bytes"] == 0
            with query.stream(max_contexts=4) as stream:
                held = list(stream)
            assert len(held) >= 4
            assert all(b.num_rows <= 32768 for b in held)
            assert runtime.stats()["working_live_bytes"] == 0
    result = pa.Table.from_batches([pa.record_batch(b) for b in held]).sort_by("k")
    assert result.to_pydict() == {"k": list(range(98305)), "s": [1] * 98305}


@pytest.mark.parametrize("threads", [1, 8])
def test_overlapping_high_cardinality_groups(threads):
    # Each repeated batch contributes to the same keys from a different morsel.
    keys = list(range(-65536, 65537))
    batch = pa.record_batch({
        "k": pa.array(keys, type=pa.int32()),
        "d": pa.array([None if k % 3 == 0 else k for k in keys], type=pa.date32()),
        "v": pa.array([None if k == 0 else (1 << 62) for k in keys], type=pa.int64()),
    })
    data = pa.Table.from_batches([batch] * 4)
    with make_runtime(cpu_threads=threads, memory_limit="256 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="192 MiB") as session:
            def aggregate():
                return session.from_arrow(data).group_by("k", "d").agg(
                    qe.col("v").sum().alias("s"), qe.count_rows().alias("n"))

            with pytest.raises(qe.ResourceLimitError):
                aggregate().collect(memory_limit="1 MiB")
            assert runtime.stats()["active_reserved_bytes"] == runtime.stats()["working_live_bytes"] == 0
            result = pa.table(aggregate().collect()).sort_by("k")
            assert result["k"].combine_chunks().equals(batch["k"])
            assert result["d"].combine_chunks().equals(batch["d"])
            assert result["s"].to_pylist() == [None if k == 0 else 0 for k in keys]
            assert result["n"].to_pylist() == [4] * len(keys)
            distinct = pa.table(session.from_arrow(data).group_by("k", "d").agg().collect()).sort_by("k")
            assert distinct.equals(pa.Table.from_batches([batch]).select(["k", "d"]))
            assert runtime.stats()["active_reserved_bytes"] == runtime.stats()["working_live_bytes"] == 0


def test_parallel_merge_uses_string_values_across_batches():
    names = [f"group-{i}" for i in range(65537)]
    # Reverse insertion order so local string IDs cannot identify a shared key.
    a = pa.record_batch({"k": names, "v": ["beta"] * len(names)})
    b = pa.record_batch({"k": names[::-1], "v": ["alpha"] * len(names)})
    with make_runtime(cpu_threads=8, memory_limit="256 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="192 MiB") as session:
            source = session.from_arrow(pa.Table.from_batches([a, b, a, b]))
            result = pa.table(source.group_by("k").agg(
                qe.col("v").min().alias("first"), qe.count_rows().alias("n")).collect())
            assert result.num_rows == len(names)
            assert set(result["k"].to_pylist()) == set(names)
            assert result["first"].to_pylist() == ["alpha"] * len(names)
            assert result["n"].to_pylist() == [4] * len(names)
            assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0
