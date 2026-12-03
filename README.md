# Quixote

Quixote is an experimental C++20 query engine for Apache Arrow data and local
Parquet files, with Python and C++ APIs. It is a pragmatic project for building
and learning about vectorized execution, memory accounting, disk spilling, and
zero-copy Arrow C Data/C Stream interchange.

Both APIs are experimental and there is no SQL parser. Build physical query
plans in Python or C++, then collect results, stream batches, or write Parquet.
Full documentation and benchmarks live at [quixote.sh](https://quixote.sh/).

## Install and try it in Python

Install `quixote-engine` in a fresh virtual environment and import it as
`quixote` (the unrelated `quixote` web framework uses the same import name).
The wheel has no runtime Python dependencies; this example uses PyArrow to pass
an Arrow batch in and read the result back:

```sh
uv venv .venv --python 3.14
uv pip install --python .venv/bin/python quixote-engine pyarrow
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

Prebuilt wheels target CPython 3.11 through 3.14 on Linux x86-64
(`manylinux_2_28`) and Apple Silicon (macOS 15 or later). See the
[installation guide](https://quixote.sh/installation/) to build from source or
use the C++20 SDK.

## What it does

- **Arrow interchange**: 19 nullable scalar types (signed/unsigned 8- to 64-bit
  integers, Float32, Float64, Boolean, Date32, Date64, microsecond Timestamp,
  Decimal128, Utf8, LargeUtf8, Binary, LargeBinary) and nested Struct, List,
  LargeList, and Map columns via Arrow C Data and C Stream.
- **Physical operators**: filters, projections, linear-time UTF-8 regular
  expressions, inner/left/right/full/semi/anti/cross joins, scalar and grouped
  aggregates, union/intersection/difference, stable sort and top-K, and window
  functions.
- **Standalone Parquet I/O**: reads V1/V2 pages and writes V2 pages for flat and
  nested columns without linking `libarrow` or `libparquet`. Supports
  uncompressed, Zstd, Snappy, LZ4_RAW, and Gzip pages, plus row-group and
  page-index pruning.
- **Memory limits, spilling, and profiling**: query-wide memory accounting,
  optional disk spilling for large sorts, grouped aggregates, and set
  operations, and `QueryProfile` export to JSON, OTLP, or Perfetto traces.

## Documentation

- Website and guide: [quixote.sh](https://quixote.sh/)
- Benchmarks and status: [quixote.sh/benchmarks/](https://quixote.sh/benchmarks/)
- Source docs: `docs/user/index.md` and runnable files in `examples/`
- Agent-friendly exports: [llms.txt](https://quixote.sh/llms.txt) and
  [llms-full.txt](https://quixote.sh/llms-full.txt)
