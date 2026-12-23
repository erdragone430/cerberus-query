#!/usr/bin/env bash
# One query with plenty of memory and with very little: the same result.
# Usage: ./demo.sh [SCALE_FACTOR]   (default 0.3, about 90 MiB of Parquet)
set -euo pipefail
cd "$(dirname "$0")"
scale=${1:-0.3}
data=data/tpch-sf$scale
engine=build/release/cerberus
if [[ ! -x $engine ]]; then
  scripts/build_deps.sh release
  cmake --preset release >/dev/null
  cmake --build --preset release -j"$(nproc)"
fi
build/release/tpch_gen "$scale" "$data" >/dev/null
query=$(cat bench/queries/q18.sql)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

echo "$query"
echo
echo "Input: $(du -ch "$data"/{customer,orders,lineitem}.parquet | tail -1 | cut -f1) of Parquet"
for limit in 1GB 8MB; do
  "$engine" --memory-limit $limit --data "$data" "$query" >"$out/$limit.txt" 2>"$out/$limit.stats"
  printf '%-6s limit: %s\n' "$limit" "$(tail -1 "$out/$limit.stats")"
done
cmp "$out/1GB.txt" "$out/8MB.txt"
echo "Same result, byte for byte: $(sha256sum <"$out/8MB.txt" | cut -c1-16)"
