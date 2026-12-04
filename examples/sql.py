"""Register Arrow data, define a view and query it with SQL."""
import pyarrow as pa
import quixote as qe


def run():
    orders = pa.table({
        "region": ["east", "west", "east", "north"],
        "amount": pa.array([120, 75, 30, 200], type=pa.int64()),
    })
    with qe.Runtime(cpu_threads=2, io_threads=1, memory_limit="64 MiB") as runtime:
        with qe.Session(runtime, query_memory_limit="16 MiB") as session:
            session.register("orders", orders)
            session.execute("CREATE VIEW large_orders AS SELECT * FROM orders WHERE amount >= 50")
            query = session.sql("""
                SELECT region, sum(amount) AS total, count(*) AS n
                FROM large_orders
                GROUP BY region
                ORDER BY total DESC
            """)
            result = query.collect()
    return pa.table(result)


if __name__ == "__main__":
    result = run()
    assert result.to_pydict() == {"region": ["north", "east", "west"], "total": [200, 120, 75], "n": [1, 1, 1]}
    print(result)
