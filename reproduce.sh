#!/usr/bin/env bash
# Everything the README claims, from nothing: dependencies, build, tests, data,
# benchmarks with every result checked against DuckDB, and the charts.
#
# Usage: ./reproduce.sh [--quick]
#   --quick  little data and few settings, to see that everything works; writes
#            to build/quick and leaves the committed results alone
#
# Needs Linux on x86-64 with AVX2, GCC 13, CMake 3.28, Python 3 and about 6 GB
# of disk; the Dockerfile has them all. Benchmarks want a machine that is idle.
set -euo pipefail
cd "$(dirname "$0")"
quick=0
case "${1:-}" in
  "") ;;
  --quick) quick=1 ;;
  *) sed -n '2,11p' "$0"; exit 2 ;;
esac
step() { printf '\n== %s\n' "$*"; }

step "Dependencies, build and tests"
scripts/ci.sh release

step "Python environment for the benchmark scripts"
# An environment that another tool made may lack pip; this adds it.
.venv/bin/python -m pip --version >/dev/null 2>&1 || python3 -m venv .venv
.venv/bin/python -m pip install --quiet --require-hashes -r bench/requirements.txt

if ((quick)); then
  results=build/quick/results charts=build/quick/charts
  step "Benchmarks (quick)"
  .venv/bin/python bench/run.py --quick --data data/tpch-sf0.3 --results "$results"
else
  results=bench/results charts=docs/charts
  step "TPC-H data, scale factor 1"
  build/release/tpch_gen 1 data/tpch-sf1
  step "Benchmarks"
  .venv/bin/python bench/run.py --data data/tpch-sf1 --results "$results"
fi

step "Charts"
.venv/bin/python bench/charts.py --results "$results" --out "$charts"
.venv/bin/python bench/charts.py --results "$results" --table
ls "$charts"

step "Demo"
./demo.sh 0.3
