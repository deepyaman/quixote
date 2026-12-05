"""Prepare E1 inputs: TPC-H lineitem plus a row_id column, as Parquet and Vortex.

Both files come from the same Arrow table and are written by Quixote:
Parquet with 131,072-row groups and 8,192-row pages (page indexes on), and
Vortex with its default layout. The script records each file's size and the
Parquet page encodings, and writes the Vortex encodings with the pinned
upstream package:

    uv run --no-sync python benchmarks/vortex/prepare_e1.py \\
        --lineitem build/tpch-data/sf1.0/tables/lineitem.parquet --out build/vortex-e1/sf1
    uv run --no-project --with vortex-data==0.93.0 --with pyarrow \\
        python -I benchmarks/vortex/prepare_e1.py --encodings build/vortex-e1/sf1
"""
import argparse
import json
from pathlib import Path


def prepare(lineitem: Path, out: Path) -> None:
    import pyarrow as pa
    import pyarrow.parquet as pq
    import quixote as qe

    out.mkdir(parents=True, exist_ok=True)
    table = pq.read_table(lineitem)
    table = table.add_column(0, "row_id", pa.array(range(table.num_rows), pa.int64()))
    parquet, vortex = out / "lineitem_rowid.parquet", out / "lineitem_rowid.vortex"
    with qe.Runtime(cpu_threads=8, io_threads=4, memory_limit="16 GiB") as runtime:
        with qe.Session(runtime, query_memory_limit="8 GiB") as session:
            source = session.from_arrow(session.from_arrow(table).collect())
            source.sink_parquet(parquet, row_group_rows=131072, page_rows=8192, overwrite=True)
            source.sink_vortex(vortex, overwrite=True)
    metadata = pq.ParquetFile(parquet).metadata
    encodings = {}
    for c in range(metadata.num_columns):
        name = metadata.schema.column(c).name
        seen = set()
        for g in range(metadata.num_row_groups):
            seen.update(metadata.row_group(g).column(c).encodings)
        encodings[name] = sorted(seen)
    report = {
        "rows": table.num_rows,
        "columns": table.num_columns,
        "parquet_bytes": parquet.stat().st_size,
        "vortex_bytes": vortex.stat().st_size,
        "parquet_row_groups": metadata.num_row_groups,
        "parquet_has_page_index": metadata.row_group(0).column(0).has_offset_index,
        "parquet_encodings": encodings,
    }
    (out / "files.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


def vortex_encodings(out: Path) -> None:
    import vortex

    chunk = next(iter(vortex.open(str(out / "lineitem_rowid.vortex")).scan()))
    trees = {name: chunk.field(name).display_tree() for name in chunk.names()}
    (out / "vortex_encodings.json").write_text(json.dumps(trees, indent=2) + "\n")
    for name, tree in trees.items():
        print(f"== {name}\n{tree}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--lineitem", type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--encodings", type=Path, help="record Vortex encodings for a prepared directory")
    args = parser.parse_args()
    if args.encodings:
        vortex_encodings(args.encodings)
    else:
        prepare(args.lineitem, args.out)


if __name__ == "__main__":
    main()
