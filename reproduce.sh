#!/usr/bin/env bash
# Everything the README claims, from nothing: dependencies, build, tests, data,
# benchmarks with every result checked against DuckDB, and the charts.
#
# Usage: ./reproduce.sh [--quick]
#   --quick  little data and few settings, to see that everything works; writes
#            to build/quick and leaves the committed results alone
#
# It checks first that everything it needs is there, and installs nothing itself.
# Benchmarks want a machine that is idle.
set -euo pipefail
cd "$(dirname "$0")"
quick=0
disk_mb=3000
case "${1:-}" in
  "") ;;
  --quick) quick=1 ;;
  *) sed -n '2,9p' "$0"; exit 2 ;;
esac
# Everything that is missing, in one list.
missing=() packages=()
need() { missing+=("$1"); [[ -z ${2:-} ]] || packages+=("$2"); }
at_least() { printf '%s\n%s\n' "$1" "$2" | sort -CV; } # is $1 <= $2?
have() { command -v "$1" >/dev/null; }

[[ $(uname -sm) == "Linux x86_64" ]] && grep -qw avx2 /proc/cpuinfo || need "Linux on x86-64 with AVX2 (this is $(uname -sm))"
cxx=${CXX:-c++}
cxx_found=$("$cxx" -dumpfullversion 2>/dev/null) || true
at_least 13 "${cxx_found:-0}" || need "GCC 13 or newer as $cxx (found: ${cxx_found:-none})" g++
cmake_found=$(cmake --version 2>/dev/null | awk 'NR == 1 {print $3}') || true
at_least 3.28 "${cmake_found:-0}" || need "CMake 3.28 or newer (found: ${cmake_found:-none})" cmake
for tool in make curl git; do have $tool || need "$tool" $tool; done
[[ -n $(ls /etc/ssl/certs 2>/dev/null) ]] || need "CA certificates, for downloads" ca-certificates
uv_wanted=$(sed -n 's/^required-version = ">=\(.*\)"/\1/p' pyproject.toml)
uv_found=$(uv --version 2>/dev/null | cut -d' ' -f2) || true
at_least "$uv_wanted" "${uv_found:-0}" ||
  need "uv $uv_wanted or newer (found: ${uv_found:-none}): curl -LsSf https://astral.sh/uv/install.sh | sh
    or see https://docs.astral.sh/uv/getting-started/installation/ (then open a new shell)"
# What an earlier run left here counts as space.
used=$(du -scm .deps build data .venv 2>/dev/null | awk 'END {print $1}') || true
free=$(df -Pm . | awk 'NR == 2 {print $4}')
((free + used >= disk_mb)) || need "disk space: $((disk_mb - used)) MB in $PWD (free: $free MB)"
if ((${#missing[@]})); then
  echo "reproduce.sh cannot start. Missing:"
  printf '  - %s\n' "${missing[@]}"
  ((${#packages[@]} == 0)) || printf 'On Ubuntu 24.04: sudo apt-get update && sudo apt-get install -y %s\n' "${packages[*]}"
  echo "Or use Docker, which needs none of this; see README.md."
  exit 1
fi >&2

step() { printf '\n== %s\n' "$*"; }

step "Dependencies, build and tests"
scripts/ci.sh release

if ((quick)); then
  results=build/quick/results charts=build/quick/charts
  step "Benchmarks (quick)"
  uv run --locked bench/run.py --quick --data data/tpch-sf0.3 --results "$results"
else
  results=bench/results charts=docs/charts
  step "TPC-H data, scale factor 1"
  build/release/tpch_gen 1 data/tpch-sf1
  step "Benchmarks"
  uv run --locked bench/run.py --data data/tpch-sf1 --results "$results"
fi

step "Charts"
uv run --locked bench/charts.py --results "$results" --out "$charts"
uv run --locked bench/charts.py --results "$results" --table
ls "$charts"

step "Demo"
./demo.sh 0.3
