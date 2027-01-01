#!/usr/bin/env python3
"""Times the 22 queries of TPC-H from SQL text to code and from code to result, next to the handwritten plans.

usage: bench_sql.py <scale factor> [runs] [path to the umbrette binary]
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main():
    sf, runs = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else "11"
    binary = sys.argv[3] if len(sys.argv) > 3 else os.path.join(ROOT, "build/umbrette")
    data = os.path.join(ROOT, "data", "sf" + sf)
    print("| Query | Parse | Bind | Plan | Compile | SQL to code, P50 | P99 | SQL, 1 worker (ms) | Handwritten | SQL, all workers (ms) | Handwritten |")
    print("|---|" + "---:|" * 10)
    for n in range(1, 23):
        text = subprocess.run([binary, "sql", f"q{n}"], check=True, capture_output=True, text=True).stdout
        first = text.split(".print")[1].split("\n", 1)[1]
        plain = subprocess.run([os.path.join(ROOT, "scripts/plain_sql.sh")], input=first, check=True, capture_output=True, text=True).stdout
        times = subprocess.run([binary, "times", data, runs], input=plain, check=True, capture_output=True, text=True).stdout.split("\n")[1].split()
        # Q11 has a fixed fraction, so from SF10 on no row passes and there is nothing to time.
        hand = subprocess.run([binary, "bench", f"q{n}", data, runs], check=n != 11, capture_output=True, text=True).stdout
        medians = [f"{float(m):.2f}" for m in re.findall(r"JIT C, vector filter +\d+ +[\d.]+ +([\d.]+)", hand)] or ["", ""]
        *steps, one, many, _ = times
        print(f"| Q{n} | {' | '.join(steps)} | {one} | {medians[0]} | {many} | {medians[1]} |", flush=True)


main()
