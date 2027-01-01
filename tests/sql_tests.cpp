// Queries in SQL over small tables. scripts/check_random.py compares many more with DuckDB; what is here has a reason to be
// fragile, or is about errors, which are not the same there.
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory_resource>
#include <optional>
#include <ranges>
#include <set>

#include "check.h"
#include "sql/csv.h"
#include "sql/sql.h"

using namespace umb;

namespace {
std::shared_ptr<const Table> tableOf(std::string_view definition, std::string_view csv) {
  std::pmr::monotonic_buffer_resource arena;
  return makeTable(sql::readCsv(*sql::parseCreateTable(definition, &arena), csv));
}

class Database {
public:
  explicit Database(WorkerPool& pool) : pool_(pool) {}
  void create(std::string_view definition, std::string_view csv) { catalog_.add(tableOf(definition, csv)); }

  /// The rows with a newline behind each. Without ORDER BY they are sorted.
  void expect(std::string_view query, std::string_view want, std::source_location at = std::source_location::current()) {
    std::string got;
    try {
      Lines lines = sql::runInAllWays(compiler_, catalog_, query, pool_);
      if (!query.contains("order by")) std::ranges::sort(lines);
      for (const std::string& line : lines) got += line + "\n";
    } catch (const std::exception& e) {
      got = e.what();
    }
    check(got == want, std::format("{}\ngives\n{}and not\n{}", query, got, want), at);
  }
  /// `where` is the line and column that the message has to begin with.
  void expectError(std::string_view query, std::string_view where, std::string_view what, std::source_location at = std::source_location::current()) {
    try {
      const sql::CompiledSql compiled(compiler_, catalog_, query);
      check(false, std::format("{} has no error", query), at);
    } catch (const sql::SqlError& e) {
      const std::string_view message = e.what();
      check(message.starts_with(where) && message.contains(what), std::format("{} gives: {}", query, message), at);
    }
  }
  const Catalog& catalog() const { return catalog_; }
  Compiler& compiler() { return compiler_; }

private:
  WorkerPool& pool_;
  Compiler compiler_;
  Catalog catalog_;
};

void testCsv() {
  Database db(WorkerPool::serial());
  db.create("create table t (a integer not null, s varchar, d decimal(8, 2), day date, ok boolean, x double)",
            "1,plain,1.5,1999-12-31,true,0.5\r\n"
            "2,\"with, comma and \"\"quotes\"\"\",-0.05,1970-01-01,false,-1e3\n"
            "3,\"\",,,,\n"
            "4,,100,2000-02-29,t,3"); // the last newline may be missing
  db.expect("select * from t order by a", "1|plain|1.50|1999-12-31|true|0.500000\n"
                                          "2|with, comma and \"quotes\"|-0.05|1970-01-01|false|-1000.000000\n"
                                          "3||NULL|NULL|NULL|NULL\n"
                                          "4|NULL|100.00|2000-02-29|true|3.000000\n");
  const char* const two = "create table t (a integer not null, d decimal(4, 1))";
  for (const char* csv : {"x,1", "1", "1,2,3", ",1", "1,2.25", "1,\"2", "1.5,1", "1,1e", "99999999999999999999,1"})
    checkThrows<std::runtime_error>([&] { tableOf(two, csv); }, csv);
  checkThrows<std::runtime_error>([&] { tableOf("create table t (d date)", "2001-02-29\n"); }, "a day that is not there");
  checkThrows<std::invalid_argument>([&] { tableOf("create table t (a integer unique)", "1\n2\n1\n"); }, "a value that is there twice");
}

void testQueries(WorkerPool& pool) {
  Database db(pool);
  db.create("create table d (id bigint not null unique, name varchar not null, size bigint)", "1,one,10\n2,two,\n3,three,30\n4,four,10\n");
  db.create("create table f (d bigint, v decimal(6, 2) not null, tag varchar)", "1,1.00,a\n1,2.00,b\n2,3.00,\n,4.00,a\n9,5.00,äöü\n3,-6.00,a\n");
  db.create("create table none (k bigint not null, j bigint, flag boolean, tag varchar)", "");

  // Names, positions and orders.
  db.expect("select name as n, size from d order by size desc nulls last, n limit 3", "three|30\nfour|10\none|10\n");
  db.expect("select name, size from d order by 2 nulls first, 1 desc limit 2 offset 1", "one|10\nfour|10\n");
  db.expect("select size, count(*) from d group by 1 order by size", "10|2\n30|1\nNULL|1\n");
  db.expectError("select size as id, count(*) from d group by id", "line 1, column 8: ", "neither a key"); // a column comes before an item
  db.expect("select \"name\" from d where ID = 1", "one\n");

  // Outer joins keep the rows that fit nothing, and a condition on the other side takes them away again.
  db.expect("select name, v from d left join f on id = d order by name, v", "four|NULL\none|1.00\none|2.00\nthree|-6.00\ntwo|3.00\n");
  db.expect("select name, count(v), sum(v) from d left join f on id = d and v > 1 group by name", "four|0|NULL\none|1|2.00\nthree|0|NULL\ntwo|1|3.00\n");
  db.expect("select v from d left join f on id = d where v > 1", "2.00\n3.00\n");
  db.expect("select v, name from f left join d on id = d where name is null", "4.00|NULL\n5.00|NULL\n");

  // Nulls in conditions.
  db.expect("select id from d where not size = 10", "3\n");
  db.expect("select id from d where size <> 10 or size is null", "2\n3\n");
  db.expect("select count(*) from d where size in (10, null)", "2\n");
  db.expect("select count(*) from d where size not in (30, null)", "0\n");
  db.expect("select size, sum(size) = 1.5, sum(size) <> 1.5, sum(size) not in (1.5, 60) from d group by size", "10|false|true|true\n30|false|true|true\nNULL|NULL|NULL|NULL\n");
  db.expect("select id from (select id, sum(size) as s from d group by id) x where s <> 1.5", "1\n3\n4\n");
  db.expect("select id from d where id not in (select d from f)", "");
  db.expect("select id from d where id not in (select d from f where d is not null)", "4\n");
  db.expect("select id from d where id not in (select k from none)", "1\n2\n3\n4\n");
  db.expect("select id from d where size not in (select k from none)", "1\n2\n3\n4\n");
  db.expect("select id from d where size not in (select v from f)", "1\n3\n4\n");
  db.expect("select id from d where not exists (select * from f where d = id)", "4\n");

  // No rows: one group without keys, and none with them, also if the keys are the same everywhere.
  db.expect("select count(*), sum(k), min(tag) from none", "0|NULL|NULL\n");
  db.expect("select count(*) from none group by k", "");
  db.expect("select 7 as a, count(*) from none group by a", "");
  db.expect("select 7 as a, 8 as b, count(*) from none group by a, b", "");
  db.expect("select 7 as a, 8 as b, count(*) from d group by a, b", "7|8|4\n");
  db.expect("select 7 as a, count(*) from none group by all", "7|0\n");
  db.expect("select count(*) from none having count(*) > 0", "");
  db.expect("select substring(tag from 1 for 1), flag from none", "");

  // A filter that is never true leaves ranges behind that fit nothing.
  db.expect("select distinct k - id from none left join d on k = id where k > 5", "");
  db.expect("select distinct k - id from none left join d on k = id where flag", "");
  db.expect("select id, sum(size * 2) from d where id > 100 group by id", "");

  // Subqueries.
  db.expect("select name from d where id = (select max(d) from f where v < 5)", "three\n");
  db.expect("select v from f where v > (select avg(x.v) from f x where x.d = f.d)", "2.00\n");
  db.expect("select id from d where exists (select * from f where d = id and v > 2) or size = 10", "1\n2\n4\n");
  db.expect("with s as (select d as k, sum(v) as total from f group by d) select name, total from d, s where id = k and total = (select max(total) from s where k < 9)", "one|3.00\ntwo|3.00\n");

  // Strings are counted in characters, and LIKE knows them as well.
  db.expect("select substring(tag from 2 for 1) from f where tag like '_ö%'", "ö\n");
  db.expect("select count(distinct tag), count(*) from f", "3|6\n");
  db.expect("select case when tag = 'a' then 'b' else tag end as t, count(*) from f group by t", "NULL|1\nb|4\näöü|1\n");

  // Numbers.
  db.expect("select sum(v) * 0.5, avg(v), min(v) / 4, sum(v / 0) from f", "4.500|1.500000|-1.500000|NULL\n");
}

/// A join with many more rows than its inputs: every pair of rows that match comes exactly once, rows without a match and
/// those whose key is null come as the kind of join says, and that for results of many batches.
void testManyMatches(WorkerPool& pool) {
  constexpr int kRows = 1500, kKeys = 12;
  const auto keyOf = [](int id, int salt) { // null for every 11th row, and some keys that the other side does not have
    return id % 11 == 0 ? -1 : id * salt % (kKeys + salt % 5);
  };
  const auto csv = [&](int salt) {
    std::string text;
    for (int id = 0; id < kRows; ++id) {
      const int key = keyOf(id, salt);
      text += key < 0 ? std::format("{},,{}\n", id, id % 4) : std::format("{},{},{}\n", id, key, id % 4);
    }
    return text;
  };
  Database db(pool);
  db.create("create table l (a bigint not null unique, k bigint, m bigint not null)", csv(7));
  db.create("create table r (b bigint not null unique, j bigint, n bigint not null)", csv(13));
  for (const bool composite : {false, true}) {
    const auto match = [&](int a, int b) { return keyOf(a, 7) >= 0 && keyOf(a, 7) == keyOf(b, 13) && (!composite || a % 4 == b % 4); };
    Lines inner, left, semi, anti;
    for (int a = 0; a < kRows; ++a) {
      bool found = false;
      for (int b = 0; b < kRows; ++b)
        if (match(a, b)) inner.push_back(std::format("{}|{}", a, b)), found = true;
      if (!found) left.push_back(std::format("{}|NULL", a));
      (found ? semi : anti).push_back(std::format("{}", a));
    }
    check(inner.size() > 20 * kRows && !anti.empty(), "there are many matches, and rows without any");
    left.insert(left.end(), inner.begin(), inner.end());
    const std::string on = composite ? "k = j and m = n" : "k = j";
    for (auto& [query, want] : {std::pair<std::string, Lines&>{"select a, b from l, r where " + on, inner}, {"select a, b from l left join r on " + on, left},
                                {"select a from l where exists (select * from r where " + on + ")", semi},
                                {"select a from l where not exists (select * from r where " + on + ")", anti}}) {
      Lines got = sql::runInAllWays(db.compiler(), db.catalog(), query, pool);
      std::ranges::sort(got), std::ranges::sort(want);
      check(got == want, std::format("{}: {} rows instead of {}", query, got.size(), want.size()));
    }
  }
}

/// The sum of a key that is never null, where the plan takes the other one that can be: then it also counts those that are not
/// null, and a worker can have only so many numbers of its own.
void testSumOfJoinedKey(WorkerPool& pool) {
  Database db(pool);
  std::string rows, keys;
  int64_t sums[2][3] = {};
  for (int i = 0; i < 400; ++i) {
    const int key = i * 7 % 60;
    rows += key < 40 ? std::format("{},{},{}\n", i % 2, key, i) : std::format("{},,{}\n", i % 2, i);
    if (key < 40) sums[i % 2][0] += key, sums[i % 2][1] += 3 * key, sums[i % 2][2] += i;
  }
  for (int key = 0; key < 40; ++key) keys += std::format("{},{}\n", key, 3 * key);
  db.create("create table f (g bigint not null, n bigint, v bigint not null)", rows);
  db.create("create table d (id bigint not null unique, w bigint not null)", keys);
  std::string want;
  for (int g = 0; g < 2; ++g) want += std::format("{}|{}|{}|{}\n", g, sums[g][0], sums[g][1], sums[g][2]);
  db.expect("select g, sum(id), sum(w), sum(v) from f, d where n = id group by g", want);
}

/// Subqueries with one value for each row around them, which have a value also if they read no rows: each says the same as its
/// other form with the function around the subquery.
void testEmptyInput(WorkerPool& pool) {
  Database db(pool);
  db.create("create table c (k bigint not null unique)", "1\n2\n3\n4\n5\n");
  // 1 has a sum, 2 only nulls, 3 a sum of zero from a zero, 4 one from two values, and 5 has no rows.
  db.create("create table o (k bigint not null, v bigint, w bigint not null)", "1,7,1\n1,,1\n2,,1\n2,,2\n3,0,1\n4,5,1\n4,-5,2\n");
  struct Case {
    std::string_view value, rest, want; // the rest of the condition after the value
  };
  constexpr Case cases[] = {
      {"coalesce(sum(v), 0)", "= 0", "2\n3\n4\n5\n"},
      {"coalesce(sum(v), 9)", "= 9", "2\n5\n"},
      {"coalesce(sum(v), 0) + 1", "= 1", "2\n3\n4\n5\n"},
      {"coalesce(max(v), min(v), 3)", "= 3", "2\n5\n"},
      {"case when sum(v) is null then 1 else 2 end", "= 1", "2\n5\n"},
      {"case when sum(v) = 0 then 1 else 2 end", "= 2", "1\n2\n5\n"},
      {"case when sum(v) is null then null else 2 end", "= 2", "1\n3\n4\n"},
      {"case when sum(v) is null then null else 2 end", "is null", "2\n5\n"},
      {"sum(v) is null", "", "2\n5\n"},
      {"sum(v) is not null", "", "1\n3\n4\n"},
      {"sum(v)", "is null", "2\n5\n"},
      {"sum(v)", "= 0", "3\n4\n"},
      {"count(v)", "= 0", "2\n5\n"},
      {"count(*)", "= 0", "5\n"},
      {"coalesce(sum(v), count(*))", "= 0", "3\n4\n5\n"},
      {"sum(v) + count(*)", "is null", "2\n5\n"},
      {"coalesce(sum(v), 0)", "< 1", "2\n3\n4\n5\n"},
      {"coalesce(sum(v), 0)", "> 0", "1\n"},
  };
  for (const Case& c : cases) db.expect(std::format("select k from c where (select {} from o where o.k = c.k) {} order by k", c.value, c.rest), c.want);
  const std::pair<std::string_view, std::string_view> forms[] = {
      {"(select coalesce(sum(v), 0) from o where o.k = c.k{})", "coalesce((select sum(v) from o where o.k = c.k{}), 0)"},
      {"(select case when sum(v) is null then 1 else 2 end from o where o.k = c.k{})", "case when (select sum(v) from o where o.k = c.k{}) is null then 1 else 2 end"},
  };
  for (const auto& [inside, outside] : forms)
    for (const std::string_view also : {"", " and w = 1", " and w = 2", " and w > 5"})
      for (const int limit : {0, 1, 2, 7}) {
        const auto put = [&](std::string_view form) {
          const size_t at = form.find("{}");
          return std::format("select k from c where {}{}{} = {} order by k", form.substr(0, at), also, form.substr(at + 2), limit);
        };
        std::string want;
        for (const std::string& line : sql::runInAllWays(db.compiler(), db.catalog(), put(outside), pool)) want += line + "\n";
        db.expect(put(inside), want);
      }
  // An aggregate makes one row of all, also if the value is the same without it.
  for (const std::string_view value : {"case when count(*) > 1 then 3 else 3 end", "coalesce(3, sum(v))"})
    for (const std::string_view where : {"", " where w = 1", " where w > 5"}) {
      db.expect(std::format("select {} from o{}", value, where), "3\n");
      db.expect(std::format("select x, count(*) from (select {} as x from o{}) t group by x", value, where), "3|1\n");
      db.expect(std::format("select 3 from o{} order by {}", where, value), "3\n");
      db.expect(std::format("select k from c where k < (select {} from o{}) order by k", value, where), "1\n2\n");
      db.expect(std::format("select k from c where (select {} from o where o.k = c.k{}) = 3 order by k", value, where.empty() ? "" : std::format(" and {}", where.substr(7))), "1\n2\n3\n4\n5\n");
    }
  // Without an aggregate there is no row, and so no value.
  db.expect("select k from c where (select coalesce(v, 0) from o where o.k = c.k and w = 2) = 0 order by k", "2\n");
  db.expect("select k from c where (select coalesce(v, 0) from o where o.k = c.k and w = 2) is null order by k", "1\n3\n5\n");
}

/// A subquery with a join and groups of which a few are needed: it looks for these where it reads their keys.
void testFewGroups(WorkerPool& pool) {
  struct Row {
    int id;
    std::optional<int> g, w;
    int v;
  };
  std::vector<Row> rows;
  std::string csv, parts, few, twice;
  const auto text = [](const std::optional<int>& v) { return v ? std::to_string(*v) : ""; };
  for (int i = 0; i < 4000; ++i) {
    rows.push_back({i, i % 17 ? std::optional(i * 7 % 300) : std::nullopt, i % 19 ? std::optional(i % 11) : std::nullopt, i * i % 50 - 20});
    csv += std::format("{},{},{},{}\n", i, text(rows.back().g), text(rows.back().w), rows.back().v);
  }
  for (int i = 0; i < 9; ++i) parts += std::format("{},{},{}\n", i, i % 3, i * 5); // 9 and 10 are missing
  std::set<int> keys; // that are wanted
  for (int k = 0; k < 400; ++k) {
    few += std::format("{},{}\n", k, k % 80), twice += std::format("{0},{1},1\n{0},{1},2\n", k, k % 80);
    if (k % 80 == 3) keys.insert(k);
  }
  Database db(pool);
  db.create("create table t (id bigint not null unique, g bigint, w bigint, v bigint not null)", csv);
  db.create("create table part (n bigint not null unique, kind bigint not null, size bigint not null)", parts);
  db.create("create table few (k bigint not null unique, a bigint not null)", few);
  db.create("create table twice (k bigint not null, a bigint not null, b bigint not null)", twice);

  const auto groups = [&](auto&& keyOf) { // the sum of v for kind 1
    std::map<int, int> sums;
    for (const Row& r : rows)
      if (r.w && *r.w < 9 && *r.w % 3 == 1)
        if (const std::optional<int> key = keyOf(r)) sums[*key] += r.v;
    return sums;
  };
  const auto sums = groups([](const Row& r) { return r.g; });
  std::string once, both, positive;
  for (const int k : keys)
    if (const auto s = sums.find(k); s != sums.end()) {
      once += std::format("{}|{}\n", k, s->second);
      if (s->second > 0) positive += std::format("{}|{}\n", k, s->second), both += std::format("{0}|1\n{0}|2\n", k);
    }
  check(once != positive && !positive.empty(), "some of the groups have a sum above zero");
  const auto expect = [&](const std::string& query, std::string_view note, const std::string& want) {
    std::vector<std::string> notes;
    const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = {.notes = &notes}});
    check(std::ranges::any_of(notes, [&](const std::string& n) { return n.contains(note); }), std::format("{} needs a note: {}", query, note));
    db.expect(query, want);
  };
  const std::string_view early = "looks for its groups where t is read";
  const auto inner = [](std::string_view having) { return std::format("(select g, sum(v) as s from t, part where w = n and kind = 1 group by g{}) x", having); };
  expect(std::format("select k, s from few, {} where k = g and a = 3 order by k", inner("")), early, once);
  expect(std::format("select k, s from few, {} where k = g and a = 3 order by k", inner(" having sum(v) > 0")), early, positive);
  expect("select k, b from twice where a = 3 and k in (select g from t, part where w = n and kind = 1 group by g having sum(v) > 0) order by 1, 2", early, both);

  // The key is in the smaller table, so its rows look for the groups twice: before they are in a table, and after the join.
  std::string sizes;
  for (const auto& [size, sum] : groups([](const Row& r) { return std::optional(*r.w * 5); }))
    if (size == 5 || size == 20) sizes += std::format("{}|{}\n", size, sum);
  db.create("create table sizes (k bigint not null unique, a bigint not null)", "0,1\n5,7\n10,2\n15,3\n20,7\n25,4\n30,5\n35,6\n40,8\n");
  expect("select k, s from sizes, (select size, sum(v) as s from t, part where w = n and kind = 1 group by size) x where k = size and a = 7 order by k", "looks for its groups where part is read", sizes);
}

