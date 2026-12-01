# SQL

Pass a SELECT statement and its named sources to `session.sql`. The returned
`Query` supports the same filters, projections, collection, streaming and
Parquet output as a query built with the Python API.

```python
--8<-- "examples/sql_query.py"
```

A source can be a query from the same session, an Arrow array or stream
producer, or a local Parquet path. To reuse a name across statements, call
`session.register("sales", sales)`. A matching entry in `tables` overrides it
for that call. An Arrow stream reader supplies a single pass. Use a replayable
source such as a batch or a file for repeated execution.

In C++, include `<quixote/sql.h>` and pass named queries to
`session.Sql("SELECT count(*) AS n FROM sales", {{"sales", query}})`.
The parser and planner link with `Quixote::core`.

## Writing queries

Use non-recursive WITH clauses and FROM subqueries to name intermediate
results. Qualify ambiguous columns with a table name or alias. Joins support
inner, left, right, full, cross, left semi and left anti forms. Use equality
between named columns for outer, semi and anti join keys. Add extra conditions
to ON to test candidate matches. In a comma-separated FROM list, each explicit
JOIN applies within its own list item.

GROUP BY accepts expressions and select-list positions. HAVING filters groups.
Window functions support PARTITION BY and ORDER BY with the default SQL frame
through the current peer group. LAG and LEAD accept a constant default. SQL
converts it to the value column's type and uses it when the requested row
falls outside the partition. ORDER BY accepts output aliases and positions,
ASC or DESC, and NULLS FIRST or LAST. Finish with LIMIT to cap the output.

Use numeric casts, ISO date literals, CASE, COALESCE, BETWEEN, IN lists,
and literal LIKE patterns. Scalar string and date
functions use the same semantics as Quixote expressions. See the
[Python guide](python.md) for the supported operations.

A bare NULL column has nullable Int32 type. Use CAST to give it another
output type. Give computed fields an AS alias when another query will refer
to them by name. Repeated output names receive numeric suffixes.
