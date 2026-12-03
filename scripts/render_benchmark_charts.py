"""Generate light and dark SVG TPC-H benchmark charts from measured JSON results.

Usage:
  uv run --no-sync python scripts/render_benchmark_charts.py
"""
from __future__ import annotations

import json
import math
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RESULTS_DIR = ROOT / "benchmarks" / "tpch" / "results"
SCALING_DIR = RESULTS_DIR / "sf100-scaling"
ASSETS_DIR = ROOT / "docs" / "user" / "assets"

PALETTES = {
    "light": {
        "bg": "#ffffff",
        "card_bg": "#f8fafc",
        "border": "#e2e8f0",
        "grid": "#e2e8f0",
        "text": "#0f172a",
        "muted": "#475569",
        "subtle": "#64748b",
        "quixote": "#0f766e",
        "quixote_text": "#0f766e",
        "duckdb": "#475569",
        "acero": "#64748b",
        "datafusion": "#94a3b8",
        "pill_bg": "#ccfbf1",
        "pill_text": "#115e59",
    },
    "dark": {
        "bg": "#11161d",
        "card_bg": "#161d27",
        "border": "#263241",
        "grid": "#243040",
        "text": "#f1f5f9",
        "muted": "#cbd5e1",
        "subtle": "#94a3b8",
        "quixote": "#2dd4bf",
        "quixote_text": "#5eead4",
        "duckdb": "#94a3b8",
        "acero": "#7b8aa0",
        "datafusion": "#5b6b82",
        "pill_bg": "#134e4a",
        "pill_text": "#99f6e4",
    },
}

FONT_SANS = "-apple-system, BlinkMacSystemFont, 'Inter', 'Segoe UI', Roboto, Helvetica, Arial, sans-serif"
FONT_MONO = "'JetBrains Mono', ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace"


def _load_suite(quixote_file: str, datafusion_file: str) -> dict:
    qj = json.loads((RESULTS_DIR / quixote_file).read_text())
    dj = json.loads((RESULTS_DIR / datafusion_file).read_text())
    qq = {r["query"]: r for r in qj["queries"]}
    dq = {r["query"]: r for r in dj["queries"]}
    queries = []
    for i in range(1, 23):
        key = f"Q{i:02d}"
        queries.append(
            {
                "query": key,
                "quixote_ms": qq[key]["median_ms"],
                "duckdb_ms": qq[key]["duckdb_ms"],
                "datafusion_ms": dq[key]["median_ms"],
                "peak_mib": qq[key]["peak_working_bytes"] / (1024 * 1024),
            }
        )
    return {
        "quixote_s": sum(q["quixote_ms"] for q in queries) / 1000.0,
        "duckdb_s": sum(q["duckdb_ms"] for q in queries) / 1000.0,
        "datafusion_s": sum(q["datafusion_ms"] for q in queries) / 1000.0,
        "queries": queries,
    }


