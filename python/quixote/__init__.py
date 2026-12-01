"""An embeddable Arrow-compatible query engine."""

from collections.abc import Iterable

from ._native import (
    Batch, CancelledError, Expr, Field, GroupedQuery, Query, ResourceLimitError, Result, Runtime,
    Schema, Session, SortKey, Stream, Type, TypeId, __version__, coalesce, col, count_rows, dense_rank, if_else, lit, lit_float32, rank, row_number,
)

float32 = Type.float32

__all__ = [
    "Batch", "CancelledError", "Expr", "Field", "GroupedQuery", "Query", "ResourceLimitError", "Result",
    "Runtime", "Schema", "Session", "SortKey", "Stream", "Type", "TypeId", "__version__", "coalesce", "col", "count_rows", "dense_rank", "if_else", "lit", "lit_float32", "float32", "rank", "row_number", "union_all",
]


def union_all(queries: Iterable[Query]) -> Query:
    """Append the rows of one or more queries in iterable order, keeping duplicates."""
    items = list(queries)
    if not items:
        raise ValueError("union_all requires at least one query")
    if not all(isinstance(q, Query) for q in items):
        raise TypeError("union_all expects Query objects")
    # Keep the bound tree shallow even for a long list of files.
    while len(items) > 1:
        pairs = [items[i].union_all(items[i + 1]) for i in range(0, len(items) - 1, 2)]
        if len(items) % 2:
            pairs.append(items[-1])
        items = pairs
    return items[0]
