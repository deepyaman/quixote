"""Create, query and write Parquet with an installed Quixote package."""
from pathlib import Path
from tempfile import TemporaryDirectory

import pyarrow as pa
import quixote as qe


def run():
    data = pa.record_batch({"id": [1, 2, 3], "value": [10, None, 30]})
    with TemporaryDirectory() as directory:
        input_path = Path(directory) / "input.parquet"
        output_path = Path(directory) / "output.parquet"
        with qe.Runtime(cpu_threads=2, io_threads=2) as runtime:
            with qe.Session(runtime) as session:
                session.from_arrow(data).sink_parquet(input_path)
                selected = session.scan_parquet(input_path).filter(
                    qe.col("value").is_not_null()
                ).select("id", "value")
                arrivals = session.from_arrow(pa.record_batch({"id": [4], "value": [40]}))
                selected.union_all(arrivals).sink_parquet(output_path)
                result = session.scan_parquet(output_path).collect()
    table = pa.table(result)
    assert table.to_pydict() == {"id": [1, 3, 4], "value": [10, 30, 40]}
    return table


if __name__ == "__main__":
    print(run())
