// Queries with parameters, and code that is used again for other parameters and other tables. Most tests compare with the
// same query where the values are in its text, which sql_tests.cpp and scripts/check_random.py look after.
#include <algorithm>
#include <array>
#include <atomic>
#include <memory_resource>
#include <random>
#include <thread>

#include "check.h"
#include "sql/cache.h"
#include "sql/csv.h"
#include "sql/sql.h"

using namespace umb;
using sql::Argument, sql::QueryCache;
using Outcome = QueryCache::Outcome;

namespace {
std::shared_ptr<const Table> tableOf(std::string_view definition, std::string_view csv) {
  std::pmr::monotonic_buffer_resource arena;
  return makeTable(sql::readCsv(*sql::parseCreateTable(definition, &arena), csv));
}
Lines sorted(Lines lines) {
  std::ranges::sort(lines);
  return lines;
}
std::string joined(const Lines& lines) {
  std::string all;
  for (const std::string& line : lines) all += line + "\n";
  return all;
}
const char* name(Outcome o) { return std::array{"a hit", "rebound", "a miss", "stale", "another plan"}[static_cast<size_t>(o)]; }

/// The query with literals in place of $1, $2 and so on.
std::string withLiterals(std::string_view query, std::span<const Argument> arguments) {
  std::string text;
  for (size_t i = 0; i < query.size(); ++i) {
    if (query[i] != '$') {
      text += query[i];
      continue;
    }
    const auto& value = arguments[static_cast<size_t>(query[++i] - '1')];
    const auto* string = std::get_if<std::string>(&value.value());
    const auto* real = std::get_if<double>(&value.value());
    if (string && !string->empty() && string->find_first_not_of("0123456789.") == std::string::npos) text += *string; // a number
    else if (real) text += std::format("({:.3f})", *real);
    else text += string ? toString(value) : "(" + toString(value) + ")"; // in parentheses, the other side would not say what a string is
  }
  return text;
}

void testParameters(WorkerPool& pool) {
  Compiler compiler;
  Catalog catalog;
  std::string rows, texts;
  for (int i = 0; i < 400; ++i) {
    const auto orNull = [&](int every, const std::string& s) { return i % every == 3 ? std::string() : s; };
    rows += std::format("{},{},{},{},{},{},{}\n", i, orNull(11, std::format("{}.{:02}", i % 37 - 10, i % 100)), orNull(13, std::format("{:.3f}", i / 8.)),
                        orNull(7, std::format("1995-{:02}-{:02}", i % 12 + 1, i % 28 + 1)), orNull(5, std::string(1, static_cast<char>('b' + 2 * (i % 7)))), orNull(9, i % 3 ? "true" : "false"), i % 50);
    texts += std::format("{},{}\n", i % 50, orNull(17, std::format("text {}", i * 7 % 311)));
  }
  catalog.add(tableOf("create table t (k bigint not null unique, d decimal(8, 2), x double, day date, s varchar, ok boolean, j bigint not null)", rows));
  catalog.add(tableOf("create table u (i bigint not null, s varchar)", texts));

  // Values at the borders, between two that the column can have, outside of its range, and very far outside.
  const Argument null = nullptr;
  const std::vector<Argument> numbers{0, 7, -3, 100, Argument::decimal(50, 1), Argument::decimal(512, 2), Argument::decimal(5125, 3), Argument::decimal(-10001, 3), Argument::decimal(-9999999, 6),
                                      26.5, 1e15, -1e15, INT64_MAX, -INT64_MAX, "12.5", null};
  const std::vector<Argument> days{"1995-01-01", "1995-06-15", "1995-12-28", "1994-12-31", "0001-01-01", "9999-12-31", null};
  const std::vector<Argument> strings{"b", "c", "n", "a", "z", "", "ö", "text 7", "text 99", "text 0", null};
  const auto compareAll = [&](const std::string& query, const std::vector<Argument>& values, size_t count = 1) {
    const sql::CompiledSql compiled(compiler, catalog, query);
    check(compiled.parameters() == count, std::format("{} has {} parameters", query, compiled.parameters()));
    for (size_t i = 0; i < values.size() * (count > 1 ? values.size() : 1); ++i) {
      std::vector<Argument> arguments{values[i % values.size()]};
      if (count > 1) arguments.push_back(values[i / values.size()]);
      const std::string literal = withLiterals(query, arguments);
      std::string got, want;
      try {
        want = joined(sorted(printResult(sql::CompiledSql(compiler, catalog, literal).run())));
        got = joined(sorted(printResult(compiled.run(arguments, i % 2 ? pool : WorkerPool::serial()))));
        if (i % 7 == 0) got = joined(sorted(sql::runInAllWays(compiler, catalog, query, pool, arguments)));
      } catch (const std::exception& e) {
        got = e.what();
      }
      check(got == want, std::format("{}\ngives\n{}and not\n{}", literal, got.substr(0, 500), want.substr(0, 500)));
    }
  };
  for (const char* op : {"<", "<=", "=", "<>", ">", ">="}) {
    compareAll(std::format("select k from t where d {} $1", op), numbers);
    compareAll(std::format("select k from t where $1 {} d", op), numbers);
    compareAll(std::format("select k from t where x {} $1", op), numbers);
    compareAll(std::format("select k from t where k {} $1 and j < 30", op), numbers);
    compareAll(std::format("select k from t where d * 3 {} $1 or k = 5", op), numbers);
    compareAll(std::format("select k from t where day {} $1", op), days);
    compareAll(std::format("select k from t where $1 {} day", op), days);
    compareAll(std::format("select k from t where s {} $1", op), strings);
    compareAll(std::format("select i, count(*) from u where s {} $1 group by i", op), strings);
    compareAll(std::format("select j, sum(d) from t group by j having sum(d) {} $1", op), {5, Argument::decimal(3137, 2), Argument::decimal(31365, 3), -100, 200, 1e15, -1e15, null});
    compareAll(std::format("select k from t where k {} (select min(i) from u where s > $1)", op), strings);
  }
  compareAll("select k from t where d between $1 and $2", numbers, 2);
  compareAll("select k from t where day between $1 and $2", days, 2);
  compareAll("select k from t where d >= $1 and d < $2 and j = 10", numbers, 2);
  compareAll("select k, i from t, u where j = i and t.s = $1 and u.s < $2", strings, 2);
  compareAll("select k, u.s from t left join u on j = i and u.s < $1", strings);
  compareAll("select k from t where j in ($1, 3, $2)", numbers, 2);
  compareAll("select k from t where s in ('b', $1, $2)", strings, 2);
  compareAll("select k from t where not (d < $1)", numbers);
  compareAll("select k from t where ($1 is null or d = $1) and k < 50", numbers);
  compareAll("select sum(case when d < $1 then 1 else 0 end), sum(case j when $1 then d end) from t", numbers);
  compareAll("select k, nullif(j, $1) from t where k < 60", numbers);
  compareAll("select k from t where k in (select i from u where s >= $1) and k not in (select i from u where s = $2)", strings, 2);

  // With a type in the query.
  const auto expect = [&](const std::string& query, const std::vector<Argument>& arguments, std::string_view want, std::source_location at = std::source_location::current()) {
    std::string got;
    try {
      got = joined(sql::runInAllWays(compiler, catalog, query, pool, arguments));
    } catch (const std::exception& e) {
      got = e.what();
    }
    check(got == want, std::format("{}\ngives\n{}and not\n{}", query, got, want), at);
  };
  expect("select k, d * cast(? as decimal(4, 1)) from t where k = ?", {Argument::decimal(-15, 1), 12}, "12|-3.180\n");
  expect("select ?::bigint + k, cast(? as double) / 4, ?::date from t where k = 1", {41, 3, "2000-02-29"}, "42|0.750000|2000-02-29\n");
  expect("select count(*) from t where ?::boolean and ok", {true}, "266\n");
  expect("select count(*) from t where ok = ?", {false}, "89\n"); // and 45 are null
  expect("select count(*) from t where ? <> ok", {false}, "266\n");
  expect("select count(*) from t where (ok = ?) is null", {false}, "45\n");
  expect("select count(*) from t where (ok = ?) is null", {nullptr}, "400\n");
  expect("select count(*) from t where cast(? as boolean) or ok", {nullptr}, "266\n");
  expect("select count(*) from t where day < ? + interval '1' month", {"1995-01-31"}, joined(printResult(sql::CompiledSql(compiler, catalog, "select count(*) from t where day < date '1995-02-28'").run())));
  expect("select ?::date - interval '1' year + interval '2' day from t where k = 0", {"1996-02-29"}, "1995-03-02\n");
  expect("select $2::bigint, $1::bigint, $2::bigint from t where k = 0", {1, 2}, "2|1|2\n");
}

void testParameterErrors() {
  Compiler compiler;
  Catalog catalog;
  catalog.add(tableOf("create table t (a bigint, s varchar, day date, ok boolean, d decimal(4, 2), total bigint not null)", "1,x,2000-01-01,true,1.5,9223372036854775807\n2,y,2001-01-01,false,2.5,0\n"));
  const auto expectError = [&](const std::string& query, const std::vector<Argument>& arguments, std::string_view what, std::source_location at = std::source_location::current()) {
    try {
      sql::CompiledSql(compiler, catalog, query).run(arguments);
      check(false, query + " has no error", at);
    } catch (const sql::SqlError& e) {
      check(std::string_view(e.what()).contains(what), std::format("{} gives: {}", query, e.what()), at);
    }
  };
  expectError("select ? from t", {1}, "line 1, column 8: the type of this parameter is not known");
  expectError("select a from t where ? = ?", {1, 1}, "line 1, column 23: the type of this parameter is not known");
  expectError("select a + ? from t", {1}, "line 1, column 12: the type of this parameter is not known");
  expectError("select a from t limit ?", {1}, "line 1, column 23: the number of rows cannot be a parameter");
  expectError("select a from t where s like ?", {"x"}, "line 1, column 30: a pattern cannot be a parameter");
  expectError("select a from t where s = ?::varchar", {"x"}, "a parameter can only be a string where it is compared");
  expectError("select a from t where a = $0", {1}, "parameters are counted from 1");
  expectError("select a from t where a = $1001", {1}, "at most 1000 parameters");
  expectError("select a from t where a = ? and d = ?", {1}, "needs 2 values for its parameters and not 1");
  expectError("select a from t where a = ?", {1, 2}, "needs 1 values for its parameters and not 2");
  expectError("select a from t where a = ?", {"one"}, "parameter 1 is 'one', which is not a number");
  expectError("select a from t where a = ?", {true}, "parameter 1 is true, which is not a number");
  expectError("select a from t where day = ?", {1}, "parameter 1 is 1, which is not a date");
  expectError("select a from t where day = ?", {"2001-02-29"}, "which is not a date");
  expectError("select a from t where s = ?", {1}, "which is not a string");
  expectError("select a from t where ok = ?", {"maybe"}, "is neither true nor false");
  expectError("select d + cast(? as decimal(4, 1)) from t", {Argument::decimal(125, 2)}, "parameter 1 is 1.25, which has more than 1 digits behind the point");
  expectError("select d + cast(? as decimal(4, 1)) from t", {1000}, "which does not fit a decimal(1)");
  expectError("select ?::date + interval '1' month from t", {"9999-12-31"}, "which does not fit a date");
  expectError("select a from t where day < ? + interval '1' day + interval '1' month", {"2000-01-01"}, "months can only be added to a parameter before anything else");

  // There is nothing beyond the largest number that could stand for larger ones, where that matters.
  const auto count = [&](const char* condition, const Argument& value) { return printResult(sql::CompiledSql(compiler, catalog, std::string("select count(*) from t where ") + condition).run({{value}})); };
  for (const Argument& huge : {Argument(INT64_MAX), Argument(9.3e17), Argument("9999999999999999999")})
    check(huge == Argument("9999999999999999999") || count("total <= ?", huge) == Lines{huge == Argument(INT64_MAX) ? "2" : "1"}, "the largest number");
  check(count("total < ?", INT64_MAX) == Lines{"1"} && count("total = ?", INT64_MAX) == Lines{"1"} && count("total = ?", -1) == Lines{"0"} && count("total <> ?", 0.5) == Lines{"2"}, "the largest number again");
  expectError("select a from t where total * 1.0 < ?", {INT64_MAX}, "does not fit a decimal(1)");
  check(printResult(sql::CompiledSql(compiler, catalog, "select count(*) from t group by a having sum(d) = ? or sum(d) <> ?").run({{1.505, 2.5051}})).size() == 2, "sums can be all numbers, but not these");
  expectError("select a from t where total = ?", {"9999999999999999999"}, "is not a number with at most 18 digits");
}

/// What becomes of the code when the catalog has another table.
void testReuse() {
  Compiler compiler;
  Catalog catalog;
  QueryCache cache(catalog);
  constexpr std::string_view kDefinition = "create table t (k bigint not null unique, s varchar not null, n bigint, c varchar not null)";
  const auto rowsOf = [](int from, int to, std::string_view names = "xyz", int factor = 1) {
    std::string rows;
    for (int i = from; i < to; ++i) rows += std::format("{},{},{},comment {}\n", i, names[static_cast<size_t>(i) % names.size()], i % 10 * factor, i * 7919 % 10007);
    return rows;
  };
  const auto ask = [&](const std::string& query, const std::vector<Argument>& arguments, Outcome want, std::source_location at = std::source_location::current()) {
    Outcome got;
    const auto code = cache.get(compiler, query, {}, &got);
    check(got == want, std::format("{} is {} and not {}", query, name(got), name(want)), at);
    const Lines fresh = sorted(printResult(sql::CompiledSql(compiler, catalog, withLiterals(query, arguments)).run()));
    const Lines lines = sorted(printResult(code->run(arguments)));
    check(lines == fresh, std::format("{} gives\n{}and not\n{}", query, joined(lines).substr(0, 300), joined(fresh).substr(0, 300)), at);
    return code;
  };
  const std::string byName = "select s, count(*), sum(n) from t where k >= $1 and s <> $2 group by s";
  catalog.add(tableOf(kDefinition, rowsOf(0, 1000)));
  ask(byName, {10, "x"}, Outcome::Miss);
  ask(byName, {500, "nothing"}, Outcome::Hit);

  // Another table for which the same holds: fewer rows, more rows but not too many, and columns in another order.
  catalog.add(tableOf(kDefinition, rowsOf(5, 800)));
  ask(byName, {10, "y"}, Outcome::Rebound);
  ask(byName, {10, "z"}, Outcome::Hit);
  catalog.add(tableOf("create table t (c varchar not null, more bigint not null, n bigint, s varchar not null, k bigint not null unique)", [&] {
    std::string rows;
    for (int i = 0; i < 1000; ++i) rows += std::format("comment,5,{},{},{}\n", i % 10, "zyx"[i % 3], i);
    return rows;
  }()));
  ask(byName, {10, "y"}, Outcome::Rebound);
  // What the code builds on does not hold any more.
  catalog.add(tableOf(kDefinition, rowsOf(0, 1001)));
  ask(byName, {10, "y"}, Outcome::Stale); // the largest key
  catalog.add(tableOf(kDefinition, rowsOf(0, 1000, "xy")));
  ask(byName, {10, "y"}, Outcome::Stale); // fewer strings, so that they have other numbers
  catalog.add(tableOf(kDefinition, rowsOf(0, 1000, "xw")));
  ask(byName, {10, "w"}, Outcome::Stale); // as many strings, but others
  catalog.add(tableOf(kDefinition, rowsOf(0, 1000, "xw", 2)));
  ask(byName, {10, "w"}, Outcome::Stale); // larger numbers
  catalog.add(tableOf(kDefinition, rowsOf(0, 1000, "xw", -1)));
  ask(byName, {10, "w"}, Outcome::Stale); // negative ones, which are stored in another way
  catalog.add(tableOf("create table t (k bigint not null unique, s varchar not null, n decimal(8, 1), c varchar)", rowsOf(0, 1000, "xw", -1)));
  ask(byName, {10, "w"}, Outcome::Stale); // another type

  // The number of rows alone, where no column tells it.
  const std::string rows = "select count(*), sum(n) from t where n < $1";
  const auto same = [&](int count) {
    std::string all;
    for (int i = 0; i < count; ++i) all += std::format("{},{}\n", i, i % 10);
    catalog.add(tableOf("create table t (k bigint not null, n bigint not null)", all));
  };
  same(4000);
  ask(rows, {5}, Outcome::Miss);
  same(7000);
  ask(rows, {5}, Outcome::Rebound);
  same(7100); // the bound is 4000 * 3 / 2 + 1024
  ask(rows, {5}, Outcome::Stale);
  // From no rows to some.
  same(0);
  ask(rows, {5}, Outcome::Rebound);
  ask("select k from t where n = $1", {0}, Outcome::Miss);
  same(20);
  ask("select k from t where n = $1", {0}, Outcome::Stale);

  // So many strings that to compare them would take longer than to make the code again.
  for (const int count : {4000, 5000}) {
    std::string all;
    for (int i = 0; i < count; ++i) all += std::format("{},name {}\n", i % 10, i);
    const std::string names = std::format("select s, sum(n) from t where n < $1 and {0} = {0} group by s", count);
    catalog.add(tableOf("create table t (n bigint not null, s varchar not null)", all));
    ask(names, {5}, Outcome::Miss);
    catalog.add(tableOf("create table t (n bigint not null, s varchar not null)", all));
    ask(names, {5}, count <= 4096 ? Outcome::Rebound : Outcome::Stale);
  }

  // Texts: also their parts and their order belong to the table.
  const auto texts = [&](int from, int count, const char* more = "") {
    std::string all;
    for (int i = from; i < from + count; ++i) all += std::format("{},{}\n", i % 100, i % 7 == 3 ? "" : std::format("{} text {}{}", i % 3, i, more));
    catalog.add(tableOf("create table t (k bigint not null, c varchar)", all));
  };
  texts(0, 1500);
  ask("select c from t where c < $1", {"1 text"}, Outcome::Miss);
  ask("select substring(c, 1, 1) as p, count(*) from t where c like '%5%' group by p", {}, Outcome::Miss);
  ask("select k from t where c like '%7'", {}, Outcome::Miss);
  texts(0, 1500, "!");
  ask("select c from t where c < $1", {"1 text"}, Outcome::Stale);
  ask("select substring(c, 1, 1) as p, count(*) from t where c like '%5%' group by p", {}, Outcome::Rebound);
  ask("select k from t where c like '%7'", {}, Outcome::Rebound);

  // A promise, without which a join or a group is another one.
  const std::string join = "select t.k, sum(u.n), t.v from u, t where u.k = t.k and u.n < $1 group by t.k, t.v";
  const auto keys = [&](const char* unique, int other) {
    std::string all;
    for (int i = 0; i < 100; ++i) all += std::format("{},{}\n", i == 50 ? other : i, i % 20);
    catalog.add(tableOf(std::format("create table t (k bigint not null {}, v bigint not null)", unique), all));
  };
  std::string many;
  for (int i = 0; i < 3000; ++i) many += std::format("{},{}\n", i % 100, i % 30);
  catalog.add(tableOf("create table u (k bigint not null, n bigint not null)", many));
  keys("unique", 50);
  ask(join, {20}, Outcome::Miss);
  keys("unique", 50);
  ask(join, {25}, Outcome::Rebound);
  keys("", 51);
  ask(join, {25}, Outcome::Stale);
  keys("unique", 50);
  ask(join, {25}, Outcome::Rebound); // a promise that the code does not need

  // A table that is gone.
  catalog.remove("t");
  checkThrows<sql::SqlError>([&] { cache.get(compiler, join); }, "a query without its table");
  cache.refresh();
  check(cache.statistics().queries == 0, "nothing is left without the table");

  // Options, and values for which the code was made.
  keys("unique", 50);
  const auto outcomeOf = [&](const sql::Options& options, const char* query = "select count(*) from t where k < $1 or k = $2") {
    Outcome outcome;
    const auto code = cache.get(compiler, query, options, &outcome);
    return std::pair(outcome, options.constants ? printResult(code->run(*options.constants)) : Lines());
  };
  const std::vector<Argument> ten{10, 5}, twelve{12, 5}, other{"10", 5}, texted{10, "5"};
  check(outcomeOf({}).first == Outcome::Miss && outcomeOf({.constants = &ten}) == std::pair(Outcome::Miss, Lines{"10"}) && outcomeOf({.constants = &twelve}) == std::pair(Outcome::Miss, Lines{"12"}), "each set of constants has its own code");
  check(outcomeOf({}).first == Outcome::Hit && outcomeOf({.constants = &ten}) == std::pair(Outcome::Hit, Lines{"10"}) && outcomeOf({.constants = &twelve}) == std::pair(Outcome::Hit, Lines{"12"}), "and finds it again");
  check(outcomeOf({.constants = &other}).first == Outcome::Miss && outcomeOf({.constants = &texted}).first == Outcome::Miss, "a string is not a number");
  check(outcomeOf({.expected = &ten}).first == Outcome::Other && outcomeOf({.expected = &twelve}).first == Outcome::Hit && outcomeOf({}).first == Outcome::Hit, "similar values share what was not made for any values");
  const unsigned more = sql::PlannerOptions().workers + 1;
  check(outcomeOf({.strategy = Strategy::ShortCircuit}).first == Outcome::Miss && outcomeOf({.planner = {.workers = more}}).first == Outcome::Miss, "other options");
  const QueryCache::Statistics s = cache.statistics();
  check(s.queries == 8 && s.codeBytes > 0 && s.evictions == 0, std::format("{} queries with {} bytes", s.queries, s.codeBytes));
  cache.clear();
  check(cache.statistics().queries == 0 && cache.statistics().codeBytes == 0, "nothing is left");

  // The least recently used one goes, and whoever has it can still run it.
  QueryCache small(catalog, {.queries = 2});
  const auto first = small.get(compiler, "select count(*) from t where k < 1 + $1::bigint");
  small.get(compiler, "select count(*) from t where k < $1 and v < 10");
  Outcome outcome;
  small.get(compiler, "select count(*) from t where k < 1 + $1::bigint", {}, &outcome);
  check(outcome == Outcome::Hit, "both are there");
}

/// Plans for values with which many rows pass, and others for values with which few do.
void testValues() {
  Compiler compiler;
  Catalog catalog;
  QueryCache cache(catalog);
  const auto fill = [&](int rows, int more = 0) {
    std::string all;
    for (int i = 0; i < rows; ++i) all += std::format("{},{},{},{}\n", i, i * 7919 % 1000 + more, i % 10 ? "most" : i % 100 ? "some" : "few", i % 4 ? "" : std::to_string(i % 500));
    catalog.add(tableOf("create table t (k bigint not null unique, v bigint not null, s varchar not null, n bigint)", all));
  };
  fill(20'000);
  const auto ask = [&](const std::string& query, const std::vector<Argument>& arguments, Outcome want, std::source_location at = std::source_location::current()) {
    Outcome got;
    const auto code = cache.get(compiler, query, {.expected = &arguments}, &got);
    check(got == want, std::format("{} for {} is {} and not {}", query, toString(arguments[0]), name(got), name(want)), at);
    const Lines fresh = sorted(printResult(sql::CompiledSql(compiler, catalog, withLiterals(query, arguments)).run()));
    check(sorted(printResult(code->run(arguments))) == fresh, std::format("{} for {} gives something else", query, toString(arguments[0])), at);
    return code;
  };
  const std::string less = "select count(*), sum(k) from t where v < $1";
  const auto few = ask(less, {10}, Outcome::Miss), many = ask(less, {900}, Outcome::Other);
  check(ask(less, {20}, Outcome::Hit) == few && ask(less, {700}, Outcome::Hit) == many && ask(less, {5000}, Outcome::Hit) == many, "similar values share their plan");
  check(cache.get(compiler, less) == many, "without values it is the last one");
  check(ask(less, {nullptr}, Outcome::Other) == ask(less, {-5}, Outcome::Hit), "no rows at all");
  check(cache.statistics().others == 2 && cache.statistics().queries == 3, "three plans");

  // Both ends of an interval count together, and a string counts as often as it is there.
  const std::string between = "select count(*) from t where v >= $1 and v <= $2";
  ask(between, {100, 110}, Outcome::Miss);
  ask(between, {100, 900}, Outcome::Other);
  ask(between, {890, 900}, Outcome::Hit);
  ask(between, {900, 100}, Outcome::Other); // nothing
  const std::string equal = "select count(*), min(v) from t where s = $1";
  ask(equal, {"most"}, Outcome::Miss);
  ask(equal, {"few"}, Outcome::Other);
  ask(equal, {"some"}, Outcome::Other);
  ask(equal, {"few"}, Outcome::Hit);
  const std::string nulls = "select count(*) from t where n > $1";
  ask(nulls, {-1}, Outcome::Miss);
  ask(nulls, {490}, Outcome::Other);
  const std::string key = "select v from t where k = $1";
  ask(key, {7}, Outcome::Miss);
  ask(key, {70'000}, Outcome::Hit); // one row at most, as always

  // Other tables, for each of the plans.
  fill(19'000);
  ask(less, {10}, Outcome::Rebound);
  ask(less, {900}, Outcome::Rebound);
  ask(less, {10}, Outcome::Hit);
  fill(20'000, 500);
  ask(less, {510}, Outcome::Stale);
  ask(less, {1400}, Outcome::Other); // the one before was nearer to 510, as far as the old table could tell
  ask(less, {510}, Outcome::Hit);
  ask(less, {1400}, Outcome::Hit);
  cache.refresh(); // drops what does not work any more, but not the two plans that only read n
  check(cache.statistics().queries == 4, std::format("{} plans are left", cache.statistics().queries));
  checkThrows<sql::SqlError>([&] { const std::vector<Argument> none; cache.get(compiler, less, {.expected = &none}); }, "a value is missing");

  // There are not more and more of them.
  const std::string both = "select count(*) from t a, t b where a.k = b.k and a.v < $1 and b.v < $2";
  Outcome got = Outcome::Miss;
  for (int round = 0; round < 2; ++round)
    for (const int a : {501, 510, 550, 750, 1500})
      for (const int b : {501, 510, 550, 750, 1500}) {
        const std::vector<Argument> arguments{a, b};
        const auto code = cache.get(compiler, both, {.expected = &arguments}, &got);
        check(printResult(code->run(arguments)) == Lines{std::to_string((std::min(a, b) - 500) * 20)}, "the nearest plan is right as well");
      }
  check(got == Outcome::Hit && cache.statistics().queries == 4 + 16, std::format("{} plans", cache.statistics().queries));
}

/// Random tables in place of each other. What the cache gives always has to be what new code would.
void testRandomChanges() {
  Compiler compiler;
  Catalog catalog;
  QueryCache cache(catalog, {.queries = 12});
  std::mt19937_64 rng(1);
  const auto below = [&](uint64_t n) { return static_cast<int>(rng() % n); };
  const std::array<std::string_view, 3> words{"abc", "abd", "ab"};
  const auto change = [&](const std::string& table) {
    const int rows = std::array{0, 40, 300, 320, 3000}[static_cast<size_t>(below(5))], range = std::array{10, 12, 200}[static_cast<size_t>(below(3))], first = below(3) ? 0 : -5;
    const bool unique = below(3), nulls = below(3) == 0, swapped = below(3) == 0;
    const std::string_view names = words[static_cast<size_t>(below(8)) % 3];
    std::string definition = std::format("k{0} bigint not null{1}", table, unique ? " unique" : ""), text;
    const std::string value = std::format("n{0} bigint, s{0} varchar", table);
    definition = std::format("create table {} ({}, day{} date not null)", table, swapped ? value + ", " + definition : definition + ", " + value, table);
    for (int i = 0; i < rows; ++i) {
      const std::string k = std::to_string(unique ? i : i * 7 % 250), v = std::format("{},{}", nulls && i % 9 == 2 ? "" : std::to_string(first + i % range), nulls && i % 8 == 4 ? "" : std::string(1, names[static_cast<size_t>(i) % names.size()]));
      text += std::format("{},1995-{:02}-01\n", swapped ? v + "," + k : k + "," + v, 1 + i % 12);
    }
    catalog.add(tableOf(definition, text));
  };
  change("a"), change("b");
  const std::vector<std::pair<std::string, int>> queries{
      {"select ka, na from a where na < $1 and ka >= $2", 2},
      {"select sa, count(*), sum(na), min(daya) from a where ka <> $1 group by sa", 1},
      {"select ka, kb, sb from a, b where ka = kb and na <= $1 and nb > $2", 2},
      {"select kb, sum(na), nb from a, b where ka = kb and na < $1 group by kb, nb", 1},
      {"select ka, nb from a left join b on ka = kb and nb < $1", 1},
      {"select na, count(*) from a where ka in (select kb from b where nb = $1) group by na having count(*) > $2", 2},
      {"select ka from a where na = (select max(nb) from b where kb < $1)", 1},
      {"select count(distinct na), max(sa), avg(na) from a where extract(month from daya) = 3 or na = $1", 1},
      {"select sa, sb from a, b where na = nb and ka < $1 and kb < 5", 1},
      {"select case when sa = 'a' then 1 when sa = 'd' then 2 else 0 end as c, count(*) from a where na > $1 group by c", 1}};
  for (int step = 0; step < 1500; ++step) {
    if (below(3) == 0) change(below(2) ? "a" : "b");
    if (below(50) == 0) cache.refresh();
    const auto& [query, count] = queries[static_cast<size_t>(below(queries.size()))];
    std::vector<Argument> arguments;
    for (int i = 0; i < count; ++i) arguments.push_back(below(12) ? Argument(below(20) - 4) : Argument(nullptr));
    const std::string literal = withLiterals(query, arguments);
    try {
      const Lines want = sorted(printResult(sql::CompiledSql(compiler, catalog, literal).run()));
      const Lines got = sorted(printResult(cache.get(compiler, query, {.expected = below(2) ? &arguments : nullptr})->run(arguments)));
      check(got == want, std::format("step {}: {} gives {} rows and not {}", step, literal, got.size(), want.size()));
    } catch (const std::exception& e) {
      check(false, std::format("step {}: {} gives {}", step, literal, e.what()));
    }
  }
  const auto s = cache.statistics();
  check(s.hits > 200 && s.rebound > 30 && s.misses >= queries.size() && s.stale > 200 && s.others > 100 && s.hits + s.rebound + s.misses + s.stale + s.others == 1500, std::format("{} hits, {} rebound, {} misses, {} stale, {} others", s.hits, s.rebound, s.misses, s.stale, s.others));
}

/// Threads share the cache and run its code at once, while tables change and queries are dropped.
void testThreads() {
  constexpr int kThreads = 6, kRounds = 150, kRows = 2000;
  // In each version, all rows have a value that says which one it is.
  const auto tableFor = [](int version) {
    std::string rows;
    for (int i = 0; i < kRows; ++i) rows += std::format("{},{},{},{}\n", i, version, version % 3 ? "b" : "a", i / 100);
    return tableOf("create table t (k bigint not null unique, v bigint not null, s varchar not null, h bigint not null)", rows);
  };
  std::vector<std::shared_ptr<const Table>> versions;
  for (int i = 0; i < 8; ++i) versions.push_back(tableFor(i * i)); // which needs one or two bytes, and another range
  Catalog catalog;
  catalog.add(versions[0]);
  QueryCache cache(catalog, {.queries = 3});
  std::atomic<int> before = 0, after = 0; // versions: at most the first is there for sure, and at most the second could be
  std::atomic<bool> done = false;
  std::atomic<int> wrong = 0, ran = 0;
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t)
    threads.emplace_back([&, t] {
      Compiler compiler;
      std::mt19937_64 rng(static_cast<uint64_t>(t));
      for (int round = 0; round < kRounds || !done; ++round) {
        const int query = static_cast<int>(rng() % 5), most = static_cast<int>(rng() % kRows);
        const int first = before.load();
        const std::vector<Argument> arguments{Argument(most)};
        const auto code = cache.get(compiler, std::format("select min(v), max(v), count(*), min(s) from t where k < $1 and k <> {}", kRows + query), {.expected = rng() % 2 ? &arguments : nullptr});
        const int last = after.load();
        if (rng() % 8 == 0) cache.refresh();
        const Lines lines = printResult(code->run(arguments));
        bool ok = false;
        for (int v = first; v <= last; ++v) ok |= lines == Lines{most ? std::format("{0}|{0}|{1}|{2}", v % 8 * (v % 8), most, v % 8 * (v % 8) % 3 ? "b" : "a") : "NULL|NULL|0|NULL"};
        wrong += !ok, ++ran;
      }
    });
  for (int v = 1; v < 60; ++v) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    after = v;
    catalog.add(versions[static_cast<size_t>(v % 8)]);
    before = v;
  }
  done = true;
  for (std::thread& t : threads) t.join();
  const auto s = cache.statistics();
  check(wrong == 0 && ran >= kThreads * kRounds, std::format("{} of {} results are wrong", wrong.load(), ran.load()));
  check(s.evictions > 0 && s.stale > 0 && s.queries <= 3, std::format("{} evictions, {} stale, {} queries", s.evictions, s.stale, s.queries));

  // One piece of code with a state for each execution.
  Compiler compiler;
  catalog.add(tableFor(7));
  const sql::CompiledSql code(compiler, catalog, "select h, count(*), sum(k) from t where k >= $1 and k < $2 group by h");
  wrong = 0;
  threads.clear();
  for (int t = 0; t < kThreads; ++t)
    threads.emplace_back([&, t] {
      WorkerPool pool(2);
      for (int round = 0; round < 60; ++round) {
        const int from = (t * 311 + round * 97) % kRows, to = from + 50 * (t + 1);
        int64_t count = 0, sum = 0, wantCount = 0, wantSum = 0;
        const Result result = code.run({{Argument(from), Argument(to)}}, pool);
        for (const Batch& b : result.batches)
          for (uint64_t r = 0; r < b.rows(); ++r) count += static_cast<int64_t>(b.number(1, r)), sum += static_cast<int64_t>(b.number(2, r));
        for (int k = from; k < std::min(to, kRows); ++k) ++wantCount, wantSum += k;
        wrong += count != wantCount || sum != wantSum;
      }
    });
  for (std::thread& t : threads) t.join();
  check(wrong == 0, std::format("{} results at the same time are wrong", wrong.load()));
}
} // namespace

void testPrepared(WorkerPool& pool) {
  testParameters(pool);
  testParameterErrors();
  testReuse();
  testValues();
  testRandomChanges();
  testThreads();
}
