"""Prepare E2 inputs: string columns of one ClickBench partition, as Parquet and Vortex.

ClickBench's partitioned files (hits_N.parquet from the public hits_compatible
dataset) store strings as binary. This keeps the columns E2 filters on, casts
them to UTF-8, and writes both formats with Quixote from the same Arrow table.
It records sizes, Parquet encodings and value counts:

    uv run --no-sync python benchmarks/vortex/prepare_e2.py \\
        --hits build/vortex-e2/download/hits_0.parquet --out build/vortex-e2/hits0
    uv run --no-project --with vortex-data==0.93.0 --with pyarrow \\
        python -I benchmarks/vortex/prepare_e2.py --encodings build/vortex-e2/hits0
"""
import argparse
import json
from pathlib import Path

STRINGS = ["URL", "Title", "Referer", "SearchPhrase"]
NUMBERS = ["CounterID", "UserID", "RegionID"]


def prepare(hits: Path, out: Path) -> None:
    import pyarrow as pa
    import pyarrow.compute as pc
    import pyarrow.parquet as pq
    import quixote as qe

    out.mkdir(parents=True, exist_ok=True)
    table = pq.read_table(hits, columns=STRINGS + NUMBERS)
    table = pa.table({name: (pc.cast(table[name], pa.utf8()) if name in STRINGS else table[name])
                      for name in STRINGS + NUMBERS})
    parquet, vortex = out / "hits.parquet", out / "hits.vortex"
    with qe.Runtime(cpu_threads=8, io_threads=4, memory_limit="16 GiB") as runtime:
        with qe.Session(runtime, query_memory_limit="8 GiB") as session:
            source = session.from_arrow(session.from_arrow(table).collect())
            source.sink_parquet(parquet, row_group_rows=131072, page_rows=8192, overwrite=True)
            source.sink_vortex(vortex, overwrite=True)
    metadata = pq.ParquetFile(parquet).metadata
    encodings = {}
    for c in range(metadata.num_columns):
        seen = set()
        for g in range(metadata.num_row_groups):
            seen.update(metadata.row_group(g).column(c).encodings)
        encodings[metadata.schema.column(c).name] = sorted(seen)
    report = {
        "rows": table.num_rows,
        "parquet_bytes": parquet.stat().st_size,
        "vortex_bytes": vortex.stat().st_size,
        "parquet_encodings": encodings,
        "distinct": {name: pc.count_distinct(table[name]).as_py() for name in STRINGS},
        "url_contains_google": pc.sum(pc.match_substring(table["URL"], "google")).as_py(),
    }
    (out / "files.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


def vortex_encodings(out: Path) -> None:
    import vortex

    chunk = next(iter(vortex.open(str(out / "hits.vortex")).scan()))
    trees = {name: chunk.field(name).display_tree() for name in chunk.names()}
    (out / "vortex_encodings.json").write_text(json.dumps(trees, indent=2) + "\n")
    for name, tree in trees.items():
        print(f"== {name}\n{tree.splitlines()[0]}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--hits", type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--encodings", type=Path)
    args = parser.parse_args()
    if args.encodings:
        vortex_encodings(args.encodings)
    else:
        prepare(args.hits, args.out)


if __name__ == "__main__":
    main()
