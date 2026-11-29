# Parquet

The default Python wheel includes the standalone reader/writer. In C++, link the
SDK's `Quixote::parquet` component and include `<quixote/parquet.h>`.

## Read, query and write

This complete example creates its own input, filters it, writes a second file
and reads the result. It cleans up its temporary files when finished.
The source distribution supplies it as `examples/parquet_roundtrip.py`:

```python
--8<-- "examples/parquet_roundtrip.py"
```

Expected result: `{"id": [1, 3], "value": [10, 30]}`. PyArrow supplies the input
array and displays the output; Quixote reads, queries and writes the files.

For your own file, use `session.scan_parquet("input.parquet", columns=["x"])`
inside a live session. Keep the input unchanged while the query exists. Write
with `query.sink_parquet("output.parquet")`. An existing destination is an
error unless you explicitly pass `overwrite=True`.

`columns=None` selects every field. An explicit list defines order and can omit
unsupported flat fields in a wider schema. Every expression's input column must
be selected. `columns=[]` preserves row counts without reading value columns.

## Supported files

| File feature | Reader | Writer |
| --- | --- | --- |
| Flat signed Int32, Int64, Float64, Utf8, Date32 | Required/optional | Nullable output |
| Decimal128 | INT32, INT64, fixed byte widths 1–16 with valid annotations | Exact decimal output |
| PLAIN / dictionary | Supported, including transitions | PLAIN or dictionary for Int32, Float64 and Utf8 |
| DELTA_BINARY_PACKED | INT32/INT64 storage, including dates/decimals | Adaptive integer encoding |
| Data pages | V1 and V2 | V2 |
| Compression | Uncompressed, Zstd | Uncompressed, Zstd |
| DELTA_BYTE_ARRAY / DELTA_LENGTH_BYTE_ARRAY | UTF-8 strings | Adaptive string encoding |
| Booleans, nested values | Unsupported selected columns | Unsupported |
| Encryption, external column files, other codecs | Unsupported | Unsupported |

There is no statistics-based skipping. Filtering can avoid hydrating discarded
payload values, but it does not promise to avoid reading/decompressing their
pages. A large compressed page or dictionary can exceed the query budget.

`sink_parquet()` accepts `compression="zstd"` or `"uncompressed"`,
`row_group_rows=131072`, `page_rows=8192`, `overwrite=False`, and the normal
`memory_limit`/`max_contexts` overrides. Values must be positive where applicable.
It writes bounded groups without first collecting the full result. Completion
includes footer and close; publication atomically installs the completed file.
Failure/cancellation removes the temporary output and leaves an existing
destination intact. Completion is not an fsync durability guarantee.

C++ equivalents are `ScanParquet(session, path, columns)` and
`WriteParquet(query, path, write_options, execution_options)`.

## Exact TPC-H Q6

Quixote can read the needed numeric/date columns from an ordinary wide lineitem
file, omitting its strings. The source distribution includes
`examples/tpch/q6.py`; its query is:

```python
import datetime as dt
from decimal import Decimal

query = session.scan_parquet("lineitem.parquet", columns=[
    "l_shipdate", "l_quantity", "l_extendedprice", "l_discount",
])
selected = query.filter(
    (qe.col("l_shipdate") >= dt.date(1994, 1, 1))
    & (qe.col("l_shipdate") < dt.date(1995, 1, 1))
    & (qe.col("l_discount") >= Decimal("0.05"))
    & (qe.col("l_discount") <= Decimal("0.07"))
    & (qe.col("l_quantity") < Decimal("24"))
)
revenue = selected.select(
    (qe.col("l_extendedprice") * qe.col("l_discount")).sum().alias("revenue"),
)
print(pa.table(revenue.collect()))
```

Run inside a live session with `import pyarrow as pa` and `import quixote as qe`. Revenue is
decimal128(38, 4) for the usual Q6 decimal inputs. The supplied tiny
`tests/fixtures/tpch_q6.parquet` fixture returns exactly **19.0000**; a real
lineitem file has its own result. `examples/tpch/generate_q6.py` uses a separate
DuckDB tool to generate data. Quixote executes Q6; this does not imply support
for every TPC-H plan or benchmark certification.
