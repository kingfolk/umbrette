#!/usr/bin/env python3
"""Times what happens only once in a process: making the compiler, the first compilation and the first execution.
usage: scripts/bench_cold.py [processes] [path to the umbrette binary] [query]...

Starts the given number of processes for each query, which take turns, and prints P50 and P99 in us. The query runs on
a database with 17 lineitems, so its execution is the cost of calling new code, not of reading data.
"""
import pathlib
import subprocess
import sys

processes = int(sys.argv[1]) if len(sys.argv) > 1 else 300
binary = sys.argv[2] if len(sys.argv) > 2 else pathlib.Path(__file__).resolve().parent.parent / "build/umbrette"
queries = sys.argv[3:] or ["q6", "q1", "q3", "q13", "q8"]
stages = ["make the compiler", "compile", "execute", "sum"]

times = {query: [] for query in queries}
for _ in range(processes):
    for query in queries:
        first = [int(ns) for ns in subprocess.run([binary, "cold", query], check=True, capture_output=True, text=True).stdout.split()]
        times[query].append(first + [sum(first)])

print(f"first times of {processes} processes, P50 / P99 (us)")
print("query" + "".join(f"{stage:>21}" for stage in stages))
for query, rows in times.items():
    line = f"{query:5}"
    for column in zip(*rows):
        ordered = sorted(column)
        line += f"{ordered[len(ordered) // 2] / 1e3:12.1f} /{ordered[int(.99 * (len(ordered) - 1))] / 1e3:7.1f}"
    print(line)
