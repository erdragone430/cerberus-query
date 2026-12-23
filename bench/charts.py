"""Draws docs/charts/*.svg from bench/results/*.json, and from nothing else.

usage: uv run --locked bench/charts.py [--results DIR] [--out DIR] [--table]

Each chart is written twice, for light and dark pages. Its first line, the
takeaway, is computed from the same numbers. --table prints the cold and warm
times of every query as Markdown instead.
"""
import argparse
import json
import math
import pathlib
from html import escape
from statistics import median

ROOT = pathlib.Path(__file__).resolve().parent.parent
MB = 1024 * 1024
THEMES = {
    "light": dict(surface="#ffffff", ink="#191919", soft="#666666", grid="#e7e7e7", axis="#c2c2c2", critical="#dc3c3d", good="#0aac23",
                  series=["#257de0", "#f47230", "#00b894", "#f2a600", "#ee7fac"]),
    "dark": dict(surface="#191919", ink="#efefef", soft="#9c9c9c", grid="#303030", axis="#474747", critical="#dc3c3d", good="#0aac23",
                 series=["#338ced", "#e76624", "#00a888", "#d28e05", "#e24d8b"]),
}
WIDTH = 800


class Svg:
    def __init__(self, theme, height, takeaway, note):
        self.t = THEMES[theme]
        self.height = height
        self.parts = [f'<rect width="{WIDTH}" height="{height}" fill="{self.t["surface"]}"/>']
        self.label = takeaway
        self.text(24, 32, takeaway, size=16, weight=600)
        self.text(24, 53, note, soft=True, size=12)

    def text(self, x, y, s, anchor="start", size=12, weight=400, soft=False):
        self.parts.append(f'<text x="{x:.1f}" y="{y:.1f}" text-anchor="{anchor}" font-size="{size}" font-weight="{weight}" '
                          f'fill="{self.t["soft" if soft else "ink"]}">{escape(s)}</text>')

    def line(self, x1, y1, x2, y2, color, width=1, dash=""):
        dash = f' stroke-dasharray="{dash}"' if dash else ""
        self.parts.append(f'<line x1="{x1:.1f}" y1="{y1:.1f}" x2="{x2:.1f}" y2="{y2:.1f}" stroke="{color}" stroke-width="{width}"{dash}/>')

    def path(self, points, color):
        d = "M" + "L".join(f"{x:.1f},{y:.1f}" for x, y in points)
        self.parts.append(f'<path d="{d}" fill="none" stroke="{color}" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"/>')

    def dot(self, x, y, color):
        self.parts.append(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="4.5" fill="{color}" stroke="{self.t["surface"]}" stroke-width="2"/>')

    def cross(self, x, y):
        for s in (-1, 1):
            self.line(x - 5, y - 5 * s, x + 5, y + 5 * s, self.t["critical"], 2.5)

    def legend(self, x, y, names, colors):
        for name, color in zip(names, colors):
            self.line(x, y - 4, x + 18, y - 4, color, 3)
            self.text(x + 24, y, name)
            x += 44 + 7 * len(name)

    def save(self, path):
        path.write_text(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} {self.height}" role="img" '
                        f'aria-label="{escape(self.label)}" font-family="system-ui, -apple-system, \'Segoe UI\', sans-serif">\n'
                        + "\n".join(self.parts) + "\n</svg>\n")


def setup(env, extra=""):
    size = sum(env["input_bytes"].values()) / MB
    return f'Derived from TPC-H ({env["data"].removeprefix("tpch-")}, {size:.0f} MiB of Parquet) · {env["cpu"].split(" @")[0]}{extra}'


def busy(svg, env):
    """Says so if other programs were using more than a quarter of the machine."""
    others = env["other_threads_busy_before"]
    if others > env["hardware_threads"] / 4:
        svg.text(24, svg.height - 12, f"Measured while other programs kept {others:.0f} of {env['hardware_threads']} hardware threads busy, so times are too long and noisy.",
                 size=11, soft=True)


def seconds(s):
    return f"{s:.1f} s" if s >= 9.95 else f"{s:.2f} s"


def grouped(runs, key):
    out = {}
    for r in runs:
        out.setdefault(key(r), []).append(r)
    return out


def ticks_to(top, steps=5):
    raw = top / steps
    unit = 10 ** math.floor(math.log10(raw))
    step = next(m * unit for m in (1, 2, 2.5, 5, 10) if m * unit >= raw)
    return [i * step for i in range(math.ceil(top / step - 1e-9) + 1)]


