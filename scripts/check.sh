#!/bin/sh
# Compares generated code (all strategies), the C++ reference and DuckDB for every parameter set of the
# TPC-H specification, plus one that matches nothing.
# usage: scripts/check.sh <q1|q3|q6> <scale factor> [path to the umbrette binary]
set -eu
query=${1:?usage: check.sh <q1|q3|q6> <scale factor> [umbrette binary]}
sf=${2:?usage: check.sh <q1|q3|q6> <scale factor> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${3:-$root/build/umbrette}
dir=$root/data/sf$sf
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# One statement per parameter set. Each output line starts with the parameters.
q1() { # last ship date in days since 1992-01-01
  cat <<SQL
SELECT concat_ws('|', $1, l_returnflag, l_linestatus, sum(l_quantity)::BIGINT, sum(l_extendedprice),
  sum(l_extendedprice * (1 - l_discount)), sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)),
  printf('%.6f', avg(l_quantity)), printf('%.6f', avg(l_extendedprice)), printf('%.6f', avg(l_discount)), count(*))
FROM lineitem WHERE l_shipdate <= DATE '1992-01-01' + $1
GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus;
SQL
}
q3() { # segment, date in days since 1992-01-01
  cat <<SQL
SELECT concat_ws('|', '$1', $2, l_orderkey, revenue, o_orderdate, o_shippriority) FROM (
  SELECT l_orderkey, sum(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority
  FROM customer, orders, lineitem
  WHERE c_mktsegment = '$1' AND c_custkey = o_custkey AND l_orderkey = o_orderkey
    AND o_orderdate < DATE '1992-01-01' + $2 AND l_shipdate > DATE '1992-01-01' + $2
  GROUP BY l_orderkey, o_orderdate, o_shippriority
  ORDER BY revenue DESC, o_orderdate, l_orderkey LIMIT 10) ORDER BY revenue DESC, o_orderdate, l_orderkey;
SQL
}
q6() { # year, lowest discount in percent, quantity
  cat <<SQL
SELECT concat_ws('|', DATE '$1-01-01' - DATE '1992-01-01', $2, $3, coalesce(sum(l_extendedprice * l_discount)::VARCHAR, 'NULL'))
FROM lineitem WHERE l_shipdate >= DATE '$1-01-01' AND l_shipdate < DATE '$(($1 + 1))-01-01'
  AND l_discount BETWEEN 0.0$2 AND $(printf '0.%02d' $(($2 + 2))) AND l_quantity < $3;
SQL
}
case $query in
q1)
  delta=60
  while [ $delta -le 120 ]; do q1 $((2526 - delta)); delta=$((delta + 1)); done
  q1 0
  sets=62
  ;;
q3)
  for segment in AUTOMOBILE BUILDING FURNITURE HOUSEHOLD MACHINERY; do
    day=1155 # 1995-03-01
    while [ $day -le 1185 ]; do q3 $segment $day; day=$((day + 1)); done
  done
  q3 NONE 1169
  sets=156
  ;;
q6)
  for year in 1993 1994 1995 1996 1997; do
    for low in 1 2 3 4 5 6 7 8; do
      for quantity in 24 25; do q6 $year $low $quantity; done
    done
  done
  q6 2005 5 24
  sets=81
  ;;
*) echo "unknown query $query" >&2; exit 2 ;;
esac > "$tmp/query.sql"

duckdb -no-agent -readonly -list -noheader "$dir/tpch.duckdb" < "$tmp/query.sql" > "$tmp/duckdb.txt"
"$bin" sweep "$query" "$dir" > "$tmp/umbrette.txt"
[ -s "$tmp/duckdb.txt" ] || { echo "DuckDB returned nothing" >&2; exit 1; }
diff "$tmp/duckdb.txt" "$tmp/umbrette.txt" > "$tmp/diff.txt" || { head -20 "$tmp/diff.txt"; echo "$query sf$sf: MISMATCH"; exit 1; }
echo "$query sf$sf: $sets parameter sets, $(wc -l < "$tmp/duckdb.txt" | tr -d ' ') result rows match DuckDB"
