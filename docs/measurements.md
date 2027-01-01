# Measurements

Reference numbers for the [measurement protocol](../ROADMAP.md#measurement-protocol), to compare later milestones with.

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
