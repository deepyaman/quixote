"""Both formats fetch the same rows: equal row counts and checksums per mode."""
import datetime
from decimal import Decimal
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import pyarrow as pa
import quixote as qe

ROWS = 50_000
probe = sys.argv[1]
with tempfile.TemporaryDirectory(prefix="fetch-probe-", dir=Path.cwd()) as directory:
    table = pa.table({
        "row_id": pa.array(range(ROWS), pa.int64()),
        "quantity": pa.array([Decimal(i % 50).scaleb(-2) for i in range(ROWS)], pa.decimal128(15, 2)),
        "ship": pa.array([datetime.date(1995, 1, 1) + datetime.timedelta(days=i % 900) for i in range(ROWS)]),
        "comment": pa.array([None if i % 13 == 0 else f"comment {i}" for i in range(ROWS)], pa.utf8()),
        "price": pa.array([i * 0.25 for i in range(ROWS)], pa.float64()),
    })
    parquet, vortex = Path(directory) / "s.parquet", Path(directory) / "s.vortex"
    with qe.Runtime(cpu_threads=2, io_threads=1, memory_limit="512 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="256 MiB") as session:
            source = session.from_arrow(session.from_arrow(table).collect())
            source.sink_parquet(parquet, row_group_rows=16384, page_rows=1024)
            source.sink_vortex(vortex)
    caches = (("clustered", "warm"), ("scattered", "warm")) + ((("scattered", "cold"),) if sys.platform != "darwin" else ())
    for mode, cache in caches:
        for open_mode in ("reuse", "fresh"):
            reports = {}
            for fmt, path in (("parquet", parquet), ("vortex", vortex)):
                result = subprocess.run(
                    [probe, f"--format={fmt}", f"--file={path}", f"--mode={mode}", "--k=37", "--requests=5",
                     "--seed=11", f"--open={open_mode}", "--cpu=2", "--io=1", f"--cache={cache}"],
                    capture_output=True, text=True, check=True)
                assert result.stderr == "", result.stderr
                reports[fmt] = json.loads(result.stdout)
            assert reports["parquet"]["rows"] == reports["vortex"]["rows"] == 5 * 37, reports
            assert reports["parquet"]["checksum"] == reports["vortex"]["checksum"], reports
print("fetch probe: formats agree on fetched rows and values")
