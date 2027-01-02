# Umbrette roadmap

Compile analytical queries to AArch64 in microseconds. A new table, expression or combination of
operators should work without rebuilding Umbrette. Keep the handwritten TPC-H plans as executable
references for correctness, code quality and latency.

**First design test — Q3 without a query-specific state struct.** Build the two hash tables and update revenue
in the order entry using a layout computed at query compile time. Compare the generated loop to the
handwritten plan before adding a SQL front end.

## Milestones

P0 establishes that dynamic plans can preserve the JIT's speed. P1 makes the engine usable on new
schemas and SQL queries. P2 improves plan selection and reuse once the first SQL path works.
M0 to M11 are done. Each one lists what it did not reach. M8 to M11 come from a review of the finished M7, and M12 from what M11 found.

| Priority | Milestone | Depends on | Evidence of completion |
|---|---|---|---|
| P0 | [M0 · Correctness and timing](#m0-correctness-and-timing) | — | Reproducible reference runs and edge cases |
| P0 | [M1 · Dynamic state layout](#m1-dynamic-state-layout) | M0 | Q6, Q1 and Q3 use computed offsets |
| P0 | [M2 · Dynamic physical plans](#m2-dynamic-physical-plans) | M1 | A generic compiler emits the three plans |
| P1 | [M3 · Runtime schemas and typed expressions](#m3-runtime-schemas-and-typed-expressions) | M2 | A new schema runs without a rebuild |
| P1 | [M4 · General joins and aggregation](#m4-general-joins-and-aggregation) | M3 | Bounded buffers handle fan-out and intermediate results |
| P1 | [M5 · SQL to native code](#m5-sql-to-native-code) | M3 | SQL text runs end to end for Q6, Q1 and Q3 |
| P2 | [M6 · Physical optimization](#m6-physical-optimization) | M4, M5 | The optimizer selects and explains fast plans |
| P2 | [M7 · Prepared queries and reuse](#m7-prepared-queries-and-reuse) | M5 | Repeated executions reuse code safely |
| P0 | [M8 · Subqueries that read no rows](#m8-subqueries-that-read-no-rows) | M6 | Any expression of aggregates has its value for no rows |
| P0 | [M9 · A limit for the search](#m9-a-limit-for-the-search) | M6 | Planning time grows slowly with the number of joins |
| P1 | [M10 · Many groups](#m10-many-groups) | M6 | Q10, Q11 and Q16 lose half as much time against the handwritten plans |
| P2 | [M11 · Other data](#m11-other-data) | M7 | Tables that are not like TPC-H run correctly and fast |
| P2 | [M12 · More questions](#m12-more-questions) | M11 | All 60 questions about other data have an answer |

M4 and M5 can proceed independently after M3. M5 can use the unique-key joins and aggregation from
M2. M7 can start once SQL binding and execution have stable interfaces.

## Design boundaries

| When | Decisions | Checks |
|---|---|---|
| Building Umbrette | Operator implementations, primitive values, typed pointers and access modes | C++ types and concepts reject invalid operations |
| Compiling a query | SQL types, column identity, physical strategy, field placement and pipeline dependencies | Binder and plan verifier resolve and validate all handles |
| Executing a query | Addresses, parameters, row counts and buffer capacity | Validate assumptions at entry and retain necessary data-dependent checks |

Keep the [16-byte SSA instruction](src/umb/ir.h), range analysis, NEON filters, AsmJit encoder and
[existing calling convention](src/umb/abi.h). The second argument points to the current
worker's frame. Resolve field names, types and offsets before the row loop. Precompiled C++ handles
allocation, scheduling and bulk operations. Let generated code specialize the hot loops.

## Delivery plan

### M0 Correctness and timing

- [x] Record warm compilation, cold compiler setup, data mapping and validation, first kernel execution,
  and steady-state execution separately. Ensure the cold fixture passes its filters and enters native code.
- [x] Bound **all** updates to each accumulator, including aliases, multiple writers and join fan-out.
  Keep checked arithmetic or widen the accumulator when a safe bound is unavailable. Estimates can guide
  a strategy, but only proven bounds may remove checks.
- [x] Track group existence and aggregate validity separately. Cover no input, all-NULL input and a valid
  zero sum in reference fixtures. Check Q10 and Q15 against independent zero-revenue results.

**Exit.** Add `UINT32_MAX × UINT32_MAX` twice to one 64-bit sum in a single row. Every filter strategy
reports overflow. Zero-revenue groups survive. Record both serial and parallel
results against the [measurement protocol](#measurement-protocol).

**Done.** The results are in [docs/measurements.md](docs/measurements.md). Left for later milestones:

- No join passes on more than one match yet. When M4 adds that, the number of matches has to go into
  `Function::boundSums`, the one place that bounds updates.
- Merging hash table entries is C++ code that cannot report an overflow. A pipeline whose merged sums might not fit
  64 bits does not compile. The hash aggregation of M4 can lift this with the merge operations of M1.
- There are no nullable columns before M3. Until then `Maybe` stands for NULL in the tests.

### M1 Dynamic state layout

- [x] Register typed slots and fields in an append-only layout builder. Align each field, check size
  arithmetic, round the final stride to the required alignment and freeze it before emitting accesses.
  Keep layout identity and access mode on handles. Resolve them to byte offsets in the compiler.
- [x] Split resource ownership from the views used by generated code. Allocate a frame for each active
  worker of a pipeline and isolate frames on cache-line boundaries. Preserve `own` arrays for hot updates.
- [x] Give each aggregate initialize, update, merge, finalize and destroy operations. Emit updates inline.
  Replace [whole-frame addition](src/umb/run.cpp) with explicit merge operations over declared fields. Batch adjacent sums
  and skip padding, pointers and cursors.

| Layout | Lifetime | Contents |
|---|---|---|
| Query | One execution | C++ owners of shared tables, buffers and final aggregates |
| Worker | One worker in one pipeline | Access views, cursors, local aggregates and scratch space |
| Entry | One table or group array | Keys, payload, aggregate fields and validity bits |
| Result | One output batch | Column buffers, validity and references to owned variable-length data |

Keep non-trivial C++ objects under RAII. Let the frame contain plain values and views with explicit
initialization and alignment. A runtime allocation can change its address and capacity while its access
view and entry stride stay fixed.

| First migrations | Layout to reproduce | What to compare |
|---|---|---|
| Q6 | 16 bytes, revenue at 0 and count at 8 | Identical inner loop under strategy C |
| Q1 | 180 possible groups, 64-byte stride, six 8-byte fields | Same indexing and aggregation, merge only the 48 live bytes |
| Q3 | 12-byte customer entry and 32-byte order entry | Direct probe and update with no layout lookup in the loop |

For [Q3](src/queries/q3.h), place the chain link at byte 0, order key at 8, date at 12, priority at 14, revenue at 16 and
match count at 24. A worker binds only the tables it uses. The offset of a table view in that frame
can change independently of the offsets inside an order entry.

**Exit.** The new path runs Q6, Q1 and Q3 without query-specific state or entry structs. Compare IR,
disassembly and results with the handwritten versions. Reject foreign fields, misaligned atomic
updates and writes through read-only handles. Test cleanup after an aborted execution.

**Done.** `q6-layout`, `q1-layout` and `q3-layout` compile to the same bytes as the handwritten plans. All plans, also
the handwritten ones, now run on frames and explicit merges. The results are in [docs/measurements.md](docs/measurements.md).
Left for later milestones:

- Computed layouts cover single aggregates, arrays of groups and hash tables with unique keys. Dense tables with their
  `own` arrays and entries that are merged still need a C++ struct. M4 needs both for Q13 and Q8.
- The results are read through typed handles in C++. The result layout comes with the output step of M2.
- Writes through read-only handles are C++ type errors. Once a plan is data, the verifier of M2 has to reject them, too.
- A frame has 512 bytes for tables and single aggregates, and a pipeline merges at most 16 separate ranges. The
  registers run out first. Both limits have to grow with the wide plans of M4.

### M2 Dynamic physical plans

- [x] Represent physical operators and expressions in contiguous arrays with distinct node, expression
  and column IDs. Use typed payloads for scan, filter, project, hash build and probe, scalar and dense
  aggregation, grouped updates to unique join entries, TopK and output. Derive AVG from SUM and COUNT
  for non-null inputs. Start with a C++ builder over the existing TPC-H schema.
- [x] Propagate required columns, freeze the relevant layouts and translate operators directly into
  pipeline SSA. Share repeated expressions such as Q1's discounted price. Keep temporary plan data,
  per-pipeline scratch and durable compiled metadata in separate storage.
- [x] Compile a dependency graph with setup, worker execution, merge, finalize and cleanup steps.
  Schedule ready pipelines in topological order using the existing worker pool within each step.
  Verify that each table is built before it is read and that shared updates have a safe write mode.
- [x] Return typed batches from a generic output step. Keep formatting at the CLI boundary.

**Exit.** Build Q6, Q1 and Q3 as plan data without per-query compile or result callbacks. Change a
projection, predicate and aggregate list at runtime. Reject a cyclic dependency and an invalid probe
before publishing code. Meet the applicable [compilation targets](#compilation-targets).

**Done.** `q6-plan`, `q1-plan` and `q3-plan` are data. They compile within the targets, to as many instructions as the
handwritten plans, and run as fast. Random plans are compared with an interpreter. The results are in
[docs/measurements.md](docs/measurements.md). Left for later milestones:

- Pipelines run one after the other in topological order, each on all workers. Those that do not need each other could
  overlap, and the schedule already says which. M4 brings the first plans that could gain from it, such as Q8.
- The result consists of the rows of an aggregate or a group join, with or without TopK. HAVING, arithmetic on aggregates
  and another join need the scans over entries and batches of M4; rows without an aggregate need an output buffer.
- Strings can only be compared with a constant, and text not at all. Nothing is null but aggregates of no rows. Both belong
  to M3. The schema is still that of TPC-H, as data made from the C++ types.
- A plan has at most 1,024 nodes, expressions and columns each, 64 pipelines and 65,536 groups in an array.
- Compiling Q6 takes as long as its target allows. What M3 adds to the verifier has to be paid for elsewhere.

### M3 Runtime schemas and typed expressions

- [x] Store schemas, column encodings, dictionary identities, validated bounds and constraints in a
  catalog. Bind only required columns. Reuse checked mappings across queries and pin them for execution.
- [x] Represent a SQL expression during compilation with its logical type, physical representation,
  IR value and optional null predicate. Resolve precision, scale and casts once. Emit three-valued
  logic through typed `Val<T>`, `Field<T>` and `Slot<T>` interfaces. For example, multiplying two
  scale-2 decimals produces a scale-4 value. Proven bounds can allow a single integer multiply-add.
- [x] Support signed arithmetic, wider decimal accumulators, nullable columns and variable-length
  strings. Keep the existing `Dec<S>` API for handwritten plans. Share the primitive lowering rules.
- [x] Separate immutable `CompiledQuery` metadata and owned code from per-run `ExecutionState`.
  Ensure generated code and result buffers remain alive for their consumers.

**Exit.** Load a new schema with nullable decimals and strings, vary column order and scale, and match
DuckDB for filters, projections and aggregates. Reject incompatible types and dictionary comparisons
without a valid conversion. Verify that a second execution inherits no state from the first.

**Done.** `umbrette create` makes a table from a schema and CSV, and random tables and queries match DuckDB. The results are in
[docs/measurements.md](docs/measurements.md). Left for later milestones:

- Expressions carry their type, range and null predicate in the plan, not in C++ types such as `Val<T>`: the compiler of
  plans resolves them once. The typed API stays for the handwritten plans, and both share the IR.
- Only sums have 128 bits. Products, and sums of other values, have to fit 64 bits, or the query ends with an overflow.
- Strings of different dictionaries cannot be compared. They are rejected. Doubles cannot be keys and have no minimum or maximum.
- A table is written once. Another version of it replaces the whole table, and running queries keep the old one.

### M4 General joins and aggregation

- [x] Add scans over hash entries, dense tables and intermediate batches. Let setup steps size tables
  from prior results. In Q13 the maximum order count determines the second table's capacity at runtime.
- [x] Support duplicate and composite keys, many-to-many, outer, semi and anti joins. Start with bounded
  batches of matching row pairs and a resumable cursor. Preserve the direct unique-key probe. Introduce
  structured match loops where profiling justifies fusing the consumer.
- [x] Add hash aggregation, DISTINCT, MIN, MAX and AVG with explicit merge and NULL semantics. Share
  COUNT state only when the inputs have the same validity and filter conditions.
- [x] Keep small inline metadata for common plans. Add overflow storage for wide plans, extended offsets,
  register spill and reload, and indexed lookup when linear searches dominate compilation.

**Exit.** Exercise Q8 and Q13 and the DISTINCT and existence patterns of Q16 and Q21. Test a join whose
output exceeds its input and spans many batches, including NULL keys and unmatched rows. Verify every
match exactly once. Stress more than 32 columns, six tables, four local sums and the register budget.
Report peak memory and compilation time for increasing plan sizes. Check Q8 and Q13 against the
[compilation targets](#compilation-targets).

**Done.** `q8-plan`, `q13-plan`, `q16-plan` and `q21-plan` are data. Q8 and Q13 compile within the targets, and they run
as fast as by hand, but for Q21, which is 6% slower at SF10, and Q16, which takes up to 2.2 times as long. The results are in [docs/measurements.md](docs/measurements.md). Left for later milestones:

- A scan over hash entries, groups or batches goes through a list with the address of each row, which C++ makes before. It is a column
  like any other for the generated code, but costs one pass over the rows.
- A join passes on its matches in an inner loop of the generated code. There are no batches of pairs of rows, because no profile asked for them.
- Plans say how to group and where to put tables. That SQL makes use of direct tables, shared groups and probes into
  groups is part of M6. The choice that Q16 lacked, for groups that have hardly more than one row each, came later.
- Keys of a hashed join have at most 64 bits together, and those of groups in a hash table four words. Text and doubles cannot be keys.

### M5 SQL to native code

- [x] Parse SELECT, FROM, WHERE, equijoins, GROUP BY, ORDER BY and LIMIT. Bind names, scopes, aliases,
  parameter types and aggregate results against the catalog. Report unsupported forms explicitly.
- [x] Lower a small logical plan through column pruning, safe predicate pushdown and constant folding
  into the same physical builder. Start with a deterministic join order. Require proven uniqueness
  and grouping dependencies for updates to a join entry. Expose the selected plan.
- [x] Add a SQL execution entry point and stage timings. Keep the existing reference SQL printer for
  differential tests.

**Exit.** Run Q6, Q1 and Q3 from SQL text and run an unseen query over the M3 schema. Compare typed
results with DuckDB, including empty input and ordering ties. Report uncached SQL-to-publication P50
and P99 separately from execution. No query-name dispatch is allowed on the SQL path.

**Done.** All 22 queries run from SQL text, with a P50 of 4 to 43 us to published code. Q6, Q1 and Q3 run as fast as the
handwritten plans. Left for later milestones:

- Parameters are parsed and then rejected. M7 adds them.
- The join order is already searched with a cost model and not fixed, because that took no more work. Explaining and
  comparing the choices is part of M6, and so are the queries that are much slower than by hand.
- There are no outer joins to both sides, joins without an equal key, set operations or window functions.

### M6 Physical optimization

- [x] Choose dense, dictionary-indexed, hash or streaming aggregation using key bounds, ordering,
  expected groups, worker count and memory budget. Compare local arrays with shared atomic updates
  on Q13 and Q15, and scalar with vector filtering on Q1 and Q6.
- [x] Use bounded join-order search. Fuse Q3's aggregate into the orders table only when uniqueness,
  functional dependencies and join multiplicity justify it. Keep the ordinary join and aggregate path.
- [x] Extend SQL coverage through subqueries, CTEs and complex grouping. Retain all 22 handwritten plans
  as references and report unsupported cases explicitly as coverage grows.

**Exit.** Explain each strategy choice and compare it with a forced alternative. Show Q3 taking the
fused path and a duplicate-key variant taking the general path with correct results. Publish SQL
coverage and time per stage for all 22 queries, including any remaining gaps.

**Done.** `umbrette explain` says what the planner has chosen and why, and `umbrette choices` times it against every
alternative. Q3 groups in the entries of its join. With orders that come twice it groups after the join, and both match
a reference. All 22 queries run from SQL. The results are in [docs/measurements.md](docs/measurements.md). What was not reached:

- **There is no streaming aggregation.** Rows in the order of a dense key go to an array, whose accesses are then
  sequential. Keys that are in order but far apart still go to a hash table.
- **Some queries are still slower than by hand.** With eight workers at SF1, Q11 takes 1.9 times as long and Q16 1.4 times; with one worker Q12,
  Q18 and Q9 take 1.3 to 1.4 times as long. (At first more of them were: Q21, Q2, Q7 and Q10 are about as fast as by hand since later changes.)
- **Q3 groups in its join whenever that is correct**, without comparing costs. This needs a quarter of the memory and is as fast with eight
  workers, but with one worker a join and then groups takes half the time at SF10 (85 and 172 ms).
- **Estimates know nothing about correlation.** They come from ranges and from how many different values a column has.
- There is no `ROLLUP`, `CUBE` or `GROUPING SETS`, and no two different `DISTINCT` aggregates in a query. Each is an error that says so.

### M7 Prepared queries and reuse

- [x] Support specialized literals and typed runtime parameters. Hoist invariant parameter loads out
  of row loops. Cache immutable machine code and metadata with a bounded lifetime.
- [x] Validate schema and encoding versions, dictionaries, proven ranges, row-count bounds, specialized
  constants and CPU features before reuse. Recompile or use a conservative plan when assumptions change.

**Exit.** Run one compiled plan concurrently with different parameters and independent execution states.
Grow a table past its proven row bound and change a dictionary. Confirm stale code is never used and
eviction leaves in-flight executions valid. Report cache hits and misses separately.

**Done.** `sql::QueryCache` gives code for a text and checks it against the tables of now. Unit tests run one compiled plan in
several threads with different parameters, replace tables at random and compare each result with code made anew, let a table grow
past its bound, change a dictionary, and drop queries while they run, also under the thread sanitizer. Hits, tables that
were exchanged, misses and stale code are counted apart, and their times are in [docs/measurements.md](docs/measurements.md). What was not reached:

- **The key is the exact text.** Two queries that differ in a literal or a space have code of their own. Finding the literals automatically
  would need a decision when code for any value is good enough.
- **CPU features are not checked**, because the cache lives no longer than the process. Code on disk would need that.
- There are no parameters for `LIKE`, `LIMIT`, the result of a string expression, or where nothing says which type they have. Each is an
  error that says so.
- If a table is replaced, its old version stays in memory until somebody asks for the query again or calls `refresh`.
- The plan stays as it was when the data changes within its bounds, also if another one would be faster now.

### M8 Subqueries that read no rows

- [x] Compute what a subquery with one value gives for no rows from its whole expression, and use the null of the outer join only if
  that is null for sure. Whether a row has a partner and whether its value is null are two questions.
- [x] Cover a sum, only nulls, a valid zero and no rows, with `COALESCE`, `CASE`, `IS NULL` and `COUNT` inside and around the subquery.
  Let the random queries have such expressions.

**Done.** `(select coalesce(sum(x), 0) ...) = 0` lost the rows without a partner, without an error. The tests found a second case: if an
aggregate made no difference, as in `case when count(*) > 1 then 3 else 3 end`, the query counted as one without groups. What was not reached:

- `EXISTS` over a query with aggregates and subqueries that use a value of the query around them in anything but an equality are errors.

### M9 A limit for the search

- [x] Count the pairs of sets that the search for an order has to compare before it starts, and say in `explain` how many there are and
  why it did not try them all.
- [x] With more than 500 pairs, put the relations in a line that a greedy search finds, and find the best way to join neighbors. What the
  greedy search found is kept, so no work is lost and there is always a complete plan.
- [x] Test chains, stars, snowflakes, cycles and dense graphs, written in any order, and compare the cost with that of the best order.

**Exit.** A star with 6 to 13 relations compiles in less than 100 µs (P50), and the plans of the 22 queries stay the same.

**Done.** The results are in [docs/measurements.md](docs/measurements.md). There is no limit of 12 relations any more; 32 is the most that a query
can have. On the way, joins with several partners for a key turned out to have a negative cost. What was not reached:

- A line does not have all orders. The groups can only be in the table of its last join if that divides the line at one place.

### M10 Many groups

- [x] Divide the rows by their keys before anybody looks for a group, if there are many groups or few rows in each.
- [x] Compare orders of joins with what the groups cost after them.

**Exit.** With eight workers at SF1, Q10, Q11 and Q16 together take at most 1.73 ms longer than by hand, which is half of what it was.

**Done.** It is 1.1 ms. What was not reached:

- Q10 keeps the name, address, phone number and comment of every customer in the table of its join. It could read them for the first
  20 rows alone.

### M11 Other data

- [x] Import facts and dimensions that have nothing to do with TPC-H, with dictionaries of their own, nulls, long strings and skew, and run
  queries with parameters over them while tables are replaced. Count what is an error and where the planner is wrong.
- [x] Decide after that what SQL needs next. Joins of strings with different dictionaries come first.

**Done.** [scripts/gen_visits.sh](scripts/gen_visits.sh) makes the log of a shop with six tables, and [scripts/visits.sql](scripts/visits.sql) asks 60
questions about it that were written before anybody tried them. The results are in [docs/measurements.md](docs/measurements.md).

- At first 29 of the 60 had an answer, and all of these were right. 13 compared strings of different dictionaries, and 9 needed a function of dates,
  numbers or strings. Now 51 have an answer.
- The planner was wrong about skew, nulls and values that are more common than others. It now looks at a sample of each column.
- A plan for some values of the parameters took up to 45 times as long for others. The cache now keeps several plans for such a query.
- Workers that changed the same entry at the same time made five queries up to 23 times as slow as they are now.

What was not reached:

- 9 questions are still errors. They are the next milestone.
- A plan is made for a number of workers. With fewer of them, some of the questions take up to twice as long as with a plan for these.
- The planner takes conditions on several columns as independent of each other, also where the values belong together.

### M12 More questions

What the 9 questions need, those first that open up the most:

- [ ] Window functions: sums that run along, ranks in a group and the row before. They are 3 of the 9.
- [ ] `UNION` and `UNION ALL`, and full outer joins, which can be a union of two joins.
- [ ] `ROLLUP`, as groups of groups.
- [ ] `stddev` and `var` from sums that are there already, and `median`, which needs all values of a group.
- [ ] `||`, and upper and lower case for more than ASCII.

## Measurement protocol

The reference run used commit `7ceb2d0` (22 handwritten TPC-H queries), an Apple M1, SF1, the
first parameter set, strategy C and 10,000 compilations with a warm compiler. These measurements
cover building and publishing the handwritten plan. Parsing, data loading and execution are separate.

### Compilation targets

| Query | Pipelines | Measured P50 (µs) | Measured P99 (µs) | Proposed dynamic plan P50 (µs) | First milestone |
|---|---:|---:|---:|---:|---|
| Q6 | 1 | 0.88 | 0.96 | ≤ 1.5 | M2 |
| Q1 | 1 | 1.38 | 1.50 | ≤ 2.5 | M2 |
| Q3 | 3 | 2.92 | 3.17 | ≤ 5.0 | M2 |
| Q13 | 2 | 1.58 | 1.79 | ≤ 3.0 | M4 |
| Q8 | 8 | 8.00 | 10.17 | ≤ 12.0 | M4 |

- **Dynamic plan.** Time from receipt of a physical plan through verification, layout, IR generation,
  lowering and code publication. Record plan construction separately. Disable code reuse. Report P50
  and P99, generated bytes and pipeline count. Compare equivalent algorithms on the same machine.
- **Execution.** Alternate the handwritten and dynamic paths with identical data, strategies, worker
  counts and result handling. Aim for at most 5% median regression per query at one and eight workers,
  at SF1 and at SF10: an array per group can fit the cache at one scale and not at the other.
  Repeat noisy results and inspect the loop before attributing a change to the layout.
- **SQL.** Aim for warm P50 below 100 µs from SQL text to published code for the five queries above as
  they become supported. Start with budgets of 10 µs for parsing, 15 µs for binding, 20 µs for logical
  optimization, 25 µs for physical planning and 15 µs for layout, IR and code publication.
  Report each stage, P99 and cold startup separately. Treat this as an engineering goal for this workload.
- **Correctness.** Run unit tests and compare every supported parameter set with DuckDB at SF0.01 and
  SF1. Include independently written edge cases, all filter strategies and serial and parallel runs.
  State the parameter conventions, especially the fixed Q11 fraction in the reference workload.

At the reference revision, use `ctest --test-dir build` for unit tests, `scripts/check.sh q3 1` for
differential tests, `build/umbrette bench q6 data/sf1` for warm timings and `build/umbrette dump q6 3`
for the vector-filter IR and machine code. Repeat with the other query names.
