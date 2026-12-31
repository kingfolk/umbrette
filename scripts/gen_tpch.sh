#!/bin/sh
# Generates TPC-H data with DuckDB and imports the lineitem columns into data/sf<SF>.
# usage: scripts/gen_tpch.sh <scale factor> [path to the umbrette binary]
set -eu
sf=${1:?usage: gen_tpch.sh <scale factor> [umbrette binary]}
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${2:-$root/build/umbrette}
dir=$root/data/sf$sf
mkdir -p "$dir"
db=$dir/tpch.duckdb
if [ ! -f "$db" ]; then
  rm -f "$db.tmp"
  duckdb -no-agent "$db.tmp" -c "SET memory_limit='6GB'; INSTALL tpch; LOAD tpch; CALL dbgen(sf=$sf);" > /dev/null
  mv "$db.tmp" "$db"
fi
# Every value becomes the integer that the column store keeps; `import` rejects anything out of bounds.
duckdb -no-agent -readonly "$db" -c "COPY (
  SELECT l_shipdate - DATE '1992-01-01', (l_discount * 100)::INTEGER, l_quantity::INTEGER, (l_extendedprice * 100)::INTEGER,
         (l_tax * 100)::INTEGER, ascii(l_returnflag), ascii(l_linestatus)
  FROM lineitem) TO '/dev/stdout' (FORMAT csv, HEADER false, USE_TMP_FILE false);" | "$bin" import "$dir"