/// What several subqueries read, or a total and the groups it is compared with, is read only once.
void testSharedReads(WorkerPool& pool) {
  struct Row {
    int id, g, w;
    std::optional<int> v;
  };
  std::vector<Row> rows;
  std::string csv, keys;
  for (int i = 0; i < 900; ++i) {
    rows.push_back({i, i * 7 % 300, i % 11, i % 13 ? std::optional(i * i % 5) : std::nullopt});
    csv += std::format("{},{},{},{}\n", i, rows.back().g, rows.back().w, rows.back().v ? std::to_string(*rows.back().v) : "");
  }
  for (int i = 0; i < 300; i += 2) keys += std::format("{}\n", i);
  Database db(pool);
  db.create("create table t (id bigint not null unique, g bigint not null, w bigint not null, v bigint)", csv);
  db.create("create table d (k bigint not null unique)", keys);
  const auto expect = [&](const std::string& query, std::string_view note, bool has, const std::string& want) {
    std::vector<std::string> notes;
    const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = {.notes = &notes}});
    check(std::ranges::any_of(notes, [&](const std::string& n) { return n.contains(note); }) == has, std::format("{} {} a note: {}", query, has ? "needs" : "must not have", note));
    db.expect(query, want);
  };

  // Each subquery has conditions of its own, and compares in its own way.
  using Test = bool (*)(const Row& other, const Row& row);
  struct Part {
    std::string_view text;
    Test test;
  };
  const Part parts[] = {
      {"x.v <> a.v", [](const Row& o, const Row& r) { return o.v && r.v && *o.v != *r.v; }},
      {"x.v <> a.v and x.w > 3", [](const Row& o, const Row& r) { return o.v && r.v && *o.v != *r.v && o.w > 3; }},
      {"x.v < a.v and x.w > x.v", [](const Row& o, const Row& r) { return o.v && r.v && *o.v < *r.v && o.w > *o.v; }},
      {"x.w > a.v and x.w > 3 and x.v is null", [](const Row& o, const Row& r) { return r.v && o.w > *r.v && o.w > 3 && !o.v; }},
      {"a.w >= x.w and x.v = 1", [](const Row& o, const Row& r) { return r.w >= o.w && o.v == 1; }},
  };
  for (const Part& first : parts)
    for (const Part& second : parts)
      for (const int nots : {0, 1, 2, 3}) {
        if (&first == &second) continue;
        std::vector<std::string> want;
        for (const Row& r : rows) {
          const auto exists = [&](Test test) { return std::ranges::any_of(rows, [&](const Row& o) { return o.g == r.g && test(o, r); }); };
          if (exists(first.test) != ((nots & 1) != 0) && exists(second.test) != ((nots & 2) != 0)) want.push_back(std::to_string(r.id) + "\n");
        }
        std::ranges::sort(want);
        std::string all;
        for (const std::string& line : want) all += line;
        const auto exists = [](bool isNot, std::string_view text) { return std::format("{}exists (select * from t x where x.g = a.g and {})", isNot ? "not " : "", text); };
        expect(std::format("select id from t a where {} and {}", exists(nots & 1, first.text), exists(nots & 2, second.text)), "in the same pass", true, all);
      }
  // With another key they have nothing in common.
  expect("select count(*) from t a where exists (select * from t x where x.g = a.g and x.id <> a.id) and exists (select * from t x where x.w = a.w and x.id <> a.id)", "in the same pass", false, "900\n");

  // A total of the rows that are in the groups.
  int64_t sum = 0, count = 0, values = 0;
  std::map<int, std::pair<int64_t, int>> groups; // sum and rows
  for (const Row& r : rows) {
    if (r.g % 2 || r.w < 2) continue;
    auto& [s, n] = groups[r.g];
    s += r.v.value_or(0), ++n;
    sum += r.v.value_or(0), ++count, values += r.v.has_value();
  }
  const auto joined = [](std::string_view a, std::string_view b, int least = 2) { return std::format("from t {0}, d {1} where {0}.g = {1}.k and {0}.w >= {2}", a, b, least); };
  const auto totals = std::format("(select sum(v) {0}), (select count(*) {0}), (select count(v) + max(w) {0})", joined("x", "y"));
  std::vector<std::string> want;
  for (const auto& [g, group] : groups)
    if (static_cast<double>(group.second) > static_cast<double>(sum) / static_cast<double>(values)) want.push_back(std::format("{}|{}|{}|{}\n", g, sum, count, values + 10));
  std::ranges::sort(want);
  std::string all;
  for (const std::string& line : want) all += line;
  check(!want.empty() && want.size() < groups.size(), "a total that some groups exceed");
  const std::string note = "the total of all groups";
  expect(std::format("select a.g, {} {} group by a.g having count(*) > (select avg(v) {})", totals, joined("a", "b"), joined("c", "e")), note, true, all);
  expect(std::format("select count(*) from (select a.g {} group by a.g having count(*) * 0 = (select count(*) {})) s", joined("a", "b"), joined("x", "y", 100)), note, false, std::format("{}\n", groups.size()));
  expect(std::format("select a.g {} group by a.g having sum(v) >= (select sum(v) {})", joined("a", "b", 100), joined("x", "y", 100)), note, true, "");
}

