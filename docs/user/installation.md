# Installation

Install `quixote-engine` and import it as `quixote`. For this alpha, use a candidate wheel or build the source archive.
Use an isolated environment because the unrelated `quixote`
distribution uses the same import name.

## Python wheel

Choose a candidate wheel that matches your interpreter and platform. Candidates
target regular CPython 3.11 through 3.14 on Linux x86-64 (manylinux 2.28) and
Apple Silicon (macOS 15 or later). Each candidate bundle identifies the source
revision it contains. To use features added since that revision, build from
the current source.

Put the one matching wheel in the current directory. The engine wheel needs
no compiler. PyArrow supplies the Arrow data for the Python examples.

```sh
uv venv .venv --python 3.14
uv pip install --python .venv/bin/python ./quixote_engine-*.whl pyarrow==26.0.0
uv run --no-project --python .venv/bin/python python -I -c 'import quixote; print(quixote.__version__)'
```

The `quixote-alpha-candidate` artifact from a successful Wheel candidates CI
run contains the wheels, C++ SDKs, examples and matching guide. Its README
gives offline installation commands.

## Python from source

From a checkout or unpacked source archive, use uv and a C11/C++20 toolchain:

```sh
uv venv .venv --python 3.14
uv pip install --python .venv/bin/python . pyarrow==26.0.0
uv run --no-project --python .venv/bin/python python -I examples/getting_started.py
```

The quickstart prints a total of 36 for three rows. The build installs CMake,
Ninja and the Python build tools in an isolated environment as needed.

## C++ SDK

Use the supplied SDK with CMake 3.28 or later and a compatible C++20 toolchain.
The SDK contains static libraries. Its C++ ABI can change between revisions.
To build the SDK from source with Parquet support:

```sh
cmake -S . -B build/sdk -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DQUIXOTE_BUILD_PARQUET=ON -DBUILD_TESTING=OFF
cmake --build build/sdk --parallel 4
cmake --install build/sdk --prefix "$PWD/prefix" --component Development
```

Pass the installed prefix to CMake as `CMAKE_PREFIX_PATH` when building the C++ quickstart. The core and Arrow C
interchange targets work without libarrow or Python. The Parquet target includes its codec and metadata libraries.

## Optional native components

| Build option | CMake component | Link target | Use |
| --- | --- | --- | --- |
| `QUIXOTE_BUILD_PARQUET=ON` | `parquet` | `Quixote::parquet` | Read and write local Parquet files |
| `QUIXOTE_BUILD_TBB=ON` | `tbb` | `Quixote::tbb` | Use shared oneTBB in place of the default thread pool |
| `QUIXOTE_BUILD_ARROW_ADAPTER=ON` | `arrow_adapter` | `Quixote::arrow` | Use Apache Arrow C++ RecordBatch and reader objects |

Request installed components with `find_package`, for example
`find_package(Quixote CONFIG REQUIRED COMPONENTS parquet)`. TBB and the Arrow
adapter require their respective libraries. Python builds with TBB enabled
accept `Runtime(cpu_executor="tbb")`.
