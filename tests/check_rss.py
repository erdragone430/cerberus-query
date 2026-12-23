#!/usr/bin/env python3
"""Compares the peak memory of the real process with the memory limit.

usage: check_rss.py <cerberus binary> <data directory>

What a process needs without any query (code, libraries, file metadata) is
measured first and subtracted. On top of the limit, a run may use 10% + 4 MB
for what the budget does not track: allocator overhead, stacks, plans.
"""
import pathlib
import re
import subprocess
import sys

binary, data = sys.argv[1:]
queries = pathlib.Path(__file__).resolve().parent.parent / "bench" / "queries"
MB = 1e6


def peak_rss(sql, *options):
    # The program reports its own peak. That of os.wait4 would include the size
    # of this script, because it survives exec.
    process = subprocess.run([binary, "--quiet", "--data", data, *options, sql], stderr=subprocess.PIPE, text=True)
    if process.returncode != 0:
        sys.exit(f"query failed: {process.stderr}")
    return int(re.search(r"process peak (\d+) bytes", process.stderr)[1])


base = peak_rss("SELECT count(*) FROM region")
failed = False
for query in ("q1", "q3", "q5", "q18"):
    for limit in (8, 16, 64):
        used = peak_rss((queries / f"{query}.sql").read_text(), "--memory-limit", f"{limit}MB") - base
        limit_bytes = limit * 1024 * 1024
        ok = used <= limit_bytes * 1.1 + 4 * MB
        failed |= not ok
        print(f"{query} limit {limit_bytes / MB:6.1f} MB, process used {used / MB:6.1f} MB {'' if ok else ' TOO MUCH'}")
sys.exit(failed)
