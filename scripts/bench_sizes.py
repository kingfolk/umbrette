#!/usr/bin/env python3
"""Queries that grow in one direction: how long does it take to compile them, and how much memory do they need?

usage: scripts/bench_sizes.py [path to the umbrette binary]

Prints a table in Markdown: P50 from SQL to code in us, and the most memory for tables and rows while running, in MB. The
data is random and small, and lies in a temporary directory.
"""
import random
import subprocess
import sys
import tempfile
from pathlib import Path

COLUMNS, TABLES = 200, 20
SIZES = [1, 4, 8, 16, 20, 32, 64, 128, 200]


def listed(n, item, separator=", "):
    return separator.join(item(i) for i in range(n))


# Of each: what there are n of, how many there can be, and the query.
SHAPES = [
    ("columns selected", COLUMNS, lambda n: f"select {listed(n, 'c{}'.format)} from w where k < 1000"),
    ("predicates", COLUMNS, lambda n: f"select count(*) from w where {listed(n, 'c{} >= 0'.format, ' and ')}"),
    ("sums", COLUMNS, lambda n: f"select {listed(n, 'sum(c{})'.format)} from w"),
    ("sums by a key with 50 values", COLUMNS, lambda n: f"select g, {listed(n, 'sum(c{})'.format)} from w group by g"),
    ("sums by a unique key", COLUMNS, lambda n: f"select k, {listed(n, 'sum(c{})'.format)} from w group by k"),
    ("joins with one table each", TABLES, lambda n: f"select count(*), {listed(n, 'sum(v{})'.format)} from w, {listed(n, 't{}'.format)} where {listed(n, lambda i: f'j{i} = k{i}', ' and ')}"),
    ("joins in a chain", TABLES - 1, lambda n: f"select count(*), sum(v{n}) from {listed(n + 1, 't{}'.format)} where {listed(n, lambda i: f'n{i} = k{i + 1}', ' and ')}"),
]


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else str(Path(__file__).resolve().parent.parent / "build/umbrette")
    rng = random.Random(5)
    with tempfile.TemporaryDirectory() as data:
        def create(definition, rows):
            subprocess.run([binary, "create", data, f"create table {definition}"], input=rows, text=True, check=True, stdout=subprocess.DEVNULL)

        names = [f"c{i}" for i in range(COLUMNS)]
        small = [f"j{i}" for i in range(TABLES)]
        rows = ""
        for k in range(20_000):
            values = ["" if i % 4 == 0 and rng.random() < .2 else str(rng.randrange(10 ** (1 + i % 9))) for i in range(COLUMNS)]
            rows += ",".join([str(k), str(rng.randrange(50)), *(str(rng.randrange(50)) for _ in small), *values]) + "\n"
        create(f"w (k bigint not null unique, g bigint not null, {', '.join(n + ' bigint not null' for n in small)}, {', '.join(n + ' bigint' for n in names)})", rows)
        for t in range(TABLES):
            create(f"t{t} (k{t} bigint not null unique, n{t} bigint not null, v{t} bigint not null)",
                   "".join(f"{k},{rng.randrange(50)},{rng.randrange(1000)}\n" for k in range(50)))

        print("| n " + "".join(f"| {name} " for name, _, _ in SHAPES) + "|\n|---:" + "|---:" * len(SHAPES) + "|")
        for n in SIZES:
            cells = []
            for _, most, query in SHAPES:
                if n > most:
                    cells.append("")
                    continue
                out = subprocess.run([binary, "times", data, "1"], input=query(n) + ";", text=True, check=True, capture_output=True).stdout
                fields = out.split("\n")[1].split()
                cells.append(f"{float(fields[4]):.1f} us, {fields[-1]} MB")
            print(f"| {n} | " + " | ".join(cells) + " |", flush=True)


main()
