#!/usr/bin/env python3
"""Compares the queries of scripts/visits.sql with DuckDB over the data of scripts/gen_visits.sh.

`umbrette check` runs each one in all ways. What is not supported is listed, but only a wrong result is a failure.

usage: check_visits.py <thousands of visits> [path to the umbrette binary]
"""
import os
import subprocess
import sys

from check_random import ROOT, split


def same(a, b):
    a, b = a.replace(" 00:00:00", "").split("|"), b.split("|")  # DuckDB makes timestamps of some dates
    if len(a) != len(b):
        return False
    for x, y in zip(a, b):
        if x == y:
            continue
        try:
            if "." not in x + y and "e" not in x + y or abs(float(x) - float(y)) > 2e-6 + 1e-9 * abs(float(x)):
                return False
        except ValueError:
            return False
    return True


def main():
    data = os.path.join(ROOT, "data", "visits" + sys.argv[1])
    binary = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "build/umbrette")
    names, script = [], ""
    for line in open(os.path.join(ROOT, "scripts/visits.sql")).read().split("\n\n", 1)[1].splitlines():
        if line.startswith("-- "):
            script += f".print #query {len(names)}\n"
            names.append(line[3:])
        else:
            script += line + "\n"
    theirs = subprocess.run(["duckdb", "-no-agent", "-readonly", "-list", "-noheader", "-nullvalue", "NULL", os.path.join(data, "visits.duckdb")], input=script, capture_output=True, text=True)
    ours = subprocess.run([binary, "check", data], input=script, capture_output=True, text=True)
    if theirs.returncode or theirs.stderr:
        sys.exit("DuckDB: " + theirs.stderr)
    want, got = split(theirs.stdout), split(ours.stdout)
    matches, wrong, unsupported = 0, 0, {}
    for i, name in enumerate(names):
        rows = got.get(i)
        if rows is None:
            sys.exit(f"{name}: umbrette ended with {ours.returncode}: {ours.stderr[:500]}")
        if rows and rows[0].startswith("error: ") and "another result" not in rows[0]:
            message = rows[0][7:]
            unsupported.setdefault(message.split(": ", 1)[-1], []).append(name)
        elif len(rows) == len(want[i]) and all(map(same, want[i], rows)):
            matches += 1
        else:
            wrong += 1
            k = next((k for k, (a, b) in enumerate(zip(want[i], rows)) if not same(a, b)), min(len(rows), len(want[i])))
            print(f"WRONG {name}: {len(want[i])} rows in DuckDB, {len(rows)} here, first difference in row {k}:\n  duckdb   {want[i][k:k + 1]}\n  umbrette {rows[k:k + 1]}")
    for message, which in sorted(unsupported.items(), key=lambda x: -len(x[1])):
        print(f"not supported, {len(which)}: {message}\n    " + "; ".join(which))
    print(f"visits{sys.argv[1]}: {matches} of {len(names)} queries match DuckDB, {wrong} do not, {len(names) - matches - wrong} are not supported")
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
