"""Find the largest regional total with SQL over an Arrow record batch."""
import pyarrow as pa
import quixote as qe

sales = pa.record_batch({"region": ["north", "south", "north"], "amount": [4, 6, 5]})
with qe.Runtime() as runtime, qe.Session(runtime) as session:
    result = session.sql(
        """SELECT region, sum(amount) AS total FROM sales
           GROUP BY region ORDER BY total DESC LIMIT 1""",
        tables={"sales": sales},
    ).collect()
    rows = pa.table(result).to_pylist()
    assert rows == [{"region": "north", "total": 9}]
    print(rows)
