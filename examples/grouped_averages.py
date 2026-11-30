"""Find the two regions with the highest average sale."""
import pyarrow as pa
import quixote as qe

sales = pa.record_batch({
    "region": ["west", "east", "east", "west", "north"],
    "amount": [12.0, 5.0, 15.0, None, 7.0],
})

with qe.Runtime() as runtime, qe.Session(runtime) as session:
    averages = session.from_arrow(sales).group_by("region").agg(
        qe.col("amount").avg().alias("mean_sale")
    )
    ranked = averages.sort("mean_sale", "region", descending=[True, False]).limit(2)
    result = ranked.collect()

table = pa.table(result)
assert table.to_pydict() == {"region": ["west", "east"], "mean_sale": [12.0, 10.0]}
print(table)
