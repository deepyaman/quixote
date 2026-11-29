"""TPC-H scalar types across Arrow, Parquet, and query operators."""
import os

import pyarrow as pa
import pyarrow.parquet as pq
import pytest
import quixote as qe


def test_sliced_int32_range_with_cast_bounds():
    values = [-(2**31), -2, -1, None, 0, 1, 2, 2**31 - 1] * 4096
    batch = pa.record_batch({"i": pa.array([0] + values, pa.int32())}).slice(1)
    with qe.Runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(batch)
        i = qe.col("i")
        lo, hi = (qe.lit(n).cast(qe.Type.int32) for n in (-1, 2))
        # The selection fits this budget. Materializing both cast bounds per row does not.
        selected = q.filter((i >= lo) & (i < hi)).select(qe.count_rows().alias("n"))
        assert pa.table(selected.collect(memory_limit="256 KiB")).to_pydict() == {"n": [3 * 4096]}
        with pytest.raises(ValueError, match="overflow"):
            q.filter(i < qe.lit(2**31).cast(qe.Type.int32)).select(qe.count_rows()).collect()


def test_sliced_types_group_and_sort():
    data = pa.record_batch({
        "s": ["skip", "é", "", None, "é"],
        "i": pa.array([0, 2, 1, 3, 2], pa.int32()),
        "f": [0., 1., 2., None, 5.],
    }).slice(1)
    with qe.Runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(data)
        assert pa.table(query.collect()).equals(pa.Table.from_batches([data]))
        result = query.group_by("s", "i").agg(
            qe.col("f").avg().alias("mean"), qe.col("f").min().alias("low"),
            qe.col("f").max().alias("high")).sort("s")
        assert pa.table(result.collect()).to_pydict() == {
            "s": ["", "é", None], "i": [1, 2, 3], "mean": [2., 3., None],
            "low": [2., 1., None], "high": [2., 5., None]}