def render_summary_svg(linux: dict, m4: dict, mode: str) -> str:
    p = PALETTES[mode]
    w, h = 760, 316
    bar_x = 156
    bar_max_w = 456
    max_val = 160.0  # seconds

    def bx(sec: float) -> float:
        return (sec / max_val) * bar_max_w

    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" role="img" aria-label="TPC-H SF 100 total execution time: Quixote vs DuckDB 2.0.1 vs DataFusion 55.0">',
        f'  <rect x="0.5" y="0.5" width="{w - 1}" height="{h - 1}" rx="12" fill="{p["card_bg"]}" stroke="{p["border"]}"/>',
        f'  <text x="24" y="34" font-family="{FONT_SANS}" font-size="15" font-weight="650" fill="{p["text"]}">TPC-H SF 100 total time (22 queries, 8 threads)</text>',
        f'  <text x="24" y="54" font-family="{FONT_SANS}" font-size="12" fill="{p["subtle"]}">23 GiB Zstd Parquet · warm cache · lower is better · Quixote uses hand-written physical plans</text>',
    ]

    # Legend top-right
    legend = [
        ("Quixote", p["quixote"], 474),
        ("DuckDB 2.0.1", p["duckdb"], 546),
        ("DataFusion 55", p["datafusion"], 644),
    ]
    for label, color, lx in legend:
        lines.append(f'  <rect x="{lx}" y="22" width="10" height="10" rx="2.5" fill="{color}"/>')
        lines.append(
            f'  <text x="{lx + 15}" y="31" font-family="{FONT_SANS}" font-size="11.5" font-weight="500" fill="{p["muted"]}">{label}</text>'
        )

    # Vertical grid lines
    grid_top = 74
    grid_bottom = 270
    for sec in (0, 40, 80, 120, 160):
        gx = bar_x + bx(sec)
        lines.append(
            f'  <line x1="{gx:.1f}" y1="{grid_top}" x2="{gx:.1f}" y2="{grid_bottom}" stroke="{p["grid"]}" stroke-width="1" stroke-dasharray="{"" if sec == 0 else "3,3"}"/>'
        )
        lines.append(
            f'  <text x="{gx:.1f}" y="{grid_bottom + 17}" text-anchor="middle" font-family="{FONT_MONO}" font-size="10.5" fill="{p["subtle"]}">{sec}s</text>'
        )

    groups = [
        ("Linux x86-64", "AVX2 · 8 CPU / 8 I/O", linux, 88),
        ("Apple Silicon M4", "NEON · 8 CPU / 8 I/O", m4, 184),
    ]

    for title, sub, data, gy in groups:
        lines.append(
            f'  <text x="24" y="{gy + 22}" font-family="{FONT_SANS}" font-size="13" font-weight="650" fill="{p["text"]}">{title}</text>'
        )
        lines.append(
            f'  <text x="24" y="{gy + 39}" font-family="{FONT_SANS}" font-size="10.5" fill="{p["subtle"]}">{sub}</text>'
        )

        rows = [
            ("Quixote", data["quixote_s"], p["quixote"], True, ""),
            ("DuckDB", data["duckdb_s"], p["duckdb"], False, f'{data["duckdb_s"] / data["quixote_s"]:.2f}x'),
            ("DataFusion", data["datafusion_s"], p["datafusion"], False, f'{data["datafusion_s"] / data["quixote_s"]:.2f}x'),
        ]
        for idx, (_name, val, color, is_primary, ratio) in enumerate(rows):
            ry = gy + idx * 24
            bw = max(4.0, bx(val))
            bh = 16 if is_primary else 14
            y_off = 0 if is_primary else 1
            lines.append(
                f'  <rect x="{bar_x}" y="{ry + y_off}" width="{bw:.1f}" height="{bh}" rx="4" fill="{color}"/>'
            )
            label_x = bar_x + bw + 8
            val_text = f"{val:.1f}s"
            weight = "700" if is_primary else "500"
            tcolor = p["quixote_text"] if is_primary else p["muted"]
            lines.append(
                f'  <text x="{label_x:.1f}" y="{ry + 12}" font-family="{FONT_MONO}" font-size="11.5" font-weight="{weight}" fill="{tcolor}">{val_text}</text>'
            )
            if ratio:
                rx = label_x + (48 if val >= 100 else 42)
                lines.append(
                    f'  <text x="{rx:.1f}" y="{ry + 12}" font-family="{FONT_MONO}" font-size="10.5" fill="{p["subtle"]}">({ratio})</text>'
                )

    lines.append(
        f'  <text x="24" y="{h - 11}" font-family="{FONT_SANS}" font-size="10.5" fill="{p["subtle"]}">Quixote commit 8c70ca9 (-O2 -g0 -DNDEBUG) · DuckDB 2.0.1 · Apache DataFusion 55.0.0 · 22/22 verified results</text>'
    )
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def render_queries_svg(linux: dict, m4: dict, mode: str) -> str:
    p = PALETTES[mode]
    w = 760
    row_h = 26
    top_y = 78
    h = top_y + 22 * row_h + 44
    max_s = 34.0  # Q18 Linux DataFusion is 32.67s

    panels = [
        ("Linux x86-64 (AVX2)", linux["queries"], 58, 300),
        ("Apple Silicon M4 (NEON)", m4["queries"], 426, 300),
    ]

    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" role="img" aria-label="Per-query TPC-H SF 100 latency for Q01 through Q22 across Linux x86-64 and Apple Silicon M4">',
        f'  <rect x="0.5" y="0.5" width="{w - 1}" height="{h - 1}" rx="12" fill="{p["card_bg"]}" stroke="{p["border"]}"/>',
        f'  <text x="22" y="32" font-family="{FONT_SANS}" font-size="14.5" font-weight="650" fill="{p["text"]}">TPC-H SF 100 per-query median latency (Q01–Q22)</text>',
    ]

    # Legend top-right
    legend = [
        ("Quixote", p["quixote"], 474),
        ("DuckDB 2.0.1", p["duckdb"], 546),
        ("DataFusion 55", p["datafusion"], 644),
    ]
    for label, color, lx in legend:
        lines.append(f'  <rect x="{lx}" y="21" width="10" height="10" rx="2.5" fill="{color}"/>')
        lines.append(
            f'  <text x="{lx + 14}" y="30" font-family="{FONT_SANS}" font-size="11" font-weight="500" fill="{p["muted"]}">{label}</text>'
        )

    for title, queries, px, pw in panels:
        lines.append(
            f'  <text x="{px}" y="62" font-family="{FONT_SANS}" font-size="12" font-weight="650" fill="{p["text"]}">{title}</text>'
        )
        bottom_y = top_y + 22 * row_h
        for sec in (0, 10, 20, 30):
            gx = px + (sec / max_s) * pw
            lines.append(
                f'  <line x1="{gx:.1f}" y1="{top_y - 4}" x2="{gx:.1f}" y2="{bottom_y}" stroke="{p["grid"]}" stroke-width="1" stroke-dasharray="{"" if sec == 0 else "2,3"}"/>'
            )
            lines.append(
                f'  <text x="{gx:.1f}" y="{bottom_y + 15}" text-anchor="middle" font-family="{FONT_MONO}" font-size="10" fill="{p["subtle"]}">{sec}s</text>'
            )

        for idx, q in enumerate(queries):
            ry = top_y + idx * row_h
            if idx % 2 == 1:
                lines.append(
                    f'  <rect x="{px - 36}" y="{ry - 1}" width="{pw + 42}" height="{row_h}" fill="{p["border"]}" opacity="0.22"/>'
                )
            lines.append(
                f'  <text x="{px - 8}" y="{ry + 16}" text-anchor="end" font-family="{FONT_MONO}" font-size="10.5" font-weight="600" fill="{p["muted"]}">{q["query"]}</text>'
            )
            vals = [
                (q["quixote_ms"] / 1000.0, p["quixote"], 6),
                (q["duckdb_ms"] / 1000.0, p["duckdb"], 5),
                (q["datafusion_ms"] / 1000.0, p["datafusion"], 5),
            ]
            by = ry + 3
            for val, color, bh in vals:
                bw = max(2.0, (val / max_s) * pw)
                lines.append(f'  <rect x="{px}" y="{by}" width="{bw:.1f}" height="{bh}" rx="1.5" fill="{color}"/>')
                by += bh + 1.5

    lines.append(
        f'  <text x="22" y="{h - 10}" font-family="{FONT_SANS}" font-size="10.5" fill="{p["subtle"]}">Median of 3 runs after warmup · 8 threads · lower is better · full numeric table below</text>'
    )
    lines.append("</svg>")
    return "\n".join(lines) + "\n"


