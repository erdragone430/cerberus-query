#!/usr/bin/env python3
"""Runs the benchmarks and writes raw results to bench/results/<experiment>.json.

usage: run.py [--data DIR] [--results DIR] [--repeat N] [--threads N] [--quick] [experiment...]

Experiments: queries, limits, rules, threads, trace, profile, memory,
matrix (default: all).
Every measurement is a process of its own, for both engines, and the result of
every run is compared with the first unlimited DuckDB run. "Warm" means that the
files are in the operating system's cache; "cold" that they were dropped from it.
"""
import argparse
import csv
import hashlib
import json
import os
import pathlib
import platform
import re
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent
ENGINE = ROOT / "build/release/cerberus"
FUZZ = ROOT / "build/release/fuzz"
QUERIES = ["q1", "q3", "q5", "q6", "q18"]
RULES = ["filter_pushdown", "projection_pushdown", "row_group_skipping", "join_order"]
MB = 1024 * 1024


# DuckDB's own command line tool, to measure its memory without that of Python.
DUCKDB_CLI = "https://github.com/duckdb/duckdb/releases/download/v2.0.1/duckdb-cli-linux-amd64.tar.gz"
DUCKDB_CLI_SHA256 = "b676268be4d39e4e41a904442c9796c9914e645cc085c7505f048f2c992b5eca"

# What an aggregation costs, by kind and number of keys and sums.
AGGREGATIONS = [f"SELECT {columns} FROM lineitem GROUP BY {keys}" for columns, keys in (
    ("l_linenumber, count(*)", "1"),
    ("l_returnflag, count(*)", "1"),
    ("l_returnflag, l_linestatus, count(*)", "1, 2"),
    ("l_linenumber, sum(l_quantity)", "1"),
    ("l_linenumber, sum(l_quantity), sum(l_tax), sum(l_discount), sum(l_extendedprice)", "1"),
)]


def text(path):
    return pathlib.Path(path).read_text().strip()


def shell(*command):
    return subprocess.run(command, capture_output=True, text=True, cwd=ROOT).stdout.strip()


def threads_in_use():
    """Hardware threads that other programs keep busy. The load average would include the benchmark before."""
    def read():
        ticks = [int(v) for v in text("/proc/stat").split("\n", 1)[0].split()[1:9]]
        return sum(ticks), ticks[3] + ticks[4]
    (total, idle), _ = read(), time.sleep(3)
    total2, idle2 = read()
    return os.cpu_count() * (1 - (idle2 - idle) / (total2 - total))


def environment(args):
    cache = dict(line.split("=", 1) for line in text(ROOT / "build/release/CMakeCache.txt").splitlines() if "=" in line)
    cpu = next(line.split(":", 1)[1].strip() for line in text("/proc/cpuinfo").splitlines() if line.startswith("model name"))
    memory = int(text("/proc/meminfo").split()[1]) * 1024
    return {
        "commit": shell("git", "rev-parse", "HEAD") + ("-dirty" if shell("git", "status", "--porcelain", "--untracked-files=no", "--", "src", "include", "tools", "CMakeLists.txt") else ""),
        "cpu": cpu, "cores": len(set(re.findall(r"physical id\s*: (\d+).*?core id\s*: (\d+)", text("/proc/cpuinfo"), re.S))) or None, "hardware_threads": os.cpu_count(), "memory_bytes": memory,
        "os": platform.platform(), "compiler": shell(cache["CMAKE_CXX_COMPILER:FILEPATH"] if "CMAKE_CXX_COMPILER:FILEPATH" in cache else "c++", "--version").splitlines()[0],
        "flags": cache["CMAKE_CXX_FLAGS_RELEASE:STRING"] + " -march=x86-64-v3",
        "duckdb": __import__("duckdb").__version__, "arrow": "26.0.1",
        "data": pathlib.Path(args.data).name, "input_bytes": {p.stem: p.stat().st_size for p in sorted(pathlib.Path(args.data).glob("*.parquet"))},
        "repeat": args.repeat, "other_threads_busy_before": round(threads_in_use(), 2), "load_average_before": os.getloadavg()[0], "time": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }


