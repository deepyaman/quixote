"""Load a table and query it through the ADBC driver (needs adbc-driver-manager and PyArrow)."""
import pyarrow as pa
import quixote.adbc


def run():
    orders = pa.table({"region": ["east", "west", "east"], "amount": [120, 75, 30]})
    with quixote.adbc.connect() as conn, conn.cursor() as cur:
        cur.adbc_ingest("orders", orders, mode="create")
        cur.execute("SELECT region, sum(amount) AS total FROM orders WHERE amount > ? GROUP BY region ORDER BY region",
                    (50,))
        return cur.fetch_arrow_table()


if __name__ == "__main__":
    result = run()
    assert result.to_pydict() == {"region": ["east", "west"], "total": [120, 75]}
    print(result)
