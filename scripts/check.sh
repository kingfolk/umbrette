#!/bin/sh
# Compares generated code with DuckDB for every parameter set of a query. All strategies, with one and with
# several workers, have to agree, and so does the C++ version of q1, q3 and q6.
# usage: scripts/check.sh <query> <scale factor> [path to the umbrette binary]
set -eu
query=${1:?usage: check.sh <query> <scale factor> [umbrette binary]}
sf=${2:?usage: check.sh <query> <scale factor> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${3:-$root/build/umbrette}
dir=$root/data/sf$sf
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

"$bin" sql "$query" > "$tmp/query.sql" # one statement per parameter set, each after a line with its number
duckdb -no-agent -readonly -list -noheader "$dir/tpch.duckdb" < "$tmp/query.sql" > "$tmp/duckdb.txt"
"$bin" sweep "$query" "$dir" > "$tmp/umbrette.txt"
sets=$(grep -c '^set [0-9]*$' "$tmp/umbrette.txt")
rows=$(($(wc -l < "$tmp/umbrette.txt") - sets))
[ "$rows" -gt 0 ] || { echo "$query sf$sf: no result has any rows" >&2; exit 1; }
diff "$tmp/duckdb.txt" "$tmp/umbrette.txt" > "$tmp/diff.txt" || { head -20 "$tmp/diff.txt"; echo "$query sf$sf: MISMATCH"; exit 1; }
echo "$query sf$sf: $sets parameter sets, $rows result rows match DuckDB"
