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


@pytest.mark.parametrize("threads", [1, 8])
@pytest.mark.parametrize("key_type", [pa.int32(), pa.int64()])
def test_integer_runs_across_batches_and_disordered_tail(threads, key_type):
    from decimal import Decimal
    from random import Random

    low = -(1 << (key_type.bit_width - 1))
    high = -(low + 1)
    keys = [low] + [i // 3 for i in range(135001)] + [high]
    random = Random(742)
    tail = [random.randrange(-200, 200) for _ in range(65539)] + [high, None, None]
    with make_runtime(cpu_threads=threads, memory_limit="96 MiB") as runtime, qe.Session(runtime, query_memory_limit="64 MiB") as session:
        for input_keys in (keys, keys + tail):
            values = [None if k == high or i % 9 == 0 else Decimal(i % 11 - 5)
                      for i, k in enumerate(input_keys)]
            table = pa.table({"k": pa.array(input_keys, key_type),
                              "v": pa.array(values, pa.decimal128(15, 2))})
            batches = table.to_batches(max_chunksize=16385)
            def source():
                return session.from_arrow(pa.Table.from_batches(batches))
            def sums():
                return source().group_by("k").agg(qe.col("v").sum().alias("total"))
            with pytest.raises(qe.ResourceLimitError):
                sums().collect(memory_limit="128 KiB")
            assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0
            expected = {}
            for k, v in zip(input_keys, values):
                total = expected.setdefault(k, None)
                if v is not None:
                    expected[k] = (total or 0) + v
            result = pa.table(sums().collect())
            assert result.num_rows == len(expected)
            assert dict(zip(result["k"].to_pylist(), result["total"].to_pylist())) == expected
            distinct = pa.table(source().group_by("k").agg().collect())
            assert Counter(distinct["k"].to_pylist()) == Counter(expected.keys())
            assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0


@pytest.mark.parametrize("threads", [1, 8])
def test_dense_integer_distinct_with_sparse_batches(threads):
    from random import Random

    gen = Random(289)
    dense = [gen.randrange(-2048, 2048) for _ in range(32768)]
    tail = [None, -(1 << 63), 1 << 42, (1 << 63) - 1, 0, -2048]
    batches = [pa.record_batch({"k": dense})] * 4 + [pa.record_batch({"k": tail})]
    table = pa.Table.from_batches(batches)
    with make_runtime(cpu_threads=threads) as runtime, qe.Session(runtime) as session:
        got = pa.table(session.from_arrow(table).group_by("k").agg().collect())
        assert Counter(got["k"].to_pylist()) == Counter(set(dense + tail))


def test_decimal_sum_filter_preserves_nulls_scales_and_overflow():
    from decimal import Decimal

    data = pa.table({"k": [1, 2, 3, 4, 5, 5],
                     "v": pa.array([None, -120, 0, 201, 200, 2], pa.decimal128(15, 2))})
    with make_runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        def summed(table):
            return session.from_arrow(table).group_by("k").agg(qe.col("v").sum().alias("s"))
        for threshold, expected in ((Decimal("200"), [4, 5]), (Decimal("-0.001"), [3, 4, 5]),
                                    (Decimal("1000"), [])):
            result = summed(data).filter(qe.col("s") > threshold).collect()
            assert sorted(pa.table(result)["k"].to_pylist()) == expected
        maximum = Decimal("9" * 38)
        bad = pa.table({"k": [1, 1], "v": pa.array([maximum, maximum], pa.decimal128(38, 0))})
        with pytest.raises(ValueError, match="decimal sum overflow"):
            summed(bad).filter(qe.col("s") < Decimal("0")).collect()
        assert runtime.stats()["working_live_bytes"] == runtime.stats()["active_reserved_bytes"] == 0


@pytest.mark.parametrize("precision", [9, 18])
@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
def test_sum_of_narrow_decimal_runs_with_null_key(tmp_path, precision):
    from decimal import Decimal

    count = 131073
    keys = [i // 3 if i % 4096 else None for i in range(count)]
    limit = 10 ** precision - 1
    values = [1 if key is None else limit if i % 9 < 4 else -limit for i, key in enumerate(keys)]
    amounts = pa.array(values, pa.decimal128(precision, 0))
    path = tmp_path / "narrow.parquet"
    pq.write_table(pa.table({"k": pa.array(keys, pa.int32()), "v": amounts}), path,
                   row_group_size=16385, compression="zstd", store_decimal_as_integer=True, use_dictionary=False)
    expected = Counter()
    for k, v in zip(keys, values):
        expected[k] += v
    with make_runtime(cpu_threads=8) as rt, qe.Session(rt) as session:
        grouped = session.scan_parquet(str(path)).group_by("k").agg(qe.col("v").sum().alias("s"))
        for contexts in (1, 8):
            for bound in (0, expected[None]):
                result = pa.table(grouped.filter(qe.col("s") == Decimal(bound)).collect(max_contexts=contexts))
                assert rows(result) == Counter((k, total) for k, total in expected.items() if total == bound)
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0


@pytest.mark.parametrize("threads", [1, 8])
def test_count_distinct_tuples_by_prefix(threads):
    names = ["", "blue", "red", None]
    keys = [(names[i % 4], (i // 4) % 9, None if i % 31 == 0 else i % 16003)
            for i in range(80001)]
    first = pa.record_batch(dict(zip(("label", "n", "entity"), zip(*keys))))
    reverse = first.take(pa.array(range(len(keys) - 1, -1, -1)))
    data = pa.Table.from_batches([first, reverse, first])
    expected = Counter((label, n) for label, n, entity in set(keys))
    with make_runtime(cpu_threads=threads, memory_limit="256 MiB") as rt, qe.Session(rt, query_memory_limit="128 MiB") as session:
        distinct = session.from_arrow(data).group_by("label", "n", "entity").agg()
        counted = distinct.group_by("label", "n").agg(qe.count_rows().alias("number"))
        result = pa.table(counted.collect())
        assert rows(result) == Counter((label, n, count) for (label, n), count in expected.items())
        assert result.column_names == ["label", "n", "number"]
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0


def test_mixed_column_groups_preserve_empty_nulls_and_offsets():
    from random import Random

    gen = Random(484)
    keys = [(gen.choice(["", "m", None, "é"]), gen.choice([None, 3, -(1 << 31)]),
             gen.choice(["", "m", None, "æ"]), gen.choice([None, 0, (1 << 63) - 1]))
            for _ in range(20001)]
    batch = pa.record_batch([pa.array(c, t) for c, t in zip(zip(*keys),
                             (pa.string(), pa.int32(), pa.string(), pa.int64()))],
                            names=["a", "b", "c", "d"]).slice(1)
    expected = Counter(keys[1:])
    with make_runtime(cpu_threads=8) as rt, qe.Session(rt) as session:
        q = session.from_arrow(batch).group_by("a", "b", "c", "d").agg(qe.count_rows())
        assert rows(pa.table(q.collect())) == Counter((*k, n) for k, n in expected.items())


def test_wide_grouped_sum_cancels_intermediate_overflow():
    from decimal import Decimal

    maximum = 10 ** 38 - 1
    values = [maximum, -maximum, maximum, -maximum, -maximum, maximum,
              -maximum, maximum, None, None, 7, -7]
    source = pa.table({"k": [0, 1] * 6,
                       "v": pa.array([None if x is None else Decimal(x) for x in values],
                                     pa.decimal128(38, 0))})
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        grouped = session.from_arrow(source).group_by("k").agg(qe.col("v").sum().alias("s"))
        assert rows(pa.table(grouped.collect())) == Counter([(0, 7), (1, -7)])
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0


@pytest.mark.parametrize("outlier", [65534, 65535, -1, 2**50])
def test_distinct_prefix_count_with_late_integer_and_nullable_suffix(outlier):
    keys = [("x" if i % 2 else "", None if i % 3 else "é", i % 13,
             None if i % 7 == 0 else i % 101) for i in range(24001)]
    keys.extend([("x", None, outlier, None), ("x", None, outlier, outlier)])
    batch = pa.record_batch(dict(zip(("a", "b", "n", "v"), zip(*keys))))
    data = pa.Table.from_batches([batch, batch, batch])
    with make_runtime(cpu_threads=8) as rt, qe.Session(rt) as session:
        for prefix in [("a", "b"), ("a", "b", "n")]:
            expected = Counter(key[:len(prefix)] for key in set(keys))
            distinct = session.from_arrow(data).group_by("a", "b", "n", "v").agg()
            result = pa.table(distinct.group_by(*prefix).agg(qe.count_rows()).collect(max_contexts=8))
            assert rows(result) == Counter((*key, count) for key, count in expected.items())


def test_partitioned_distinct_prefix_after_cardinality_changes():
    # Change from distinct keys to one repeated key, then revisit the first keys.
    n = 90001
    keys = [(None if i % 13 == 0 else str(i % 541), i % 113, i % 7, i)
            for i in range(n)]
    keys += [keys[17]] * n + keys[::-1]
    batch = pa.record_batch(dict(zip(("a", "b", "c", "d"), zip(*keys))))
    table = pa.Table.from_batches([batch.slice(i, 4093) for i in range(0, len(keys), 4093)])
    expected = Counter(key[:3] for key in set(keys))
    with make_runtime(cpu_threads=8) as rt, qe.Session(rt) as session:
        def query():
            distinct = session.from_arrow(table).group_by("a", "b", "c", "d").agg()
            return distinct.group_by("a", "b", "c").agg(qe.count_rows())
        with pytest.raises(qe.ResourceLimitError):
            query().collect(memory_limit="1 MiB")
        with query().stream() as stream:
            next(iter(stream))
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0
        assert rows(pa.table(query().collect())) == Counter((*k, n) for k, n in expected.items())


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
def test_ordered_sum_filter_across_batch_boundaries(tmp_path):
    from decimal import Decimal

    n = 330007
    keys = pa.array([i // 3 for i in range(n)], type=pa.int32())
    values = [100 if i // 3 % 4001 == 0 else -1 for i in range(n)]
    data = pa.table({"k": keys, "v": pa.array(values, pa.decimal128(9, 0))})
    path = tmp_path / "ordered.parquet"
    pq.write_table(data, path, compression="zstd", row_group_size=16384, store_decimal_as_integer=True)
    with make_runtime(cpu_threads=8) as rt, qe.Session(rt) as session:
        groups = session.scan_parquet(path).group_by("k").agg(qe.col("v").sum().alias("s"))
        query = groups.filter(qe.col("s") > Decimal(0))
        expected = Counter((k, min(3, n - 3 * k) * 100) for k in range(0, (n + 2) // 3, 4001))
        assert rows(pa.table(query.collect())) == expected


def test_distinct_prefix_repeated_tail_fits_working_budget():
    n = 32768
    batch = pa.record_batch({"a": [1] * n, "b": [2] * n, "c": list(range(64)) + [64] * (n - 64)})
    last = pa.record_batch({"a": [1], "b": [2], "c": [65]})
    table = pa.Table.from_batches([batch] * 4 + [last] * 4)
    with make_runtime(cpu_threads=2) as rt, qe.Session(rt) as session:
        distinct = session.from_arrow(table).group_by("a", "b", "c").agg()
        query = distinct.group_by("a", "b").agg(qe.count_rows().alias("n"))
        assert pa.table(query.collect(max_contexts=2, memory_limit="1 MiB")).to_pylist() == [
            {"a": 1, "b": 2, "n": 66}]


def test_parallel_numeric_merge_combines_partial_sums():
    from decimal import Decimal

    n = 48907
    keys = [None if i == 0 else (i * 17) % n for i in range(n)]
    batches = [pa.record_batch({"k": keys, "v": pa.array([amount] * n, type=pa.decimal128(15, 0))})
               for amount in (7, -2, None, 11)]
    table = pa.Table.from_batches(batches)
    with make_runtime(cpu_threads=8) as rt, qe.Session(rt) as session:
        query = session.from_arrow(table).group_by("k").agg(qe.col("v").sum().alias("total"))
        assert rows(pa.table(query.collect(max_contexts=8))) == Counter((k, Decimal(16)) for k in keys)


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
def test_ordered_decimal_runs_fit_budget(tmp_path):
    from decimal import Decimal

    n = 600_000
    path = tmp_path / "runs.parquet"
    pq.write_table(pa.table({"k": pa.array(range(n), pa.int32()),
                             "v": pa.array([1] * n, pa.decimal128(15, 0))}),
                   path, store_decimal_as_integer=True, row_group_size=32768)
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as session:
        grouped = session.scan_parquet(path).group_by("k").agg(qe.col("v").sum().alias("s"))
        result = pa.table(grouped.filter(qe.col("s") > Decimal(1)).collect(memory_limit="36 MiB"))
        assert result.num_rows == 0
        assert rt.stats()["working_live_bytes"] == 0


@pytest.mark.parametrize("contexts", [1, 4])
def test_dense_counts_include_null_only_groups_and_wide_tail(contexts):
    # Each batch covers the same compact domain. The last introduces a null
    # key and an integer well outside the domain.
    keys = [i % 4001 - 8500 for i in range(32768)]
    vals = [None if k % 3 == 0 else 7 for k in keys]
    batch = pa.record_batch({"k": keys, "v": vals})
    tail = pa.record_batch({"k": [None, 2**60, -8500], "v": [1, None, 2]})
    with make_runtime(cpu_threads=contexts) as rt, qe.Session(rt) as s:
        for batches in ([batch.slice(0, 0)], [batch] * 8, [batch] * 8 + [tail]):
            table = pa.Table.from_batches(batches)
            expected = dict.fromkeys(table["k"].to_pylist(), 0)
            for k, v in zip(table["k"].to_pylist(), table["v"].to_pylist()):
                expected[k] += v is not None
            result = s.from_arrow(table).group_by("k").agg(qe.col("v").count().alias("n")).collect()
            assert rows(pa.table(result)) == Counter(expected.items())
            assert rt.stats()["working_live_bytes"] == 0


@pytest.mark.skipif(not os.environ.get("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
def test_filtered_narrow_sums_promote_without_losing_rows(tmp_path):
    from decimal import Decimal

    large = 10**18 - 1
    n = 32768
    keys = list(range(n)) + [n] * 12 + [n + 1, 1, 2, None]
    amounts = [1] * n + [large] * 11 + [-large, -4, 7, None, 6]
    path = tmp_path / "wider.parquet"
    pq.write_table(pa.table({"k": pa.array(keys, pa.int32()),
                             "v": pa.array(amounts, pa.decimal128(18, 0))}),
                   path, store_decimal_as_integer=True, row_group_size=n)
    with make_runtime(cpu_threads=4) as rt, qe.Session(rt) as s:
        totals = s.scan_parquet(path).group_by("k").agg(qe.col("v").sum().alias("s"))
        for contexts in (1, 4):
            sparse = totals.filter(qe.col("s") > Decimal(5)).collect(max_contexts=contexts)
            assert rows(pa.table(sparse)) == Counter([(1, 8), (n, 10 * large), (None, 6)])
            dense = totals.filter(qe.col("s") >= Decimal(1)).collect(max_contexts=contexts)
            values = dict(zip(pa.table(dense)["k"].to_pylist(), pa.table(dense)["s"].to_pylist()))
            assert len(values) == n + 2
            assert values[1] == 8 and values[2] == 1 and values[n] == 10 * large
            assert values[None] == 6


def test_skewed_prefix_merges_packed_and_wide_suffixes():
    # One partition receives more tuples than fit in a bounded sort. Include
    # null, the largest packable suffix, and integers that need the full key.
    suffixes = list(range(70001)) + [None, 2**32 - 2, 2**32 - 1, -17]
    batch = pa.record_batch({"a": ["same"] * len(suffixes), "b": [9] * len(suffixes),
                             "c": suffixes})
    data = pa.Table.from_batches([batch, batch, batch])
    with make_runtime(cpu_threads=4) as rt, qe.Session(rt) as s:
        full = s.from_arrow(data).group_by("a", "b", "c").agg()
        query = full.group_by("a", "b").agg(qe.count_rows().alias("n"))
        assert pa.table(query.collect(max_contexts=4)).to_pylist() == [
            {"a": "same", "b": 9, "n": 70005}]
        assert rt.stats()["working_live_bytes"] == rt.stats()["active_reserved_bytes"] == 0


def test_count_distinct_prefixes_with_constant_and_varying_bytes():
    # Three suffix bytes vary. Prefixes exercise the high lanes and null marker.
    tuples = [(None if i % 19 == 0 else i % 509, (i % 41) * 257,
               (i * 65537) % (2**32 - 1)) for i in range(15000)]
    a, b, c = zip(*(tuples + tuples[::3]))
    data = pa.table({"a": a, "b": b, "c": c})
    expected = Counter((a, b) for a, b, _ in set(tuples))
    with make_runtime(cpu_threads=1) as rt, qe.Session(rt) as s:
        distinct = s.from_arrow(data).group_by("a", "b", "c").agg()
        result = distinct.group_by("a", "b").agg(qe.count_rows().alias("n")).collect()
        assert rows(pa.table(result)) == Counter((*k, n) for k, n in expected.items())
