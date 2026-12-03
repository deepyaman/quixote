# Quixote

Quixote is an embeddable C++20 physical query engine. Build a query in Python
or C++, give it Arrow data or local Parquet files, then collect the result,
stream batches or write a Parquet file. Both APIs are experimental. Quixote
has no SQL parser. See the [user guide](#user-guide) for installation and examples.

## Try it in Python

Install a candidate `quixote-engine` wheel in a fresh environment. Import it
as `quixote`. The unrelated Quixote web framework uses the same import name.
The wheel needs no compiler or runtime Python dependencies. This example uses
PyArrow to supply the input and read the result. With one matching wheel in the
current directory, run:

```sh
uv venv .venv --python 3.14
uv pip install --python .venv/bin/python ./quixote_engine-*.whl pyarrow
```

```python
import pyarrow as pa
import quixote as qe

sales = pa.record_batch({"shop": ["east", "west", "east"], "units": [4, 2, 7]})
with qe.Runtime() as runtime, qe.Session(runtime) as session:
    query = session.from_arrow(sales).filter(qe.col("shop") == "east")
    result = query.select(qe.col("units").sum().alias("sold")).collect()
    assert pa.table(result).to_pydict() == {"sold": [11]}
```

## What you can query

Quixote supports 19 nullable scalar types. These are signed and unsigned
8-, 16-, 32- and 64-bit integers, Float32, Float64, Boolean, Date32, Date64,
Timestamp (microseconds), Decimal128, Utf8, LargeUtf8, Binary and LargeBinary.
Struct, List, LargeList and Map can contain scalars or other nested values.

- Filter and project columns. Match, extract or replace UTF-8 text with regular
  expressions that run in linear time for a fixed pattern.
- Join on keys with inner, left, right, full, semi or anti joins. Use a cross
  join for all pairs. Aggregate over the entire input or by group.
- Combine inputs with union, intersection or difference. Use a stable sort
  with a limit for top-K results. Window functions include rank, lag, lead and
  aggregates over frames.
- Let sorts, grouped aggregates, intersections and differences spill to a
  directory you choose. Stream the output when it exceeds the collection budget.
- Inspect operator time, rows, memory and I/O with `QueryProfile`. Export
  OTLP/HTTP JSON or a trace you can open in Perfetto.

The standalone Parquet reader and writer handle flat and nested columns without
linking libarrow or libparquet. Both support uncompressed pages, Zstd, Snappy,
LZ4_RAW and Gzip. The reader accepts V1 and V2 data pages, including plain,
dictionary, delta and BYTE_STREAM_SPLIT encodings for the applicable types.
It can skip row groups and pages using statistics and indexes. The writer emits
V2 data pages.

## User guide

On PyPI, follow **Documentation** under Project links. In the source
distribution, start at `docs/user/index.md`. The installation, Python and C++
pages walk through the runnable files in `examples/`. In the candidate
bundle, the same guide is available offline under `docs/`.
