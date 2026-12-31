// umbrette command line: imports TPC-H columns, runs queries and measures them.
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <print>
#include <string_view>
#include <thread>
#include <vector>

#include "queries/q1.h"
#include "queries/q3.h"
#include "queries/q6.h"

#if defined(__APPLE__)
#include <pthread.h>
#include <time.h>
#endif

using namespace umb;

namespace {

uint64_t nowNs() {
#if defined(__APPLE__)
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// Asks macOS to keep this thread, and pools that it makes, on the performance cores.
void preferPerformanceCores() {
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

double percentile(std::vector<uint64_t>& v, double p) {
  std::ranges::sort(v);
  return static_cast<double>(v[static_cast<size_t>(p * static_cast<double>(v.size() - 1))]);
}

/// A table with a single row of the smallest values.
template <class Table>
TableView<Table> oneRow() {
  static auto row = std::apply([](const auto&... c) { return std::tuple<typename std::remove_cvref_t<decltype(c)>::Storage...>{}; },
                               Table::columns());
  typename TableView<Table>::Pointers pointers{};
  [&]<size_t... I>(std::index_sequence<I...>) {
    const auto fill = []<class L, class T>(const Column<Table, L, T>& c, T& value) {
      if constexpr (!std::same_as<T, ShortString>) value = c.min;
      return &value;
    };
    ((pointers[I] = fill(std::get<I>(Table::columns()), std::get<I>(row))), ...);
  }(std::make_index_sequence<columnCount<Table>>());
  return TableView<Table>::check(pointers, 1);
}

// What the commands need to know about a query.

template <class Tables, class Params, class Result>
struct Baseline {
  const char* name;
  Result (*run)(const Tables&, const Params&);
};

/// A query with one pipeline over lineitem. Its result is the pipeline's final state.
template <class P, class State, void (*kPlan)(Scan<Lineitem, State>, const P&)>
struct LineitemQuery {
  using Params = P;
  using Result = State;
  using Tables = TableView<Lineitem>;
  using Files = MappedTable<Lineitem>;
  using Compiled = Pipeline<Lineitem, State>;

  static Tables oneRowEach() { return oneRow<Lineitem>(); }
  static uint64_t lineitems(const Tables& t) { return t.rows(); }
  static Compiled compile(Compiler& compiler, const Tables& t, Strategy s, const Params& q) {
    return compiler.compile<Lineitem, State>(t.rows(), s, [&](auto scan) { kPlan(scan, q); });
  }
  static State execute(const Compiled& pipeline, const Tables& t, WorkerPool& pool) {
    State state;
    if (pipeline.run(t, state, pool) != Status::Ok) throw std::overflow_error("a sum exceeds 64 bits");
    return state;
  }
  template <class F>
  static void forEachPipeline(F&& f) {
    f.template operator()<Lineitem, State>([](auto scan) { kPlan(scan, {}); });
  }
};

struct Q6 : LineitemQuery<Q6Params, Q6State, planQ6> {
  static constexpr std::string_view kName = "q6";
  static constexpr auto kReference = q6Reference;
  static constexpr Baseline<Tables, Params, Result> kBaselines[] = {{"C++ -O2, short-circuit", q6ShortCircuit},
                                                                    {"C++ -O2, fastest scalar (baseline)", q6Baseline},
                                                                    {"C++ -O2, fastest NEON (baseline)", q6Neon}};
  static std::vector<std::string> print(const Result& r) { return {r.result() ? toString(*r.result()) : "NULL"}; }

  /// Every substitution parameter set of the TPC-H specification, plus one that matches nothing.
  static std::vector<Params> specParams() {
    std::vector<Params> all;
    for (int year = 1993; year <= 1997; ++year)
      for (uint64_t discount = 2; discount <= 9; ++discount)
        for (uint64_t quantity = 24; quantity <= 25; ++quantity)
          all.push_back({date(year, 1, 1), date(year + 1, 1, 1), {discount - 1}, {discount + 1}, {quantity}});
    all.push_back({date(2005, 1, 1), date(2006, 1, 1)});
    return all;
  }
  static std::string describe(const Params& q) { return std::format("{}|{}|{}", q.from.raw, q.discountLo.raw, q.quantity.raw); }
};

struct Q1 : LineitemQuery<Q1Params, Q1State, planQ1> {
  static constexpr std::string_view kName = "q1";
  static constexpr auto kReference = q1Reference;
  static constexpr Baseline<Tables, Params, Result> kBaselines[] = {{"C++ -O2, same algorithm (baseline)", q1Baseline}};
  static std::vector<std::string> print(const Result& r) { return resultQ1(r); }

  /// DELTA from 60 to 120 days, plus a date before all orders.
  static std::vector<Params> specParams() {
    std::vector<Params> all;
    for (uint64_t delta = 60; delta <= 120; ++delta) all.push_back({{date(1998, 12, 1).raw - delta}});
    all.push_back({{0}});
    return all;
  }
  static std::string describe(const Params& q) { return std::to_string(q.to.raw); }
};

struct Q3 {
  static constexpr std::string_view kName = "q3";
  using Params = Q3Params;
  using Result = Q3Result;
  using Tables = Q3Tables;
  using Compiled = Q3Query;
  struct Files {
    explicit Files(const std::filesystem::path& dir) : customer(dir), orders(dir), lineitem(dir) {}
    Tables view() const { return {customer.view(), orders.view(), lineitem.view()}; }
    MappedTable<Customer> customer;
    MappedTable<Orders> orders;
    MappedTable<Lineitem> lineitem;
  };
  static constexpr auto kReference = q3Reference;
  static constexpr Baseline<Tables, Params, Result> kBaselines[] = {{"C++ -O2, same algorithm (baseline)", q3Baseline}};

  static Tables oneRowEach() { return {oneRow<Customer>(), oneRow<Orders>(), oneRow<Lineitem>()}; }
  static uint64_t lineitems(const Tables& t) { return t.lineitem.rows(); }
  static Compiled compile(Compiler& compiler, const Tables& t, Strategy s, const Params& q) { return {compiler, t, s, q}; }
  static Result execute(const Compiled& query, const Tables& t, WorkerPool& pool) { return query.run(t, pool); }
  template <class F>
  static void forEachPipeline(F&& f) {
    f.template operator()<Customer, Q3State>([](auto scan) { planQ3Customer(scan, {}); });
    f.template operator()<Orders, Q3State>([](auto scan) { planQ3Orders(scan, {}); });
    f.template operator()<Lineitem, Q3State>([](auto scan) { planQ3Lineitem(scan, {}); });
  }
  static std::vector<std::string> print(const Result& r) {
    std::vector<std::string> lines;
    for (const Q3Row& row : r)
      lines.push_back(std::format("{}|{}|{}|{}", row.orderkey.raw, toString(row.revenue), toString(row.orderdate), row.shippriority.raw));
    return lines;
  }

  /// Every segment with every day of March 1995, plus a segment that does not exist.
  static std::vector<Params> specParams() {
    std::vector<Params> all;
    for (std::string_view segment : {"AUTOMOBILE", "BUILDING", "FURNITURE", "HOUSEHOLD", "MACHINERY"})
      for (unsigned day = 1; day <= 31; ++day) all.push_back({segment, date(1995, 3, day)});
    all.push_back({std::string_view("NONE"), date(1995, 3, 15)});
    return all;
  }
  static std::string describe(const Params& q) { return std::format("{}|{}", q.segment.view(), q.date.raw); }
};

/// Reads CSV lines, one value per schema column, from stdin into `<dir>/<table>/<column>.bin`.
template <class Table>
void importCsv(const std::filesystem::path& root) {
  const auto dir = root / Table::kName;
  std::filesystem::create_directories(dir);
  std::array<std::ofstream, columnCount<Table>> files;
  const auto path = [&](const auto& c, const char* suffix) { return dir / std::format("{}.bin{}", c.name, suffix); };
  forEachColumn<Table>([&](const auto& c) {
    files[c.index].exceptions(std::ios::failbit | std::ios::badbit);
    files[c.index].open(path(c, ".tmp"), std::ios::binary);
  });
  std::ios::sync_with_stdio(false);
  uint64_t rows = 0;
  for (std::string line; std::getline(std::cin, line); ++rows) {
    const char* p = line.data();
    const char* const end = p + line.size();
    forEachColumn<Table>([&]<class L, class T>(const Column<Table, L, T>& c) {
      T value{};
      const char* next;
      bool valid;
      if constexpr (std::same_as<T, ShortString>) {
        next = std::find(p, end, ',');
        value = std::string_view(p, next); // throws if it is too long
        valid = value.length > 0;
      } else {
        const auto parsed = std::from_chars(p, end, value);
        next = parsed.ptr;
        valid = parsed.ec == std::errc{} && value >= c.min && value <= c.max;
      }
      const bool last = c.index + 1 == columnCount<Table>;
      if (!valid || (last ? next != end : next == end || *next != ','))
        throw std::runtime_error(std::format("row {}: bad value for {} in '{}'", rows + 1, c.name, line));
      p = last ? next : next + 1;
      files[c.index].write(reinterpret_cast<const char*>(&value), sizeof value);
    });
  }
  if (!rows) throw std::runtime_error("no input rows");
  forEachColumn<Table>([&](const auto& c) {
    files[c.index].close();
    std::filesystem::rename(path(c, ".tmp"), path(c, ""));
  });
  std::println("imported {} rows into {}", rows, dir.string());
}

/// Prints the result for every parameter set of the specification, to compare with DuckDB. All
/// strategies, with one and with several workers, and the C++ reference have to agree.
template <class Q>
void sweep(const typename Q::Tables& tables) {
  const auto params = Q::specParams();
  std::vector<std::string> output(params.size());
  std::atomic<size_t> next = 0;
  WorkerPool pool; // whoever finds it busy works alone
  const auto work = [&] {
    Compiler compiler;
    for (size_t i; (i = next++) < params.size();) {
      const auto want = Q::kReference(tables, params[i]);
      for (Strategy s : kStrategies) {
        const auto compiled = Q::compile(compiler, tables, s, params[i]);
        for (WorkerPool* p : {&WorkerPool::serial(), &pool})
          if (Q::execute(compiled, tables, *p) != want)
            throw std::runtime_error(std::format("{}: strategy {} and the C++ reference disagree", Q::describe(params[i]), name(s)));
      }
      for (const std::string& line : Q::print(want)) output[i] += std::format("{}|{}\n", Q::describe(params[i]), line);
    }
  };
  std::array<std::future<void>, 4> workers;
  for (auto& w : workers) w = std::async(std::launch::async, work);
  for (auto& w : workers) w.get();
  for (const std::string& text : output) std::print("{}", text);
}

/// Prints the IR and the machine code of all pipelines as an assembler source file.
template <class Q>
void dump(Strategy strategy) {
  constexpr uint64_t kRows = 6'001'215;
  Compiler compiler;
  Q::forEachPipeline([&]<class Table, class State>(auto plan) {
    ir::Function fn(std::pmr::get_default_resource(), kRows);
    plan(Scan<Table, State>(&fn));
    std::string text = fn.dump();
    for (size_t at = 0; (at = text.find('\n', at)) != text.npos && ++at < text.size();) text.insert(at, "// ");
    std::print("// {}, pipeline over {}, strategy {}\n// {}", Q::kName, Table::kName, name(strategy), text);
    const auto pipeline = compiler.compile<Table, State>(kRows, strategy, plan);
    const auto code = compiler.lastCode();
    std::println("{}:", Table::kName);
    for (size_t i = 0; i < code.size(); ++i) {
      if (i && i == compiler.lastEntry()) std::println("{}_entry:", Table::kName);
      std::println(".long {:#010x}", code[i]);
    }
  });
}

/// First compilation of this process, from the plan to the end of a run over one row. Prints nanoseconds.
template <class Q>
void cold() {
  const auto tables = Q::oneRowEach();
  const uint64_t start = nowNs();
  Compiler compiler;
  Q::execute(Q::compile(compiler, tables, Strategy::VectorFilter, {}), tables, WorkerPool::serial());
  std::println("{}", nowNs() - start);
}

template <class Q>
void bench(const typename Q::Tables& tables, int repeats) {
  using Result = typename Q::Result;
  Compiler compiler;
  std::println("compile with a warm context, 10000 runs (us)   P50     P99");
  for (Strategy s : kStrategies) {
    std::vector<uint64_t> times;
    for (int i = 0; i < 10'000; ++i) {
      const uint64_t start = nowNs();
      const auto compiled = Q::compile(compiler, tables, s, {});
      times.push_back(nowNs() - start);
    }
    std::println("  {:42} {:5.2f}   {:5.2f}", name(s), percentile(times, .5) / 1e3, percentile(times, .99) / 1e3);
  }

  const Result expected = Q::kReference(tables, {});
  const auto rows = static_cast<double>(Q::lineitems(tables));
  std::println("\nexecute, {} lineitems, {} runs (ms)       min   median   ns/lineitem", Q::lineitems(tables), repeats);
  struct Variant {
    std::string name;
    std::function<Result()> run;
    std::vector<uint64_t> times = {};
  };
  std::vector<Variant> variants;
  for (const auto& b : Q::kBaselines) variants.emplace_back(b.name, [&] { return b.run(tables, {}); });
  std::vector<typename Q::Compiled> compiled;
  for (Strategy s : kStrategies) compiled.push_back(Q::compile(compiler, tables, s, {}));
  for (size_t i = 0; i < compiled.size(); ++i)
    variants.emplace_back(std::format("JIT {}", name(kStrategies[i])), [&, i] { return Q::execute(compiled[i], tables, WorkerPool::serial()); });
  for (int i = 0; i < repeats; ++i) { // take turns, so that other load on the machine hits all of them
    for (Variant& v : variants) {
      const uint64_t start = nowNs();
      const Result got = v.run();
      v.times.push_back(nowNs() - start);
      if (got != expected) throw std::runtime_error(std::format("{}: wrong result", v.name));
    }
  }
  for (Variant& v : variants) {
    const double median = percentile(v.times, .5), best = static_cast<double>(v.times.front());
    std::println("  {:36} {:7.2f}  {:7.2f}  {:7.2f}", v.name, best / 1e6, median / 1e6, best / rows);
  }
}

/// Times every strategy with 1, 2, 4, ... workers, up to one per core, and prints the median in ms.
template <class Q>
void scaling(const typename Q::Tables& tables, int repeats) {
  Compiler compiler;
  std::vector<typename Q::Compiled> compiled;
  for (Strategy s : kStrategies) compiled.push_back(Q::compile(compiler, tables, s, {}));
  const auto expected = Q::kReference(tables, {});
  const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
  std::println("median of {} runs (ms)\nworkers        A        B       B'        C", repeats);
  for (unsigned workers = 1;; workers = std::min(2 * workers, cores)) {
    WorkerPool pool(workers);
    std::array<std::vector<uint64_t>, kStrategies.size()> times;
    for (int i = 0; i < repeats; ++i) {
      for (size_t s = 0; s < compiled.size(); ++s) {
        const uint64_t start = nowNs();
        const auto got = Q::execute(compiled[s], tables, pool);
        times[s].push_back(nowNs() - start);
        if (got != expected) throw std::runtime_error(std::format("strategy {}: wrong result", name(kStrategies[s])));
      }
    }
    std::print("{:7}", workers);
    for (auto& t : times) std::print("  {:7.2f}", percentile(t, .5) / 1e6);
    std::println("");
    if (workers == cores) break;
  }
}

/// The date before which about `share` of the rows were shipped.
Date shipdateQuantile(const TableView<Lineitem>& table, double share) {
  std::vector<uint64_t> histogram(Lineitem::shipdate.max + 1u);
  const uint16_t* days = table.data(Lineitem::shipdate);
  for (uint64_t i = 0; i < table.rows(); ++i) ++histogram[days[i]];
  const auto target = static_cast<uint64_t>(share * static_cast<double>(table.rows()));
  uint64_t rows = 0, day = 0;
  while (day < histogram.size() && rows < target) rows += histogram[day++];
  return {day};
}

/// Times every strategy at rising selectivity and prints CSV with ns per row, best of `repeats`.
///   1 predicate:  only the date range restricts; the other two predicates always hold and fold away
///   3 predicates: each keeps about the cube root of the target, which is hardest to predict
void selectivity(const TableView<Lineitem>& table, int repeats) {
  Compiler compiler;
  std::println("predicates,selectivity,A,B,B',C");
  for (int predicates : {1, 3}) {
    for (double target : {.01, .02, .05, .1, .2, .3, .4, .5, .6, .7, .8, .9, .95, .98}) {
      Q6Params q{.from = {0}, .discountLo = {0}, .discountHi = {10}, .quantity = {51}};
      double date = target;
      if (predicates == 3) {
        if (target > .85) continue; // the discount alone removes one row in eleven
        const double each = std::cbrt(target);
        const auto discounts = static_cast<uint64_t>(std::clamp(std::lround(each * 11), 1l, 10l));
        const auto quantities = static_cast<uint64_t>(std::clamp(std::lround(each * 50), 1l, 49l));
        q.discountHi = {discounts - 1};
        q.quantity = {quantities + 1};
        date = std::min(.98, target / (static_cast<double>(discounts) / 11 * static_cast<double>(quantities) / 50));
      }
      q.to = shipdateQuantile(table, date);
      const Q6State want = q6Reference(table, q);
      std::vector<Pipeline<Lineitem, Q6State>> pipelines;
      for (Strategy s : kStrategies) pipelines.push_back(Q6::compile(compiler, table, s, q));
      std::vector<uint64_t> best(pipelines.size(), ~0ull);
      for (int i = 0; i < repeats; ++i) {
        for (size_t s = 0; s < pipelines.size(); ++s) {
          const uint64_t start = nowNs();
          const Q6State got = Q6::execute(pipelines[s], table, WorkerPool::serial());
          best[s] = std::min(best[s], nowNs() - start);
          if (got != want) throw std::runtime_error(std::format("strategy {}: wrong result", name(kStrategies[s])));
        }
      }
      std::print("{},{:.4f}", predicates, static_cast<double>(want.rows.raw) / static_cast<double>(table.rows()));
      for (uint64_t ns : best) std::print(",{:.3f}", static_cast<double>(ns) / static_cast<double>(table.rows()));
      std::println("");
    }
  }
}

int usage() {
  std::println(stderr, "usage: umbrette import <table> <dir>          read CSV from stdin (see scripts/gen_tpch.sh)\n"
                       "       umbrette run <query> <dir>             run q1, q3 or q6 with generated code\n"
                       "       umbrette sweep <query> <dir>           run it with every TPC-H parameter set\n"
                       "       umbrette bench <query> <dir> [runs]    measure compilation and execution\n"
                       "       umbrette scaling <query> <dir> [runs]  time it with more and more workers\n"
                       "       umbrette cold <query>                  time the first compilation of the process, in ns\n"
                       "       umbrette dump <query> [strategy 0-3]   print IR and machine code as assembler input\n"
                       "       umbrette selectivity <dir> [runs]      time Q6 from 1% to 98% matching rows");
  return 2;
}

template <class Q>
int command(std::string_view verb, const std::vector<std::string>& args) {
  const auto number = [&](size_t i, int otherwise) { return args.size() > i ? std::stoi(args[i]) : otherwise; };
  if (verb == "cold") return cold<Q>(), 0;
  if (verb == "dump") return dump<Q>(kStrategies.at(static_cast<size_t>(number(2, 0)))), 0;
  if (args.size() < 3) return usage();
  const typename Q::Files files(args[2]);
  const typename Q::Tables tables = files.view();
  if (verb == "sweep") return sweep<Q>(tables), 0;
  if (verb == "scaling") return scaling<Q>(tables, std::max(1, number(3, 31))), 0;
  if (verb == "bench") return bench<Q>(tables, std::max(1, number(3, 31))), 0;
  if (verb != "run") return usage();
  Compiler compiler;
  WorkerPool pool;
  for (const std::string& line : Q::print(Q::execute(Q::compile(compiler, tables, Strategy::VectorFilter, {}), tables, pool)))
    std::println("{}", line);
  return 0;
}

} // namespace

int main(int argc, char** argv) try {
  const std::vector<std::string> args(argv + 1, argv + argc);
  if (args.size() < 2) return usage();
  preferPerformanceCores();
  if (args[0] == "import" && args.size() == 3) {
    if (args[1] == Customer::kName) return importCsv<Customer>(args[2]), 0;
    if (args[1] == Orders::kName) return importCsv<Orders>(args[2]), 0;
    if (args[1] == Lineitem::kName) return importCsv<Lineitem>(args[2]), 0;
    return usage();
  }
  if (args[0] == "selectivity") {
    const MappedTable<Lineitem> table(args[1]);
    return selectivity(table.view(), args.size() > 2 ? std::max(1, std::stoi(args[2])) : 31), 0;
  }
  if (args[1] == Q1::kName) return command<Q1>(args[0], args);
  if (args[1] == Q3::kName) return command<Q3>(args[0], args);
  if (args[1] == Q6::kName) return command<Q6>(args[0], args);
  return usage();
} catch (const std::exception& e) {
  std::println(stderr, "umbrette: {}", e.what());
  return 1;
}
