// umbrette command line: imports TPC-H columns, runs Q6 and measures it.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <print>
#include <string_view>
#include <vector>

#include "queries/q1.h"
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

/// Asks macOS to keep this thread on the performance cores.
void preferPerformanceCores() {
#if defined(__APPLE__)
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}

double percentile(std::vector<uint64_t>& v, double p) {
  std::ranges::sort(v);
  return static_cast<double>(v[static_cast<size_t>(p * static_cast<double>(v.size() - 1))]);
}

/// Runs a pipeline from an empty state.
template <class State>
State execute(const Pipeline<Lineitem, State>& pipeline, const TableView<Lineitem>& table) {
  State state;
  if (pipeline.run(table, state) != Status::Ok) throw std::overflow_error("a sum exceeds 64 bits");
  return state;
}

// What the commands need to know about a query.

struct Q6 {
  static constexpr std::string_view kName = "q6";
  using Params = Q6Params;
  using State = Q6State;
  static void plan(Scan<Lineitem, State> scan, const Params& q) { planQ6(scan, q); }
  static State reference(const TableView<Lineitem>& t, const Params& q) { return q6Reference(t, q); }
  struct Baseline {
    const char* name;
    State (*run)(const TableView<Lineitem>&, const Params&);
  };
  static constexpr Baseline kBaselines[] = {{"C++ -O2, short-circuit", q6ShortCircuit},
                                            {"C++ -O2, fastest scalar (baseline)", q6Baseline},
                                            {"C++ -O2, fastest NEON (baseline)", q6Neon}};
  static uint64_t rows(const State& s) { return s.rows.raw; }
  static std::vector<std::string> result(const State& s) { return {s.result() ? toString(*s.result()) : "NULL"}; }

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

struct Q1 {
  static constexpr std::string_view kName = "q1";
  using Params = Q1Params;
  using State = Q1State;
  static void plan(Scan<Lineitem, State> scan, const Params& q) { planQ1(scan, q); }
  static State reference(const TableView<Lineitem>& t, const Params& q) { return q1Reference(t, q); }
  struct Baseline {
    const char* name;
    State (*run)(const TableView<Lineitem>&, const Params&);
  };
  static constexpr Baseline kBaselines[] = {{"C++ -O2, same algorithm (baseline)", q1Baseline}};
  static uint64_t rows(const State& s) {
    uint64_t n = 0;
    for (const Q1Group& g : s.groups) n += g.rows.raw;
    return n;
  }
  static std::vector<std::string> result(const State& s) { return resultQ1(s); }