/// The groups of Q3 can be in the entries of the join, unless an order is there twice.
void testGroupsInJoin(WorkerPool& pool) {
  constexpr int kOrders = 3000, kLines = 12'000;
  const auto dayOf = [](int order, int copy) { return 1 + (order + copy) % 28; };
  const auto orders = [&](int copies) {
    std::string text;
    for (int i = 0; i < kOrders * copies; ++i) text += std::format("{},1995-03-{:02}\n", i % kOrders, dayOf(i % kOrders, i / kOrders));
    return text;
  };
  std::string lines;
  for (int i = 0; i < kLines; ++i) lines += std::format("{},{}.25\n", i * 7 % (kOrders + 50), i);
  Database db(pool);
  db.create("create table once (o bigint not null unique, day date not null)", orders(1));
  db.create("create table twice (o bigint not null, day date not null)", orders(2));
  db.create("create table line (l bigint not null, price decimal(12, 2) not null)", lines);
  for (const int copies : {1, 2}) {
    const std::string query = std::format("select l, sum(price), day from {}, line where o = l and day < date '1995-03-15' group by l, day", copies == 1 ? "once" : "twice");
    std::map<std::pair<int, int>, int64_t> sums;
    for (int i = 0; i < kLines; ++i)
      for (int copy = 0; copy < copies; ++copy)
        if (const int o = i * 7 % (kOrders + 50); o < kOrders && dayOf(o, copy) < 15) sums[{o, dayOf(o, copy)}] += i * 100 + 25;
    Lines want;
    for (const auto& [key, sum] : sums) want.push_back(std::format("{}|{}.{:02}|1995-03-{:02}", key.first, sum / 100, sum % 100, key.second));
    std::vector<std::string> notes;
    const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = {.notes = &notes}});
    const bool fused = std::ranges::any_of(notes, [](const std::string& n) { return n.contains("in the entries of the join"); });
    check(fused == (copies == 1), std::format("{} orders with the same key, and the groups are {}in the join", copies, fused ? "" : "not "));
    Lines got = sql::runInAllWays(db.compiler(), db.catalog(), query, pool);
    std::ranges::sort(got), std::ranges::sort(want);
    check(got == want, std::format("{} orders with the same key: {} groups instead of {}", copies, got.size(), want.size()));
  }
}