def number(v):
    return f"{v:g}"


def limits(theme, data, out):
    env, runs = data["environment"], data["runs"]
    points = grouped(runs, lambda r: (r["engine"], r["threads"], r["limit"]))
    series = list(dict.fromkeys(k[:2] for k in points))  # the engine first
    xs = sorted({r["limit"] for r in runs}, key=lambda m: m or math.inf, reverse=True)
    name = lambda m: f"{m // MB} MiB" if m else "none"
    label = lambda s: ("cerberus-query" if s[0] == "cerberus" else "DuckDB " + env["duckdb"]) + (", 1 thread" if s[1] == 1 else f", {'up to ' * (s[0] == 'cerberus')}{s[1]} threads")
    done = {s: [m for m in xs if all(r["status"] == "ok" for r in points[(*s, m)])] for s in series}
    lowest = {s: min((m for m in done[s] if m), default=0) for s in series}
    ours, best = lowest[series[0]], min(lowest[s] for s in series[1:])
    if ours < best:
        fails = max(m for m in xs if m < best)
        takeaway = f"TPC-H Q18 completes with {name(ours)}; DuckDB runs out of memory at {name(fails)}"
    else:
        takeaway = f"TPC-H Q18 completes with {name(ours)}, in DuckDB with {name(best)}"
    svg = Svg(theme, 505, takeaway, setup(env, f' · median and range of {env["repeat"]} warm run{"s" * (env["repeat"] > 1)}'))
    left, right, top, bottom = 200, WIDTH - 30, 110, 340
    times = [r["seconds"] for r in runs if r["status"] == "ok"]
    low, high = 10 ** math.floor(math.log10(min(times))), max(times) * 1.15
    y = lambda s: bottom - (bottom - top) * math.log(s / low) / math.log(high / low)
    x = lambda i: left + 30 + i * (right - left - 60) / max(len(xs) - 1, 1)
    for tick in (m * 10.0 ** e for e in range(-3, 4) for m in (1, 2, 5)):
        if low <= tick <= high:
            svg.line(left, y(tick), right, y(tick), svg.t["grid"])
            svg.text(left - 8, y(tick) + 4, f"{number(tick)} s", "end", soft=True)
    svg.line(left, bottom, right, bottom, svg.t["axis"])
    for i, m in enumerate(xs):
        svg.text(x(i), bottom + 20, name(m), "middle", soft=True)
    svg.text((left + right) / 2, bottom + 40, "memory limit (time on a logarithmic scale)", "middle", soft=True)
    svg.legend(24, 82, [label(s) for s in series], svg.t["series"])
    svg.cross(WIDTH - 126, 78)
    svg.text(WIDTH - 114, 82, "out of memory")
    for k, (s, color) in enumerate(zip(series, svg.t["series"])):
        row = bottom + 66 + 20 * k
        svg.text(left - 8, row + 4, label(s), "end", soft=True)
        line = []
        for i, m in enumerate(xs):
            if m not in done[s]:
                svg.cross(x(i), row)
                continue
            t = [r["seconds"] for r in points[(*s, m)]]
            svg.text(x(i), row + 4, seconds(median(t)), "middle", size=11)
            svg.line(x(i), y(min(t)), x(i), y(max(t)), color, 1.5)
            line.append((x(i), y(median(t))))
        if line:
            svg.path(line, color)
        for p in line:
            svg.dot(*p, color)
    used = {m: max(r["threads_used"] for r in points[(*series[0], m)]) for m in done[series[0]]}
    fewer = grouped([m for m in xs if used.get(m, series[0][1]) < series[0][1]], used.get)
    if fewer:
        svg.text(24, bottom + 136, "cerberus-query runs fewer threads when memory is short: "
                 + ", ".join(f"{n} at {' and '.join(map(name, ms))}" for n, ms in fewer.items()) + ".", soft=True)
    busy(svg, env)
    svg.save(out)


