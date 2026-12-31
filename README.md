# umbrette

A minimal query compiler in the spirit of [Umbra](https://umbra-db.com): a typed C++ plan becomes a
small SSA expression IR, and the IR becomes AArch64 machine code in about a microsecond. No LLVM, no
MLIR; [AsmJit](https://asmjit.com) is used as the instruction encoder only.

Status: TPC-H Q1 and Q6, with four ways to lower a filter from the same plan and IR.

| Strategy | Lowering | Q6 | Q1 |
|---|---|---|---|
| A, short-circuit | one early exit per predicate | 9.9 ms | 16.3 ms |
| B, merged branch | `cmp` + `ccmp` chain, one branch | 5.3 ms | 16.2 ms |
| B', branchless | the same chain into a mask, rejected rows add zero | 4.3 ms | 16.3 ms |
| C, vector filter | precompiled NEON filters select rows, generated code processes them | 1.2 ms | 17.8 ms |
| C++ `-O2`, fastest scalar loop, for Q1 the same algorithm | | 5.7 ms | 19.3 ms |
| C++ `-O2`, fastest NEON loop | | 1.6 ms | |

SF1, one thread, best of 41 to 101 runs on an Apple M1. Compiling takes about 1 us with a warm context.

## Build and run

Needs an AArch64 machine, CMake 3.25+, a C++23 compiler and DuckDB (for data and reference results).
Developed on Apple Silicon.

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build          # unit and differential tests, no data needed
scripts/gen_tpch.sh 1           # TPC-H SF1 into data/sf1
build/umbrette run q6 data/sf1  # 123141078.2283
scripts/check.sh q1 1           # all parameter sets of a query against DuckDB
build/umbrette bench q1 data/sf1 # compile latency and execution time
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
time goes into the sums, so the selection vector only adds work and C is the slowest of the four.

## Layout

| Path | Role |
|---|---|
| `src/umb/types.h` | `Date`, `Dec<Scale>`: SQL types whose unit and scale are part of the C++ type |
| `src/umb/table.h` | schema with value bounds, checked when a table is loaded; mmap column store |
| `src/umb/codegen.h` | typed plan API (`Scan`, `Val`, `Pred`, `Ref`), `Compiler`, `Pipeline` |
| `src/umb/ir.h` | the IR; value ranges drive folding and decide which sums need overflow checks |
| `src/umb/lower_a64.cpp` | IR to AArch64: fixed registers for columns and sums, a small pool for the rest |
| `src/umb/vector_filter.*` | NEON filter primitives that turn predicates into a selection vector |
| `src/umb/run.cpp` | feeds morsels or selection vectors to generated code |
| `src/umb/abi.h` | the one function signature between generated code and the runtime |
| `src/queries/` | the plans and independent C++ versions |
