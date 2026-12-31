#!/usr/bin/env python3
"""Times DuckDB on the queries of `umbrette tpch`: the same data, the same parameters.
usage: scripts/bench_duckdb.py <scale factor> <threads> [runs] [path to the umbrette binary]

Prints the median in ms from DuckDB's own profile, which leaves out the start of the process and the output.
Two runs before the measurement bring the data into DuckDB's buffers.
"""
import json
import pathlib
import statistics
import subprocess
import sys
import tempfile

if len(sys.argv) < 3:
    sys.exit(__doc__)
root = pathlib.Path(__file__).resolve().parent.parent
scale, threads = sys.argv[1], int(sys.argv[2])
runs = int(sys.argv[3]) if len(sys.argv) > 3 else 7
binary = sys.argv[4] if len(sys.argv) > 4 else root / "build/umbrette"

with tempfile.TemporaryDirectory() as tmp:
    script = f"SET threads={threads};\n.output {tmp}/rows\n"
    for number in range(1, 23):
        sql = subprocess.run([binary, "sql", f"q{number}"], check=True, capture_output=True, text=True).stdout
        query = sql.split(".print set 1\n")[0].removeprefix(".print set 0\n")
        script += query * 2 + "SET enable_profiling='json';\n"
        for run in range(runs):
            script += f"SET profiling_output='{tmp}/q{number}_{run}.json';\n{query}"
        script += "SET enable_profiling='no_output';\nPRAGMA disable_profiling;\n"
    subprocess.run(["duckdb", "-no-agent", "-bail", "-readonly", root / f"data/sf{scale}/tpch.duckdb"],
                   input=script, check=True, text=True)
    print(f"DuckDB, scale factor {scale}, {threads} threads, median of {runs} runs (ms)")
    for number in range(1, 23):
        profiles = [json.loads(pathlib.Path(f"{tmp}/q{number}_{run}.json").read_text()) for run in range(runs)]
        print(f"q{number:<3} {statistics.median(p['query']['total_time'] for p in profiles) * 1e3:9.2f}")