/// So many groups with a few rows each that it matters how the planner makes them.
void testManyGroups(WorkerPool& pool) {
  constexpr int kBuyers = 40'000, kSales = 60'000, kLands = 30; // rows
  const auto buyerOf = [](int sale) { return static_cast<int>(int64_t{sale} * 48'271 % 45'007); }; // some of them do not exist
  const auto flagOf = [](int sale) { return "ANR"[sale % 7 % 3]; };
  const auto dayOf = [](int sale) { return sale % 5; };
  std::string buyers, sales, lands;
  for (int i = 0; i < kBuyers; ++i) buyers += std::format("{},{},b{}\n", i, i * 11 % (kLands + 2), i); // and some lands do not
  for (int i = 0; i < kSales; ++i) sales += std::format("{},{},{},{}\n", buyerOf(i), flagOf(i), dayOf(i), i % 1000);
  for (int i = 0; i < kLands; ++i) lands += std::format("{},land {}\n", i, i);
  Database db(pool);
  db.create("create table buyer (b bigint not null unique, land bigint not null, name varchar not null)", buyers);
  db.create("create table sale (s bigint not null, flag char(1) not null, day bigint not null, v bigint not null)", sales);
  db.create("create table land (n bigint not null unique, title varchar not null)", lands);
  const auto sale = db.catalog().find("sale");
  check(sale->distinct(*sale->find("flag")) == 3 && sale->distinct(*sale->find("v")) == 1000, "letters that are in use, and a range of numbers");

  const auto expect = [&](const std::string& query, std::string_view note, const sql::PlannerOptions& options, Lines want) {
    std::vector<std::string> notes;
    sql::PlannerOptions noting = options;
    noting.notes = &notes;
    const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = noting});
    check(std::ranges::any_of(notes, [&](const std::string& n) { return n.contains(note); }), std::format("{} needs a note: {}", query, note));
    Lines got = sql::runInAllWays(db.compiler(), db.catalog(), query, pool);
    std::ranges::sort(got), std::ranges::sort(want);
    check(got == want, std::format("{}: {} groups instead of {}", query, got.size(), want.size()));
  };
  const auto sumsOf = [&](auto&& keyOf) {
    std::map<std::string, int> sums;
    for (int i = 0; i < kSales; ++i)
      if (const std::string key = keyOf(i); !key.empty()) sums[key] += i % 1000;
    Lines lines;
    for (const auto& [key, sum] : sums) lines.push_back(std::format("{}|{}", key, sum));
    return lines;
  };
  // The join with the lands would be faster as the last one, but then the groups could not be in the table of buyers.
  const std::string joined = "select b, name, title, sum(v) from sale, buyer, land where s = b and land = n and flag = 'R' group by b, name, title";
  const Lines buyersOfR = sumsOf([&](int i) {
    const int b = buyerOf(i), land = b * 11 % (kLands + 2);
    return flagOf(i) == 'R' && b < kBuyers && land < kLands ? std::format("{}|b{}|land {}", b, b, land) : "";
  });
  expect(joined, "sale x (buyer x land)", {}, buyersOfR);
  expect(joined, "in the entries of the join with buyer", {}, buyersOfR);
  expect(joined, "sale x buyer x land", {.orderToFuse = sql::Use::Never}, buyersOfR);
  expect("select s, day, v, sum(v) from sale group by s, day, v", "after all rows were divided by their keys", {}, sumsOf([&](int i) { return std::format("{}|{}|{}", buyerOf(i), dayOf(i), i % 1000); }));
}