@pytest.mark.skipif(not os.getenv("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
@pytest.mark.parametrize("encoding", ["PLAIN", "dictionary", "DELTA_LENGTH_BYTE_ARRAY", "DELTA_BYTE_ARRAY"])
def test_string_page_encodings(tmp_path, encoding):
    table = pa.table({"s": ["", None, "prefixα", "prefixβ", "prefixα"] * 113})
    path = tmp_path / "input.parquet"
    pq.write_table(table, path, compression="zstd", use_dictionary=encoding == "dictionary",
                   column_encoding=None if encoding == "dictionary" else encoding)
    with qe.Runtime() as runtime, qe.Session(runtime) as session:
        query = session.scan_parquet(path)
        assert pa.table(query.collect()).equals(table)
        output = tmp_path / "output.parquet"
        query.sink_parquet(output, page_rows=53)
        assert pq.read_table(output).equals(table)


def test_numeric_and_string_expressions():
    data = pa.record_batch({"i": pa.array([4, -2, None], pa.int32()),
                            "f": [2.5, -1., 0.], "s": ["z", "", None]})
    with qe.Runtime() as runtime, qe.Session(runtime) as session:
        q = session.from_arrow(data)
        i, f, s = qe.col("i"), qe.col("f"), qe.col("s")
        result = q.select((-i).alias("neg"), (i.cast(qe.Type.float64) / f).alias("div"),
                          ((f * 2.) + 1.).alias("mul"), (s > "").alias("cmp"))
        assert pa.table(result.collect()).to_pydict() == {
            "neg": [-4, 2, None], "div": [1.6, 2., None], "mul": [6., -1., 1.],
            "cmp": [True, False, None]}
        assert pa.table(q.select(i.avg(), s.min(), s.max()).collect()).to_pydict() == {
            "avg(i)": [1.], "min(s)": [""], "max(s)": ["z"]}


@pytest.mark.skipif(not os.getenv("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
@pytest.mark.parametrize("nullable", [False, True])
@pytest.mark.parametrize("encoding", ["PLAIN", "dictionary", "DELTA_BINARY_PACKED"])
def test_numeric_parquet(tmp_path, nullable, encoding):
    schema = pa.schema([pa.field("i", pa.int32(), nullable), pa.field("f", pa.float64(), nullable)])
    values = [None if nullable and i % 7 == 1 else i for i in range(1001)]
    table = pa.Table.from_arrays([pa.array(values, pa.int32()), pa.array(values, pa.float64())], schema=schema)
    path = tmp_path / "input.parquet"
    pq.write_table(table, path, compression="NONE", use_dictionary=encoding == "dictionary",
                   column_encoding=None if encoding == "dictionary" else {"i": encoding, "f": "PLAIN"})
    with qe.Runtime() as runtime, qe.Session(runtime) as session:
        q = session.scan_parquet(path)
        assert pa.table(q.collect()).equals(table)
        out = tmp_path / "out.parquet"
        q.sink_parquet(out, compression="uncompressed")
        assert pq.read_table(out).equals(table)


@pytest.mark.skipif(not os.getenv("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
@pytest.mark.parametrize("codec", ["uncompressed", "zstd"])
def test_written_page_encodings(tmp_path, codec):
    values = list(range(1000))
    table = pa.table({
        "dict_i": pa.array(([0, 1000000, -11] * 334)[:1000], pa.int32()),
        "dict_f": [1.5, 7.5] * 500,
        "dict_s": ["alpha", "omega"] * 500,
        "delta_i": pa.array(values, pa.int32()),
        "prefix_s": [f"shared long prefix {i:05d}" for i in values],
        "length_s": [chr(65 + i % 26) + str(i) for i in values],
    })
    path = tmp_path / "encodings.parquet"
    with qe.Runtime() as runtime, qe.Session(runtime) as session:
        session.from_arrow(table).sink_parquet(path, compression=codec)
        assert pa.table(session.scan_parquet(path).collect()).equals(table)
    assert pq.read_table(path).equals(table)
    metadata = pq.read_metadata(path).row_group(0)
    encodings = [metadata.column(i).encodings for i in range(table.num_columns)]
    for actual, expected in zip(encodings, ["RLE_DICTIONARY"] * 3 + [
            "DELTA_BINARY_PACKED", "DELTA_BYTE_ARRAY", "DELTA_LENGTH_BYTE_ARRAY"], strict=True):
        assert expected in actual


def test_float_group_identity_and_sort_order():
    from math import inf, isnan

    data = pa.record_batch({"f": [float("nan"), -0., inf, None, float("nan"), 0., -inf]})
    with qe.Runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(data).group_by("f").agg(qe.count_rows().alias("n")).sort("f")
        result = pa.table(query.collect()).to_pydict()
    assert result["f"][:3] == [-inf, 0., inf]
    assert isnan(result["f"][3]) and result["f"][4] is None
    assert result["n"] == [1, 2, 1, 2, 1]


def test_parallel_string_groups_remap_dictionary_ids():
    batches = [pa.record_batch({"s": [key, "x"] * 20000, "n": [n, n] * 20000})
               for n, key in enumerate(["z", "a", "m", "β"])]
    data = pa.Table.from_batches(batches)
    with qe.Runtime(cpu_threads=4) as runtime, qe.Session(runtime) as session:
        result = session.from_arrow(data).group_by("s").agg(qe.col("n").sum().alias("total")).sort("s")
        assert pa.table(result.collect(max_contexts=4)).to_pydict() == {
            "s": ["a", "m", "x", "z", "β"], "total": [20000, 40000, 120000, 0, 60000]}


def test_decimal_average_uses_wide_group_partials():
    from decimal import Decimal

    value = Decimal("9" * 38)
    data = pa.record_batch({"d": pa.array([value, value, None], pa.decimal128(38, 0)),
                            "key": ["a", "a", "a"]})
    with qe.Runtime() as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(data)
        for result in [query.select(qe.col("d").avg().alias("mean")),
                       query.group_by("key").agg(qe.col("d").avg().alias("mean"))]:
            assert pa.table(result.collect()).column("mean").to_pylist() == [float(value)]


@pytest.mark.parametrize("grouped", [False, True])
def test_monotonic_string_extrema_fit_query_budget(grouped):
    def word(i):
        return f"{i:04d}-" + "é" * 32

    # Each input batch fits comfortably. Every non-null row replaces a winner.
    batches = [pa.record_batch({
        "key": [i % 2 for i in range(start, start + 64)],
        "asc": [word(i) for i in range(start, start + 64)],
        "desc": [word(4095 - i) for i in range(start, start + 64)],
    }) for start in range(0, 4096, 64)]
    with qe.Runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        query = session.from_arrow(pa.Table.from_batches(batches))
        extremes = [qe.col("asc").max().alias("hi"), qe.col("desc").min().alias("lo")]
        if grouped:
            query = query.group_by("key").agg(*extremes).sort("key")
            expected = {"key": [0, 1], "hi": [word(4094), word(4095)], "lo": [word(1), word(0)]}
        else:
            query = query.select(*extremes)
            expected = {"hi": [word(4095)], "lo": [word(0)]}
        assert pa.table(query.collect(memory_limit="192 KiB", max_contexts=1)).to_pydict() == expected


@pytest.mark.skipif(not os.getenv("QUIXOTE_TEST_PARQUET"), reason="requires Parquet")
def test_parquet_large_string_literal_min(tmp_path):
    path = tmp_path / "rows.parquet"
    pq.write_table(pa.table({"id": [1, 2, 3]}), path)
    value = "é" * (256 * 1024)
    with qe.Runtime(cpu_threads=1) as runtime, qe.Session(runtime) as session:
        query = session.scan_parquet(path).select(qe.lit(value).min().alias("winner"))
        with pytest.raises(qe.ResourceLimitError):
            query.collect(memory_limit="128 KiB", max_contexts=1)
        result = query.collect(memory_limit="4 MiB", max_contexts=1)
        assert pa.table(result).column("winner").to_pylist() == [value]
