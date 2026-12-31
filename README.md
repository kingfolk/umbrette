# umbrette

A minimal query compiler in the spirit of [Umbra](https://umbra-db.com): a typed C++ plan becomes a
small SSA expression IR, and the IR becomes AArch64 machine code in about a microsecond. No LLVM, no
MLIR; [AsmJit](https://asmjit.com) is used as the instruction encoder only.

Status: TPC-H Q6, with four ways to lower its filter from the same plan and IR.

| Strategy | Lowering | Q6, SF1, one thread |
|---|---|---|
| A, short-circuit | one early exit per predicate | 9.9 ms |
| B, merged branch | `cmp` + `ccmp` chain, one branch | 5.3 ms |
| B', branchless | the same chain into a mask, rejected rows add zero | 4.3 ms |
| C, vector filter | precompiled NEON filters select rows, generated code processes them | 1.2 ms |
| C++ `-O2`, fastest scalar loop | | 5.7 ms |
| C++ `-O2`, fastest NEON loop | | 1.6 ms |

Best of 101 runs on an Apple M1. Compiling takes about 1 us with a warm context.

## Build and run

Needs an AArch64 machine, CMake 3.25+, a C++23 compiler and DuckDB (for data and reference results).
Developed on Apple Silicon.

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build          # unit and differential tests, no data needed
scripts/gen_tpch.sh 1           # TPC-H SF1 into data/sf1
build/umbrette q6 data/sf1      # 123141078.2283
scripts/check_q6.sh 1           # 81 parameter sets against DuckDB
build/umbrette bench data/sf1   # compile latency and execution time
```

To read the generated code:

```sh
build/umbrette dump 1 > q6.s && clang -c -x assembler q6.s -o q6.o && otool -tv q6.o
```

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
| `src/queries/q6.*` | the Q6 plan and independent C++ versions |
