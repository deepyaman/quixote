# ADBC

Quixote ships an [ADBC](https://arrow.apache.org/adbc/) 1.1 driver, so tools that
speak Arrow Database Connectivity can run [SQL](sql.md) on Quixote and receive Arrow
results. The driver is a standalone library inside the Python package; it does not
load Python, Arrow C++ or Parquet libraries.

## Python

Install `adbc-driver-manager` (and PyArrow for Arrow-returning methods), then run
`examples/adbc_query.py`:

```python
--8<-- "examples/adbc_query.py"
```

`quixote.adbc.connect()` opens a DB-API connection to a new in-memory database.
`quixote.adbc.driver_path()` returns the driver library for other driver managers;
its entry point is `AdbcDriverInit`.

Pass settings with `connect(db_kwargs={...})`: `quixote.cpu_threads`,
`quixote.io_threads`, `quixote.memory_limit` and `quixote.query_memory_limit`
(byte counts and thread counts as strings).

## Behavior

- Connections to one database share its tables and views. Temporary objects
  belong to one connection.
- Quixote runs in autocommit mode only; each statement takes effect when it
  finishes.
- Bulk ingest (`adbc_ingest`) supports the `create`, `append`, `replace` and
  `create_append` modes.
- Parameters use `?` or `$1`. A query that returns rows accepts one row of
  parameters; statements without results accept many.
- Running a statement again, or cancelling or closing it, ends the stream from
  its previous run. Batches you already received stay valid.
- Partitioned results, Substrait plans and statistics are not supported.

## C and C++

Link `Quixote::adbc` and pass `QuixoteAdbcDriverInit` to a driver manager, or
load `libquixote_adbc` from the SDK's library directory. Include
`<quixote/adbc.h>`; it includes the standard `<arrow-adbc/adbc.h>`.
