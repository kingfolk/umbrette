# umbrette

[Roadmap](ROADMAP.md) · Dynamic plans, typed state layouts and SQL compilation milestones.

A minimal query compiler in the spirit of [Umbra](https://umbra-db.com): a typed C++ plan becomes a
small SSA expression IR, and the IR becomes AArch64 machine code in about a microsecond per pipeline. No
LLVM, no MLIR; [AsmJit](https://asmjit.com) is used as the instruction encoder only.

Status: all 22 queries of TPC-H, on one or several cores, with four ways to lower a filter from the same
plan and IR. They exist as handwritten plans, which the tables below are about, and [in SQL](#sql), which becomes machine
code in 4 to 42 microseconds.

| Strategy | Lowering | Q6 | Q1 | Q3 |
|---|---|---|---|---|
| A, short-circuit | one early exit per predicate | 9.9 ms | 16.3 ms | 19.5 ms |
| B, merged branch | `cmp` + `ccmp` chain, one branch | 5.3 ms | 16.2 ms | 19.6 ms |
| B', branchless | the same chain into a mask, rejected rows add zero | 4.3 ms | 16.3 ms | as B |
| C, vector filter | precompiled NEON filters select rows, generated code processes them | 1.2 ms | 17.8 ms | 9.8 ms |
| C++ `-O2`, fastest scalar loop, for Q1 and Q3 the same algorithm | | 5.7 ms | 19.3 ms | 19.3 ms |
| C++ `-O2`, fastest NEON loop | | 1.6 ms | | |

SF1, one thread, best of 31 to 101 runs on an Apple M1.

## All of TPC-H

Median in ms on an Apple M1 with 16 GB, next to DuckDB 2.0.1 with the same data and as many threads. All
queries use strategy C, the validation parameters of the specification and a warm context for compiling.

| Query | Pipelines | Compile | SF1, 1 thread | DuckDB | SF1, 8 threads | DuckDB | SF10, 8 threads | DuckDB |
|---|---|---|---|---|---|---|---|---|
| Q1 | 1 | 1.4 us | 17.5 | 94.8 | 3.61 | 21.4 | 35.7 | 190 |
| Q2 | 6 | 7.2 us | 1.23 | 9.33 | 0.41 | 6.70 | 3.76 | 20.6 |
| Q3 | 3 | 2.9 us | 10.1 | 47.6 | 2.80 | 15.6 | 54.2 | 123 |
| Q4 | 2 | 1.8 us | 20.4 | 41.4 | 3.92 | 13.0 | 39.0 | 117 |
| Q5 | 6 | 5.5 us | 7.51 | 52.4 | 1.93 | 16.5 | 18.7 | 125 |
| Q6 | 1 | 0.8 us | 1.32 | 30.6 | 0.72 | 7.01 | 7.20 | 59.9 |
| Q7 | 5 | 5.4 us | 6.13 | 52.0 | 1.92 | 16.8 | 18.7 | 128 |
| Q8 | 8 | 7.8 us | 8.60 | 50.6 | 2.37 | 16.7 | 25.3 | 117 |
| Q9 | 6 | 6.2 us | 14.9 | 180 | 4.42 | 49.8 | 76.6 | 534 |
| Q10 | 4 | 3.4 us | 5.86 | 81.4 | 1.85 | 31.1 | 28.8 | 237 |
| Q11 | 3 | 2.6 us | 0.98 | 9.09 | 0.33 | 4.92 | 3.28 | 21.8 |
| Q12 | 2 | 2.3 us | 4.98 | 59.1 | 1.39 | 15.1 | 14.9 | 132 |
| Q13 | 2 | 1.6 us | 20.9 | 174 | 4.09 | 51.6 | 47.6 | 430 |
| Q14 | 2 | 1.9 us | 1.64 | 40.2 | 0.70 | 14.2 | 7.11 | 115 |
| Q15 | 2 | 1.6 us | 1.38 | 33.9 | 1.11 | 9.60 | 12.5 | 85.4 |
| Q16 | 3 | 4.0 us | 4.72 | 29.7 | 1.68 | 17.1 | 9.58 | 94.8 |
| Q17 | 3 | 2.6 us | 10.1 | 52.9 | 1.99 | 14.8 | 23.1 | 122 |
| Q18 | 3 | 2.4 us | 15.9 | 176 | 3.58 | 37.0 | 35.6 | 390 |
| Q19 | 2 | 3.1 us | 1.65 | 51.7 | 0.77 | 18.3 | 7.93 | 101 |
| Q20 | 6 | 6.0 us | 5.21 | 58.6 | 1.53 | 18.4 | 15.0 | 125 |
| Q21 | 5 | 5.0 us | 23.9 | 121 | 5.67 | 32.6 | 101 | 286 |
| Q22 | 3 | 4.7 us | 2.97 | 28.0 | 0.93 | 19.0 | 7.32 | 64.2 |
| Sum | | | 188 | 1475 | 47.7 | 447 | 593 | 3620 |

umbrette reads columns that are mapped into memory and as narrow as their values, and somebody has written
each plan by hand. DuckDB parses, plans and optimizes SQL, which takes up to 3 ms of its times, and reads its own
compressed file. So the table shows what generated code can do with a good plan, not that one system could
replace the other.
`build/umbrette tpch data/sf1` and `scripts/bench_duckdb.py 1 8` print the columns.

- umbrette is faster on every query: at SF1 by a factor of 2 to 31 with one thread and 3 to 24 with eight, and
  at SF10 by 2 to 16 with eight. The geometric means are 9.3, 10.2 and 6.8.
- Compiling takes 1 to 8 us for a whole query.
- Q15 hardly gains from more than two workers, because like Q6 it is limited by memory.
- Q16 hardly gains from more than four workers: for each row that goes into its hash table, an efficiency core
  needs three times as long as a performance core.

## Build and run

Needs an AArch64 machine with LSE atomics (Armv8.1), CMake 3.25+, a C++23 compiler and DuckDB (for data and reference results).
Developed on Apple Silicon.

```sh
cmake -S . -B build && cmake --build build -j
ctest --test-dir build          # unit and differential tests, no data needed
scripts/gen_tpch.sh 1           # TPC-H SF1 into data/sf1
build/umbrette run q6 data/sf1  # 123141078.2283
build/umbrette query data/sf1 "select count(*) from orders where o_totalprice > 400000"
scripts/check.sh q3 1           # all parameter sets of a query against DuckDB, handwritten and in SQL
scripts/check_random.py 0 100   # random queries over random tables against DuckDB
scripts/bench_sql.py 1          # from SQL to code and to the result, all queries
scripts/bench_sizes.py          # compile time and memory of queries that get larger and larger
build/umbrette tpch data/sf1    # compile and execution times of all queries
build/umbrette bench q1 data/sf1 # compile latency and execution time on one thread
build/umbrette scaling q1 data/sf1 # execution time with 1, 2, 4, ... workers
scripts/bench_cold.py           # first compilation and execution of a process
scripts/gen_zero.sh 0.01        # the same data, but nearly everything is for free
scripts/check.sh q10 0.01-zero  # groups whose sum is zero
scripts/gen_visits.sh 20        # a shop with 20,000 visits: other keys, nulls, long strings and skew, into data/visits20
scripts/check_visits.py 20      # 60 questions about it against DuckDB, and which of them are not supported
build/umbrette values data/visits20 < scripts/visits_values.sql # plans for some values of the parameters, used with others
build/umbrette replace data/visits20 data/visits23 < scripts/visits_values.sql # the same queries while tables are replaced
```

[docs/measurements.md](docs/measurements.md) has the reference measurements.

To read the generated code:

```sh
build/umbrette dump q6 1 > q6.s && clang -c -x assembler q6.s -o q6.o && otool -tv q6.o
```

## SQL

```sh
build/umbrette create data/shop 'create table sales (day date not null, item varchar, price decimal(8, 2))' < sales.csv
build/umbrette query data/shop "select item, sum(price) from sales where day >= date '1995-03-15' group by item"
build/umbrette explain data/shop < query.sql   # the plan, and why it looks like this
```

A catalog holds tables whose schemas are data: a new one needs no C++ compiler. Numbers are stored in as few bytes as
their range needs, strings with few different values as positions in a sorted dictionary, and a column that has
nulls says so. A query binds only the columns that it reads and keeps them until it is done, also if somebody replaces the
table.

The text goes through four steps, all in one arena on the stack:

| Step | Q6 | Q1 | Q3 | slowest | What it does |
|---|---|---|---|---|---|
| Parse | 0.8 us | 2.2 us | 1.6 us | 3.8 us | recursive descent to a syntax tree |
| Bind | 0.8 us | 1.5 us | 2.5 us | 5.6 us | names and types; constants are folded, and every expression knows its range |
| Plan | 0.8 us | 1.8 us | 2.9 us | 22.4 us | order of the joins, where to group and in what |
| Compile | 1.6 us | 2.8 us | 4.2 us | 14.8 us | the plan as data to machine code, as below |

- **Queries**: inner, left, semi and anti joins on equal keys, subqueries in `FROM`, `WHERE`, `IN` and `EXISTS`, also with
  references to the query around them, `WITH`, `GROUP BY`, `HAVING`, `DISTINCT`, `ORDER BY`, `LIMIT`, `CASE`, `LIKE`,
  and the usual aggregates.
- **Functions**: `extract`, `date_trunc` and arithmetic with dates, `substring`, `lower`, `upper` and `length`, `floor`, `ceil` and `round`,
  `greatest`, `least` and `coalesce`. Those of a string are evaluated once for each string in the dictionary.
- **Strings of different dictionaries** can be compared and joined. The query gets a table that says for each string of one
  dictionary where it is in the other one, so the code compares positions.
- **Errors** name the line and the column. What is not supported is an error, too, and never a wrong result.
- **Decimals are exact.** Their scale is part of the type, and a product has the sum of both. Sums have up to 128 bits.
  Other results that do not fit 64 bits end the query. Division always gives a double, and dividing by zero null, where
  DuckDB has an infinite number or nan.

The planner estimates rows and nanoseconds from what the catalog knows: how many rows a table has, the range of each column
and how many different values it has, which columns are unique, and whether neighboring rows have similar values. A sample of 1,024 rows
for each column shows nulls and values that are more common than others. It only counts where chance alone does not explain the difference.
`explain` says what it has chosen and why.

| Choice | Alternatives | What decides |
|---|---|---|
| Order of joins | all without cross products if they come from at most 500 pairs of sets, else those that join neighbors in a line | the cost of filling and probing each table, of mispredicted branches, and of groups that cannot be in the last table. `a = c` is added if `a = b` and `b = c` |
| Table of a join | hashed, or direct with an entry for each possible key | bytes to clear, cache misses, and whether the rows come in the order of the key |
| Groups | an array for each worker; one that all share, with atomic updates; the same with sums of their own for each worker; a hash table | how many combinations of keys are possible, how many rows and groups there are, workers and the memory limit |
| Hash table of groups | each worker looks for the group of a row at once, or divides the rows by their keys first | the latter if there are more groups than a worker finds in its cache, or many with fewer than four rows each, unless the rows come in the order of the key |
| Join and `GROUP BY` of its key | the groups in the entries of the join, as in the handwritten Q3, or one after the other | the key of the join has to decide the group, and no row may have two partners |
| Sums in the entries of a join | in the entry with atomic updates, or in arrays of each worker | arrays, if there are many rows for each entry, or if one key is so common that the workers would wait for each other |
| Minimum, maximum and keys without duplicates in an entry that workers share | write it at once, or read it first and write only what changes | the latter, if a key is so common that the workers would wait for each other |
| `GROUP BY` over an outer join | before or after the join | before, if each group has a single row of the other side |
| Groups of a subquery | all, or only those that somebody looks for, and these before or after the other joins of the subquery | how many rows look for one, how many the subquery reads, and what its joins cost |
| Subqueries with `<>` or `<` | one pass over a table for all that compare the same key, or one for each | one pass |
| A total next to its groups | the sum of the groups, or the same joins again | the groups, if the subquery has the same tables and conditions |
| Filters | vectors that select rows first, or a branch in the loop | vectors, unless nearly all rows stay |
| Conditions between columns | before the first join, or after it | a branch that is hard to predict costs more than a look into a small table |

Two checks stand behind this. `scripts/check.sh` runs the 22 queries with all parameter sets. `scripts/check_random.py`
makes tables with random types, scales, orders of columns and nulls, and random queries over them. Both run each query with
every choice forced the other way, serial and parallel, and compare all results with DuckDB. `build/umbrette choices data/sf1`
times the same alternatives.

With eight workers, 19 of the 22 queries take at most 1.25 times as long as the handwritten plans at SF1, and 7 of them less. Q11
takes 1.9 times as long and Q16 1.4 times. The geometric mean of all queries is 1.08 at SF1 and 1.03 at SF10. From text to code it is 4 to 44 us. All numbers are in [docs/measurements.md](docs/measurements.md).

What is not there: outer joins to both sides or without an equal key, set operations, window functions, `ROLLUP`,
`CUBE` and `GROUPING SETS`, `FILTER`, two different `DISTINCT` aggregates in one query, `stddev` and `median`, `||`, queries without
`FROM`, subqueries in `SELECT` that depend on the query around them, the smallest or largest double, groups by a double,
`lower` and `upper` for letters beyond ASCII, and keys of more than 64 bits in a join or 256 in a group.

### Parameters and reuse

```cpp
sql::QueryCache cache(catalog);                // shared by all threads
auto query = cache.get(compiler, "select count(*) from sales where day >= ? and price < ?");
const std::vector<sql::Argument> values{"1995-03-15", sql::Argument::decimal(999, 2)}; // 9.99
Result r = query->run(values, pool);
```

A parameter is `?` or `$1`, and its type follows from what it is compared with, or from a cast such as `?::date`. The
code reads it from the state of the execution, once before the loop over the rows. So the code never changes, and any number of
threads can run it at once with different values. Filters on a column become vector filters as with a literal: before a
pipeline starts, the value turns into an interval of stored numbers. If that is empty, no row is read.

**The value adapts to the column, not the code to the value.** `price < 9.995` becomes `price < 10.00` if prices have
two digits, a string is looked up in the sorted dictionary of its column, and a number outside of the range of a column becomes the nearest
one that is still outside.

A lookup takes the exact text and the options, and checks what the code relies on:

| Since the code was made | What happens |
|---|---|
| nothing | a hit |
| another table took the place of one, with the same types, encodings, strings and promises (unique, not null), with values inside of the proven ranges and no more rows than the code was proven for | the same code with the new table, unless there are so many strings that comparing them takes longer than compiling |
| anything else, such as a value outside of a range, another string, more rows or a null | the code is made again |

The cache asks for code that also works for a table with half as many rows more, so that tables can grow. Queries that are running keep their code and their tables, also
if the cache drops them. It holds up to 1,000 queries or 16 MiB of code, and drops those that were not used for the longest time.

A plan that is good for some values can take many times as long for others. So a query can have several plans: `cache.get(compiler, text, {.expected = &values})`
estimates from the samples which share of each table passes, and takes the plan that was made for the most similar shares. If these differ by more than a
factor of four, it makes another one, up to 16 for a query. Each of them works for all values, so this only changes how long a query takes.

A hit takes about 0.1 us, or 0.7 with expected values, the same code for other tables 1 to 5, and a miss 7 to 48. If the planner gets expected values, 20 of the 22 queries
are as fast with parameters as with their literals. The numbers are in [docs/measurements.md](docs/measurements.md).

A plan for parameters knows less: the planner guesses how many rows pass, unless it gets values that are `expected`. There are no parameters
for `LIKE`, `LIMIT` and casts of strings yet.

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

A pipeline runs on a `WorkerPool`. Every worker calls the same generated code with a frame of its own, and
the runtime merges the aggregates in the frames at the end, so generated code needs no locks and does not know about
threads. The exception are sums in the entry of a table, which all workers share: those take an atomic
instruction, or an array per worker (see below). Median in ms with strategy A for Q1 and C for Q3 and Q6, on
the four performance and four efficiency cores of an M1:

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

### Many rows for few entries

Q13 counts the orders of each customer and Q15 adds up the revenue of each supplier, 10 and 22 rows per entry.
If all workers add to the same table, the performance and the efficiency cores take its cache lines from each
other, and eight workers are slower than four. So in these two plans `own` takes the place of `at`: each worker
adds to an array of its own, and the runtime adds the arrays to the table at the end. Median in ms:

| Workers | Q13 SF1, shared | own | Q13 SF10, shared | own | Q15 SF1, shared | own | Q15 SF10, shared | own |
|---|---|---|---|---|---|---|---|---|
| 1 | 21.3 | 20.9 | 256 | 212 | 1.52 | 1.37 | 16.5 | 16.0 |
| 2 | 11.6 | 10.8 | 130 | 109 | 1.29 | 1.13 | 12.2 | 12.2 |
| 4 | 6.8 | 5.7 | 68 | 60 | 1.18 | 1.10 | 12.0 | 12.2 |
| 8 | 11.2 | 4.1 | 78 | 48 | 1.58 | 1.10 | 14.8 | 12.5 |

The arrays have to be small. With a copy of the whole table for each worker, 12 MB for Q13 at SF10, four workers
took 33 ms longer, because the copies do not fit the L2 cache together. Therefore an array holds nothing but the sums,
and a count has only one byte there: when it is full, the generated code adds 256 to the shared entry.

The plan has to choose, because the number of rows that arrive is not known before. Q10 and Q11 have less than one
row per entry. There, clearing and adding up the arrays takes longer than the atomic instructions: with eight
workers at SF1, Q10 would take 2.4 ms instead of 1.9 and Q11 0.8 ms instead of 0.3.

### After the last pipeline

C++ code looks for the rows of the result, sorts and prints them. As long as one thread did that, it took 76% of
the time of Q16 with eight workers at SF1, 48% of Q11 and 22% of Q10. Now these steps are loops for all cores too:
`collect`, `sortRows` and `printLines` in `src/queries/common.h`.

Q13 also counts how many customers have the same number of orders. A hash table with an entry per customer for
about 40 groups was slower with eight workers than with one. The number of orders is small, so it now is the index
into an array. Median in ms with eight workers:

| Query | SF1, before | after | SF10, before | after |
|---|---|---|---|---|
| Q10 | 2.25 | 1.85 | 33.4 | 28.8 |
| Q11 | 0.41 | 0.33 | 3.9 | 3.3 |
| Q13 | 4.64 | 4.09 | 58 | 48 |
| Q16 | 3.97 | 1.68 | 15.3 | 9.6 |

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

The memory of the last sixteen arrays and directories is kept for the next query. New pages are slow to touch
first, and eight workers are no faster at it than one. Q3 at SF10 uses 100 MB in total.

## Sums

A sum has 64 bits. The compiler knows the largest value of each column and the number of rows, and where this proves
that a sum fits, it emits no overflow check. The proof takes in everything that changes the same field: several sums
and counts of a pipeline, also if they reach an entry in different ways, and the pipelines that ran before. If it
fails, all of them check, and the query reports an overflow instead of a wrong result. Of the 22 queries only Q21
needs such a check. Each table also remembers how large its sums can be, and a pipeline that was compiled for smaller
ones refuses to run.

A sum of zero is not the same as no sum. So a query has to know which groups exist: most count the rows of a group,
and Q10 sets a flag. For Q15, counting would take a quarter longer on one thread at SF10. There a sum above zero proves that
the supplier is in the result, and only rows without revenue set a flag.

## States, frames and layouts

What a query keeps lies in its state, which one execution owns: tables and final aggregates. Generated code never
sees it. For each pipeline the compiler lays out a frame with no more than that pipeline uses, which is where the
tables are and the worker's share of the aggregates. A worker that gets rows makes its frame, and at the end the runtime
merges the aggregates field by field. In Q1 that is 48 of the 64 bytes of a group, and neighbors go together.

The plans of the 22 queries declare their state and the entries of their tables as C++ structs. That needs a C++
compiler for every new combination of fields. So there is a second way, in which a plan computes the layouts:

```cpp
HashEntryLayout<Key<Orders>> order;                      // 12 bytes: the link of the chain and the key
const auto orderdate = order.field<Date, uint16_t>();    // at 12
const auto revenue = order.aggregate<Sum<Dec<4>>>();     // at 16
const auto orders = program.slots().hashTable(std::move(order));
program.scan(lineitem, [&](auto s) {
  const auto entry = s.update(orders, s[Lineitem::orderkey]);
  entry[revenue] += s[Lineitem::extendedprice] * (1.00_dec - s[Lineitem::discount]);
});
```

Q1, Q3 and Q6 exist in both ways. `q1-layout`, `q3-layout` and `q6-layout` name the second one, and a test makes sure that
IR and machine code are the same, byte for byte. Offsets are constants in the code, so the loop does not get slower,
and computing them takes 0.1 to 0.3 us for each query.

- **Handles know their layout.** A field works only with entries of the layout that made it; anything else does not
  compile, and neither does a layout that could still grow. This is checked when the query is compiled, because only then
  do the layouts exist.
- **Access is part of the type.** `lookup` gives an entry to read, `update` one whose aggregates may change, by
  atomic instructions, and `insert` and `groupBy` one that belongs to the worker. Writing through the wrong one is an
  error of the C++ compiler. An atomic update of an unaligned field is an error of ours.
- **Aggregates have five steps**: initialize, update, merge, finalize and destroy. Update is generated code, the
  others are C++. An execution that ends early still destroys what it has made.

## Plans that are data

The plans above are C++ code: a new query needs a C++ compiler. `plan::Plan` is the same as data, a handful of arrays with
nodes, expressions and columns that refer to each other by number. Whoever fills them decides at run time what to
filter, join and add up. There is a builder for it:

```cpp
plan::Plan plan;
plan::Builder b(plan);
const auto order = b.scan<Orders>();
const auto orders = b.hashBuild(b.filter(order, {order[Orders::orderdate] < date(1995, 3, 15)}), order[Orders::orderkey]);

const auto lineitem = b.scan<Lineitem>();
const auto sales = b.groupJoin(lineitem, orders, lineitem[Lineitem::orderkey]);
const auto revenue = b.sum(sales, lineitem[Lineitem::extendedprice] * (1.00_dec - lineitem[Lineitem::discount]));
const auto orderdate = b.fromEntry(sales, b.computed(orders, order[Orders::orderdate]));
b.output(b.topK(sales, 10, {{.column = revenue, .descending = true}}), {orderdate, revenue});

const plan::CompiledPlan compiled(compiler, plan, tableData(tables), Strategy::VectorFilter);
const Result result = compiled.run(pool); // columns with types, in batches
```

`q1-plan`, `q3-plan`, `q6-plan`, `q8-plan`, `q13-plan`, `q16-plan` and `q21-plan` are written like this. They have no state struct, no
code of their own that is called while compiling, and none that makes the result. The machine code of the first three has as many
instructions as that of the handwritten plans, and for Q6 it is the same, byte for byte.

- **Only what is needed.** A column that nobody uses is neither read nor stored nor computed. Equal expressions are one
  expression, and an average shares the sum and the count of its group.
- **Pipelines come from the plan.** A hash build, an aggregate and a group join end one. The compiler sorts them by what
  they need and then checks the schedule by itself: every table is filled before it is used, nobody reads one that
  changes, and nobody needs one that was given back. They run one after the other, each on all workers.
- **Plans can be wrong.** Cycles, keys of another table, columns that are not available where they are used and types that
  do not fit are `ir::CompileError`s that name the node, before there is any code.
- **Nothing refers to the plan.** It can go as soon as it is compiled. What only the compiler needs lies on the stack.
- **Formatting comes last.** The result has batches of raw values and the type of each column; the command line prints
  them.

Compiling takes 1.5 us for Q6, 2.4 for Q1, 2.6 for Q13, 3.7 for Q3 and 10.9 for Q8, which is 0.5 to 4 us more than for the
handwritten plans. Putting the plan together adds 0.2 to 0.9 us.

A plan also says where its tables are. A hash build can be *direct*: an array with an entry for each key, as in the dense tables
below. One field of an entry that is never zero tells whether there is a row, and if there is none, the entry gets a byte for it.
The size comes from the range of the key, or is measured when the pipeline begins: from the largest count that an
earlier pipeline has found, as in Q13, or the largest value in a column. Groups can lie in an array for each worker, in one that all
workers share and update with atomic instructions, or in a hash table. Joins can look things up in such groups without
another table.

The SQL front end uses more of these plans than the three queries do: joins with several matches or none, nulls, groups in
hash tables, rows that one pipeline leaves for the next one, and arithmetic with a sign. Where a join can pass on several
matches, the generated code has an inner loop. Rows and groups of unknown number go into a row store, whose chunks grow:
when one is full, the code calls the runtime, which it never does otherwise.

## The other queries

Each query is one file in `src/queries/`: its pipelines, a few lines of C++ that sort and print the result, its
parameter sets, and the same in SQL. `scripts/check.sh` compares them with DuckDB, 772 parameter sets in
all. (Q11 has a constant that should shrink with the scale factor. It does not here, as in DuckDB's version, so
at SF10 the result is empty.) A handful of operators is enough for all of them:

- **Dense tables.** The keys of TPC-H are numbers without large gaps, so most joins, and every GROUP BY such a
  key, use an array with an entry for each key instead of a hash table. All entries start as zero, which
  stands for "no partner". A row whose key lies beyond the end goes to the next iteration.
- **Marks and optional fields.** `EXISTS` sets a flag in an entry, and `NOT EXISTS` skips rows that find one. A
  `Maybe<L>` field holds nothing or a value, so one lookup answers both whether there is a partner and what
  its nation is.
- **Merged entries.** If the type of an entry says how to merge two of them, its hash table accepts several
  entries with the same key. That is a `GROUP BY` or a `DISTINCT` over keys of up to 64 bits.
- **Minimum and maximum** in a shared entry, with one atomic instruction each. Q21 needs no more than these: an
  order has another supplier if the smallest and the largest supplier key differ.
- **Names from a fixed list**, such as nations and part types, are stored as their position in the sorted
  list. `LIKE`, `IN` and `CASE` on them are evaluated for every name while compiling and become a range check
  or a table of bytes behind the code.
- **Text.** The runtime evaluates `LIKE` on a comment or a part name for a whole vector at once: it searches the
  text of all its rows for the first piece of the pattern with NEON and looks at the hits only.
- **Scalar subqueries** are pipelines of their own, whose result goes into a table with one entry.

Generated code still never calls the runtime.

What this does not do: more than 4 GB of text in one column, and keys above 2^32. A dense table
takes memory for each possible key, 480 MB for the orders of Q18 at SF10.

## Layout

| Path | Role |
|---|---|
| `src/umb/types.h` | `Date`, `Dec<Scale>`, `Enum`, `Maybe`: SQL types whose unit and scale are part of the C++ type |
| `src/umb/schema.h` | the tables of TPC-H, with bounds for the values of each column |
| `src/umb/table.h` | checks the bounds when a table is loaded; mmap column store |
| `src/umb/codegen.h` | typed plan API (`Scan`, `Val`, `Pred`, `Place`, `Ref`), `Compiler`, `Pipeline` |
| `src/umb/layout.*` | layouts computed for a query, and the state that one execution owns |
| `src/umb/layout_scan.h` | the plan API for them |
| `src/umb/type.*` | the types and the schema of TPC-H once more, as data |
| `src/umb/catalog.*` | tables whose schemas are data, on disk and in memory, and the columns that a query has pinned |
| `src/sql/parser.cpp`, `ast.h` | SQL text to syntax tree |
| `src/sql/binder.cpp`, `bound.h`, `expressions.cpp` | names, types, constant folding and subqueries |
| `src/sql/keys.cpp` | which columns decide the others |
| `src/sql/planner.*` | join order, and a plan that is data |
| `src/sql/parameters.*`, `cache.*` | values for parameters; code of queries that have run before |
| `src/sql/expectation.*` | how many rows pass with some values, to choose among the plans of a query |
| `src/sql/sql.*`, `csv.*` | from text to code that runs; tables from CSV |
| `src/umb/plan.*` | plans that are data, and their builder |
| `src/umb/compiled_plan.*` | checks such a plan, turns it into pipelines and runs them |
| `src/umb/result.*` | the output step: finds the rows of the result, sorts them and makes typed batches |
| `src/umb/aggregate.h` | what the runtime does with aggregates: initialize, merge, destroy |
| `src/umb/ir.h` | the IR; value ranges drive folding and decide which sums need overflow checks. Lays out the frame |
| `src/umb/lower_a64.cpp` | IR to AArch64: fixed registers for columns and sums, a small pool for the rest |
| `src/umb/vector_filter.*` | NEON filter primitives that turn predicates into a selection vector |
| `src/umb/like.*` | `LIKE` patterns |
| `src/umb/hash_table.*` | hash table for joins and groups: chained entries, Bloom tags in the directory |
| `src/umb/dense_table.*` | table with an entry for every key up to the largest one |
| `src/umb/row_store.*` | rows and groups whose number is not known before |
| `src/umb/emitter_a64.h` | encodes the usual instructions directly, because that is faster than asking AsmJit |
| `src/umb/memory.*` | keeps the memory of tables for the next query |
| `src/umb/run.cpp` | feeds morsels or selection vectors to generated code, one frame per worker |
| `src/umb/worker_pool.*` | threads that share the work of a loop |
| `src/umb/abi.h` | the one function signature between generated code and the runtime |
| `src/queries/program.h` | a query as a sequence of pipelines, and the list of all queries |
| `src/queries/tiny.*` | a database with 17 lineitems in which every query finds something |
| `src/queries/q*.cpp` | the plans, the same in SQL, and C++ versions of Q1, Q3 and Q6, which also have a plan with computed layouts and one that is data |
| `tools/main.cpp` | the command line |