  /// DELTA from 60 to 120 days, plus a date before all orders.
  static std::vector<Params> specParams() {
    std::vector<Params> all;
    for (uint64_t delta = 60; delta <= 120; ++delta) all.push_back({{date(1998, 12, 1).raw - delta}});
    all.push_back({{0}});
    return all;
  }
  static std::string describe(const Params& q) { return std::to_string(q.to.raw); }
};

template <class Q>
auto compile(Compiler& compiler, uint64_t maxRows, Strategy strategy, const typename Q::Params& params) {
  return compiler.compile<Lineitem, typename Q::State>(maxRows, strategy, [&](auto scan) { Q::plan(scan, params); });
}

/// Reads lines of comma-separated integers, one per schema column, from stdin into `<dir>/<column>.bin`.
template <class Table>
void importCsv(const std::filesystem::path& dir) {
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
      const auto [next, err] = std::from_chars(p, end, value);
      const bool last = c.index + 1 == columnCount<Table>;
      if (err != std::errc{} || value < c.min || value > c.max || (last ? next != end : next == end || *next != ','))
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

/// Prints the result for every parameter set of the specification, to compare with DuckDB.
template <class Q>
void sweep(const TableView<Lineitem>& table) {
  Compiler compiler;
  for (const auto& q : Q::specParams()) {
    const auto want = Q::reference(table, q);
    for (Strategy s : kStrategies)
      if (execute(compile<Q>(compiler, table.rows(), s, q), table) != want)
        throw std::runtime_error(std::format("strategy {} and the C++ reference disagree", name(s)));
    for (const std::string& line : Q::result(want)) std::println("{}|{}", Q::describe(q), line);
  }
}

/// Prints the IR and the machine code as an assembler source file.
template <class Q>
void dump(uint64_t maxRows, Strategy strategy) {
  ir::Function fn(std::pmr::get_default_resource(), maxRows);
  Q::plan(Scan<Lineitem, typename Q::State>(&fn), {});
  std::string text = fn.dump();
  for (size_t at = 0; (at = text.find('\n', at)) != text.npos && ++at < text.size();) text.insert(at, "// ");
  std::print("// {}, strategy {}\n// {}", Q::kName, name(strategy), text);
  Compiler compiler;
  const auto pipeline = compile<Q>(compiler, maxRows, strategy, {});
  const auto code = compiler.lastCode();
  for (size_t i = 0; i < code.size(); ++i) std::println("{}.long {:#010x}", i == compiler.lastEntry() ? "entry:\n" : "", code[i]);
}

/// First compilation of this process, from plan to the end of the first call. Prints nanoseconds.
template <class Q>
void cold() {
  const void* none[columnCount<Lineitem>]{};
  const Morsel empty{none, 0, 0};
  typename Q::State state;
  const uint64_t start = nowNs();
  Compiler compiler;
  const auto pipeline = compile<Q>(compiler, 6'001'215, Strategy::VectorFilter, {});
  pipeline.code().fn(&empty, &state);
  std::println("{}", nowNs() - start);
}

template <class Q>
void bench(const TableView<Lineitem>& table, int repeats) {
  using State = typename Q::State;
  Compiler compiler;
  std::println("compile with a warm context, 10000 runs (us)   P50     P99");
  for (Strategy s : kStrategies) {
    std::vector<uint64_t> times;
    for (int i = 0; i < 10'000; ++i) {
      const uint64_t start = nowNs();
      const auto pipeline = compile<Q>(compiler, table.rows(), s, {});
      times.push_back(nowNs() - start);
    }
    std::println("  {:42} {:5.2f}   {:5.2f}", name(s), percentile(times, .5) / 1e3, percentile(times, .99) / 1e3);
  }

  const State expected = Q::reference(table, {});
  std::println("\nexecute, {} rows, {:.2f}% match, {} runs (ms)   min   median   ns/row", table.rows(),
               100.0 * static_cast<double>(Q::rows(expected)) / static_cast<double>(table.rows()), repeats);
  struct Variant {
    std::string name;
    std::function<State()> run;
    std::vector<uint64_t> times = {};
  };
  std::vector<Variant> variants;
  for (const auto& b : Q::kBaselines) variants.emplace_back(b.name, [&] { return b.run(table, {}); });
  std::vector<Pipeline<Lineitem, State>> pipelines;
  for (Strategy s : kStrategies) pipelines.push_back(compile<Q>(compiler, table.rows(), s, {}));
  for (size_t i = 0; i < pipelines.size(); ++i)
    variants.emplace_back(std::format("JIT {}", name(kStrategies[i])), [&, i] { return execute(pipelines[i], table); });
  for (int i = 0; i < repeats; ++i) { // take turns, so that other load on the machine hits all of them
    for (Variant& v : variants) {
      const uint64_t start = nowNs();
      const State got = v.run();
      v.times.push_back(nowNs() - start);
      if (got != expected) throw std::runtime_error(std::format("{}: wrong result", v.name));
    }
  }
  for (Variant& v : variants) {
    const double median = percentile(v.times, .5), best = static_cast<double>(v.times.front());
    std::println("  {:36} {:7.2f}  {:7.2f}  {:7.2f}", v.name, best / 1e6, median / 1e6, best / static_cast<double>(table.rows()));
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
      for (Strategy s : kStrategies) pipelines.push_back(compile<Q6>(compiler, table.rows(), s, q));
      std::vector<uint64_t> best(pipelines.size(), ~0ull);
      for (int i = 0; i < repeats; ++i) {
        for (size_t s = 0; s < pipelines.size(); ++s) {
          const uint64_t start = nowNs();
          const Q6State got = execute(pipelines[s], table);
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
  std::println(stderr, "usage: umbrette import <dir>                  read integer CSV from stdin (see scripts/gen_tpch.sh)\n"
                       "       umbrette run <query> <dir>             run a query, q1 or q6, with generated code\n"
                       "       umbrette sweep <query> <dir>           run it with every TPC-H parameter set\n"
                       "       umbrette bench <query> <dir> [runs]    measure compilation and execution\n"
                       "       umbrette cold <query>                  time the first compilation of the process, in ns\n"
                       "       umbrette dump <query> [strategy 0-3]   print IR and machine code as assembler input\n"
                       "       umbrette selectivity <dir> [runs]      time Q6 from 1% to 98% matching rows");
  return 2;
}

template <class Q>
int command(std::string_view verb, const std::vector<std::string>& args) {
  const auto number = [&](size_t i, int otherwise) { return args.size() > i ? std::stoi(args[i]) : otherwise; };
  if (verb == "cold") return cold<Q>(), 0;
  if (verb == "dump") return dump<Q>(6'001'215, kStrategies.at(static_cast<size_t>(number(2, 0)))), 0;
  if (args.size() < 3) return usage();
  const MappedTable<Lineitem> table(args[2]);
  if (verb == "sweep") return sweep<Q>(table.view()), 0;
  if (verb == "bench") return bench<Q>(table.view(), std::max(1, number(3, 31))), 0;
  if (verb != "run") return usage();
  Compiler compiler;
  const auto state = execute(compile<Q>(compiler, table.view().rows(), Strategy::VectorFilter, {}), table.view());
  for (const std::string& line : Q::result(state)) std::println("{}", line);
  return 0;
}

} // namespace

int main(int argc, char** argv) try {
  const std::vector<std::string> args(argv + 1, argv + argc);
  if (args.size() < 2) return usage();
  preferPerformanceCores();
  if (args[0] == "import") return importCsv<Lineitem>(args[1]), 0;
  if (args[0] == "selectivity") {
    const MappedTable<Lineitem> table(args[1]);
    return selectivity(table.view(), args.size() > 2 ? std::max(1, std::stoi(args[2])) : 31), 0;
  }
  if (args[1] == Q6::kName) return command<Q6>(args[0], args);
  if (args[1] == Q1::kName) return command<Q1>(args[0], args);
  return usage();
} catch (const std::exception& e) {
  std::println(stderr, "umbrette: {}", e.what());
  return 1;
}