def matrix(theme, data, out):
    env, runs = data["environment"], data["runs"]
    for r in runs:
        r.update({k: float(r[k]) for k in ("threads", "limit", "batch_size", "queries", "mismatches", "out_of_memory", "spilled")})
    total, wrong, oom = (int(sum(r[k] for r in runs)) for k in ("queries", "mismatches", "out_of_memory"))
    takeaway = f"{int(runs[0]['queries'])} random queries in {len(runs)} configurations: {total - oom:,} results compared with DuckDB, {wrong} different"
    svg = Svg(theme, 345, takeaway, f'Fuzz seeds {runs[0]["seed"]} to {runs[0]["seed"] + runs[0]["cases"] - 1} · DuckDB {env["duckdb"]} · “minimum” is the least memory the engine states for a query')
    threads = sorted({r["threads"] for r in runs})
    batches = sorted({r["batch_size"] for r in runs})
    limits_ = sorted({r["limit"] for r in runs}, key=lambda v: v or math.inf, reverse=True)
    cell = {(r["threads"], r["batch_size"], r["limit"]): r for r in runs}
    left, top, h, gap = 150, 132, 38, 14
    w = (WIDTH - 24 - left - gap * (len(threads) - 1)) / (len(threads) * len(batches))
    svg.text(left - 12, 118, "batch size", "end", soft=True)
    for i, t in enumerate(threads):
        x0 = left + i * (len(batches) * w + gap)
        svg.text(x0 + len(batches) * w / 2, 96, f"{t:.0f} thread" + "s" * (t > 1), "middle", weight=600)
        for j, b in enumerate(batches):
            svg.text(x0 + (j + 0.5) * w, 118, f"{b:.0f}", "middle", soft=True)
            for k, m in enumerate(limits_):
                r = cell[t, b, m]
                x, y = x0 + j * w, top + k * h
                color = svg.t["critical" if r["mismatches"] else "good"]
                svg.parts.append(f'<rect x="{x + 1:.1f}" y="{y + 1}" width="{w - 2:.1f}" height="{h - 2}" rx="4" fill="{color}" fill-opacity="0.16"/>')
                checked = int(r["queries"] - r["out_of_memory"])
                svg.text(x + w / 2, y + 17, f'✗ {int(r["mismatches"])}' if r["mismatches"] else f"✓ {checked}", "middle", weight=600)
                svg.text(x + w / 2, y + 31, f'{int(r["out_of_memory"])} oom', "middle", size=10, soft=True)
    for k, m in enumerate(limits_):
        svg.text(left - 12, top + k * h + 23, "no memory limit" if not m else "its minimum" if m == 1 else f"{number(m)} × its minimum", "end")
    svg.text(left, top + len(limits_) * h + 24, "✓ results compared, all equal  ·  ✗ different results  ·  oom: runs that ended out of memory", soft=True)
    svg.save(out)


def trace(theme, data, out):
    env, run = data["environment"], data["runs"][0]
    s = run["samples"]
    limit = run["limit"] / MB
    peak = run["tracked_peak"] / MB
    base = s[0]["process"] / MB
    takeaway = f"Q18 under a {limit:.0f} MiB limit: tracked memory peaks at {peak:.1f} MiB while {run['spilled'] / MB:.0f} MiB go to disk"
    svg = Svg(theme, 535, takeaway, setup(env, f' · {run["threads_used"]} threads · sampled every 2 ms'))
    left, right = 70, WIDTH - 30
    end = max(s[-1]["seconds"], 1e-3)
    x = lambda t: left + (right - left) * t / end

    def panel(top, bottom, title, series, reference=None):
        high = max([max(v for v in values) for _, values, _ in series] + ([reference] if reference else []))
        ticks = ticks_to(high, 4)
        y = lambda v: bottom - (bottom - top) * v / ticks[-1]
        svg.text(left, top - 14, title, weight=600)
        for tick in ticks:
            svg.line(left, y(tick), right, y(tick), svg.t["axis" if tick == 0 else "grid"])
            svg.text(left - 8, y(tick) + 4, number(tick), "end", soft=True)
        if reference:
            svg.line(left, y(reference), right, y(reference), svg.t["soft"], 1.5, "6 4")
            svg.text(right, top - 14, f"limit {reference:.0f} MiB", "end")
            svg.line(right - 104, top - 18, right - 84, top - 18, svg.t["soft"], 1.5, "6 4")
        for _, values, color in series:
            svg.path([(x(p["seconds"]), y(v)) for p, v in zip(s, values)], color)

    c = svg.t["series"]
    svg.legend(left + 160, 86, ["tracked by the engine", "resident memory of the process"], c[:2])
    panel(100, 300, "Memory, MiB", [("process", [p["process"] / MB for p in s], c[1]), ("tracked", [p["tracked"] / MB for p in s], c[0])], limit)
    panel(360, 450, "Written to disk so far, MiB", [("spilled", [p["spilled"] / MB for p in s], c[2])])
    for tick in ticks_to(end):
        if tick <= end:
            svg.text(x(tick), 470, number(round(tick, 6)), "middle", soft=True)
    svg.text((left + right) / 2, 492, f"seconds. The process starts at {base:.0f} MiB: program, libraries and Parquet metadata, which the limit does not cover.", "middle", soft=True)
    busy(svg, env)
    svg.save(out)


