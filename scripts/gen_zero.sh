#!/bin/sh
# Makes data/sf<SF>-zero from data/sf<SF>: the same rows, but hardly any lineitem has a price. In even years nobody
# has any revenue, in odd years a few orders do. A group whose sum is zero still is a group, and this is where
# `scripts/check.sh <query> <SF>-zero` finds out whether a query knows that.
# usage: scripts/gen_zero.sh <scale factor> [path to the umbrette binary]
set -eu
sf=${1:?usage: gen_zero.sh <scale factor> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
from=$root/data/sf$sf/tpch.duckdb
dir=$root/data/sf$sf-zero
[ -f "$from" ] || { echo "$from is missing, run scripts/gen_tpch.sh $sf first" >&2; exit 1; }
if [ ! -f "$dir/tpch.duckdb" ]; then
  mkdir -p "$dir"
  rm -f "$dir/tpch.duckdb.tmp"
  cp "$from" "$dir/tpch.duckdb.tmp"
  duckdb -no-agent "$dir/tpch.duckdb.tmp" -c "UPDATE lineitem SET l_extendedprice = 0
    WHERE l_orderkey % 100 <> 1 OR year(l_shipdate) % 2 = 0;" > /dev/null
  mv "$dir/tpch.duckdb.tmp" "$dir/tpch.duckdb"
fi
"$root/scripts/gen_tpch.sh" "$sf-zero" ${2:+"$2"}
