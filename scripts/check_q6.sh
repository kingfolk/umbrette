#!/bin/sh
# Compares Q6 between generated code, the C++ reference and DuckDB for all 80 parameter sets of the
# TPC-H specification and one that matches nothing.
# usage: scripts/check_q6.sh <scale factor> [path to the umbrette binary]
set -eu
sf=${1:?usage: check_q6.sh <scale factor> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${2:-$root/build/umbrette}
dir=$root/data/sf$sf
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

query() { # year, lowest discount in percent, quantity
  printf "SELECT DATE '%s-01-01' - DATE '1992-01-01', %s, %s, coalesce(sum(l_extendedprice * l_discount)::VARCHAR, 'NULL'), count(*) FROM lineitem WHERE l_shipdate >= DATE '%s-01-01' AND l_shipdate < DATE '%s-01-01' AND l_discount BETWEEN 0.%02d AND 0.%02d AND l_quantity < %s;\n" \
    "$1" "$2" "$3" "$1" "$(($1 + 1))" "$2" "$(($2 + 2))" "$3"
}
for year in 1993 1994 1995 1996 1997; do
  for low in 1 2 3 4 5 6 7 8; do
    for quantity in 24 25; do query $year $low $quantity; done
  done
done > "$tmp/q6.sql"
query 2005 5 24 >> "$tmp/q6.sql"

duckdb -no-agent -readonly -csv -noheader "$dir/tpch.duckdb" < "$tmp/q6.sql" > "$tmp/duckdb.csv"
"$bin" sweep "$dir" > "$tmp/umbrette.csv"
[ "$(wc -l < "$tmp/duckdb.csv")" -eq 81 ] || { echo "DuckDB returned an unexpected number of rows" >&2; exit 1; }
diff "$tmp/duckdb.csv" "$tmp/umbrette.csv" && echo "sf$sf: 81 of 81 parameter sets match DuckDB"