DUCKDB = """
import sys, time, json, duckdb
data, sql, threads, limit, temp = sys.argv[1:]
c = duckdb.connect(config={"threads": int(threads), "temp_directory": temp, **({"memory_limit": limit} if limit != "0" else {})})
c.execute("SET preserve_insertion_order = false")
c.execute("SET enable_progress_bar = false")
for t in ("customer", "lineitem", "nation", "orders", "region", "supplier"):
    c.execute(f"CREATE VIEW {t} AS SELECT * FROM '{data}/{t}.parquet'")
def process_peak():  # not getrusage: its number survives exec, so it would include the program that started this one
    return next(int(line.split()[1]) * 1024 for line in open("/proc/self/status") if line.startswith("VmHWM:"))
before = process_peak()
start = time.perf_counter()
try:
    rows = c.execute(sql).fetchall()
except duckdb.OutOfMemoryException as e:
    print("out of memory:", str(e).splitlines()[0], file=sys.stderr)
    print(json.dumps({"process_before": before, "process_peak": process_peak()}))
    sys.exit(3)
seconds = time.perf_counter() - start
print(json.dumps({"seconds": seconds, "process_before": before, "process_peak": process_peak(), "rows": [[None if v is None else str(v) for v in r] for r in rows]}))
"""


def same(ours, expected):
    def close(a, b):
        if a == b or (b is None and a == "NULL"):
            return True
        try:
            return abs(float(a) - float(b)) <= 1e-9 * max(abs(float(a)), abs(float(b)))
        except (TypeError, ValueError):
            return False
    return len(ours) == len(expected) and all(len(a) == len(b) and all(map(close, a, b)) for a, b in zip(sorted(ours, key=str), sorted(expected, key=str)))


