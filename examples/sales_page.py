"""Show the second sale by amount, with its calendar day and rounded magnitude."""
from datetime import datetime

import pyarrow as pa
import quixote as qe

sales = pa.record_batch({
    "sold": pa.array([datetime(1969, 12, 31, 22), datetime(2025, 1, 4, 15)], pa.timestamp("us")),
    "paid": pa.array([None, -12.25], pa.float64()),
    "quoted": [15.75, 18.00],
})

with qe.Runtime() as runtime, qe.Session(runtime) as session:
    amount = qe.coalesce(qe.col("paid"), qe.col("quoted"))
    query = session.from_arrow(sales).select(
        qe.col("sold").date_trunc("day").alias("day"),
        amount.abs().round(1).alias("amount"),
    )
    page = pa.table(query.sort("amount", descending=True).limit(1, offset=1).collect())

assert page.to_pydict() == {"day": [datetime(2025, 1, 4)], "amount": [12.3]}
print(page)
