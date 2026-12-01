# Quixote

An embeddable C++20 query engine with a small Python API and Arrow interchange.
The first implementation supports nullable int64/boolean/Date32/decimal128 columns, filtering,
projection, hash joins, scalar and grouped sum/count reductions, stable sorting, bounded streaming and collection.

Start with the [user guide](docs/user/index.md), [installation](docs/user/installation.md)
and [Python](docs/user/python.md) or [C++](docs/user/cpp.md) quickstart.
The candidate distribution is `quixote-engine`, imported as `quixote`.
It is not published on PyPI yet; the existing `quixote` distribution is an
unrelated web framework. Install a supplied candidate wheel in an isolated environment.

Build or preview the user guide from this checkout:

```sh
uv sync --frozen --inexact --group docs --no-install-project
uv run --no-sync zensical build --strict
uv run --no-sync zensical serve
```

The build also provides `llms.txt`, expanded Markdown for each page, and
`llms-full.txt` for agents. Python and Parquet examples in the guide are runnable
files under `examples/`.

```python
import pyarrow as pa
import quixote as qe

with qe.Runtime(cpu_threads=2, memory_limit="4 MiB") as runtime:
    with qe.Session(runtime, query_memory_limit="1 MiB") as session:
        query = session.from_arrow(pa.record_batch({"x": [1, None, 600, 3]}))
        result = query.filter(qe.col("x") < 512).select(
            (qe.col("x") + 10).alias("value")).collect()
assert pa.table(result).to_pydict() == {"value": [11, 13]}
```

Empty/all-null sums return null; Polars returns zero. Collected output must fit
the query budget. Streaming transfers delivered batches to caller-held ownership,
so retaining earlier batches does not prevent the next pull from progressing.
The runtime limit controls admission, not total process memory.

The engine builds as PIC static archives without Arrow, Python or TBB runtime
dependencies. Python binds the same native execution path and exchanges Arrow
capsules; PyArrow is an optional consumer. A separate C++ adapter accepts official
Arrow RecordBatch and RecordBatchReader objects through Arrow's C bridge.
An optional `Quixote::tbb` component selects shared oneTBB for CPU execution;
the plain pool remains the default. Python selects it with
`Runtime(cpu_executor="tbb")` in a build that enables the component.
Queries run bounded parallel contexts with one shared working budget. Filter/project
output retains source order; grouped output is unordered until explicitly sorted.
`query.sort("key", descending=True)` orders named columns with stable ties and
nulls last. An adjacent limit bounds the sort index. Retained rows keep their
backing batches alive. The index and engine-owned buffers must fit the query's
working-memory budget. Use `collect(max_contexts=1)` for a sequential control.
The default context limit follows the runtime's CPU capacity.

The optional Parquet reader supports flat signed and unsigned 8-, 16-, 32- and 64-bit integers, Float32, Float64, Utf8, Date32 and decimal PLAIN/dictionary data,
delta-encoded integer and string values, V1/V2
pages and ZSTD. It uses private decoding and metadata code, vendored minimal
Thrift and static Zstandard, without linking libarrow or libparquet.
`query.sink_parquet(path)` writes bounded row groups through the same CPU/I/O
runtime, using PLAIN V2 pages and Zstandard. See the [Parquet contract](docs/parquet.md)
for the supported schema, budgets and atomic publication behavior.

The [Q6 example](examples/tpch/q6.py) reads ordinary wide lineitem Parquet files
and returns exact decimal revenue. [Generate test data](examples/tpch/generate_q6.py)
with a separate DuckDB tool, then execute through Quixote's installed query API.

- [Query APIs and semantics](docs/api.md)
- [Runtime and scheduling](docs/runtime.md), [memory accounting](docs/memory.md)
- [Arrow interchange and C++ adapter](docs/interchange.md)
- [Scheduled Parquet reads and writes](docs/parquet.md)
- [Build and installed-package qualification](docs/development.md)
- [Experiment runner and profiling tools](docs/experiments.md)
- [Provenance and qualification limits](docs/provenance.md)
- [Development ledger](docs/development-progress.md)

Development uses feature branches and PRs against `main` in
[wesm/quixote](https://github.com/wesm/quixote).
Run `uv run --no-sync python scripts/workspace.py check` before building. Reuse
the CMake preset directories; compilation uses a shared 8 GiB ccache. Completed
research artifacts live in verified compressed bundles, rather than accumulated
unpacked build trees. See [workspace upkeep](docs/development.md#workspace-upkeep).

Hosted candidate wheels pass for regular CPython 3.11–3.14 on Linux x86-64
(manylinux 2.28) and Apple Silicon (macOS 15 Sequoia; tested on 15.8.2).
The wheel workflow produces a `quixote-alpha-candidate` bundle with install
instructions, source, wheels, C++ SDKs, examples, guide and checksums. Publication
and final release approval remain separate. The numeric reader is qualified against an offline corpus from
multiple writers, and the bounded writer is cross-read by Arrow, DuckDB and
Polars. Broader throughput, parallel compressed writing and Apple performance
work remain open. This numeric subset does not yet cover all TPC-H physical plans.
The [development goal](docs/development-goal.md) tracks that work.
