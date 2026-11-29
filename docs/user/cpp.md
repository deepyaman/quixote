# C++

The installed SDK exports CMake targets and public headers. This example imports
one nullable int64 column through Arrow C Data, executes a query and reads its
result without linking Apache Arrow C++ or Python. The input arrays remain alive
and immutable until the query releases them.

`examples/cpp/CMakeLists.txt`:

```cmake
--8<-- "examples/cpp/CMakeLists.txt"
```

`examples/cpp/main.cc`:

```cpp
--8<-- "examples/cpp/main.cc"
```

With both files in the current directory and a supplied SDK at `/path/to/sdk`:

```sh
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=/path/to/sdk
cmake --build build --parallel 4
./build/quixote_quickstart
```

Expected output: `total=36 rows=3`. The source distribution also supplies these
files under `examples/cpp`; point `cmake -S` there when using that layout.

## Targets

| CMake target | Purpose |
| --- | --- |
| `Quixote::core` | Runtime, schemas, immutable batches/tables, expressions and execution |
| `Quixote::thread_pool` | Default executor; normally pulled in by core |
| `Quixote::interchange` | Arrow C Data/C Stream import/export; pulls in core |
| `Quixote::parquet` | Standalone reads/writes and private static codecs; request component `parquet` |
| `Quixote::arrow` | Optional official Arrow C++ adapter; request component `arrow_adapter` |
| `Quixote::tbb` | Optional shared-oneTBB executor; request component `tbb` |

For example, `find_package(Quixote CONFIG REQUIRED COMPONENTS parquet)` makes
`Quixote::parquet` available in an SDK built with that component. Optional Arrow
and TBB components need their corresponding SDK/runtime installations.

## Public query and interchange API

| Header / names | Contract |
| --- | --- |
| `runtime.h`: `RuntimeOptions`, `Runtime::Make`, `Close`, `stats` | Shared CPU/I/O capacity and admission; `MemoryStats` counters are in `memory.h` |
| `runtime.h`: `Session` | Constructor takes a runtime and query budget; `FromTable`, `FromSource`, `Cancel`, `Close` |
| `batch.h`: `TypeId`, `Type`, `Field`, `Schema`, `Metadata` | Int32, Int64, Float64, Utf8, Boolean, Date32 and Decimal128(precision, scale) descriptors and metadata |
| `batch.h`: `Batch`, `Table` | `schema()`, `num_rows()`; `Table::FromBatches` and `batches()` |
| `expression.h`: `Col`, `Lit`, `LitDecimal`, `LitUtf8`, `IfElse`, `CountRows`, `Expr` | `Add`, `Subtract`, `Multiply`, `Divide`, `Negate`, `Cast`, `Less`, `LessEqual`, `Greater`, `GreaterEqual`, `Equal`, `NotEqual`, `And`, `Or`, `Not`, null tests, `IsIn`, `Year`, `StartsWith`, `EndsWith`, `Contains`, `Like`, `Substr`, `Sum`, `Avg`, `Min`, `Max`, `Count`, `Alias` |
| `query.h`: `Query`, `ExecutionOptions`, `SortKey`, `JoinType` | `Filter`, `Select`, `GroupBy`, `Join`, `Sort`, `Limit`, `schema`, `Explain`, `Collect`, `Stream`; memory/context overrides |
| `query.h`: `ResultStream` | Move-only cursor: `Next`, `WaitFor`, `Close`, `schema`; one consumer |
| `query.h`: `BatchSource` | Stable `schema`, serialized blocking `Next`, nonblocking `RequestCancel`; one admitted execution |
| `interchange.h` | `ImportArray`, `ImportStream`, `ExportArray`, `ExportTable`, `ExportStream` |
| `parquet.h` | `ScanParquet`, `WriteParquet`, `ParquetWriteOptions`, `ParquetCompression` |
| `arrow.h` | Optional `FromArrow` for RecordBatch/readers and `ToArrow` for Batch/ResultStream |
| `tbb.h` | Optional `MakeTbbRuntime(RuntimeOptions)` |
| `error.h` | `EngineError::code/what`; `ErrorCode`: Invalid, Type, ResourceLimit, Cancelled, IO, NotImplemented, Internal |

Use explicit `int64_t` for integer `Lit` calls to distinguish them from booleans.
Dates use `std::chrono::sys_days`; exact decimal literals use `LitDecimal("0.05")`.
`query.Sort({{"key"}, {"total", true}})` orders by ascending key then descending
total. `SortKey` holds `name`, `descending` and `nulls_first`; both bools default
to false. Equal keys keep incoming order. Sorting consumes all input before
output; its index and engine-owned buffers must fit the query budget.

Successful C imports consume the input structs: `release` becomes null. A failed
import leaves ownership with the caller. Keep imported buffers immutable.
Exports need empty output structs and own their lifetimes independently of the
runtime; always call their release callbacks. Serialize calls to a C Stream,
including its release. Callbacks do not throw. `get_schema()`/`get_next()` return
integer status, `get_last_error()` returns error text and `release()` returns
void. Normal end-of-stream has a null array release callback.

`ResultStream::Next()` blocks until output, EOF or failure. `WaitFor(duration)`
offers bounded waiting before a pull. `Close()` cancels and drains outstanding
work. Call blocking waits and close from application threads, not engine workers.
See [semantics](semantics.md) for budgets and first-error behavior.
