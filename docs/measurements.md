# Measurements

Reference numbers for the [measurement protocol](../ROADMAP.md#measurement-protocol), to compare later milestones with.

## Other data, 2027-01-01

[scripts/gen_visits.sh](../scripts/gen_visits.sh) makes the log of a shop: 2 million visits, 166,000 purchases, 200,000 visitors, 6,000 pages, 120
countries and 80 campaigns. Keys are strings with a dictionary in each table, most columns have nulls, referrers are long, and a few visitors and pages
have most of the rows. [scripts/visits.sql](../scripts/visits.sql) asks 60 questions, which were written before anybody tried them.

### What is an error

| | Before | After |
|---|---:|---:|
| right, in all ways of planning | 29 | 51 |
| wrong | 0 | 0 |
| compares strings of different dictionaries | 13 | 0 |
| needs a function of dates, numbers or strings | 9 | 0 |
| window functions | 3 | 3 |
| union, full outer join, rollup, `stddev_samp`, `median`, `\|\|` | 6 | 6 |

### How fast the questions are

Medians in ms with one and with eight workers, without the time for the code, next to DuckDB 2.0.1 on its own file with one and eight threads. DuckDB tells its
time in whole milliseconds and includes parsing and planning. For the 46 questions that take it 2 ms or more, it needs 8.0 times as long with one
thread, and for the 45 with eight threads 10.7 times, as the geometric mean. The smallest factor is 1.5.

| Question | Miss, us | Umbrette | DuckDB |
|---|---:|---:|---:|
| visits per day | 4.3 | 4.30 / 0.74 | 7 / 2 |
| the most popular pages with their titles | 7.1 | 1.75 / 0.63 | 88 / 25 |
| visits per continent, with different visitors | 8.4 | 24.6 / 10.9 | 79 / 25 |
| pages that nobody has seen | 5.4 | 1.34 / 0.31 | 11 / 4 |
| visitors who came on many days | 7.2 | 22.2 / 13.4 | 68 / 20 |
| what each campaign sold | 10.9 | 3.47 / 1.98 | 39 / 8 |
| visits from another country than the one of the visitor | 6.1 | 4.17 / 1.01 | 49 / 15 |
| the best customers | 6.8 | 1.48 / 1.13 | 18 / 16 |
| visits per hour | 3.4 | 3.40 / 0.73 | 20 / 5 |
| visits on the last day of each visitor | 6.0 | 11.5 / 4.10 | 71 / 23 |
| visits from Europe | 6.2 | 4.94 / 0.92 | 13 / 4 |
| the same referrer many times | 3.9 | 16.7 / 6.44 | 200 / 65 |

Over all 51, a hit takes 0.08 to 0.12 us, the same code for other tables 0.6 to 15 and 1.5 in the middle, and a miss 2.3 to 23 and 6.0 in the middle. 9 of them are
made again for other tables, because they have so many strings that comparing these takes longer. To translate between two dictionaries takes up
to 100 us for 6,000 strings, but only once for each pair.

### Where the planner was wrong

It took all values to be equally common and did not know how many are null. Now it has a sample of 1,024 rows for each column, which counts only if chance alone
does not explain the difference to the old guess. The plans of the 22 TPC-H queries stay the same.

- **Workers in each other's way.** One page has 6% of all visits, so the workers often want to add to the same entry. Medians in ms with eight workers:

  | Question | Before | After | What changed |
  |---|---:|---:|---|
  | the most popular pages | 16.1 | 0.70 | sums of each worker, which are added up at the end |
  | purchases per visitor | 3.9 | 1.4 to 2.0 | the same |
  | pages that nobody has seen | 2.6 | 0.36 | a worker looks first whether the entry is there |
  | visits on the last day of each visitor | 25.0 | 5.0 to 6.6 | a worker looks first whether the maximum changes |
  | when visitors came first | 10.5 | 2.2 | the same |

  With one worker, these plans for eight are not always better: the third question takes 1.4 instead of 0.7 ms, and the fourth 12.3 instead of 8.0. A plan
  for one worker does without all this. To look first costs a branch, which is a loss without a common key: Q22 took 3.2 instead of 2.1 ms with one worker. So
  the plan says where to do it.
- **Nulls.** 95% of the visits have no campaign, and a join drops them. The planner did not know that and joined another table first, which took
  9.8 / 2.0 ms instead of 3.3 / 0.7.
- **Groups by a rounded number**, such as `floor(second / 3600)`, were in a hash table. The range of the result is known, so now they are in an array.

After that, `build/umbrette choices` finds two questions of the 51 where another way is more than 20% and 0.1 ms faster. For the best customers, one worker and
eight workers want different plans. First and last names of something take 0.68 instead of 0.54 ms with eight workers.

### Parameters whose values make a difference

[scripts/visits_values.sql](../scripts/visits_values.sql) has 9 queries with 33 sets of values, with which few or most rows pass. Each is timed with one and
with eight workers, so there are 66 times. So many of them are more than a quarter longer than with the plan for the same values:

| Plan | Times |
|---|---:|
| made for other values of the same query, the worst one | 33 |
| made for any values | 14 |
| from the cache, with expected values | 1 |

Before, the cache gave the plan that it had made first, for whatever values that was. The worst case was 45 times as long. Now it made 26 plans for the 33 sets. A hit with expected values takes 0.75 us (P99 0.88), and another
plan 10.8 (P99 16.5).

### Tables that are replaced

Six threads ran these 9 queries for five seconds while the six tables were replaced 1,704 times by those of another shop. Each of the 1,003,441 results has
to be that of one shop or the other for each table, and all were. The times include waiting for a core:

| What happened | Times | P50, us | P99, us |
|---|---:|---:|---:|
| hit | 989,889 | 1.33 | 33.4 |
| the same code for another table | 9,093 | 4.96 | 64.5 |
| made again for other tables | 3,839 | 20.8 | 160 |
| another plan for other values | 590 | 16.9 | 130 |
| miss | 30 | 22.5 | 126 |

### TPC-H

The times at SF1 are the same as before, with a geometric mean of 1.00 with one worker and 1.00 with eight, and so are the times to compile, with 1.01.

### Correctness

The 51 questions match DuckDB with 20,000 and with 2 million visits. All 22 queries match it at SF 0.01 and 1 with every parameter set, and at SF 0.01
with zeros. 9,600 random queries match it, which now compare strings of different dictionaries and use the new functions, and 8,000 random plans match their
interpreter. The tests pass, also with the address and thread sanitizers, and so do replaced tables.

## A limit for the search, 2027-01-01

The search for the order of joins compared all pairs of sets of relations, which are 448 for a star with 8 relations and 11,264 with 12. For more than
12 relations it took the order in which they are written. Now it counts the pairs first. If there are more than 500, a greedy search puts the
relations in a line, and only neighbors in this line are joined. The 22 queries have at most 116 pairs, so their plans are the same.

Medians in µs from SQL to code, for a table with 20,000 rows that is joined with tables of 50 rows, for a chain of such tables, and for a table
that is joined with itself by its key. 2,000 compilations each.

| Relations | Planning before | Planning after | In all before | In all after |
|---|---:|---:|---:|---:|
| star, 6 | 16.2 | 14.7 | 28.7 | 25.8 |
| star, 8 | 66.7 | 69.0 | 81.9 | 84.1 |
| star, 9 | 148 | 22.2 | 166 | 39.7 |
| star, 10 | 334 | 27.1 | 354 | 46.9 |
| star, 11 | 757 | 32.1 | 780 | 54.1 |
| star, 12 | 1717 | 38.3 | 1743 | 62.2 |
| star, 13 | 10.0 | 43.6 | 35.9 | 69.8 |
| star, 25 | 22.6 | 197 | 77.3 | 255 |
| chain, 24 | 18.4 | 140 | 58.7 | 182 |
| same key, 8 | 775 | 56.0 | 789 | 67.4 |
| same key, 32 | 44.8 | 298 | 96.2 | 352 |

From 13 relations on, planning takes longer than before, because there is a search now. It pays off where the order matters. This is a star with
2 million rows and tables of 50 to 20,000 rows, of which the last three drop the most, in ms with one and with eight workers:

| Relations | Before | After |
|---|---:|---:|
| 9 | 3.25 / 0.70 | 3.28 / 0.68 |
| 12 | 4.07 / 0.93 | 4.05 / 0.92 |
| 13 | 18.4 / 3.78 | 4.61 / 1.06 |
| 15 | 21.9 / 4.53 | 4.25 / 1.15 |

How good is a line? In 192 random chains, stars, snowflakes, cycles and dense graphs with 8 to 12 relations and too many pairs, its order is expected to cost
1% more than the best one on average and 25% in the worst case. The order in which they are written costs 2.0 times as much, and 455 times in the worst
case. If a line is forced for the 22 queries, only Q5 is slower, by 9% with one worker.

Two ways to find the line are better than one. To join what leaves the fewest rows is the best rule for most graphs, but one dense graph took 9
times as long as with the best order. To join what drops the most rows for its cost is worse on average and avoids that.

A mistake came to light on the way: where a key has several partners, the loss by branches that are hard to predict was negative, so that a join
seemed to cost less the more rows it made. The cost of a join with 2 million results was -3 ms. This changes no plan of the 22 queries.

### Subqueries that read no rows

`select count(*) from customer c where (select coalesce(sum(o_totalprice), 0) from orders where o_custkey = c_custkey) = 0` gave 0 and now gives
500 at SF 0.01, like DuckDB. Without the fix, two of 1,200 random queries found this as soon as they had such expressions.

### Correctness

All 22 queries match DuckDB at SF 0.01 and 1 with every parameter set, and at SF 0.01 with zeros. 8,400 random queries match it in all ways of
planning, of which the line is one. The tests pass, also with the address and thread sanitizers.

## Small groups, 2027-01-01

Five queries took up to 1.5 to 2.4 times as long in SQL as by hand, depending on the scale factor and the number of workers. There were four reasons.

- **Q2 looked for its groups too late.** Only the groups of a few parts matter, but the subquery first joined all of partsupp with the
  suppliers of a region, a branch that is hard to predict. Now it looks for the group first if that costs less, which leaves 0.4% of the rows.
- **Q7 kept answers instead of a value.** Its entries had two bits for what was compared with a name, besides the name. Now a column of one
  byte stays as it is. So an entry has one byte, and the table of orders can be direct.
- **Q16 and Q11 looked for groups that were not there.** Each worker looked for the group of a row among its own ones before it made a new one. If groups
  have one or two rows each, that is in vain, and all rows were divided by their hash and merged afterwards anyway. Now they are divided at once.
  If a worker has many rows, it merges its own ones in between, so that few groups with many rows do not need more and more memory.
- **The fastest order of joins was not the best one for the groups of Q10.** The groups can be in the table of customers only if nation is joined
  with it before. That alone is slower. Now the planner also compares such orders, with the cost of a hash table for the groups on the other
  side. It also took the letters of `l_returnflag` for 18 different values, because it only knew the range. Now it looks at 4096 rows.

Medians in ms with the code before and after, in turns, with one and with eight workers. The other 17 queries are as fast as they were within 5%,
and the machine code of the handwritten queries is the same.

| Query | SF | Before | After | By hand |
|---|---:|---:|---:|---:|
| Q2 | 1 | 2.41 / 0.58 | 1.25 / 0.40 | 1.24 / 0.41 |
| Q2 | 10 | 25.7 / 5.33 | 15.2 / 3.61 | 15.8 / 3.64 |
| Q7 | 1 | 7.44 / 2.21 | 6.10 / 1.85 | 6.10 / 1.91 |
| Q7 | 10 | 112 / 28.9 | 65.0 / 18.5 | 67.1 / 18.9 |
| Q10 | 1 | 8.08 / 2.98 | 7.09 / 2.11 | 5.99 / 1.92 |
| Q10 | 10 | 146 / 41.2 | 74.6 / 31.1 | 101 / 29.0 |
| Q11 | 1 | 1.42 / 0.69 | 1.17 / 0.61 | 0.99 / 0.30 |
| Q11 | 10 | 17.2 / 5.79 | 11.7 / 4.50 | 8.81 / 3.25 |
| Q16 | 1 | 5.51 / 2.94 | 4.07 / 2.39 | 4.73 / 1.76 |
| Q16 | 10 | 64.3 / 25.0 | 29.0 / 11.9 | 29.4 / 10.4 |

What it costs: at SF10 Q10 now takes 300 MB instead of 89, because its table of orders is direct, Q7 62 instead of 41 and Q16 75 instead of 62.
Q11 is still slower than by hand. The handwritten plan knows that no group has the value zero, so its array needs no count, and it adds up the total in the
same pass. What is left of Q16 with eight workers is a second pass for the groups of groups.

### Hash tables of groups

Total time in ms at SF10 with one and eight workers, and the most memory. All groups have a count and a sum. *At once* looks for the group of each row,
*divided* divides the rows by their keys first.

| Rows | Groups | Rows per group | At once | Divided |
|---|---:|---:|---:|---:|
| lineitem by part and supplier | 8M | 7.5 | 3303 / 1183, 1976 MB | 821 / 593, 2009 MB |
| lineitem by part | 2M | 30 | 2486 / 1035, 1918 MB | 441 / 229, 1356 MB |
| lineitem by supplier and flag | 300,000 | 200 | 1661 / 533, 1293 MB | 428 / 144, 323 MB |
| orders by customer | 1M | 15 | 496 / 211, 465 MB | 117 / 65, 416 MB |
| lineitem by supplier | 100,000 | 600 | 329 / 90, 41 MB | 304 / 125, 113 MB |
| lineitem by order, in this order | 15M | 4 | 615 / 266, 617 MB | 757 / 273, 1111 MB |

So the planner divides the rows if there are more than 2^17 groups, which is what a worker can find, or more than 2^14 with fewer than four rows
each. If the rows come in the order of the key and there are more of them for each group, it does not.

### Correctness

All 22 queries match DuckDB at SF 0.01, 1 and 10 with every parameter set. 9,599 of 9,600 random queries match it in all ways of planning, and
for the other one DuckDB contradicts itself. 20,000 random plans match the interpreter. The tests pass with the address and thread sanitizers, and if the planner counts on three workers.
A test for letters in a repeating pattern found that samples at equal distances can miss values. They are at irregular ones now.

### SQL, and the handwritten plans before and after the roadmap

*Original* is commit 7ceb2d0, before any plan was data, and *today* are the same plans with the engine as it is, both as they were measured for
the section below. Medians in ms with filters in vectors. SQL takes 1.01 and 1.08 times as long as the original at SF1 with one and eight workers, and 0.99 and 1.03
times at SF10, as the geometric mean of all queries. With the code before, in the same run, it was 1.08, 1.14, 1.14 and 1.13. Text to code takes another
4 to 44 us, which is not in the table. Q11 has no result at SF10 in any of them, because its fraction is fixed.

| Query | SF1, 1 worker: original | today | SQL | 8 workers: original | today | SQL | SF10, 1 worker: original | today | SQL | 8 workers: original | today | SQL |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Q1 | 17.7 | 17.8 | 15.8 | 3.60 | 3.55 | 3.11 | 179 | 179 | 159 | 35.7 | 35.7 | 30.7 |
| Q2 | 1.25 | 1.24 | 1.25 | 0.40 | 0.41 | 0.40 | 15.9 | 15.8 | 15.2 | 3.74 | 3.64 | 3.61 |
| Q3 | 10.2 | 10.2 | 8.47 | 2.79 | 2.84 | 2.28 | 187 | 187 | 166 | 50.6 | 50.1 | 41.4 |
| Q4 | 20.4 | 20.3 | 23.0 | 3.89 | 3.94 | 4.32 | 211 | 212 | 259 | 42.8 | 44.5 | 50.2 |
| Q5 | 7.34 | 7.39 | 7.89 | 1.84 | 2.00 | 2.00 | 76.0 | 77.3 | 84.2 | 18.7 | 19.2 | 21.9 |
| Q6 | 1.30 | 1.30 | 1.33 | 0.70 | 0.69 | 0.71 | 12.8 | 12.7 | 13.1 | 7.37 | 7.31 | 7.01 |
| Q7 | 6.12 | 6.10 | 6.10 | 1.89 | 1.91 | 1.85 | 67.0 | 67.1 | 65.0 | 18.8 | 18.9 | 18.5 |
| Q8 | 8.38 | 8.56 | 8.81 | 2.15 | 2.27 | 2.22 | 103 | 104 | 100 | 25.3 | 26.1 | 22.5 |
| Q9 | 14.9 | 14.9 | 18.9 | 4.47 | 4.39 | 4.75 | 319 | 337 | 354 | 76.4 | 76.1 | 82.8 |
| Q10 | 6.07 | 5.99 | 7.09 | 1.88 | 1.92 | 2.11 | 102 | 101 | 74.6 | 29.0 | 29.0 | 31.1 |
| Q11 | 0.98 | 0.99 | 1.17 | 0.32 | 0.30 | 0.61 | 8.82 | 8.81 | 11.7 | 3.28 | 3.25 | 4.50 |
| Q12 | 4.51 | 4.58 | 6.36 | 1.35 | 1.39 | 1.59 | 45.7 | 45.8 | 62.8 | 15.1 | 15.2 | 16.0 |
| Q13 | 20.8 | 21.1 | 21.4 | 4.17 | 4.16 | 4.12 | 213 | 217 | 216 | 50.4 | 50.7 | 46.1 |
| Q14 | 1.65 | 1.65 | 1.77 | 0.70 | 0.67 | 0.68 | 20.1 | 20.5 | 19.0 | 7.24 | 7.18 | 7.02 |
| Q15 | 1.36 | 1.37 | 1.43 | 1.11 | 1.07 | 1.01 | 15.9 | 16.1 | 15.2 | 12.6 | 12.7 | 11.6 |
| Q16 | 4.74 | 4.73 | 4.07 | 1.67 | 1.76 | 2.39 | 28.8 | 29.4 | 29.0 | 10.0 | 10.4 | 11.9 |
| Q17 | 10.0 | 9.82 | 10.0 | 1.99 | 1.99 | 1.99 | 117 | 117 | 117 | 23.2 | 23.8 | 22.7 |
| Q18 | 15.9 | 15.9 | 20.4 | 3.34 | 3.57 | 4.09 | 161 | 161 | 201 | 35.3 | 35.0 | 40.5 |
| Q19 | 1.64 | 1.67 | 1.57 | 0.75 | 0.78 | 0.78 | 18.4 | 19.9 | 15.2 | 7.96 | 7.97 | 7.39 |
| Q20 | 5.21 | 4.67 | 3.78 | 1.53 | 1.45 | 1.68 | 65.1 | 59.1 | 54.5 | 14.8 | 14.6 | 16.2 |
| Q21 | 22.8 | 23.0 | 19.3 | 5.60 | 5.74 | 5.57 | 388 | 399 | 357 | 103 | 105 | 91.5 |
| Q22 | 2.93 | 2.92 | 1.97 | 0.88 | 0.93 | 1.11 | 31.2 | 31.1 | 25.5 | 7.17 | 7.75 | 9.90 |

## Shared reads, 2027-01-01

The planner reads and joins less often what it needs more than once. The machine is the same as for M0.

- **One pass for several subqueries.** Q21 asks twice whether an order has another supplier, once for any and once for a late one. Both read
  lineitem with the same key, so one pass finds the smallest and the largest supplier of each, as in the handwritten plan.
- **A total of groups.** Q11 compares the groups of a join with the total of the same join. Now that is the sum of the groups.
- **Conditions after a join.** Vectors cannot compare two columns of a row, so that takes a branch for each row, which is hard to predict if it
  is true half of the time. If the next join keeps few rows and its table is small, it comes first: in Q21, 4% of the rows of
  lineitem have a supplier of the nation, and 63% were late. Reading it took 22 ms in one order and 5.7 ms in the other one.

Medians in ms with the code before and after, in turns, with one and with eight workers. The other 19 queries are as fast as they were,
and the machine code of the handwritten queries is the same.

| Query | SF | Before | After | By hand |
|---|---:|---:|---:|---:|
| Q11 | 1 | 2.18 / 0.78 | 1.41 / 0.71 | 0.98 / 0.30 |
| Q11 | 10 | 24.2 / 7.53 | 17.3 / 5.79 | 8.81 / 3.25 |
| Q19 | 1 | 2.33 / 0.94 | 1.58 / 0.80 | 1.64 / 0.75 |
| Q19 | 10 | 22.8 / 8.79 | 15.3 / 7.66 | 18.4 / 7.96 |
| Q21 | 1 | 59.0 / 13.4 | 19.9 / 5.77 | 22.8 / 5.60 |
| Q21 | 10 | 786 / 174 | 371 / 96.4 | 388 / 103 |

What is left of Q11 is the problem of Q16 and Q10: groups with one or two rows each, in tables of the workers that are merged at the end.

### SQL, and the handwritten plans before and after the roadmap

*Original* is commit 7ceb2d0, before any plan was data, and *today* are the same plans with the engine as it is. Both are medians in ms with filters
in vectors, the smaller one of two for the original. SQL takes 1.10 and 1.18 times as long as the original at SF1 with one and eight workers and
1.17 and 1.18 times at SF10, as the geometric mean of all queries. Before the changes above it was 1.20, 1.25, 1.26 and 1.24. Text to code
takes another 4 to 44 us, which is not in the table. Q11 has no result at SF10 in any of them, because its fraction is fixed.

| Query | SF1, 1 worker: original | today | SQL | 8 workers: original | today | SQL | SF10, 1 worker: original | today | SQL | 8 workers: original | today | SQL |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Q1 | 17.7 | 17.8 | 15.9 | 3.60 | 3.55 | 3.14 | 179 | 179 | 160 | 35.7 | 35.7 | 31.4 |
| Q2 | 1.25 | 1.24 | 2.47 | 0.40 | 0.41 | 0.61 | 15.9 | 15.8 | 25.9 | 3.74 | 3.64 | 5.64 |
| Q3 | 10.2 | 10.2 | 8.99 | 2.79 | 2.84 | 2.41 | 187 | 187 | 174 | 50.6 | 50.1 | 45.2 |
| Q4 | 20.4 | 20.3 | 23.3 | 3.89 | 3.94 | 4.36 | 211 | 212 | 268 | 42.8 | 44.5 | 52.3 |
| Q5 | 7.34 | 7.39 | 8.01 | 1.84 | 2.00 | 2.14 | 76.0 | 77.3 | 88.5 | 18.7 | 19.2 | 22.8 |
| Q6 | 1.30 | 1.30 | 1.33 | 0.70 | 0.69 | 0.76 | 12.8 | 12.7 | 13.1 | 7.37 | 7.31 | 7.28 |
| Q7 | 6.12 | 6.10 | 7.70 | 1.89 | 1.91 | 2.35 | 67.0 | 67.1 | 115 | 18.8 | 18.9 | 30.1 |
| Q8 | 8.38 | 8.56 | 8.89 | 2.15 | 2.27 | 2.26 | 103 | 104 | 104 | 25.3 | 26.1 | 23.6 |
| Q9 | 14.9 | 14.9 | 19.2 | 4.47 | 4.39 | 4.88 | 319 | 337 | 378 | 76.4 | 76.1 | 87.3 |
| Q10 | 6.07 | 5.99 | 8.42 | 1.88 | 1.92 | 3.11 | 102 | 101 | 155 | 29.0 | 29.0 | 43.5 |
| Q11 | 0.98 | 0.99 | 1.41 | 0.32 | 0.30 | 0.71 | 8.82 | 8.81 | 17.3 | 3.28 | 3.25 | 5.79 |
| Q12 | 4.51 | 4.58 | 6.47 | 1.35 | 1.39 | 1.66 | 45.7 | 45.8 | 65.4 | 15.1 | 15.2 | 16.7 |
| Q13 | 20.8 | 21.1 | 21.6 | 4.17 | 4.16 | 4.25 | 213 | 217 | 218 | 50.4 | 50.7 | 48.8 |
| Q14 | 1.65 | 1.65 | 1.79 | 0.70 | 0.67 | 0.72 | 20.1 | 20.5 | 20.2 | 7.24 | 7.18 | 7.06 |
| Q15 | 1.36 | 1.37 | 1.46 | 1.11 | 1.07 | 1.08 | 15.9 | 16.1 | 15.7 | 12.6 | 12.7 | 12.0 |
| Q16 | 4.74 | 4.73 | 5.60 | 1.67 | 1.76 | 3.11 | 28.8 | 29.4 | 66.0 | 10.0 | 10.4 | 26.5 |
| Q17 | 10.0 | 9.82 | 10.2 | 1.99 | 1.99 | 2.05 | 117 | 117 | 118 | 23.2 | 23.8 | 23.4 |
| Q18 | 15.9 | 15.9 | 20.6 | 3.34 | 3.57 | 4.24 | 161 | 161 | 203 | 35.3 | 35.0 | 42.6 |
| Q19 | 1.64 | 1.67 | 1.58 | 0.75 | 0.78 | 0.80 | 18.4 | 19.9 | 15.3 | 7.96 | 7.97 | 7.66 |
| Q20 | 5.21 | 4.67 | 3.95 | 1.53 | 1.45 | 1.70 | 65.1 | 59.1 | 55.8 | 14.8 | 14.6 | 16.7 |
| Q21 | 22.8 | 23.0 | 19.9 | 5.60 | 5.74 | 5.77 | 388 | 399 | 371 | 103 | 105 | 96.4 |
| Q22 | 2.93 | 2.92 | 1.97 | 0.88 | 0.93 | 1.12 | 31.2 | 31.1 | 25.8 | 7.17 | 7.75 | 10.5 |

## M7, 2027-01-01

Queries whose literals became parameters, and a cache for their code. The machine is the same as for M0.

### What a lookup takes

`umbrette prepared data/sf1 9`: P50 and P99 of 2,000 lookups in us. Every literal that something is compared with is a parameter.

- **Hit**: the text is known and nothing has changed.
- **Other tables**: all tables were replaced by others with the same rows, so that everything has to be checked that the code relies on.
- **Miss**: from text to code, and into the cache.

| Query | Hit, P50 | P99 | Other tables, P50 | P99 | Miss, P50 | P99 | Bytes of code |
|---|---:|---:|---:|---:|---:|---:|---:|
| Q1 | 0.12 | 0.12 | 1.29 | 1.50 | 10.21 | 12.21 | 252 |
| Q2 | 0.17 | 0.17 | 4.62 | 5.71 | 36.04 | 39.00 | 2174 |
| Q3 | 0.12 | 0.17 | 2.62 | 3.25 | 14.50 | 16.83 | 460 |
| Q4 | 0.12 | 0.12 | 2.33 | 2.75 | 9.46 | 10.12 | 344 |
| Q5 | 0.12 | 0.17 | 4.29 | 4.96 | 33.75 | 36.79 | 748 |
| Q6 | 0.08 | 0.12 | 1.04 | 1.17 | 7.04 | 7.46 | 112 |
| Q7 | 0.17 | 0.21 | 3.83 | 4.71 | 34.12 | 38.71 | 3930 |
| Q8 | 0.17 | 0.17 | 5.29 | 5.92 | 48.21 | 52.50 | 4466 |
| Q9 | 0.12 | 0.17 | 4.50 | 5.00 | 33.75 | 36.50 | 3330 |
| Q10 | 0.12 | 0.17 | 3.33 | 3.92 | 23.79 | 26.33 | 900 |
| Q11 | 0.12 | 0.17 | 2.62 | 3.04 | 17.75 | 19.79 | 1168 |
| Q12 | 0.12 | 0.17 | 1.96 | 2.33 | 14.17 | 15.00 | 528 |
| Q13 | 0.08 | 0.12 | 1.67 | 1.88 | 7.71 | 8.21 | 276 |
| Q14 | 0.12 | 0.12 | 1.75 | 2.17 | 14.29 | 15.54 | 764 |
| Q15 | 0.12 | 0.17 | 1.96 | 2.17 | 13.08 | 13.71 | 496 |
| Q16 | 0.12 | 0.17 | 2.58 | 3.04 | 19.83 | 21.33 | 1108 |
| Q17 | 0.08 | 0.12 | 1.75 | 2.12 | 10.83 | 11.58 | 892 |
| Q18 | 0.12 | 0.17 | 2.33 | 2.54 | 14.75 | 15.62 | 420 |
| Q19 | 0.17 | 0.21 | 2.38 | 2.62 | 29.71 | 32.29 | 1560 |
| Q20 | 0.12 | 0.17 | 4.08 | 4.67 | 18.62 | 20.08 | 892 |
| Q21 | 0.17 | 0.17 |  |  | 26.33 | 30.29 | 1916 |
| Q22 | 0.12 | 0.17 | 2.46 | 2.62 | 12.67 | 13.04 | 570 |

The clock ticks every 42 ns, so a hit takes two to four of its ticks. Q21 groups by the names of 10,000 suppliers. To compare so many strings would take as long as
a miss, so its code is made again.

### Code for any value against code for one

Medians in ms with one and with eight workers, in turns: with the literals in the code, with parameters for which the planner has to guess, and with parameters
whose usual values it was told (`expected`). Only the queries where something differs by more than 8% at that size are here.

| Query | SF | Literals | Parameters | Expected parameters |
|---|---:|---:|---:|---:|
| Q1 | 1 | 15.8 / 3.12 | 17.8 / 3.56 | 15.9 / 3.13 |
| Q1 | 10 | 158.5 / 30.4 | 177.6 / 34.9 | 158.8 / 30.5 |
| Q7 | 1 | 7.58 / 2.26 | 7.37 / 3.08 | 7.51 / 2.25 |
| Q7 | 10 | 113.7 / 29.0 | 114.6 / 36.0 | 113.7 / 29.0 |
| Q8 | 1 | 8.85 / 2.28 | 9.11 / 2.49 | 8.88 / 2.24 |
| Q8 | 10 | 101.0 / 22.9 | 81.4 / 18.1 | 101.2 / 23.0 |
| Q16 | 1 | 5.52 / 3.00 | 6.26 / 3.23 | 6.24 / 3.24 |
| Q16 | 10 | 64.3 / 25.5 | 71.8 / 26.5 | 71.7 / 26.4 |
| Q18 | 1 | 20.4 / 4.07 | 26.5 / 11.5 | 20.7 / 4.11 |
| Q19 | 1 | 2.33 / 0.92 | 3.20 / 1.02 | 3.20 / 1.01 |
| Q19 | 10 | 22.4 / 8.54 | 31.1 / 9.22 | 31.1 / 9.25 |

- **With expected values there is hardly a difference**: 20 queries are as fast as with literals. To read a value from the state instead of an instruction
  happens once before the loop, and filters on a column run on vectors either way.
- **Without them, the plan can be another one.** The planner guesses that 30% of the rows pass a comparison, and 10% two that enclose a column. Q1 filters
  with vectors although nearly all rows pass. Q18 expects that many orders pass `HAVING` and joins them with their customers before. With eight workers at SF1,
  that takes almost three times as long. Q7 and Q8 expect fewer orders in two years than there are, and join lineitem later or earlier.
- **Q8 is faster with the wrong guess at SF10**, by a fifth. So the planner does not find the best order for the literals either.
- **Q16 and Q19 always lose something.** The eight sizes of Q16 are bits in a map if they are known, and eight comparisons if not. Some
  comparisons of Q19, such as that a size is at least 1, hold for all rows, and nobody knows that if they are parameters.

Compiling the plans of M2 takes what it did: 1.62, 2.62 and 4.00 us for Q6, Q1 and Q3 with making the plan, and the 112 dumps of machine code are
the same byte for byte.

### Correctness

- All 22 queries match DuckDB 2.0.1 with all 772 parameter sets at SF0.01, also where nearly all prices are zero, and at SF1, and ten
  of them at SF10. Each also ran with its literals as parameters, with one and with eight workers.
- About 24,000 random queries match DuckDB in the same way, and four on which it contradicts itself are left out. 360 of them ran under the address sanitizer.
- 112,000 random plans match the interpreter. Half of them have parameters in place of some constants.
- 1,500 random steps exchange, grow and change tables between queries, and each result is the same as with code made for these tables. Six threads
  ask a cache with room for three queries for five different ones, while another thread replaces the table. Then they run one piece of code at once with different parameters. Both also
  ran under the thread sanitizer.


## M6, 2027-01-01

All 22 queries from SQL, with the plans that the planner chooses for eight workers. The machine is the same as for M0.

### From SQL to code, and how fast that is

`scripts/bench_sql.py 1 9`: P50 of 2,000 runs in us for each step, and medians in ms at SF1 next to the handwritten plans. The
targets are 100 us in all, and 10, 15, 45 and 15 us for the four steps. Q8 needs the most, 42 us, half of it to
find the order in which to join its eight tables.

| Query | Parse | Bind | Plan | Compile | SQL to code, P50 | P99 | SQL, 1 worker | Handwritten | SQL, 8 workers | Handwritten |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Q1 | 2.2 | 1.5 | 1.8 | 2.8 | 8.4 | 8.8 | 15.85 | 17.74 | 3.10 | 3.56 |
| Q2 | 2.6 | 5.6 | 12.2 | 14.8 | 35.3 | 39.4 | 2.39 | 1.23 | 0.60 | 0.40 |
| Q3 | 1.6 | 2.5 | 2.9 | 4.2 | 11.2 | 13.9 | 8.37 | 9.64 | 2.36 | 2.72 |
| Q4 | 1.2 | 1.3 | 1.1 | 3.3 | 6.9 | 7.2 | 22.58 | 20.14 | 4.32 | 3.89 |
| Q5 | 1.8 | 2.8 | 17.8 | 7.7 | 30.0 | 32.9 | 7.82 | 7.37 | 2.00 | 1.85 |
| Q6 | 0.8 | 0.8 | 0.8 | 1.6 | 3.9 | 4.3 | 1.41 | 1.37 | 0.68 | 0.68 |
| Q7 | 2.7 | 4.5 | 9.7 | 11.0 | 27.9 | 30.2 | 7.36 | 6.10 | 2.21 | 1.83 |
| Q8 | 2.8 | 4.0 | 22.4 | 13.0 | 42.3 | 50.4 | 8.88 | 8.90 | 2.24 | 2.28 |
| Q9 | 2.2 | 3.9 | 17.8 | 9.2 | 33.2 | 35.4 | 18.73 | 14.74 | 4.72 | 4.37 |
| Q10 | 2.1 | 5.2 | 6.0 | 7.4 | 20.7 | 22.6 | 8.01 | 5.75 | 3.05 | 1.83 |
| Q11 | 1.9 | 2.3 | 4.5 | 7.8 | 16.5 | 18.0 | 2.13 | 0.99 | 0.86 | 0.33 |
| Q12 | 2.0 | 1.9 | 2.4 | 4.2 | 10.6 | 11.3 | 6.31 | 4.48 | 1.62 | 1.29 |
| Q13 | 1.3 | 1.2 | 1.5 | 3.2 | 7.2 | 8.5 | 21.05 | 21.22 | 4.15 | 4.13 |
| Q14 | 1.3 | 2.4 | 2.5 | 5.1 | 11.4 | 12.2 | 1.77 | 1.68 | 0.72 | 0.64 |
| Q15 | 1.8 | 1.5 | 2.6 | 4.4 | 10.3 | 11.2 | 1.43 | 1.37 | 1.11 | 1.07 |
| Q16 | 2.0 | 3.7 | 2.6 | 6.8 | 15.1 | 16.1 | 5.45 | 4.63 | 3.08 | 1.77 |
| Q17 | 1.1 | 1.4 | 2.2 | 5.3 | 10.1 | 12.8 | 9.89 | 9.77 | 1.99 | 1.94 |
| Q18 | 1.9 | 3.3 | 3.6 | 5.2 | 14.0 | 15.4 | 20.08 | 15.63 | 4.10 | 3.35 |
| Q19 | 3.8 | 5.4 | 3.8 | 7.7 | 20.8 | 23.5 | 2.28 | 1.68 | 0.91 | 0.73 |
| Q20 | 2.0 | 2.5 | 3.2 | 7.7 | 15.4 | 16.2 | 3.75 | 4.70 | 1.68 | 1.34 |
| Q21 | 2.7 | 3.2 | 6.4 | 13.0 | 25.1 | 27.1 | 57.50 | 21.95 | 13.07 | 5.45 |
| Q22 | 3.0 | 3.1 | 1.4 | 4.5 | 12.0 | 12.7 | 1.83 | 2.91 | 1.18 | 0.87 |

The same at SF10. Nobody has timed Q11 by hand there: it has no result, because its fraction is fixed.

| Query | SQL, 1 worker | Handwritten | | SQL, 8 workers | Handwritten | |
|---|---:|---:|---:|---:|---:|---:|
| Q1 | 161.9 | 178.2 | 0.91 | 31.1 | 35.5 | 0.88 |
| Q2 | 25.8 | 15.8 | 1.63 | 5.5 | 3.6 | 1.52 |
| Q3 | 167.6 | 181.4 | 0.92 | 41.8 | 47.5 | 0.88 |
| Q4 | 263.0 | 207.1 | 1.27 | 50.2 | 38.1 | 1.32 |
| Q5 | 84.9 | 76.1 | 1.12 | 21.9 | 18.3 | 1.20 |
| Q6 | 13.1 | 12.8 | 1.03 | 7.2 | 7.2 | 1.00 |
| Q7 | 111.4 | 66.9 | 1.66 | 29.7 | 18.4 | 1.62 |
| Q8 | 104.5 | 108.0 | 0.97 | 25.8 | 26.8 | 0.96 |
| Q9 | 354.6 | 299.1 | 1.19 | 82.0 | 71.7 | 1.14 |
| Q10 | 146.7 | 96.4 | 1.52 | 41.2 | 27.7 | 1.49 |
| Q11 | 24.2 |  |  | 6.7 |  |  |
| Q12 | 63.1 | 45.3 | 1.39 | 16.0 | 14.7 | 1.09 |
| Q13 | 216.1 | 216.0 | 1.00 | 46.0 | 47.4 | 0.97 |
| Q14 | 18.9 | 19.0 | 0.99 | 7.1 | 7.2 | 0.98 |
| Q15 | 15.3 | 15.8 | 0.97 | 11.6 | 12.0 | 0.97 |
| Q16 | 64.2 | 27.2 | 2.36 | 25.4 | 9.4 | 2.71 |
| Q17 | 117.4 | 116.5 | 1.01 | 22.8 | 22.7 | 1.00 |
| Q18 | 199.5 | 158.0 | 1.26 | 41.7 | 34.1 | 1.22 |
| Q19 | 22.3 | 17.6 | 1.27 | 8.5 | 7.8 | 1.10 |
| Q20 | 53.6 | 57.5 | 0.93 | 16.6 | 14.1 | 1.17 |
| Q21 | 761.9 | 370.3 | 2.06 | 165.6 | 96.3 | 1.72 |
| Q22 | 25.2 | 31.0 | 0.81 | 12.6 | 7.1 | 1.76 |

- **Slower than by hand** (see [above](#shared-reads-2027-01-01) for what has changed since): Q21 reads lineitem once for each of its two subqueries, where the handwritten plan reads it once for both.
  Q11 computes its join twice, for the groups and for their total. Q16 and Q10 put groups with one or two rows each
  into tables of the workers that are merged at the end.
- **What made the difference.** At the end of M5, before the planner compared costs, Q13 took 26.9 ms with eight workers at SF1, Q17 45.6, Q18
  25.4, Q20 14.7, Q21 88 and Q22 6.7.

Compiling the plans that are data still takes what it did: 1.45 us for Q6, 2.37 for Q1 and 3.67 for Q3, with targets of 1.5, 2.5 and 5.
The machine code of the 112 dumps of the handwritten queries is the same byte for byte as for M4.

### Choices against their alternatives

`umbrette choices` forces everything that the planner could have done instead. Medians in ms with one and with eight workers,
all alternatives of a query taking turns, so that each one finds the caches as another one left them. Only those that say
something are here.

| Query | SF | Chosen | | Alternative | |
|---|---:|---|---:|---|---:|
| Q1 | 1 | an array for each worker, one branch | 15.8 / 3.10 | one array, atomic updates | 34.0 / 343 |
| | | | | hash tables | 19.3 / 3.85 |
| | | | | vectors select the rows | 17.7 / 3.53 |
| Q6 | 1 | vectors select the rows | 1.41 / 0.70 | a branch for each condition | 9.97 / 1.74 |
| | | | | one branch for all | 5.55 / 1.18 |
| | | | | no branch | 4.44 / 0.95 |
| Q13 | 1 | an array for each worker | 21.4 / 4.14 | one array, atomic updates | 21.9 / 13.7 |
| | | | | hash tables | 34.3 / 12.3 |
| | | | | grouped after the outer join | 108 / 26.1 |
| Q13 | 10 | an array for each worker | 216 / 46.1 | one array, atomic updates | 250 / 116 |
| | | | | hash tables | 780 / 290 |
| Q15 | 10 | an array for each worker | 15.4 / 12.1 | one array, atomic updates | 15.7 / 14.7 |
| | | | | hash tables | 31.8 / 22.4 |
| Q18 | 1 | one array, atomic updates | 20.4 / 4.1 | an array for each worker | 28.9 / 25.8 |
| | | | | hash tables | 75.5 / 25.1 |
| Q18 | 10 | one array, atomic updates | 200 / 40.7 | hash tables | 682 / 284 |
| Q22 | 1 | a table with an entry for each key | 1.88 / 1.18 | hash tables | 14.6 / 6.9 |
| Q3 | 1 | hash tables | 10.4 / 2.5 | tables with an entry for each key | 24.1 / 8.9 |
| Q9 | 10 | joins with derived equalities | 356 / 83 | only those in the text | 535 / 119 |
| Q17 | 10 | the groups that somebody looks for | 117 / 22.8 | all | 254 / 350 |
| Q20 | 10 | the groups that somebody looks for | 55 / 16.3 | all | 438 / 198 |

Q13 and Q15 have ten and twenty rows for each group, in no order, so sums of its own for each worker pay although they have to be added up in
the end: three times as fast for Q13 with eight workers, and a fifth for Q15, which has only 2.2 million rows for 100,000
groups. Q18 has four rows for each of its groups, next to each other, so there is nothing to win and seven more arrays to clear.

### Groups in the entries of a join

Q3 groups by the key of its join with orders and by two columns that follow from it. Since the key is unique, the sums are in the entries
of that table:

| Q3 | 1 worker | 8 workers | Memory (MB) |
|---|---:|---:|---:|
| SF1, groups in the join | 10.4 | 2.5 | 7.0 |
| SF1, a join and then groups | 7.9 | 3.0 | 25.1 |
| SF10, groups in the join | 172 | 42.3 | 65.1 |
| SF10, a join and then groups | 84.8 | 43.6 | 246 |

**The planner takes the first one whenever it is correct, without comparing costs.** That is right for the eight workers that it plans for,
and needs a quarter of the memory. With one worker it is the wrong choice: lineitem is in the order of its orders, so the
groups on their own would lie next to each other, while the entries of a hash table do not.

With the same orders twice, the key is not unique, and the query takes the general path: a unit test compares both with a
reference, and checks which path it was.

### Correctness

- All 22 queries match DuckDB 2.0.1 from SQL with all 772 parameter sets at SF0.01, also where nearly all prices are zero, and at SF1, and
  Q2, Q5, Q9, Q13, Q15, Q17, Q18 and Q20 to Q22 also at SF10. Each ran with all 17 alternatives, with one and with eight workers.
- About 112,000 random queries match DuckDB in the same way, and eight on which it contradicts itself are left out. 1,200 of them ran
  under the address sanitizer.
- 15,000 more random plans match the interpreter. The unit tests passed under the address, undefined behavior and thread sanitizers.


## M4, 2027-01-01

Direct tables, groups that workers share, probes into groups, and plans without limits for columns and sums. The machine is
the same as for M0. `q8-plan`, `q13-plan`, `q16-plan` and `q21-plan` are the same plans as the handwritten ones, as data.

### Compilation

P50 of 10,000 runs in us with strategy C, from the receipt of the plan to published code. "With the plan" includes making it with
the builder. All code of a plan is published at once, which saves about half a microsecond for each pipeline but the first. Q8
has 9 pipelines with 3,950 bytes of code, Q13 has 2 with 288. With making the plan, their P99 is 12.6 and 3.2 us.

| Query | Target | Compile the plan | Before publishing at once | With the plan | Handwritten |
|---|---:|---:|---:|---:|---:|
| Q6 | 1.5 | 1.48 | 1.46 | 1.62 | |
| Q1 | 2.5 | 2.39 | 2.38 | 2.62 | |
| Q3 | 5.0 | 3.67 | 4.02 | 3.96 | |
| Q13 | 3.0 | 2.64 | 2.79 | 3.00 | 1.67 |
| Q8 | 12.0 | 10.89 | 12.34 | 11.88 | 7.46 |
| Q16 | | 6.19 | 6.81 | 7.21 | |
| Q21 | | 8.32 | 9.22 | 9.38 | |

### Execution

Minimum and median in ms, both versions taking turns in one process for 1.5 to 2.5 seconds each. Memory is the most that tables and
intermediate rows took at the same time, with eight workers.

| Query | SF | Handwritten, 1 worker | Plan, 1 worker | Handwritten, 8 workers | Plan, 8 workers | Memory of the plan (MB) |
|---|---:|---:|---:|---:|---:|---:|
| Q8 | 1 | 8.13 / 8.23 | 8.17 / 8.24 | 2.13 / 2.18 | 2.20 / 2.29 | |
| Q13 | 1 | 20.86 / 20.92 | 21.01 / 21.06 | 3.98 / 4.13 | 4.02 / 4.15 | |
| Q16 | 1 | 5.15 / 5.20 | 7.06 / 7.10 | 2.38 / 2.61 | 4.03 / 4.34 | |
| Q21 | 1 | 21.85 / 21.94 | 21.77 / 21.86 | 5.32 / 5.42 | 5.50 / 5.66 | |
| Q8 | 10 | 100.9 / 101.1 | 100.8 / 101.3 | 24.4 / 24.6 | 24.4 / 24.6 | 63.5 |
| Q13 | 10 | 214.3 / 216.3 | 213.8 / 217.6 | 47.2 / 47.6 | 47.4 / 47.7 | 24.1 |
| Q16 | 10 | 30.2 / 30.9 | 63.8 / 64.3 | 10.9 / 11.2 | 24.2 / 25.1 | 67.9 |
| Q21 | 10 | 369.7 / 372.2 | 386.5 / 395.9 | 95.3 / 96.8 | 101.4 / 102.7 | 117.0 |

- **Q16 is slower as a plan.** Nearly all of its distinct rows have a key of their own. The plan collects them in row
  stores, divides them by hash and merges them, while the handwritten plan inserts them into one table that it has sized before.
  It was 2.4 times as slow at SF1 until sorting put as many columns as fit into one number of 128 bits.
- **Nothing else has changed.** Against the commit that ended M3, both taking turns, the medians of all 22 handwritten
  queries and the three older plans at SF1 differ by at most 3%, but for one of 8% for Q6, whose minimum is 2% off. At SF10
  they differ by at most 1.3% for Q3, Q8, Q13, Q16, Q18, Q20 and the plans of Q3 and Q6. The machine code of the 112 dumps of M3
  is the same byte for byte.

### Plans that grow

`scripts/bench_sizes.py`: P50 from SQL to code in us, and the most memory while running with eight workers, over random tables with
20,000 and 50 rows.

| n | columns selected | predicates | sums | sums by a key with 50 values | sums by a unique key | joins with one table each | joins in a chain |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2.1 us, 0.04 MB | 1.9 us | 1.9 us | 2.5 us | 2.8 us, 1.5 MB | 3.8 us | 3.8 us |
| 4 | 3.0 us, 0.04 MB | 2.4 us | 3.2 us | 3.9 us | 4.2 us, 1.5 MB | 11.3 us | 9.5 us |
| 8 | 4.3 us, 0.04 MB | 3.3 us | 5.3 us | 6.0 us | 6.3 us, 2.9 MB | 50.9 us | 20.2 us |
| 16 | 6.8 us, 0.11 MB | 5.0 us | 9.4 us | 10.4 us | 10.9 us, 5.5 MB | 47.0 us | 36.0 us |
| 20 | 8.3 us, 0.11 MB | 5.9 us | 11.8 us | 12.9 us | 13.5 us, 5.5 MB | 62.4 us | |
| 32 | 11.8 us, 0.11 MB | 8.4 us | 17.3 us | 19.3 us | 20.1 us, 10.7 MB | | |
| 64 | 21.7 us, 0.24 MB | 16.8 us | 33.0 us | 38.2 us | 39.8 us, 21.2 MB | | |
| 128 | 41.2 us, 0.50 MB | 34.9 us | 64.8 us | 82.1 us | 85.7 us, 33.8 MB | | |
| 200 | 62.7 us, 1.0 MB | 55.4 us | 101.5 us | 136.2 us | 144.0 us, 42.2 MB | | |

Time grows in proportion to the plan. Eight joins take longer than sixteen because up to eight the planner looks at all join
orders. Where no memory is given, it is at most 0.03 MB.

### Correctness

- The four new plans match DuckDB 2.0.1 with all their parameter sets at SF0.01, also where nearly all prices are zero, and with the
  first set at SF1 and SF10. Where Q8 divides zero by zero, the plan gives null and DuckDB nan.
- 11,997 random queries in SQL match DuckDB, and three on which DuckDB contradicts itself are left out.
- 440,000 random plans match the interpreter with four strategies and with one and six workers. The first 12,000 found nothing any more;
  the others found six errors, each in fewer than one plan of five thousand: values of an entry whose group has no row, the
  count read in place of a column, negative numbers next to a column with 128 bits, a maximum that an outer join lacks, a
  key that is always null, and scalars that took the last registers. Timing found one that they did not: a plan for Q8 that was
  faster than it could be had lost the lower bound of a filter.
- The unit tests and 1,100 random plans ran under the address, undefined behavior and thread sanitizers.

## M3 and M5, 2027-01-01

Queries in SQL over a catalog. The machine is the same as for M0. `scripts/bench_sql.py 1` prints the first table.

### From SQL to code to result, SF1

P50 of 2,000 compilations in us, with a warm compiler and the same text each time, so the branches are predicted well. The
steps end when the code is published. Nothing is reused. "Plan" has both logical and physical planning. Then the median of 11
runs in ms, without the time to compile, next to the handwritten plan. Both use strategy C.

| Query | Parse | Bind | Plan | Compile | SQL to code, P50 | P99 | SQL, 1 worker (ms) | Handwritten | SQL, all workers (ms) | Handwritten |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Q1 | 2.2 | 1.5 | 1.6 | 2.9 | 8.3 | 8.9 | 17.77 | 17.74 | 3.56 | 3.59 |
| Q2 | 2.6 | 5.6 | 13.5 | 21.4 | 43.0 | 47.3 | 5.13 | 1.26 | 2.27 | 0.41 |
| Q3 | 1.5 | 2.7 | 2.0 | 4.5 | 10.8 | 11.5 | 9.55 | 9.73 | 2.70 | 2.65 |
| Q4 | 1.1 | 1.3 | 0.8 | 3.5 | 6.7 | 8.5 | 23.00 | 20.51 | 4.37 | 3.89 |
| Q5 | 1.7 | 3.4 | 4.5 | 8.6 | 18.2 | 20.0 | 25.84 | 7.44 | 6.25 | 1.83 |
| Q6 | 0.8 | 0.8 | 0.7 | 1.6 | 3.8 | 4.0 | 1.32 | 1.21 | 0.72 | 0.70 |
| Q7 | 2.7 | 4.9 | 5.2 | 11.6 | 24.4 | 27.1 | 9.13 | 6.21 | 2.74 | 1.82 |
| Q8 | 2.8 | 4.6 | 10.0 | 16.8 | 34.3 | 37.4 | 9.06 | 8.95 | 2.64 | 2.23 |
| Q9 | 2.2 | 4.5 | 5.2 | 11.7 | 23.6 | 25.9 | 29.64 | 14.78 | 9.78 | 4.24 |
| Q10 | 2.0 | 5.8 | 3.7 | 6.9 | 18.3 | 20.8 | 7.94 | 5.83 | 3.42 | 1.89 |
| Q11 | 1.8 | 2.4 | 2.8 | 8.6 | 15.7 | 18.4 | 2.75 | 1.00 | 0.98 | 0.33 |
| Q12 | 2.0 | 2.1 | 2.0 | 4.3 | 10.4 | 11.5 | 6.38 | 4.56 | 1.62 | 1.30 |
| Q13 | 1.3 | 1.2 | 0.9 | 4.3 | 7.7 | 10.0 | 109.07 | 21.34 | 26.92 | 4.09 |
| Q14 | 1.2 | 2.3 | 2.2 | 5.8 | 11.6 | 13.0 | 3.14 | 1.68 | 1.18 | 0.66 |
| Q15 | 1.8 | 1.5 | 1.8 | 5.6 | 10.7 | 15.0 | 1.83 | 1.37 | 1.38 | 1.04 |
| Q16 | 2.0 | 3.7 | 2.0 | 7.7 | 15.4 | 17.3 | 11.34 | 4.70 | 4.83 | 1.69 |
| Q17 | 1.1 | 1.4 | 1.7 | 7.5 | 11.7 | 15.5 | 74.82 | 9.89 | 45.64 | 1.95 |
| Q18 | 1.8 | 3.7 | 2.5 | 6.8 | 14.8 | 18.2 | 69.71 | 15.66 | 25.40 | 3.33 |
| Q19 | 3.8 | 5.7 | 4.8 | 7.8 | 22.1 | 24.0 | 2.33 | 1.70 | 0.91 | 0.74 |
| Q20 | 1.9 | 2.5 | 2.3 | 9.2 | 15.9 | 18.6 | 40.36 | 4.73 | 14.74 | 1.33 |
| Q21 | 2.6 | 3.3 | 3.2 | 12.7 | 21.8 | 24.2 | 270.77 | 22.18 | 88.14 | 5.38 |
| Q22 | 3.2 | 3.1 | 1.1 | 4.7 | 12.1 | 14.6 | 14.44 | 2.97 | 6.65 | 0.90 |

- The target is a P50 below 100 us for Q6, Q1, Q3, Q13 and Q8. All 22 queries stay below 50 us. Binding Q1, Q3 and Q6 takes less
  than a fifth of its budget of 15 us.
- Q1, Q3 and Q6 become the plans that somebody would write by hand. The large gaps are Q13, Q17, Q18, Q20 and Q21: their
  subqueries group a whole table, of which the handwritten plans need only a small part. They are left for M6.
- Q7, Q8 and Q9 took about 14 us longer to compile before the table from days to years was filled a year at a time.

### What M3 cost what was there before

Against the commit that ended M2, both versions taking turns.

- **Generated code.** 112 dumps, those of 28 handwritten, layout and data plans with four strategies, are the same byte for byte.
- **Compilation.** P50 of Q6, Q1 and Q3 as data: 1.62, 2.58 and 4.38 us, next to 1.58, 2.58 and 4.42 before, on this day.
  M2 measured 1.50 us for Q6, which is just the target, on a quieter machine. On this day neither version meets it.
- **Execution.** With one and eight workers, the medians of all queries at SF1 and of Q3, Q9, Q13, Q18, Q20, and the three
  plans that are data at SF10 are at most 4% slower. Q20 was 6% slower, because patterns may be of any length now. Comparing
  prefixes eight characters at a time made it up to 10% faster than before.

### Correctness

- All 22 queries in SQL match DuckDB 2.0.1 with all 772 parameter sets at SF0.01, also where nearly all prices are zero, and
  with the first set at SF1 and SF10. Each one ran with four strategies, without the join order search, without groups in
  join entries and without arrays of groups, each with one and eight workers.
- 96,000 random queries over random tables (`scripts/check_random.py`, seeds 0 to 400, 2000 to 2600 and 3000 to 3600 with
  60 queries each) match, and 3,300 more with sanitizers. In 12 cases
  DuckDB lost a `LIMIT` or got a `HAVING` wrong, and agreed once its optimizer was off. The script counts these apart. They
  found a crash after grouping by constants only, indexes out of range behind a filter that is never true, and wrong
  nulls for `NOT IN`.
- At SF10, Q9 first gave up with "too much memory", because the limit counted addresses that were reserved and not
  memory that was used.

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
