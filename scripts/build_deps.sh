#!/usr/bin/env bash
# Downloads and builds the pinned dependencies into .deps/.
# Usage: scripts/build_deps.sh [release|tsan]   (JOBS=n limits parallelism)
#   release  Arrow without sanitizers, used by every preset except tsan
#   tsan     the same Arrow instrumented with ThreadSanitizer, so races are not
#            reported falsely in code TSan cannot see
set -euo pipefail
variant=${1:-release}
root=$(cd "$(dirname "$0")/.." && pwd)
deps=$root/.deps
jobs=${JOBS:-$(nproc)}
mkdir -p "$deps/dl"

fetch() { # url file sha256
  local f=$deps/dl/$2
  if ! echo "$3  $f" | sha256sum -c --status 2>/dev/null; then
    curl -sfL --retry 3 -o "$f.tmp.$$" "$1"
    echo "$3  $f.tmp.$$" | sha256sum -c --quiet
    mv "$f.tmp.$$" "$f"
  fi
}

ARROW=26.0.1 DUCKDB=2.0.1 PG_QUERY=17-6.2.5 DOCTEST=2.5.3

prefix=$deps/$variant
stamp=$prefix/.done-arrow$ARROW-duckdb$DUCKDB-pg$PG_QUERY-doctest$DOCTEST
[[ -f $stamp ]] && { echo "deps ($variant) up to date"; exit 0; }
work=$deps/build-$variant
echo "building the dependencies ($variant), mostly Arrow, once; this takes several minutes (log: $work/arrow.log)"
rm -rf "$prefix" "$work"
mkdir -p "$prefix/include" "$prefix/lib" "$work"

fetch "https://archive.apache.org/dist/arrow/arrow-$ARROW/apache-arrow-$ARROW.tar.gz" arrow.tar.gz \
  1dd1b6701d9de58a4ed82b107539682f46ef6b9e22747e18e03204125c05a987
fetch "https://github.com/duckdb/duckdb/releases/download/v$DUCKDB/duckdb-shared-libs-linux-amd64.tar.gz" duckdb.tar.gz \
  e25502612fed533a243b61f23a2a574daad030e7e88906222a5f0ab30d06769e
fetch "https://github.com/pganalyze/libpg_query/archive/refs/tags/$PG_QUERY.tar.gz" pg_query.tar.gz \
  344ee7a39d3fa4eb5e8cdff8aa7db514a30883423c65731c9ce04b2b7089abb6
fetch "https://raw.githubusercontent.com/doctest/doctest/v$DOCTEST/doctest/doctest.h" doctest.h \
  cfd518a3ef90f67e1f3ba514df23fb3627437de1a2feeba78cf5062a40021421

san=""
[[ $variant == tsan ]] && san="-fsanitize=thread -g1"

cp "$deps/dl/doctest.h" "$prefix/include/"

mkdir "$work/duckdb"
tar xzf "$deps/dl/duckdb.tar.gz" -C "$work/duckdb"
find "$work/duckdb" -name duckdb.h -exec cp {} "$prefix/include/" \;
find "$work/duckdb" -name 'libduckdb.so*' -exec cp -P {} "$prefix/lib/" \;

tar xzf "$deps/dl/pg_query.tar.gz" -C "$work"
make -C "$work/libpg_query-$PG_QUERY" -j"$jobs" build CFLAGS="-w $san" >"$work/pg_query.log" 2>&1 ||
  { tail -30 "$work/pg_query.log"; exit 1; }
cp "$work/libpg_query-$PG_QUERY/libpg_query.a" "$prefix/lib/"
cp "$work/libpg_query-$PG_QUERY"/{pg_query,postgres_deparse}.h "$prefix/include/"
cp "$work/libpg_query-$PG_QUERY/protobuf/pg_query.pb-c.h" "$prefix/include/"
cp -r "$work/libpg_query-$PG_QUERY/vendor/protobuf-c" "$prefix/include/"

# Only what a flat Parquet reader and writer need. Arrow pins its own bundled
# Thrift, Snappy and Zstd by checksum.
tar xzf "$deps/dl/arrow.tar.gz" -C "$work"
cmake -S "$work/apache-arrow-$ARROW/cpp" -B "$work/arrow" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_CXX_FLAGS="$san" -DCMAKE_C_FLAGS="$san" \
  -DARROW_BUILD_SHARED=OFF -DARROW_BUILD_STATIC=ON -DARROW_DEPENDENCY_SOURCE=BUNDLED \
  -DARROW_PARQUET=ON -DARROW_WITH_SNAPPY=ON -DARROW_WITH_ZSTD=ON \
  -DARROW_MIMALLOC=OFF -DARROW_JEMALLOC=OFF -DARROW_SIMD_LEVEL=AVX2 \
  -DPARQUET_BUILD_EXECUTABLES=OFF >"$work/arrow.log" 2>&1 || { tail -40 "$work/arrow.log"; exit 1; }
cmake --build "$work/arrow" -j"$jobs" --target install >>"$work/arrow.log" 2>&1 || { tail -40 "$work/arrow.log"; exit 1; }

touch "$stamp"
rm -rf "$work"
echo "deps ($variant) installed in $prefix"