def rules(theme, data, out):
    env, runs = data["environment"], data["runs"]
    groups = grouped(runs, lambda r: r["rules"])
    mid = {k: median(r["seconds"] for r in v) for k, v in groups.items()}
    on = mid["all rules on"]
    single = {k: v for k, v in mid.items() if k.startswith("without")}
    worst = max(single, key=single.get)
    takeaway = (f"Q5 without the optimizer takes {mid['all rules off'] / on:.1f}× as long; "
                f"{worst.removeprefix('without ').replace('_', ' ')} alone accounts for {single[worst] / on:.1f}×")
    svg = Svg(theme, 345, takeaway, setup(env, f' · {runs[0]["threads"]} threads · median and range of {env["repeat"]} warm run{"s" * (env["repeat"] > 1)}'))
    left, right, top = 200, WIDTH - 90, 84
    ticks = ticks_to(max(r["seconds"] for r in runs))
    x = lambda v: left + (right - left) * v / ticks[-1]
    bottom = top + 34 * len(groups)
    for tick in ticks:
        svg.line(x(tick), top, x(tick), bottom, svg.t["axis" if tick == 0 else "grid"])
        svg.text(x(tick), bottom + 18, f"{number(tick)} s", "middle", soft=True)
    for i, (name, rs) in enumerate(groups.items()):
        y = top + 34 * i + 8
        svg.text(left - 10, y + 13, name.replace("_", " "), "end")
        w = max(x(mid[name]) - left, 4)
        svg.parts.append(f'<path d="M{left},{y}h{w - 4:.1f}a4,4 0 0 1 4,4v10a4,4 0 0 1 -4,4h{-(w - 4):.1f}z" fill="{svg.t["series"][0]}"/>')
        lo, hi = min(r["seconds"] for r in rs), max(r["seconds"] for r in rs)
        svg.line(x(lo), y + 9, x(hi), y + 9, svg.t["ink"], 1.5)
        svg.text(x(max(hi, mid[name])) + 8, y + 13, seconds(mid[name]))
    busy(svg, env)
    svg.save(out)


def threads(theme, data, out):
    env, runs = data["environment"], data["runs"]
    points = grouped(runs, lambda r: (r["query"], r["threads"]))
    queries = sorted({r["query"] for r in runs}, key=lambda q: int(q[1:]))
    counts = sorted({r["threads"] for r in runs})
    mid = {k: median(r["seconds"] for r in v) for k, v in points.items()}
    speedup = {q: {n: mid[q, 1] / mid[q, n] for n in counts} for q in queries}
    cores = min(env.get("cores") or counts[-1], counts[-1])
    at = max(n for n in counts if n <= cores)
    lo, hi = min(speedup[q][at] for q in queries), max(speedup[q][at] for q in queries)
    takeaway = f"{at} threads make the queries {lo:.1f} to {hi:.1f} times as fast as one"
    svg = Svg(theme, 475, takeaway, setup(env, f' · median of {env["repeat"]} warm run{"s" * (env["repeat"] > 1)} · no memory limit'))
    left, right, top, bottom = 60, WIDTH - 70, 110, 390
    ticks = ticks_to(max(max(max(s.values()) for s in speedup.values()), cores), 6)
    x = lambda n: left + (right - left) * (n - 1) / max(counts[-1] - 1, 1)
    y = lambda v: bottom - (bottom - top) * v / ticks[-1]
    for tick in ticks:
        svg.line(left, y(tick), right, y(tick), svg.t["axis" if tick == 0 else "grid"])
        svg.text(left - 8, y(tick) + 4, f"{number(tick)}×", "end", soft=True)
    for n in counts:
        svg.text(x(n), bottom + 20, str(n), "middle", soft=True)
    svg.text((left + right) / 2, bottom + 44, f"threads ({env.get('cores')} cores, {env['hardware_threads']} hardware threads)", "middle", soft=True)
    svg.line(x(1), y(1), x(cores), y(cores), svg.t["soft"], 1.5, "6 4")
    svg.text(x(cores) - 8, y(cores) + 4, "ideal", "end", soft=True)
    svg.legend(left, 86, [q.upper() for q in queries], svg.t["series"])
    for q, color in zip(queries, svg.t["series"]):
        svg.path([(x(n), y(speedup[q][n])) for n in counts], color)
        for n in counts:
            svg.dot(x(n), y(speedup[q][n]), color)
    # End labels, moved apart where lines end close together, with a leader.
    ends = sorted(queries, key=lambda q: speedup[q][counts[-1]])
    label = bottom + 14
    for q in ends:
        at_y = y(speedup[q][counts[-1]])
        label = min(at_y, label - 15)
        svg.line(right + 7, at_y, right + 20, label, svg.t["axis"])
        svg.text(right + 23, label + 4, q.upper())
    busy(svg, env)
    svg.save(out)


