#!/bin/sh
# Generates TPC-H data with DuckDB and imports the columns that the queries need into data/sf<SF>.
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
# Numbers become the integers that the column store keeps; `import` rejects anything out of bounds. The column
# order is that of src/umb/schema.h.
load() { # table, select list
  duckdb -no-agent -readonly "$db" -c "COPY (SELECT $2 FROM $1) TO '/dev/stdout' (FORMAT csv, HEADER false, DELIMITER '|', USE_TMP_FILE false);" |
    "$bin" import "$1" "$dir"
}
day() { echo "$1 - DATE '1992-01-01'"; }
cents() { echo "($1 * 100)::INTEGER"; }
balance() { echo "($1 * 100)::INTEGER + 100000"; } # above -1000.00

load region "r_regionkey, r_name"
load nation "n_nationkey, n_name, n_regionkey"
load supplier "s_suppkey, s_name, s_address, s_nationkey, s_phone, $(balance s_acctbal), s_comment"
load customer "c_custkey, c_mktsegment, c_name, c_address, c_nationkey, c_phone, $(balance c_acctbal), c_comment"
load part "p_partkey, p_name, p_mfgr, p_brand, p_type, p_size, p_container"
load partsupp "ps_partkey, ps_suppkey, ps_availqty, $(cents ps_supplycost)"
load orders "o_orderkey, o_custkey, $(day o_orderdate), o_shippriority, o_orderstatus, $(cents o_totalprice), o_orderpriority, o_comment"
load lineitem "$(day l_shipdate), $(cents l_discount), l_quantity::INTEGER, $(cents l_extendedprice), $(cents l_tax),
  l_returnflag, l_linestatus, l_orderkey, l_partkey, l_suppkey, $(day l_commitdate), $(day l_receiptdate), l_shipinstruct, l_shipmode"