class Bench:
    def __init__(self, args):
        self.args = args
        self.expected = {}

    def drop_cache(self):
        os.sync()
        for p in pathlib.Path(self.args.data).glob("*.parquet"):
            fd = os.open(p, os.O_RDONLY)
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
            os.close(fd)

    def once(self, engine, query, threads, limit=0, extra=()):
        sql = text(ROOT / f"bench/queries/{query}.sql")
        with tempfile.TemporaryDirectory(dir=self.args.temp) as temp:
            if engine == "cerberus":
                command = [ENGINE, "--data", self.args.data, "--threads", str(threads), "--spill-dir", temp, *extra]
                command += ["--memory-limit", str(limit)] if limit else []
                command += [sql]
            else:
                command = [sys.executable, "-c", DUCKDB, self.args.data, sql, str(threads), f"{limit}B" if limit else "0", temp]
            with tempfile.TemporaryFile("w+") as out, tempfile.TemporaryFile("w+") as err:
                process = subprocess.run(command, stdout=out, stderr=err)
                out.seek(0), err.seek(0)
                output, message = out.read(), err.read().strip()
        run = {"engine": engine, "query": query, "threads": threads, "limit": limit, "status": "ok"}
        if engine == "duckdb" and process.returncode in (0, 3):
            result = json.loads(output)
            run.update({k: result[k] for k in ("process_before", "process_peak")})
        if process.returncode == 3:
            return {**run, "status": "out of memory", "message": message.splitlines()[-1]}
        if process.returncode != 0:
            sys.exit(f"{engine} {query} failed ({process.returncode}): {message}")
        if engine == "cerberus":
            rows = [line.split("|") for line in output.splitlines()[1:]]
            words = message.splitlines()[-1].replace(",", "").split()
            run.update(seconds=float(words[2]), threads_used=int(words[4]), tracked_peak=int(words[8]), spilled=int(words[11]), process_peak=int(words[15]))
        else:
            rows = result["rows"]
            run["seconds"] = result["seconds"]
        if query not in self.expected:
            if engine != "duckdb" or limit:
                self.once("duckdb", query, threads)
            else:
                self.expected[query] = rows
        if not same(rows, self.expected[query]):
            sys.exit(f"{engine} {query} threads {threads} limit {limit} {extra}: wrong result")
        return run

    def repeat(self, *a, cold=False, **k):
        runs = []
        if not cold:
            self.once(*a, **k)  # warm-up, not recorded
        for _ in range(self.args.repeat):
            if cold:
                self.drop_cache()
            runs.append({**self.once(*a, **k), "cold": cold})
            if runs[-1]["status"] != "ok":
                break
        print(" ", *a, k or "", "cold" if cold else "", [round(r["seconds"], 3) if "seconds" in r else r["status"] for r in runs], flush=True)
        return runs

    def queries(self):
        return [r for q in QUERIES for cold in (False, True) for e in ("cerberus", "duckdb") for r in self.repeat(e, q, self.args.threads, cold=cold)]

    def limits(self):
        limits = [0, 64 * MB, 8 * MB] if self.args.quick else [0] + [m * MB for m in (1024, 512, 256, 128, 64, 32, 16, 8)]
        # The engine uses fewer threads when memory is short. DuckDB leaves that
        # to the user, so it also runs with one.
        engines = [("cerberus", self.args.threads), ("duckdb", self.args.threads), ("duckdb", 1)]
        return [r for m in limits for e, n in engines for r in self.repeat(e, "q18", n, limit=m)]

    def rules(self):
        out = []
        for name, off in [("all rules on", []), *((f"without {r}", [r]) for r in RULES), ("all rules off", RULES)]:
            extra = tuple(x for r in off for x in ("--without", r))
            out += [{**r, "rules": name} for r in self.repeat("cerberus", "q5", self.args.threads, extra=extra)]
        return out

    def threads(self):
        counts = [n for n in (1, 2, 3, 4, 6, 8, 12, 16, 24, 32, 64) if n < os.cpu_count()] + [os.cpu_count()]
        counts = counts[:2] if self.args.quick else counts
        return [r for q in QUERIES for n in counts for r in self.repeat("cerberus", q, n)]

    def trace(self):
        with tempfile.NamedTemporaryFile("r", suffix=".csv") as f:
            run = self.once("cerberus", "q18", self.args.threads, limit=self.args.trace_limit * MB, extra=("--trace", f.name))
            run["samples"] = [{k: float(v) for k, v in row.items()} for row in csv.DictReader(f)]
        return [run]

    def profile(self):
        """Milliseconds per kind of operator on one thread, from EXPLAIN ANALYZE of both engines."""
        import duckdb
        c = duckdb.connect(config={"threads": 1})
        c.execute("SET preserve_insertion_order = false")
        for t in ("customer", "lineitem", "nation", "orders", "region", "supplier"):
            c.execute(f"CREATE VIEW {t} AS SELECT * FROM '{self.args.data}/{t}.parquet'")

        def cerberus(sql):
            command = [ENGINE, "--data", self.args.data, "--threads", "1", "EXPLAIN ANALYZE " + sql]
            plan = subprocess.run(command, capture_output=True, text=True, check=True).stdout
            return re.findall(r"^ *(\w.*?)  .*time ([\d.]+) ms", plan, re.M)

        def duck(sql):
            def walk(node):
                yield node["type"], node["timing"] * 1000
                for child in node.get("children", []):
                    yield from walk(child)
            plan = c.execute("EXPLAIN (ANALYZE, FORMAT json) " + sql).fetchall()[0][1]
            return [x for node in json.loads(plan)["operator"] for x in walk(node)]

        kinds = {"aggregate": ("Aggregate", "GROUP_BY"), "join": ("join", "Join", "JOIN"), "scan": ("Scan", "SCAN")}
        out = []
        for name, sql in [(q, text(ROOT / f"bench/queries/{q}.sql")) for q in QUERIES] + [(s, s) for s in AGGREGATIONS]:
            for _ in range(self.args.repeat):
                for engine, analyze in (("cerberus", cerberus), ("duckdb", duck)):
                    times = dict.fromkeys((*kinds, "other"), 0.0)
                    for operator, ms in analyze(sql):
                        times[next((k for k, words in kinds.items() if any(w in operator for w in words)), "other")] += float(ms)
                    out.append({"engine": engine, "query": name, "threads": 1, "milliseconds": times})
        return out

    def duckdb_cli(self):
        folder = ROOT / ".deps/duckdb-cli-2.0.1"
        if not (folder / "duckdb").exists():
            folder.mkdir(parents=True, exist_ok=True)
            archive = folder / "cli.tar.gz"
            urllib.request.urlretrieve(DUCKDB_CLI, archive)
            if hashlib.sha256(archive.read_bytes()).hexdigest() != DUCKDB_CLI_SHA256:
                sys.exit(f"wrong checksum: {archive}")
            with tarfile.open(archive) as t:
                t.extract("duckdb", folder, filter="data")
        return folder / "duckdb"

    def memory(self):
        """Peak resident memory of both command line tools: before any real work (query "none"), and for Q18."""
        cli = self.duckdb_cli()
        trivial = "SELECT count(*) FROM region"
        self.once("duckdb", "q18", self.args.threads)  # the expected result

        def cerberus(query, threads, limit):
            if query == "q18":
                return self.once("cerberus", query, threads, limit=limit)
            command = [ENGINE, "--data", self.args.data, "--threads", str(threads), trivial]
            message = subprocess.run(command, capture_output=True, text=True, check=True).stderr
            return {"status": "ok", "process_peak": int(re.search(r"process peak (\d+)", message)[1])}

        def duck(query, threads, limit):
            with tempfile.TemporaryDirectory(dir=self.args.temp) as temp:
                setup = [f"SET threads = {threads}", f"SET temp_directory = '{temp}'", "SET preserve_insertion_order = false"]
                setup += [f"SET memory_limit = '{limit}B'"] if limit else []
                setup += [f"CREATE VIEW {t} AS SELECT * FROM '{self.args.data}/{t}.parquet'" for t in ("customer", "lineitem", "nation", "orders", "region", "supplier")]
                sql = text(ROOT / f"bench/queries/{query}.sql").rstrip(";") if query == "q18" else trivial
                # The peak is read by the same process, which goes on after an error.
                script = ";\n".join([*setup, sql, "SELECT 'peak', regexp_extract(content, 'VmHWM:\\s+(\\d+)', 1) FROM read_text('/proc/self/status')"]) + ";\n"
                p = subprocess.run([cli, "-init", "/dev/null", "-csv", "-noheader"], input=script, capture_output=True, text=True,
                                   env={"PATH": "/usr/bin", "HOME": temp})
            *lines, last = p.stdout.splitlines()
            run = {"status": "ok", "process_peak": int(last.removeprefix("peak,")) * 1024}
            if "Out of Memory" in p.stderr:
                return {**run, "status": "out of memory", "message": p.stderr.strip().splitlines()[0]}
            rows = list(csv.reader(lines))
            if p.stderr.strip() or (query == "q18" and not same(rows, self.expected["q18"])):
                sys.exit(f"DuckDB CLI, {query}, limit {limit}: {p.stderr or 'wrong result'}")
            return run

        limits = [0, 8 * MB] if self.args.quick else [0] + [m * MB for m in (1024, 512, 256, 128, 64, 32, 16, 8)]
        out = []
        for query, limit in [("none", 0)] + [("q18", m) for m in limits]:
            for engine, measure, threads in (("cerberus", cerberus, self.args.threads), ("duckdb", duck, self.args.threads), ("duckdb", duck, 1)):
                runs = [{"engine": engine, "query": query, "limit": limit, **measure(query, threads, limit), "threads": threads} for _ in range(self.args.repeat)]
                print(" ", engine, query, threads, limit // MB, [f"{r['process_peak'] / MB:.1f}{'' if r['status'] == 'ok' else ' ' + r['status']}" for r in runs], flush=True)
                out += runs
        return out

    def matrix(self):
        with tempfile.NamedTemporaryFile("r", suffix=".csv") as f:
            cases = 10 if self.args.quick else 150
            subprocess.run([FUZZ, "--seed", "1", "--cases", str(cases), "--matrix", f.name], check=True)
            return [{"seed": 1, "cases": cases, **row} for row in csv.DictReader(f)]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("experiments", nargs="*")
    p.add_argument("--data", default=str(ROOT / "data/tpch-sf1"))
    p.add_argument("--results", default=str(ROOT / "bench/results"))
    p.add_argument("--repeat", type=int, default=5)
    p.add_argument("--threads", type=int, default=min(8, os.cpu_count()))
    p.add_argument("--trace-limit", type=int, default=32, help="MiB")
    p.add_argument("--temp", help="directory for spill files (default: the system's)")
    p.add_argument("--quick", action="store_true", help="fewer settings, to check that everything runs")
    args = p.parse_args()
    if args.quick:
        args.repeat = 1
    pathlib.Path(args.results).mkdir(parents=True, exist_ok=True)
    bench = Bench(args)
    for name in args.experiments or ["queries", "limits", "rules", "threads", "trace", "profile", "memory", "matrix"]:
        print(name, flush=True)
        env = environment(args)
        others = env["other_threads_busy_before"]
        print(f"  other programs use {others:.1f} of {os.cpu_count()} hardware threads{': times will be too long and noisy' * (others > os.cpu_count() / 4)}", flush=True)
        runs = getattr(bench, name)()
        env["load_average_after"] = os.getloadavg()[0]
        (pathlib.Path(args.results) / f"{name}.json").write_text(json.dumps({"environment": env, "runs": runs}, indent=1) + "\n")


if __name__ == "__main__":
    main()