def table(data):
    env, runs = data["environment"], data["runs"]
    points = grouped(runs, lambda r: (r["query"], r["cold"], r["engine"]))
    print(f"| Query | Files | cerberus-query, s | DuckDB {env['duckdb']}, s | Ratio |\n| --- | --- | --- | --- | --- |")
    for q, cold in dict.fromkeys(k[:2] for k in points):
        s = {e: [r["seconds"] for r in points[q, cold, e]] for e in ("cerberus", "duckdb")}
        cells = [f"{median(v):.3f} ({min(v):.3f}–{max(v):.3f})" for v in s.values()]
        print(f"| {q.upper()} | {'cold' if cold else 'warm'} | {' | '.join(cells)} | {median(s['cerberus']) / median(s['duckdb']):.1f} |")


def profile_table(data):
    points = grouped(data["runs"], lambda r: (r["query"], r["engine"]))
    kinds = list(data["runs"][0]["milliseconds"])
    print(f"| Query | Engine | {' | '.join(k + ', ms' for k in kinds)} |\n| --- | --- |{' --- |' * len(kinds)}")
    for (query, engine), runs in points.items():
        cells = [f"{median(r['milliseconds'][k] for r in runs):.0f}" for k in kinds]
        name = query.upper() if len(query) < 4 else f"`{query}`"
        print(f"| {name} | {'cerberus-query' if engine == 'cerberus' else 'DuckDB'} | {' | '.join(cells)} |")


def memory_table(data):
    env = data["environment"]
    points = grouped(data["runs"], lambda r: (r["query"], r["limit"], r["engine"], r["threads"]))
    engines = list(dict.fromkeys(k[2:] for k in points))
    names = [f"cerberus-query, up to {n} threads" if e == "cerberus" else f"DuckDB {env['duckdb']}, {n} thread{'s' * (n > 1)}" for e, n in engines]
    print(f"| Memory limit | {' | '.join(names)} |\n| --- |{' --- |' * len(names)}")
    for query, limit in dict.fromkeys(k[:2] for k in points):
        cells = []
        for engine in engines:
            runs = points[query, limit, *engine]
            failed = any(r["status"] != "ok" for r in runs)
            cells.append(f"{median(r['process_peak'] for r in runs) / MB:.0f}{' (out of memory)' * failed}")
        name = "none, trivial query" if query == "none" else f"{limit // MB} MiB" if limit else "none"
        print(f"| {name} | {' | '.join(cells)} |")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--results", default=ROOT / "bench/results", type=pathlib.Path)
    p.add_argument("--out", default=ROOT / "docs/charts", type=pathlib.Path)
    p.add_argument("--table", action="store_true")
    args = p.parse_args()
    if args.table:
        table(json.loads((args.results / "queries.json").read_text()))
        print()
        profile_table(json.loads((args.results / "profile.json").read_text()))
        print()
        return memory_table(json.loads((args.results / "memory.json").read_text()))
    args.out.mkdir(parents=True, exist_ok=True)
    for draw in (limits, matrix, trace, rules, threads):
        for theme in THEMES:
            data = json.loads((args.results / f"{draw.__name__}.json").read_text())
            draw(theme, data, args.out / f"{draw.__name__}-{theme}.svg")


if __name__ == "__main__":
    main()