SCALING_ENGINES = (
    # key, label, dash pattern, marker
    ("quixote", "Quixote", "", "circle"),
    ("duckdb", "DuckDB", "", "square"),
    ("acero", "Acero", "6,4", "diamond"),
    ("datafusion", "DataFusion", "2,3", "triangle"),
)


def load_scaling(directory: Path) -> dict:
    """Total median seconds per engine and thread count from a suite output directory."""
    suite = json.loads((directory / "suite.json").read_text())
    totals: dict[str, dict[int, float]] = {}
    versions: dict[str, str] = {}
    for path in sorted(directory.glob("*-*t.json")):
        report = json.loads(path.read_text())
        if report["summary"]["passed"] != 22:
            raise ValueError(f"{path.name}: not all 22 queries passed")
        totals.setdefault(report["engine"], {})[report["threads"]] = report["total_median_ms"] / 1000.0
        versions[report["engine"]] = report["version"]
    return {"suite": suite, "totals": totals, "versions": versions}


def _marker(shape: str, x: float, y: float, color: str, ring: str) -> str:
    r = 4.0
    if shape == "circle":
        return f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{r}" fill="{color}" stroke="{ring}" stroke-width="2"/>'
    if shape == "square":
        return f'<rect x="{x - r:.1f}" y="{y - r:.1f}" width="{2 * r}" height="{2 * r}" rx="1" fill="{color}" stroke="{ring}" stroke-width="2"/>'
    if shape == "diamond":
        d = r * 1.3
        return f'<path d="M{x:.1f} {y - d:.1f}L{x + d:.1f} {y:.1f}L{x:.1f} {y + d:.1f}L{x - d:.1f} {y:.1f}Z" fill="{color}" stroke="{ring}" stroke-width="2"/>'
    d = r * 1.25
    return f'<path d="M{x:.1f} {y - d:.1f}L{x + d:.1f} {y + d * 0.8:.1f}L{x - d:.1f} {y + d * 0.8:.1f}Z" fill="{color}" stroke="{ring}" stroke-width="2"/>'