/// More columns, tables and sums than there are registers, and than a small plan has room for without allocating.
void testWidePlans(WorkerPool& pool) {
  constexpr int kColumns = 80, kTables = 12, kRows = 5000, kGroups = 40, kSmall = 30;
  const auto value = [](int row, int column) { // -1 is null. Every third column has the keys of a small table, and some others
    return column % 3 == 0 && row % 7 == column % 7 ? -1 : (row * (column + 3) + column) % (column % 3 == 1 ? kSmall + 3 : 1000);
  };
  Database db(pool);
  std::string definition = "create table wide (g bigint not null";
  for (int c = 0; c < kColumns; ++c) definition += std::format(", c{} bigint{}", c, c % 3 ? " not null" : "");
  std::string csv;
  for (int r = 0; r < kRows; ++r) {
    csv += std::format("{}", r % kGroups);
    for (int c = 0; c < kColumns; ++c) csv += value(r, c) < 0 ? "," : std::format(",{}", value(r, c));
    csv += "\n";
  }
  db.create(definition + ")", csv);
  for (int t = 0; t < kTables; ++t) {
    std::string rows;
    for (int k = 0; k < kSmall; ++k) rows += std::format("{},{}\n", k, k * (t + 2));
    db.create(std::format("create table t{} (k{} bigint not null unique, v{} bigint not null)", t, t, t), rows);
  }
  const auto list = [](int n, auto&& item) {
    std::string all;
    for (int i = 0; i < n; ++i) all += (i ? ", " : "") + item(i);
    return all;
  };

  std::string rows, groups, sums;
  for (int c = 0; c < kColumns; ++c) rows += (c ? "|" : "") + (value(17, c) < 0 ? "NULL" : std::to_string(value(17, c)));
  db.expect("select " + list(kColumns, [](int c) { return std::format("c{}", c); }) + std::format(" from wide where g = 17 and c1 = {} and c2 = {}", value(17, 1), value(17, 2)) + " order by c4 limit 1", rows + "\n");

  for (int g = 0; g < kGroups; ++g) {
    groups += std::to_string(g);
    for (int c = 0; c < kColumns; ++c) {
      int64_t sum = 0;
      int most = -1;
      for (int r = g; r < kRows; r += kGroups)
        if (const int v = value(r, c); v >= 0) sum += v, most = std::max(most, v);
      groups += c % 2 ? std::format("|{}", sum) : std::format("|{}", most);
    }
    groups += "\n";
  }
  db.expect("select g, " + list(kColumns, [](int c) { return std::format("{}(c{})", c % 2 ? "sum" : "max", c); }) + " from wide group by g order by g", groups);

  // Every join drops rows, and the sums need what all of them have found.
  std::array<int64_t, kTables> totals{};
  int64_t count = 0;
  for (int r = 0; r < kRows; ++r) {
    bool all = true;
    for (int t = 0; t < kTables; ++t) all &= value(r, 3 * t + 1) < kSmall;
    if (!all) continue;
    ++count;
    for (int t = 0; t < kTables; ++t) totals[static_cast<size_t>(t)] += value(r, 3 * t + 1) * (t + 2);
  }
  check(count > 100 && count < kRows, "the joins drop some rows");
  std::string query = "select count(*), " + list(kTables, [](int t) { return std::format("sum(v{})", t); }) + " from wide, " + list(kTables, [](int t) { return std::format("t{}", t); });
  sums = std::to_string(count);
  for (int t = 0; t < kTables; ++t) {
    query += std::format(" {} c{} = k{}", t ? "and" : "where", 3 * t + 1, t);
    sums += std::format("|{}", totals[static_cast<size_t>(t)]);
  }
  db.expect(query, sums + "\n");
}

