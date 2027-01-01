# Measurements

Reference numbers for the [measurement protocol](../ROADMAP.md#measurement-protocol), to compare later milestones with.

## M2, 2026-12-31

The same machine as for M0. "Handwritten" is the plan in C++ and "data" the one that is built as `plan::Plan`, such as
`q6-plan`. Q6 becomes the same machine code, byte for byte. In Q1 and Q3 there are as many instructions, in another order.

### Compilation

With a warm compiler in us, strategy C, 40,000 runs. The time to compile begins with a finished plan and ends when the code is
published and the compiled plan has been destroyed again. Nothing is reused.

| Query | Make the plan, P50 / P99 | Compile it, P50 / P99 | Target for P50 | Pipelines | Code (bytes) |
|---|---|---|---|---|---|
| Q6 | 0.21 / 0.25 | 1.50 / 1.62 | 1.5 | 1 | 108 |
| Q1 | 0.38 / 0.42 | 2.33 / 2.54 | 2.5 | 1 | 248 |
| Q3 | 0.42 / 0.46 | 4.17 / 4.50 | 5.0 | 3 | 568 |

Q6 has next to nothing to spare. `build/umbrette bench q6-plan data/sf1` repeats one plan only, and its branches are
predicted better: 1.37 us for Q6, 2.24 for Q1 and 3.96 for Q3. The handwritten plans take 0.88, 1.42 and 3.00 us there.

### Execution

Median in ms, both plans taking turns in one process, with the result. SF1: 41 runs, SF10: 9 runs.

| Query | Strategy | SF1, 1 worker, handwritten | data | SF1, 8 workers, handwritten | data | SF10, 1 worker, handwritten | data | SF10, 8 workers, handwritten | data |
|---|---|---|---|---|---|---|---|---|---|
| Q6 | A | 9.73 | 9.75 | 1.70 | 1.71 | | | | |
| | C | 1.32 | 1.31 | 0.69 | 0.69 | 12.6 | 12.7 | 7.21 | 7.19 |
| Q1 | A | 15.81 | 15.80 | 3.10 | 3.10 | | | | |
| | C | 17.73 | 17.74 | 3.56 | 3.56 | 178.2 | 178.3 | 35.2 | 35.1 |
| Q3 | A | 19.60 | 19.70 | 4.13 | 4.14 | | | | |
| | C | 9.73 | 9.85 | 2.67 | 2.69 | 178.2 | 179.4 | 47.4 | 47.5 |

The largest difference is 1.2%. The limit was 5%.

### What M2 cost the handwritten plans

The instructions of all 22 queries with all strategies are those of M0, apart from offsets. The medians of Q1, Q3, Q5, Q6, Q9,
Q10, Q13, Q15, Q18 and Q21 at SF1 are between 1.8% faster and 3.5% slower than those of M0.

### Correctness

- All 772 parameter sets of the handwritten plans, 302 of those with computed layouts and 302 of those that are data give the
  results of DuckDB 2.0.1, at SF1, at SF0.01 and at SF0.01 with prices of zero. At SF0.01 this was repeated with the
  sanitizers.
- 150 random plans, with every strategy, serial and parallel, give the results of an interpreter that follows the plan row by
  row. They vary filters, projections, joins, keys, aggregates, order and limit.
- The tests were tested: of 48 changes that break the planner or the output step, they find 45. Two make no
  difference: expressions that are too deep are found twice, and the planner makes no schedule that the check would
  refuse. The last one, tables that are not given back early, shows only in the memory: with `q3-plan` at SF1, that of the
  customers goes after 11 ms of 25.

## M1, 2026-12-31

The same machine as for M0. "Struct" is the handwritten plan and "layout" the one that computes its layouts, such as
`q6-layout`. Both become the same machine code, byte for byte, so the times for execution show how exact the
measurement is.

### Execution

Median in ms, both plans taking turns in one process.

| Query | Strategy | SF1, 1 worker, struct | layout | SF1, 8 workers, struct | layout | SF10, 1 worker, struct | layout | SF10, 8 workers, struct | layout |
|---|---|---|---|---|---|---|---|---|---|
| Q6 | A | 9.95 | 9.98 | 1.73 | 1.74 | | | | |
| | C | 1.37 | 1.35 | 0.68 | 0.69 | 13.2 | 13.1 | 7.38 | 7.32 |
| Q1 | A | 15.90 | 15.90 | 3.19 | 3.18 | | | | |
| | C | 17.81 | 17.82 | 3.64 | 3.68 | 178.3 | 178.3 | 35.7 | 35.6 |
| Q3 | A | 20.16 | 20.13 | 4.25 | 4.28 | | | | |
| | C | 10.31 | 10.35 | 2.70 | 2.73 | 187.6 | 186.9 | 50.1 | 49.8 |

### Compilation

With a warm compiler in us, strategy C, 40,000 runs of each plan in turns. This includes making and freezing the layouts.
The plans take turns, so the times are longer than those of `umbrette bench`, which repeats one of them.

| Query | P50, struct | layout | P99, struct | layout |
|---|---|---|---|---|
| Q6 | 1.04 | 1.12 | 1.12 | 1.25 |
| Q1 | 1.62 | 1.83 | 1.79 | 2.04 |
| Q3 | 3.46 | 3.79 | 4.62 | 5.38 |

### What M1 cost the handwritten plans

They run on frames and explicit merges now. Against the state that completes M0, both versions taking turns:

- **Generated code.** The same instructions for all 22 queries and strategies. Only the offsets differ.
- **Execution.** The medians of all queries at SF1, with one and eight workers, are within 5% of the old ones, in both
  directions. Q6 on one thread was 2% slower at first, although its code had not changed: the selection vector is on the
  stack, and a larger stack frame had moved it away from the beginning of a cache line. Now it is aligned, and Q6 is
  as fast as before: 1.35 ms against 1.40 at SF1 and 12.96 against 12.97 at SF10.
- **Warm compilation.** At most 0.08 us more for Q6, Q1, Q3, Q13 and Q8 (P50, best of six processes).

All 772 parameter sets of the handwritten plans and the 302 of the three new ones give the results of DuckDB 2.0.1 at
SF0.01 and SF1, and at SF0.01 with prices of zero. At SF0.01 this was repeated with the sanitizers.

## M0, 2026-12-31

Handwritten plans, first parameter set, Apple M1 with four performance and four efficiency cores, 16 GB, macOS 15.5. Measured on
the state that completes M0, which is based on commit `2d9c1c0`.

### Once per process

P50 / P99 of 300 processes in us, strategy C, from `scripts/bench_cold.py`. The query runs on the tiny database of
`src/queries/tiny.cpp`, where rows pass the filters of every query, so its execution is the cost of calling new code.

| Query | Make the compiler | First compilation | First execution | Sum |
|---|---|---|---|---|
| Q6 | 17.2 / 24.0 | 11.8 / 19.7 | 1.8 / 4.5 | 30.9 / 42.9 |
| Q1 | 17.2 / 25.2 | 13.4 / 20.8 | 9.1 / 12.2 | 40.1 / 51.7 |
| Q3 | 17.2 / 24.2 | 19.0 / 26.7 | 12.4 / 17.0 | 49.3 / 65.0 |
| Q13 | 17.2 / 23.6 | 13.1 / 22.8 | 9.0 / 14.4 | 39.7 / 54.8 |
| Q8 | 17.2 / 20.4 | 30.1 / 38.2 | 14.5 / 18.8 | 62.1 / 77.3 |

On a busy machine, all of these are two to four times as long.

### At SF1

From `build/umbrette bench <query> data/sf1`, one process per query. Mapping includes the check of every value against
the bounds of the schema; the files were in the page cache. The first execution is the first of the process, with one
worker, and has to get memory from the system. Strategy C.

| Query | Map and check (ms) | First execution (ms) | Compile, warm, P50 / P99 (us) | Pipelines | Code (bytes) |
|---|---|---|---|---|---|
| Q6 | 5.0 | 3.46 | 0.92 / 1.00 | 1 | 108 |
| Q1 | 6.8 | 20.3 | 1.46 / 1.58 | 1 | 248 |
| Q3 | 9.9 | 14.3 | 3.00 / 3.38 | 3 | 568 |
| Q13 | 2.5 | 26.0 | 1.79 / 2.00 | 2 | 236 |
| Q8 | 12.6 | 14.1 | 8.79 / 12.50 | 8 | 3567 |

Steady state, minimum / median of 31 runs in ms:

| Query | Strategy | 1 worker | 8 workers |
|---|---|---|---|
| Q6 | A | 9.94 / 9.98 | 1.73 / 1.75 |
| | B | 5.35 / 5.42 | 1.13 / 1.14 |
| | B' | 4.35 / 4.37 | 0.91 / 0.94 |
| | C | 1.13 / 1.25 | 0.68 / 0.70 |
| Q1 | A | 15.88 / 15.91 | 3.07 / 3.13 |
| | B | 15.86 / 15.90 | 3.03 / 3.17 |
| | B' | 15.88 / 15.98 | 3.08 / 3.21 |
| | C | 17.78 / 17.83 | 3.51 / 3.64 |
| Q3 | A | 19.94 / 20.08 | 4.08 / 4.33 |
| | B | 20.00 / 20.16 | 4.06 / 4.19 |
| | C | 10.10 / 10.25 | 2.60 / 2.72 |
| Q13 | C | 20.92 / 20.98 | 3.94 / 4.09 |
| Q8 | A | 12.35 / 12.55 | 2.76 / 2.85 |
| | C | 8.94 / 9.04 | 2.25 / 2.35 |

With joins, B' is the same code as B. Q13 has no filter that the strategies treat differently.

### What M0 cost

Against commit `2d9c1c0`, both versions taking turns on a quiet machine:

- **Generated code.** The instructions of 19 queries are the same with all strategies. Q10, Q14 and Q15 have a few more,
  because they now tell a sum of zero from no sum.
- **Execution.** The medians of all queries at SF1, with one and eight workers, and of Q10, Q14 and Q15 at SF10 are
  within 4% of the old ones, in both directions.
- **Warm compilation.** 0.04 us more for Q6, Q1 and Q3, 0.12 us for Q13 and 0.26 us for Q8 (P50, best of six processes).
- **Cold compilation.** Queries with `year()`, such as Q7 and Q8, built a table of 4096 years when they first compiled.
  Now the C++ compiler does. On a busy machine Q8 went from 372 to 90 us.

Results were compared with DuckDB 2.0.1 for all 772 parameter sets at SF0.01 and SF1, and at SF0.01 with nearly all
prices set to zero (`scripts/gen_zero.sh`), with every strategy, serial and parallel. At SF0.01 the same was done
with the address, undefined behavior and thread sanitizers. Q11 uses the fraction 0.0001 at every scale factor.
