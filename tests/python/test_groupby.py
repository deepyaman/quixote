from collections import defaultdict

import pyarrow as pa
import quixote as qe


def test_distinct_prefix_counts_with_adjacent_duplicate_tuples():
    pairs = []
    for i in range(2000):
        pair = (["a", "b", None][i % 3], i % 277)
        pairs.extend([pair] * (1 + i % 9))
    pairs += [("a", 1 << 40), ("a", 1 << 40), ("a", -1), (None, None)] * 100
    expected = defaultdict(set)
    for prefix, key in pairs:
        expected[prefix].add(key)
    prefixes, keys = zip(*pairs)
    table = pa.table({"prefix": prefixes, "key": keys})
    with qe.Runtime(cpu_threads=2) as runtime, qe.Session(runtime) as session:
        distinct = session.from_arrow(table).group_by("prefix", "key").agg()
        counts = distinct.group_by("prefix").agg(qe.count_rows().alias("n"))
        rows = pa.table(counts.collect()).to_pylist()
    assert {row["prefix"]: row["n"] for row in rows} == {
        prefix: len(keys) for prefix, keys in expected.items()
    }