/// Joins of many relations, which are connected in all kinds of ways and written in any order. The search for their order has a
/// limit, and what it finds has to have the same result and cost little more than the best order.
void testManyRelations(WorkerPool& pool) {
  constexpr int kTables = 16, kRows = 30;
  Database db(pool);
  // Table i has the rows 0, 1, ... with a key for each other table.
  const auto keyOf = [](int table, int row, int other) { return (row * (2 * other + 1) + table) % kRows; };
  for (int i = 0; i < kTables; ++i) {
    std::string definition = std::format("create table t{} (id bigint not null unique, v bigint not null, g bigint not null", i), csv;
    for (int k = 0; k < kTables; ++k) definition += std::format(", k{} bigint not null", k);
    for (int row = 0; row < kRows; ++row) {
      csv += std::format("{},{},{}", row, row * 7 % kRows, row % 3);
      for (int k = 0; k < kTables; ++k) csv += std::format(",{}", keyOf(i, row, k));
      csv += "\n";
    }
    db.create(definition + ")", csv);
  }
  enum Graph { Chain, Star, Snowflake, Cycle, Same };
  uint32_t random = 1;
  const auto pick = [&](size_t n) { return (random = random * 1664525 + 1013904223) / 65536 % n; };
  for (const Graph graph : {Chain, Star, Snowflake, Cycle, Same})
    for (const int n : {3, 6, 9, 13, 16}) {
      // Each table but the first one is found by a key of its parent, so that there is one row for each of table 0.
      std::vector<int> parents(static_cast<size_t>(n), 0);
      for (int i = 1; i < n; ++i) parents[static_cast<size_t>(i)] = graph == Chain || graph == Cycle ? i - 1 : graph == Snowflake && i > n / 2 ? i - n / 2 : 0;
      std::vector<std::string> tables, conditions;
      std::vector<int> limits(static_cast<size_t>(n), kRows);
      for (int i = 0; i < n; ++i) {
        tables.insert(tables.begin() + static_cast<std::ptrdiff_t>(pick(tables.size() + 1)), std::format("t{}", i));
        if (i) conditions.push_back(graph == Same ? std::format("t{}.id = t{}.id", pick(static_cast<size_t>(i)), i) : std::format("t{}.k{} = t{}.id", parents[static_cast<size_t>(i)], i, i));
        if (i % 4 == 2) conditions.push_back(std::format("t{}.v < {}", i, limits[static_cast<size_t>(i)] = 20 + static_cast<int>(pick(9))));
      }
      if (graph == Cycle) conditions.push_back(std::format("t{}.g = t0.g", n - 1));
      int64_t count = 0, sum = 0;
      for (int row = 0; row < kRows; ++row) {
        std::vector<int> rows{row};
        bool passes = true;
        for (int i = 1; i < n; ++i) {
          const int parent = parents[static_cast<size_t>(i)];
          rows.push_back(graph == Same ? row : keyOf(parent, rows[static_cast<size_t>(parent)], i));
          passes &= rows.back() * 7 % kRows < limits[static_cast<size_t>(i)];
        }
        if (graph == Cycle) passes &= rows.back() % 3 == row % 3;
        if (passes) ++count, sum += rows.back() * 7 % kRows;
      }
      check(count > 0, "some rows are left");
      std::string query = std::format("select count(*), sum(t{}.v) from ", n - 1);
      for (size_t i = 0; i < tables.size(); ++i) query += (i ? ", " : "") + tables[i];
      for (size_t i = 0; i < conditions.size(); ++i) query += (i ? " and " : " where ") + conditions[i];
      db.expect(query, std::format("{}|{}\n", count, sum));

      // "order of 9 relations: the best of a line, from 94 pairs instead of more than 500", and "joins: a x b, 12 us and ..."
      const auto search = [&](uint32_t mostPairs) {
        std::vector<std::string> notes;
        const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = {.mostPairs = mostPairs, .notes = &notes}});
        const auto note = std::ranges::find_if(notes, [](const std::string& s) { return s.starts_with("order of"); });
        check(note != notes.end(), "there is a note about the search");
        if (note == notes.end()) return std::pair(false, 0);
        return std::pair(note->contains("a line"), std::stoi(note->substr(note->find("from ") + 5)));
      };
      const auto [limited, pairs] = search(500);
      // A line has at most this many, as one side of each of its joins may have only one relation.
      check(limited ? pairs <= std::max(500, n * n) + 2 * n * n : pairs <= 500, std::format("{} pairs are not too many for {}", pairs, query));
      if (n <= 6) check(!limited, std::format("there are not too many pairs to compare all for {}", query));
      if (n > 12 || (graph == Star && n > 8)) check(limited, std::format("there are too many pairs to compare all for {}", query));
      check(search(0).first, std::format("no pair is allowed for {}", query));
    }

  // Many rows that look into small tables, of which the later ones drop the most, or into tables with others behind them.
  std::string csv, definition = "create table f (id bigint not null unique";
  for (int k = 0; k < kTables; ++k) definition += std::format(", k{} bigint not null", k);
  for (int row = 0; row < 20000; ++row) {
    csv += std::to_string(row);
    for (int k = 0; k < kTables; ++k) csv += std::format(",{}", (row / (k + 1) + row * k) % kRows);
    csv += "\n";
  }
  db.create(definition + ")", csv);
  for (const bool deep : {false, true}) {
    constexpr int n = 10;
    std::string from = "f", where;
    for (int i = 0; i < n; ++i) {
      from += std::format(", t{}", i);
      where += std::format("{}{}.k{} = t{}.id", i ? " and " : "", deep && i >= n / 2 ? std::format("t{}", i - n / 2) : "f", i, i);
      if (i % 2) where += std::format(" and t{}.v < {}", i, kRows - 2 * i);
    }
    const std::string query = std::format("select count(*) from {} where {}", from, where);
    const auto cost = [&](const sql::PlannerOptions& options) { // in microseconds
      std::vector<std::string> notes;
      sql::PlannerOptions noted = options;
      noted.notes = &notes;
      const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = noted});
      const auto note = std::ranges::find_if(notes, [](const std::string& s) { return s.starts_with("joins: "); });
      check(note != notes.end(), "there is a note about the order");
      return note == notes.end() ? 0 : std::stod(note->substr(note->rfind(", ") + 2));
    };
    const double best = cost({.mostPairs = UINT32_MAX}), line = cost({.mostPairs = 0}), written = cost({.searchOrder = false});
    check(best > 100 && written > best * 1.5, std::format("the order makes a difference: {} and {} us for {}", best, written, query));
    check(line >= best * .99 && line <= best * 1.1, std::format("a line has a good order: {} instead of {} us for {}", line, best, query));
  }

  // A join that makes many rows of one costs at least a nanosecond for each of them, and comes after one that drops most.
  std::string many;
  for (int row = 0; row < 3000; ++row) many += std::format("{}\n", row % kRows);
  db.create("create table many (g bigint not null)", many);
  int64_t left = 0;
  for (int row = 0; row < 20000; ++row) left += (row / 2 + row) % kRows * 7 % kRows < 3;
  const auto expect = [&](const std::string& query, int64_t rows, std::string_view order) {
    db.expect(query, std::format("{}\n", rows));
    std::vector<std::string> notes;
    const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = {.notes = &notes}});
    const auto note = std::ranges::find_if(notes, [](const std::string& s) { return s.starts_with("joins: "); });
    check(note != notes.end() && note->contains(order) && std::stod(note->substr(note->rfind(", ") + 2)) * 1e3 >= static_cast<double>(rows), std::format("{} has the order {}: {}", query, order, note == notes.end() ? "" : *note));
  };
  expect("select count(*) from f, many where f.k0 = many.g", 2'000'000, "f x many");
  expect("select count(*) from f, many, t1 where f.k0 = many.g and f.k1 = t1.id and t1.v < 3", left * 100, "f x t1");
}

