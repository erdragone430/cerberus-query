#!/usr/bin/env bash
# The command line tool reports what went wrong by its exit code.
# usage: check_cli.sh <cerberus binary> <data directory>
set -uo pipefail
bad=0
expect() { # exit code, name, then the command
  local want=$1 name=$2 got=0
  shift 2
  "$@" 2>/dev/null || got=$?
  [[ $got == "$want" ]] || { echo "$name: exit code $got, expected $want" >&2; bad=1; }
}
run() { "$engine" --data "$data" "$@"; }
engine=$1 data=$2
query="SELECT n_name FROM nation"
expect 0 "good query" run "$query" >/dev/null
expect 1 "bad query" run "SELECT nothing FROM nation" >/dev/null
expect 3 "out of memory" run --memory-limit 1KB "$query" >/dev/null
expect 1 "output cannot be written" run "$query" >/dev/full
expect 1 "trace cannot be opened" run --trace /nonexistent/trace.csv "$query" >/dev/null
expect 1 "trace cannot be written" run --trace /dev/full "$query" >/dev/null
exit $bad
