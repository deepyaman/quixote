"""Eager and late top-K agree, for both formats: same K rows in the same rank order."""
from decimal import Decimal
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import pyarrow as pa
import quixote as qe

ROWS = 20_000
probe = sys.argv[1]
with tempfile.TemporaryDirectory(prefix="topk-probe-", dir=Path.cwd()) as directory:
    # Few distinct prices, so ties must break on row_id.
    table = pa.table({
        "row_id": pa.array(range(ROWS), pa.int64()),
        "l_extendedprice": pa.array([Decimal(i % 97).scaleb(-2) for i in range(ROWS)], pa.decimal128(15, 2)),
        "l_comment": pa.array([None if i % 11 == 0 else f"comment {i}" for i in range(ROWS)], pa.utf8()),
        "l_quantity": pa.array([i % 50 for i in range(ROWS)], pa.int64()),
    })
    parquet, vortex = Path(directory) / "t.parquet", Path(directory) / "t.vortex"
    with qe.Runtime(cpu_threads=2, io_threads=1, memory_limit="512 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="256 MiB") as session:
            source = session.from_arrow(session.from_arrow(table).collect())
            source.sink_parquet(parquet, row_group_rows=4096, page_rows=512)
            source.sink_vortex(vortex)
    for k in (1, 7, 500):
        checksums = set()
        for fmt, path in (("parquet", parquet), ("vortex", vortex)):
            for strategy in ("eager", "late"):
                result = subprocess.run([probe, f"--format={fmt}", f"--file={path}", f"--strategy={strategy}",
                                         f"--k={k}", "--repeat=2", "--cpu=2", "--io=1"],
                                        capture_output=True, text=True, check=True)
                assert result.stderr == "", result.stderr
                report = json.loads(result.stdout)
                assert report["rows"] == 2 * k, report
                checksums.add(report["checksum"])
        assert len(checksums) == 1, (k, checksums)
print("topk probe: eager and late agree for both formats")