/// Strings of columns that have dictionaries of their own, so the same string has different numbers.
void testOtherStrings(WorkerPool& pool) {
  Database db(pool);
  db.create("create table f (id bigint not null, c varchar, v bigint)", "1,red,5\n2,blue,\n3,,7\n4,green,1\n5,red,2\n6,zebra,9\n");
  db.create("create table d (name varchar not null unique, kind varchar not null)", "blue,cold\ngreen,cold\nred,warm\nyellow,warm\n");
  db.create("create table o (c varchar)", "green\n\nred\nviolet\n");
  db.create("create table e (c varchar, d varchar not null)", "");
  db.create("create table gaps (c varchar)", "\n\n");
  // Either side can be the one that changes, and some strings are only in one of them.
  for (const char* join : {"f join d on c = name", "d join f on name = c"}) {
    db.expect(std::format("select id, kind from {}", join), "1|warm\n2|cold\n4|cold\n5|warm\n");
    db.expect(std::format("select kind, count(*), sum(v) from {} group by kind", join), "cold|2|1\nwarm|2|7\n");
    db.expect(std::format("select name, count(*), sum(v) from {} group by name", join), "blue|1|NULL\ngreen|1|1\nred|2|7\n");
  }
  db.expect("select id, kind from f left join d on c = name", "1|warm\n2|cold\n3|NULL\n4|cold\n5|warm\n6|NULL\n");
  db.expect("select name, count(id) from d left join f on c = name group by name", "blue|1\ngreen|1\nred|2\nyellow|0\n");
  db.expect("select f.c, count(*) from f join o on f.c = o.c group by f.c", "green|1\nred|2\n");
  db.expect("select id from f where c in (select name from d)", "1\n2\n4\n5\n");
  db.expect("select id from f where c not in (select name from d)", "6\n");
  db.expect("select id from f where c not in (select c from o)", ""); // one of these is null
  db.expect("select id from f where c not in (select c from e)", "1\n2\n3\n4\n5\n6\n");
  db.expect("select id from f where not exists (select * from o where o.c = f.c)", "2\n3\n6\n");
  db.expect("select count(*) from f where c = (select max(name) from d where kind = 'cold')", "1\n");
  // Nothing to find.
  for (const char* other : {"e", "gaps"}) {
    db.expect(std::format("select count(*) from f join {0} on f.c = {0}.c", other), "0\n");
    db.expect(std::format("select count(*) from f left join {0} on f.c = {0}.c where {0}.c is null", other), "6\n");
    db.expect(std::format("select count(*) from {0} where {0}.c in (select name from d)", other), "0\n");
  }
  // The order of strings that the other dictionary does not have.
  db.expect("select f.id, d.name from f, d where f.c < d.name", "1|yellow\n2|green\n2|red\n2|yellow\n4|red\n4|yellow\n5|yellow\n");
  db.expect("select f.id, d.name from f, d where f.c >= d.name and f.id > 4", "5|blue\n5|green\n5|red\n6|blue\n6|green\n6|red\n6|yellow\n");
  db.expect("select count(*) from f, d where f.c <= d.name", "11\n");
  db.expect("select count(*) from f, d where d.name > f.c", "7\n");
  db.expect("select count(*) from f join d on f.id = 4 and f.c <> d.name", "3\n");
  // Values from several dictionaries get one that has all of them.
  db.expect("select id, case when v > 4 then c else kind end from f join d on f.c = d.name", "1|red\n2|cold\n4|cold\n5|warm\n");
  db.expect("select id, coalesce(c, 'none') from f", "1|red\n2|blue\n3|none\n4|green\n5|red\n6|zebra\n");
  db.expect("select coalesce(c, '?') as k, count(*) from f group by k having min(v) > 1", "?|1\nred|2\nzebra|1\n");
  db.expect("select id, greatest(c, 'm'), least(c, 'm') from f where id < 5", "1|red|m\n2|m|blue\n3|m|m\n4|m|green\n");

  // Columns of texts, which have a dictionary of all of them only for this. Every string of `long` is there once.
  std::string names, uses;
  for (int i = 0; i < 1500; ++i) names += std::format("{},name {}\n", i, i * 7919 % 1500);
  for (int i = 0; i < 3000; ++i) uses += std::format("{},{}\n", i, i % 10 == 0 ? std::string() : std::format("name {}", i % 2000));
  db.create("create table long (k bigint not null unique, name varchar not null unique)", names);
  db.create("create table uses (id bigint not null unique, name varchar)", uses);
  const auto matches = [&](int id) { return id % 10 && id % 2000 < 1500; };
  const auto count = [&](auto&& f) { return std::format("{}\n", std::ranges::count_if(std::views::iota(0, 3000), f)); };
  db.expect("select count(*) from uses u join long l on u.name = l.name", count(matches));
  db.expect("select count(*) from uses u where name in (select name from long where k < 2000)", count(matches));
  db.expect("select count(*) from uses u left join long l on u.name = l.name where k is null", count([&](int id) { return !matches(id); }));
  db.expect("select count(*) from uses u where not exists (select * from long l where u.name = l.name) and id < 1600", "250\n");
}

/// Functions of strings, numbers and dates, each with nulls.
void testFunctions(WorkerPool& pool) {
  Database db(pool);
  db.create("create table n (id bigint not null, a date, b date, p decimal(6, 2), s varchar, t varchar, x double)",
            "1,2000-01-31,1999-12-25,-2.50,Ab c,äx,0.5\n2,2000-02-29,,7.45,,,-1.5\n3,,2001-07-04,,zz,aö€,\n4,1999-12-31,2000-01-01,3.00,\"\",ab,2.5\n");
  db.expect("select id, length(s), char_length(t), upper(s), lower(s) from n", "1|4|2|AB C|ab c\n2|NULL|NULL|NULL|NULL\n3|2|3|ZZ|zz\n4|0|2||\n");
  db.expect("select length(t) as n, count(*) from n group by n", "2|2\n3|1\nNULL|1\n");
  db.expect("select id from n where upper(s) = 'ZZ' or length(t) < 2", "3\n");
  db.expect("select id, floor(p), ceil(p), round(p), round(p, 1) from n", "1|-3|-2|-3|-2.5\n2|7|8|7|7.5\n3|NULL|NULL|NULL|NULL\n4|3|3|3|3.0\n");
  db.expect("select id, floor(x), ceiling(x), round(x) from n", "1|0|1|1\n2|-2|-1|-2\n3|NULL|NULL|NULL\n4|2|3|3\n");
  db.expect("select floor(x * 2) as k, count(*) from n group by k", "-3|1\n1|1\n5|1\nNULL|1\n");
  db.expect("select id, greatest(p, 3, x), least(p, id) from n", "1|3.000000|-2.50\n2|7.450000|2.00\n3|3.000000|3.00\n4|3.000000|3.00\n");
  db.expect("select id, a - b, a + 1, b - 30 from n", "1|37|2000-02-01|1999-11-25\n2|NULL|2000-03-01|NULL\n3|NULL|NULL|2001-06-04\n4|-1|2000-01-01|1999-12-02\n");
  db.expect("select id, a + interval 1 month, b - interval '1' year from n", "1|2000-02-29|1998-12-25\n2|2000-03-29|NULL\n3|NULL|2000-07-04\n4|2000-01-31|1999-01-01\n");
  db.expect("select id, date_trunc('month', a), date_trunc('year', b), date_trunc('week', a) from n",
            "1|2000-01-01|1999-01-01|2000-01-31\n2|2000-02-01|NULL|2000-02-28\n3|NULL|2001-01-01|NULL\n4|1999-12-01|2000-01-01|1999-12-27\n");
  db.expect("select id, extract(dow from a), extract(week from a), extract(quarter from b), extract(doy from a) from n", "1|1|5|4|31\n2|2|9|NULL|60\n3|NULL|NULL|3|NULL\n4|5|52|1|365\n");

  // Ranges of doubles decide how many groups there can be, so they must not be too narrow.
  std::string rows;
  for (int i = 0; i < 5000; ++i) rows += std::format("{},{}.{:02}\n", i - 2500, i % 100, i % 100);
  db.create("create table w (i bigint not null, d decimal(8, 2) not null)", rows);
  std::map<int, int> hours;
  for (int i = -2500; i < 2500; ++i) ++hours[static_cast<int>(std::floor(i / 360.))];
  std::string want;
  for (const auto& [hour, n] : hours) want += std::format("{}|{}\n", hour, n);
  db.expect("select floor(i / 360) as h, count(*) from w group by h order by h", want);
  db.expect("select min(round(d / 0.5)), max(round(d / 0.5)), min(ceil(i * 0.1 - d / 3)), count(distinct floor(d / i)) from w where i <> 0", [&] {
    double low = 1e9;
    std::set<double> quotients;
    for (int i = 0; i < 5000; ++i) {
      const double d = i % 100 * 1.01, k = i - 2500;
      if (k != 0) low = std::min(low, std::ceil(k * .1 - d / 3)), quotients.insert(std::floor(d / k));
    }
    return std::format("0|200|{}|{}\n", low, quotients.size());
  }());
}

