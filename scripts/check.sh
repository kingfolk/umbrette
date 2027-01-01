#!/bin/sh
# Compares generated code with DuckDB for every parameter set of a query. All strategies, with one and with
# several workers, have to agree, and so does the C++ version of q1, q3 and q6. Then the same for the query in
# SQL, which also has to have the same result if the planner joins and groups in other ways.
# usage: scripts/check.sh <query> <scale factor> [path to the umbrette binary]
set -eu
query=${1:?usage: check.sh <query> <scale factor> [umbrette binary]}
sf=${2:?usage: check.sh <query> <scale factor> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${3:-$root/build/umbrette}
dir=$root/data/sf$sf
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

compare() { # <file> <what>: the file has the same lines as the result of DuckDB
  diff "$tmp/duckdb.txt" "$1" > "$tmp/diff.txt" || { head -20 "$tmp/diff.txt"; echo "$query sf$sf: MISMATCH $2"; exit 1; }
}

"$bin" sql "$query" > "$tmp/query.sql" # one statement per parameter set, each after a line with its number
duckdb -no-agent -readonly -list -noheader "$dir/tpch.duckdb" < "$tmp/query.sql" > "$tmp/duckdb.txt"
"$bin" sweep "$query" "$dir" > "$tmp/umbrette.txt"
sets=$(grep -c '^set [0-9]*$' "$tmp/umbrette.txt")
rows=$(($(wc -l < "$tmp/umbrette.txt") - sets))
[ "$rows" -gt 0 ] || { echo "$query sf$sf: no result has any rows" >&2; exit 1; }
nulls() { # zero divided by zero is null in plans that are data
  sed 's/nan$/NULL/' "$tmp/duckdb.txt" > "$tmp/nulls.txt" && mv "$tmp/nulls.txt" "$tmp/duckdb.txt"
}
case $query in *-plan) nulls ;; esac
compare "$tmp/umbrette.txt" "of the handwritten plan"

case $query in
*-*) also= ;; # another version of a query that has been compared already
*)
  # `check` prints doubles and nulls as the printf and coalesce around them do.
  "$root/scripts/plain_sql.sh" < "$tmp/query.sql" | "$bin" check "$dir" > "$tmp/sql.txt" || { grep -m 3 error "$tmp/sql.txt"; echo "$query sf$sf: SQL FAILED"; exit 1; }
  nulls
  compare "$tmp/sql.txt" "of the query in SQL"
  also=", also from SQL" ;;
esac
echo "$query sf$sf: $sets parameter sets, $rows result rows match DuckDB$also"