def render_scaling_svg(data: dict, mode: str) -> str:
    p = PALETTES[mode]
    totals = data["totals"]
    w, h = 760, 400
    left, right, top, bottom = 64, 616, 78, 336
    threads = sorted({n for series in totals.values() for n in series})
    lo_t, hi_t = math.log2(threads[0]), math.log2(threads[-1])
    values = [v for series in totals.values() for v in series.values()]
    ticks = [round(m * 10.0**e, 6) for e in range(-3, 6) for m in (1, 2, 5)]
    y_lo = max(t for t in ticks if t <= min(values))
    y_hi = min(t for t in ticks if t >= max(values))
    y_ticks = [t for t in ticks if y_lo <= t <= y_hi]

    def px(n: int) -> float:
        if hi_t == lo_t:
            return (left + right) / 2.0
        return left + (math.log2(n) - lo_t) / (hi_t - lo_t) * (right - left)

    def py(sec: float) -> float:
        if y_hi == y_lo:
            return (top + bottom) / 2.0
        return bottom - (math.log10(sec) - math.log10(y_lo)) / (math.log10(y_hi) - math.log10(y_lo)) * (bottom - top)

    cpu = re.sub(r"\s+\d+-Core Processor$", "", data["suite"]["host"]["cpu_model"])
    placement = " · one socket" if data["suite"].get("pin") == "physical" else ""
    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" role="img" '
        f'aria-label="TPC-H SF 100 total time from 1 to {threads[-1]} cores for Quixote, DuckDB, Acero and DataFusion">',
        f'  <rect x="0.5" y="0.5" width="{w - 1}" height="{h - 1}" rx="12" fill="{p["card_bg"]}" stroke="{p["border"]}"/>',
        f'  <text x="24" y="34" font-family="{FONT_SANS}" font-size="15" font-weight="650" fill="{p["text"]}">TPC-H SF 100 total time by core count (22 queries)</text>',
        f'  <text x="24" y="54" font-family="{FONT_SANS}" font-size="12" fill="{p["subtle"]}">{cpu}{placement} · log scales · lower is better</text>',
    ]
    for sec in y_ticks:
        y = py(sec)
        label = f"{sec:g}s"
        out.append(f'  <line x1="{left}" y1="{y:.1f}" x2="{right}" y2="{y:.1f}" stroke="{p["grid"]}" stroke-width="1" stroke-dasharray="3,3"/>')
        out.append(f'  <text x="{left - 8}" y="{y + 3.5:.1f}" text-anchor="end" font-family="{FONT_MONO}" font-size="10.5" fill="{p["subtle"]}">{label}</text>')
    for n in threads:
        x = px(n)
        out.append(f'  <line x1="{x:.1f}" y1="{bottom}" x2="{x:.1f}" y2="{bottom + 4}" stroke="{p["subtle"]}" stroke-width="1"/>')
        out.append(f'  <text x="{x:.1f}" y="{bottom + 18}" text-anchor="middle" font-family="{FONT_MONO}" font-size="10.5" fill="{p["subtle"]}">{n}</text>')
    out.append(f'  <line x1="{left}" y1="{bottom}" x2="{right}" y2="{bottom}" stroke="{p["subtle"]}" stroke-width="1"/>')
    out.append(f'  <text x="{(left + right) / 2:.1f}" y="{bottom + 36}" text-anchor="middle" font-family="{FONT_SANS}" font-size="11.5" fill="{p["muted"]}">Physical cores (threads)</text>')

    # Perfect scaling from Quixote's single-core time, as a reference.
    q = totals.get("quixote", {})
    if len(threads) >= 2 and threads[0] in q:
        base = q[threads[0]]
        x1, y1 = px(threads[0]), py(base)
        x2, y2 = px(threads[-1]), py(base * threads[0] / threads[-1])
        out.append(f'  <line x1="{x1:.1f}" y1="{y1:.1f}" x2="{x2:.1f}" y2="{y2:.1f}" stroke="{p["quixote"]}" stroke-opacity="0.35" stroke-width="1.5" stroke-dasharray="1,4" stroke-linecap="round"/>')
        out.append(f'  <line x1="{w - 214}" y1="30" x2="{w - 190}" y2="30" stroke="{p["quixote"]}" stroke-opacity="0.5" stroke-width="1.5" stroke-dasharray="1,4" stroke-linecap="round"/>')
        out.append(f'  <text x="{w - 184}" y="34" font-family="{FONT_SANS}" font-size="11" fill="{p["subtle"]}">Quixote with perfect scaling</text>')

    labels = []
    for key, name, dash, shape in reversed(SCALING_ENGINES):
        series = totals.get(key)
        if not series:
            continue
        primary = key == "quixote"
        color = p[key]
        pts = [(px(n), py(series[n])) for n in sorted(series)]
        path = "M" + "L".join(f"{x:.1f} {y:.1f}" for x, y in pts)
        dash_attr = f' stroke-dasharray="{dash}"' if dash else ""
        out.append(f'  <path d="{path}" fill="none" stroke="{color}" stroke-width="{2.5 if primary else 2}" stroke-linejoin="round"{dash_attr}/>')
        for x, y in pts:
            out.append("  " + _marker(shape, x, y, color, p["card_bg"]))
        last = sorted(series)[-1]
        labels.append([pts[-1][1], name, series[last], primary])

    # Direct labels at the right end, nudged apart so they never overlap.
    labels.sort(key=lambda item: item[0])
    for i in range(1, len(labels)):
        labels[i][0] = max(labels[i][0], labels[i - 1][0] + 15)
    for y, name, sec, primary in labels:
        weight = "700" if primary else "500"
        color = p["quixote_text"] if primary else p["muted"]
        out.append(f'  <text x="{right + 14}" y="{y + 4:.1f}" font-family="{FONT_SANS}" font-size="12" font-weight="{weight}" fill="{color}">{name}</text>')
        out.append(f'  <text x="{right + 86}" y="{y + 4:.1f}" font-family="{FONT_MONO}" font-size="11" fill="{color}">{sec:.1f}s</text>')

    versions = data["versions"]
    rev = data["suite"]["source"]["commit"][:7]
    out.append(
        f'  <text x="24" y="{h - 12}" font-family="{FONT_SANS}" font-size="10.5" fill="{p["subtle"]}">'
        f'Quixote {rev} · DuckDB {versions.get("duckdb", "?")} · Arrow Acero {versions.get("acero", "?")} · '
        f'DataFusion {versions.get("datafusion", "?")} · labels show {threads[-1]}-core totals · 22/22 verified</text>'
    )
    out.append("</svg>")
    return "\n".join(out) + "\n"