/// Most rows have the same key, for which all workers would wait if they shared its group.
void testSkew(WorkerPool& pool) {
  constexpr int kKeys = 30'000, kRows = 50'000;
  const auto keyOf = [](int row) { return row % 5 < 2 ? 7 : static_cast<int>(int64_t{row} * 48'271 % kKeys); };
  std::string keys, rows;
  for (int i = 0; i < kKeys; ++i) keys += std::format("{},k{}\n", i, i);
  for (int i = 0; i < kRows; ++i) rows += std::format("{},{},{}\n", keyOf(i), i % 1000, i % 3 ? "" : std::to_string(i % 10 - 5));
  Database db(pool);
  db.create("create table t (k bigint not null unique, name varchar not null)", keys);
  db.create("create table r (k bigint not null, v bigint not null, w bigint)", rows);
  const auto r = db.catalog().find("r");
  const double hot = r->sample(*r->find("k"))->mostCommon;
  check(hot > .33 && hot < .47 && !r->sample(*r->find("v"))->mostCommon, std::format("two fifths of the rows have the same key, and not {}", hot));

  std::map<int, std::array<int, 5>> groups; // rows, sum, maximum; how many w there are, and their sum
  for (int i = 0; i < kRows; ++i) {
    auto& [n, sum, most, values, total] = groups[keyOf(i)];
    ++n, sum += i % 1000, most = std::max(most, i % 1000);
    if (i % 3 == 0) ++values, total += i % 10 - 5;
  }
  Lines want;
  for (const auto& [k, g] : groups) want.push_back(std::format("{}|{}|{}|{}|{}|{}", k, g[0], g[1], g[2], g[3], g[3] ? std::to_string(g[4]) : "NULL"));
  std::ranges::sort(want);
  for (const char* from : {"r", "r join t on r.k = t.k", "t join r on r.k = t.k"}) {
    const std::string query = std::format("select r.k, count(*), sum(v), max(v), count(w), sum(w) from {} group by r.k", from);
    Lines got = sql::runInAllWays(db.compiler(), db.catalog(), query, pool);
    std::ranges::sort(got);
    check(got == want, std::format("{}: {} groups instead of {}", query, got.size(), want.size()));
  }
  const auto planOf = [&](const std::string& query, unsigned workers) {
    std::string plan;
    const sql::CompiledSql planned(db.compiler(), db.catalog(), query, {.planner = {.workers = workers}, .explanation = &plan});
    return plan;
  };
  check(planOf("select t.k, count(*), sum(v) from r join t on r.k = t.k group by t.k", 8).contains("own sums"), "several workers have sums of their own");
  check(!planOf("select t.k, count(*), sum(v) from r join t on r.k = t.k group by t.k", 1).contains("own sums"), "one has no reason for that");
  check(planOf("select k, count(*), sum(v) from r group by k", 8).contains("local group"), "also without a join");
}

void testErrors(WorkerPool& pool) {
  Database db(pool);
  db.create("create table t (a bigint, s varchar, day date, ok boolean)", "1,x,2000-01-01,true\n2,y,2001-01-01,false\n");
  db.expectError("select a\nfrom t where\n  b = 1", "line 3, column 3: ", "there is no column b");
  db.expectError("select a from u", "line 1, column 15: ", "there is no table u");
  db.expectError("select a from t x, t y", "line 1, column 8: ", "several columns with the name a");
  db.expectError("select a from t, t", "line 1, column 18: ", "two tables with the name t");
  db.expectError("select a from t where s = 1", "line 1, column 25: ", "cannot be compared");
  db.expectError("select a from t where a", "line 1, column 23: ", "is not a condition");
  db.expectError("select a from t where day > 'soon'", "line 1, column 29: ", "'soon' is not a date");
  db.expectError("select sum(s) from t", "line 1, column 8: ", "has no sum");
  db.expectError("select sum(count(*)) from t", "line 1, column 12: ", "cannot be in another one");
  db.expectError("select a from t where sum(a) > 1", "line 1, column 23: ", "cannot be an aggregate here");
  db.expectError("select a, count(*) from t", "line 1, column 8: ", "neither a key");
  db.expectError("select count(*) from t group by s having a > 1", "line 1, column ", "neither a key");
  db.expectError("select count(*) from t group by s order by a + 1", "line 1, column ", "neither a key");
  db.expectError("select count(distinct s), count(distinct a) from t", "", "only one value can be counted");
  db.expect("select case when a = 1 then 'z' else s end from t", "y\nz\n"); // no column has this string
  db.expectError("select lower(s) from u2", "line 1, column 22: ", "there is no table u2");
  db.create("create table u2 (s varchar)", "Ä\n");
  db.expectError("select lower(s) from u2", "line 1, column 8: ", "only known for ASCII");
  db.expectError("select round(a, a) from t", "line 1, column ", "");
  db.expectError("select date_trunc('hour', day) from t", "line 1, column ", "");
  db.expectError("select length(a) from t", "line 1, column ", "");
  db.expectError("select cast(a / 2 as bigint) from t", "line 1, column 8: ", "a double cannot become");
  db.expectError("select a from t order by 2", "line 1, column 26: ", "no item number 2");
  db.expectError("select a from t limit -1", "line 1, column 23: ", "");
  db.expectError("select a from t where s = 'x", "line 1, column 27: ", "has no end");
  db.expectError("select a from t t2 t3", "line 1, column 20: ", "expected the end");
  db.expectError("select nothing(a) from t", "line 1, column 8: ", "no function nothing");
  db.expectError("select a from t where a in (select a, s from t x)", "line 1, column 25: ", "one column");
  db.expectError("select s, count(*) from t group by rollup (s)", "line 1, column 36: ", "rollup is not supported");
  db.expectError("select s, count(*) from t group by grouping sets ((s), ())", "line 1, column 36: ", "grouping is not supported");
  db.expectError("select sum(a) over (order by a) from t", "line 1, column 15: ", "window functions are not supported");
  db.expectError("select count(*) filter (where a > 1) from t", "line 1, column 17: ", "filter is not supported");
  db.expectError("select a from t union select a from t", "line 1, column 17: ", "union is not supported");
  db.expectError("select x.a from t x left join t y on x.a < y.a", "", "an outer join is only supported with equalities");
  db.expectError("select x.a from t x full join t y on x.a = y.a", "line 1, column 21: ", "full outer join is not supported");
  db.expectError("", "line 1, column 1: ", "");
  db.expectError("select " + std::string(5000, '(') + "a" + std::string(5000, ')') + " from t", "line 1, column ", "nested too deeply");
}

/// A query keeps the tables that it was made for, and its results keep their strings.
void testLifetime() {
  Result result;
  {
    Compiler compiler;
    Catalog catalog;
    const char* const definition = "create table t (s varchar not null, n bigint not null)";
    catalog.add(tableOf(definition, "old,1\nolder,2\n"));
    const sql::CompiledSql before(compiler, catalog, "select s, n from t order by n");
    catalog.add(tableOf(definition, "new,3\n"));
    const sql::CompiledSql after(compiler, catalog, "select s, n from t order by n");
    check(printResult(before.run()) == Lines{"old|1", "older|2"}, "the table as it was");
    check(printResult(after.run()) == Lines{"new|3"}, "the table as it is");
    catalog.remove("t");
    result = before.run();
  }
  check(printResult(result) == Lines{"old|1", "older|2"}, "a result without its query");
}
} // namespace

void testSql(WorkerPool& pool) {
  testCsv();
  testQueries(pool);
  testManyMatches(pool);
  testSumOfJoinedKey(pool);
  testEmptyInput(pool);
  testFewGroups(pool);
  testSharedReads(pool);
  testGroupsInJoin(pool);
  testManyGroups(pool);
  testWidePlans(pool);
  testManyRelations(pool);
  testOtherStrings(pool);
  testFunctions(pool);
  testSkew(pool);
  testErrors(pool);
  testLifetime();
}
