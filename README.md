# umbrette

A minimal query compiler in the spirit of [Umbra](https://umbra-db.com): a typed C++ plan becomes a
small SSA expression IR, and the IR becomes AArch64 machine code in about a microsecond. No LLVM, no
MLIR; [AsmJit](https://asmjit.com) is used as the instruction encoder only.

Status: TPC-H Q1, Q3 and Q6, with four ways to lower a filter from the same plan and IR.

| Strategy | Lowering | Q6 | Q1 | Q3 |
|---|---|---|---|---|
| A, short-circuit | one early exit per predicate | 9.9 ms | 16.3 ms | 19.5 ms |
| B, merged branch | `cmp` + `ccmp` chain, one branch | 5.3 ms | 16.2 ms | 19.6 ms |
| B', branchless | the same chain into a mask, rejected rows add zero | 4.3 ms | 16.3 ms | as B |
| C, vector filter | precompiled NEON filters select rows, generated code processes them | 1.2 ms | 17.8 ms | 9.8 ms |
| C++ `-O2`, fastest scalar loop, for Q1 and Q3 the same algorithm | | 5.7 ms | 19.3 ms | 19.3 ms |
| C++ `-O2`, fastest NEON loop | | 1.6 ms | | |

SF1, one thread, best of 31 to 101 runs on an Apple M1. With a warm context, compiling takes about
1 us for Q1 and Q6 and 3 us for the three pipelines of Q3.

## Build and run

Needs an AArch64 machine with LSE atomics (Armv8.1), CMake 3.25+, a C++23 compiler and DuckDB (for data and reference results).
Developed on Apple Silicon.

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build          # unit and differential tests, no data needed
scripts/gen_tpch.sh 1           # TPC-H SF1 into data/sf1
build/umbrette run q6 data/sf1  # 123141078.2283
scripts/check.sh q3 1           # all parameter sets of a query against DuckDB
build/umbrette bench q1 data/sf1 # compile latency and execution time on one thread
build/umbrette scaling q1 data/sf1 # execution time with 1, 2, 4, ... workers
```

To read the generated code:

```sh
build/umbrette dump q6 1 > q6.s && clang -c -x assembler q6.s -o q6.o && otool -tv q6.o
```

## Which strategy when

`build/umbrette selectivity data/sf1` varies how many rows match. Nanoseconds per row on an Apple M1:

One predicate, on the ship date:

| Rows that match | A | B | B' | C |
|---|---|---|---|---|
| 1% | 0.88 | 0.87 | 0.56 | 0.20 |
| 10% | 1.00 | 1.00 | 0.57 | 0.25 |
| 50% | 1.50 | 1.49 | 0.56 | 0.32 |
| 90% | 0.82 | 0.82 | 0.56 | 0.46 |
| 98% | 0.55 | 0.55 | 0.55 | 0.48 |

Three predicates of equal selectivity, the worst case for branch prediction:

| Rows that match | A | B | B' | C |
|---|---|---|---|---|
| 1% | 1.73 | 0.96 | 0.62 | 0.27 |
| 10% | 3.42 | 1.46 | 0.62 | 0.28 |
| 30% | 4.10 | 3.02 | 0.65 | 0.31 |
| 40% | 3.51 | 3.72 | 0.63 | 0.34 |
| 80% | 1.78 | 2.06 | 0.64 | 0.48 |

- C wins everywhere. Its cost grows with the number of rows it selects, but slowly.
- B' costs the same at any selectivity. A and B catch up with it only when nearly every row matches.
- A beats B once more than about a third of the rows pass three predicates; below that B is better.

This holds for Q6, where little happens after the filter. In Q1 98.6% of the rows pass and most of the
time goes into the sums, so the selection vector only adds work and C is the slowest of the four. In Q3
54% of the lineitems pass the date filter, close to the worst case for a branch, and C takes about half
as long as the others.

## Several cores

A pipeline runs on a `WorkerPool`. Every worker calls the same generated code with a state of its own, and
the runtime adds the states up at the end, so generated code needs no locks and does not know about
threads. The exception are sums in the entry of a hash table, which all workers share: those take an atomic
instruction. Median in ms with strategy A for Q1 and C for Q3 and Q6, on the four performance and four
efficiency cores of an M1:

| Workers | Q1 SF1 | Q1 SF10 | Q3 SF1 | Q3 SF10 | Q6 SF1 | Q6 SF10 |
|---|---|---|---|---|---|---|
| 1 | 15.9 | 159.4 | 10.2 | 186.9 | 1.30 | 13.0 |
| 2 | 8.1 | 81.0 | 5.6 | 107.1 | 0.91 | 8.3 |
| 4 | 4.2 | 42.6 | 3.1 | 63.1 | 0.74 | 7.7 |
| 8 | 3.1 | 31.3 | 2.7 | 51.6 | 0.70 | 7.3 |

Q6 stops scaling because of memory: it reads 8 bytes per row, which is 66 GB/s with 8 workers.

Ways to share out the rows, 8 workers, median in ms, all with the same generated code:

| Scheduler | Q1 SF1 | Q1 SF10 | Q3 SF1 | Q3 SF10 | Q6 SF1 | Q6 SF10 |
|---|---|---|---|---|---|---|
| **shrinking blocks from a shared counter** | 3.10 | 31.3 | 2.99 | 50.2 | 0.68 | 7.4 |
| work stealing between ranges | 3.15 | 31.2 | 2.93 | 50.1 | 0.67 | 7.5 |
| fixed blocks, workers wait on a condition variable | 3.17 | 31.6 | 3.17 | 52.2 | 0.80 | 7.9 |
| Grand Central Dispatch | 3.16 | 31.6 | 3.19 | 52.2 | 0.79 | 7.9 |
| a fiber per block, as in LingoDB | 3.22 | 32.0 | 3.13 | 52.2 | 0.81 | 7.9 |
| new threads for every pipeline | 3.24 | 31.8 | 3.39 | 53.1 | 0.88 | 8.0 |
| one equal part per worker | 4.34 | 35.7 | 3.98 | 59.7 | 0.78 | 7.6 |

- Equal parts lose because the efficiency cores finish last.
- Fibers pay off when tasks wait for each other. Generated code never waits, so they only add switches.
- Shrinking blocks and work stealing tie. The former needs one atomic counter, so that is what we use.

## Joins

Q3 has three pipelines: customer fills a hash table, orders probes it and fills a second one, and
lineitem probes that and adds the revenue directly to the order's entry. Generated code never calls the
runtime. It appends entries to an array that is reserved for the largest possible number of rows, and the
runtime links them into the hash table when the pipeline is done. A row without a partner goes to the
next iteration, just like a row that fails a filter, so the IR still needs no control flow.

Join keys must be unique on the build side; the runtime rejects duplicates.

With several workers, each appends to an array of its own. The top bits of the hash divide the directory
into 64 partitions, and one worker links all entries of a partition. Linking with compare-and-swap instead
takes twice as long on one thread, and with all eight cores it was slower than with four, because the
performance and the efficiency cores have separate L2 caches and take the directory's cache lines from
each other.

The memory of the last eight arrays and directories is kept for the next query. New pages are slow to touch
first, and eight workers are no faster at it than one. Q3 at SF10 uses 100 MB in total.

## Layout

| Path | Role |
|---|---|
| `src/umb/types.h` | `Date`, `Dec<Scale>`: SQL types whose unit and scale are part of the C++ type |
| `src/umb/table.h` | schema with value bounds, checked when a table is loaded; mmap column store |
| `src/umb/codegen.h` | typed plan API (`Scan`, `Val`, `Pred`, `Ref`), `Compiler`, `Pipeline` |
| `src/umb/ir.h` | the IR; value ranges drive folding and decide which sums need overflow checks |
| `src/umb/lower_a64.cpp` | IR to AArch64: fixed registers for columns and sums, a small pool for the rest |
| `src/umb/vector_filter.*` | NEON filter primitives that turn predicates into a selection vector |
| `src/umb/hash_table.*` | hash table for joins: chained entries, Bloom tags in the directory |
| `src/umb/run.cpp` | feeds morsels or selection vectors to generated code, one state per worker |
| `src/umb/worker_pool.*` | threads that share the work of a loop |
| `src/umb/abi.h` | the one function signature between generated code and the runtime |
| `src/queries/` | the plans and independent C++ versions |
