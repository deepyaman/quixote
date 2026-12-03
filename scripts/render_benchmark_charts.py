"""Generate light and dark SVG TPC-H benchmark charts from measured JSON results.

Usage:
  uv run --no-sync python scripts/render_benchmark_charts.py
"""
from __future__ import annotations

import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DATA_DIR = ROOT / "build" / "tpch-data"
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
        "datafusion": "#5b6b82",
        "pill_bg": "#134e4a",
        "pill_text": "#99f6e4",
    },
}

FONT_SANS = "-apple-system, BlinkMacSystemFont, 'Inter', 'Segoe UI', Roboto, Helvetica, Arial, sans-serif"
FONT_MONO = "'JetBrains Mono', ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace"


def _load_suite(quixote_file: str, datafusion_file: str) -> dict:
    qj = json.loads((DATA_DIR / quixote_file).read_text())
    dj = json.loads((DATA_DIR / datafusion_file).read_text())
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
        "linux-8c70ca9-o2-sf100-8t-io8-duckdb201.json",
        "linux-datafusion55-sf100-8t.json",
    )
    m4 = _load_suite(
        "m4-8c70ca9-o2-sf100-8t-io8-duckdb201.json",
        "m4-datafusion55-sf100-8t.json",
    )

    for mode in ("light", "dark"):
        (ASSETS_DIR / f"tpch-sf100-summary-{mode}.svg").write_text(
            render_summary_svg(linux, m4, mode)
        )
        (ASSETS_DIR / f"tpch-sf100-queries-{mode}.svg").write_text(
            render_queries_svg(linux, m4, mode)
        )

    (ASSETS_DIR / "logo.svg").write_text(render_logo_svg())
    print(f"Wrote SVG assets to {ASSETS_DIR}")


if __name__ == "__main__":
    main()
