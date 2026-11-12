# Quixote candidate

This directory contains an experimental numeric query engine for Python and C++.
It is not a PyPI release. Read `qualification.json` for the exact source and CI
run; `SHA256SUMS` covers every supplied file. The source archive contains the
build configuration, lockfile and complete implementation.

Verify the files with `sha256sum --check SHA256SUMS` on Linux, or
`shasum -a 256 --check SHA256SUMS` on macOS.

Python wheels support regular CPython 3.11–3.14 on Linux x86-64 (manylinux 2.28)
and Apple Silicon (macOS 15 Sequoia or newer). No compiler, Arrow C++ installation
or TBB library is needed for Python. C++ applications need a compatible compiler
and standard library for the chosen SDK.

## Python

Run these commands from this directory. uv selects the wheel for your interpreter
and platform; `--no-index` installs only the supplied package.

```sh
uv venv .venv --python 3.14
uv pip install --python .venv/bin/python --no-index \
  --find-links wheels/linux --find-links wheels/macos quixote-engine
uv run --no-project --python .venv/bin/python python -I -c 'import quixote; print(quixote.__version__)'
```

For the examples, install the optional PyArrow consumer:

```sh
uv pip install --python .venv/bin/python pyarrow==26.0.0
uv run --no-project --python .venv/bin/python python -I examples/getting_started.py
uv run --no-project --python .venv/bin/python python -I examples/parquet_roundtrip.py
uv run --no-project --python .venv/bin/python python -I examples/tpch/q6.py data/tpch_q6.parquet
```

The first example returns total **36** and rows **3**. The Parquet example returns
IDs **1, 3** and values **10, 30**. The supplied Q6 fixture returns revenue
**19.0000**. PyArrow displays Arrow results; Quixote executes the queries.

The `quixote-engine` distribution imports as `quixote`. Do not install the
unrelated Quixote web framework in the same environment.

## C++

Choose `sdk/linux` or `sdk/macos`. For example, on Linux:

```sh
cmake -S examples/cpp -B build/cpp -G Ninja \
  -DCMAKE_PREFIX_PATH="$PWD/sdk/linux"
cmake --build build/cpp --parallel 4
./build/cpp/quixote_quickstart
```

Expected output: `total=36 rows=3`. On Apple Silicon, use `sdk/macos` instead.
The SDK includes Parquet and its private static codecs. Request the CMake
`parquet` component and link `Quixote::parquet` to read or write Parquet files.
This bundle does not contain the optional Arrow C++ adapter or TBB executor.

## Guide and limits

Run a local HTTP server to read the six-page guide:

```sh
uv run --no-project --python .venv/bin/python python -m http.server --bind 127.0.0.1 --directory docs 8000
```

Open `http://127.0.0.1:8000/`. Agents can
read `docs/llms.txt` and `docs/llms-full.txt` directly. The guide covers query
composition, streaming, Arrow interchange, memory budgets, cancellation and
supported Parquet types/encodings.

The engine supports int64, boolean, Date32 and decimal128 expressions; selected
Parquet columns have a narrower type matrix. SQL, strings, floating point,
joins, sorting, spilling and general TPC-H plans are not supported yet.
Empty/all-null sums return null. APIs remain experimental.

The `evidence/` directory and wheel evidence contain qualification receipts,
native test images and build flags. They preserve what ran; they are not needed
to execute a query. Remaining performance limits and release review are recorded
in `RELEASE-NOTES.md`.