def render_logo_svg() -> str:
    """Minimal geometric Q + columnar bars mark for navbar and favicon."""
    return """<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32" width="32" height="32" fill="none">
  <rect x="2" y="2" width="28" height="28" rx="7" fill="#0f766e"/>
  <rect x="8" y="15" width="3.5" height="9" rx="1.2" fill="#ccfbf1"/>
  <rect x="13.5" y="11" width="3.5" height="13" rx="1.2" fill="#ffffff"/>
  <rect x="19" y="8" width="3.5" height="16" rx="1.2" fill="#5eead4"/>
  <path d="M21.5 21.5L26 26" stroke="#ffffff" stroke-width="2.6" stroke-linecap="round"/>
</svg>
"""


def main() -> None:
    ASSETS_DIR.mkdir(parents=True, exist_ok=True)
    linux = _load_suite(
        "sf100-8t/linux-quixote-duckdb.json",
        "sf100-8t/linux-datafusion.json",
    )
    m4 = _load_suite(
        "sf100-8t/m4-quixote-duckdb.json",
        "sf100-8t/m4-datafusion.json",
    )

    for mode in ("light", "dark"):
        (ASSETS_DIR / f"tpch-sf100-summary-{mode}.svg").write_text(
            render_summary_svg(linux, m4, mode)
        )
        (ASSETS_DIR / f"tpch-sf100-queries-{mode}.svg").write_text(
            render_queries_svg(linux, m4, mode)
        )

    if (SCALING_DIR / "suite.json").exists():
        scaling = load_scaling(SCALING_DIR)
        for mode in ("light", "dark"):
            (ASSETS_DIR / f"tpch-sf100-scaling-{mode}.svg").write_text(render_scaling_svg(scaling, mode))

    (ASSETS_DIR / "logo.svg").write_text(render_logo_svg())
    print(f"Wrote SVG assets to {ASSETS_DIR}")


if __name__ == "__main__":
    main()
