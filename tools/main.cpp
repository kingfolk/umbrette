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

auto compileQ6(Compiler& compiler, uint64_t maxRows, Strategy strategy, const Q6Params& params) {
  return compiler.compile<Lineitem, Q6State>(maxRows, strategy, [&](auto scan) { planQ6(scan, params); });
}

std::string show(const Q6State& s) {
  const auto r = s.result();
  return r ? toString(*r) : "NULL";
}

Q6State runQ6(const Pipeline<Lineitem, Q6State>& pipeline, const TableView<Lineitem>& table) {
  Q6State state;
  if (pipeline.run(table, state) != Status::Ok) throw std::overflow_error("Q6 revenue exceeds 64 bits");
  return state;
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

/// Every substitution parameter set of the TPC-H specification, plus one that matches nothing.
std::vector<Q6Params> specParams() {
  std::vector<Q6Params> all;
  for (int year = 1993; year <= 1997; ++year)
    for (uint64_t discount = 2; discount <= 9; ++discount)
      for (uint64_t quantity = 24; quantity <= 25; ++quantity)
        all.push_back({date(year, 1, 1), date(year + 1, 1, 1), {discount - 1}, {discount + 1}, {quantity}});
  all.push_back({date(2005, 1, 1), date(2006, 1, 1)});
  return all;
}

/// Prints `from-day,discountLo,quantity,revenue,rows` for every parameter set, to compare with DuckDB.
void sweep(const TableView<Lineitem>& table) {
  Compiler compiler;
  for (const Q6Params& q : specParams()) {
    const Q6State want = q6Reference(table, q);
    for (Strategy s : kStrategies)
      if (runQ6(compileQ6(compiler, table.rows(), s, q), table) != want)
        throw std::runtime_error(std::format("strategy {} and the C++ reference disagree", name(s)));
    std::println("{},{},{},{},{}", q.from.raw, q.discountLo.raw, q.quantity.raw, show(want), want.rows.raw);
  }
}

/// Prints the IR and the machine code as an assembler source file.
void dump(uint64_t maxRows, Strategy strategy) {
  ir::Function fn(std::pmr::get_default_resource(), maxRows);
  planQ6(Scan<Lineitem, Q6State>(&fn), {});
  std::string text = fn.dump();
  for (size_t at = 0; (at = text.find('\n', at)) != text.npos && ++at < text.size();) text.insert(at, "// ");
  std::print("// Strategy {}\n// {}", name(strategy), text);
  Compiler compiler;
  const auto pipeline = compileQ6(compiler, maxRows, strategy, {});
  for (uint32_t word : compiler.lastCode()) std::println(".long {:#010x}", word);
}

/// First compilation of this process, from plan to the end of the first call. Prints nanoseconds.
void cold() {
  const void* none[columnCount<Lineitem>]{};
  const Morsel morsel{none, 0, 0};
  Q6State state;
  const uint64_t start = nowNs();
  Compiler compiler;
  const auto pipeline = compileQ6(compiler, 6'001'215, Strategy::ShortCircuit, {});
  pipeline.code().fn(&morsel, &state);
  std::println("{}", nowNs() - start);
}

void bench(const TableView<Lineitem>& table, int repeats) {
  Compiler compiler;
  const void* none[columnCount<Lineitem>]{};
  const Morsel empty{none, 0, 0};
  Q6State state;
  std::println("compile, warm context, 10000 runs (us)   plan to IR      IR to called code   total");
  std::println("                                          P50    P99      P50    P99       P50    P99");
  for (Strategy s : kStrategies) {
    std::vector<uint64_t> build, publish, total;
    for (int i = 0; i < 10'000; ++i) {
      uint64_t planned = 0;
      const uint64_t start = nowNs();
      const auto pipeline = compiler.compile<Lineitem, Q6State>(table.rows(), s, [&](auto scan) {
        planQ6(scan, {});
        planned = nowNs();
      });
      pipeline.code().fn(&empty, &state);
      const uint64_t end = nowNs();
      build.push_back(planned - start);
      publish.push_back(end - planned);
      total.push_back(end - start);
    }
    std::print("  {:36}", name(s));
    for (auto* v : {&build, &publish, &total}) std::print("  {:5.2f}  {:5.2f}   ", percentile(*v, .5) / 1e3, percentile(*v, .99) / 1e3);
    std::println("");
  }

  const Q6State expected = q6Reference(table, {});
  std::println("\nexecute, {} rows, {:.2f}% match, {} runs (ms)   min   median   ns/row", table.rows(),
               100.0 * static_cast<double>(expected.rows.raw) / static_cast<double>(table.rows()), repeats);
  struct Variant {
    std::string name;
    std::function<Q6State()> run;
    std::vector<uint64_t> times = {};
  };
  std::vector<Variant> variants{
      {"C++ -O2, short-circuit", [&] { return q6ShortCircuit(table, {}); }},
      {"C++ -O2, fastest scalar (baseline)", [&] { return q6Baseline(table, {}); }},
      {"C++ -O2, fastest NEON (baseline)", [&] { return q6Neon(table, {}); }},
  };
  std::vector<Pipeline<Lineitem, Q6State>> pipelines;
  for (Strategy s : kStrategies) pipelines.push_back(compileQ6(compiler, table.rows(), s, {}));
  for (size_t i = 0; i < pipelines.size(); ++i)
    variants.emplace_back(std::format("JIT {}", name(kStrategies[i])), [&, i] { return runQ6(pipelines[i], table); });
  for (int i = 0; i < repeats; ++i) { // take turns, so that other load on the machine hits all of them
    for (Variant& v : variants) {
      const uint64_t start = nowNs();
      const Q6State got = v.run();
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
      for (Strategy s : kStrategies) pipelines.push_back(compileQ6(compiler, table.rows(), s, q));
      std::vector<uint64_t> best(pipelines.size(), ~0ull);
      for (int i = 0; i < repeats; ++i) {
        for (size_t s = 0; s < pipelines.size(); ++s) {
          const uint64_t start = nowNs();
          const Q6State got = runQ6(pipelines[s], table);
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
  std::println(stderr, "usage: umbrette import <dir>          read integer CSV from stdin (see scripts/gen_tpch.sh)\n"
                       "       umbrette q6 <dir>              run Q6 with generated code\n"
                       "       umbrette sweep <dir>           run Q6 with every TPC-H parameter set\n"
                       "       umbrette bench <dir> [runs]    measure compilation and execution\n"
                       "       umbrette selectivity <dir> [runs]  time all strategies from 1% to 98% matching rows\n"
                       "       umbrette cold                  time the first compilation of the process, in ns\n"
                       "       umbrette dump [strategy 0-3]   print IR and machine code as assembler input");
  return 2;
}

} // namespace

int main(int argc, char** argv) try {
  const std::vector<std::string_view> args(argv + 1, argv + argc);
  if (args.empty()) return usage();
  preferPerformanceCores();
  if (args[0] == "cold") return cold(), 0;
  if (args[0] == "dump") return dump(6'001'215, kStrategies.at(args.size() > 1 ? std::strtoul(argv[2], nullptr, 10) : 0)), 0;
  if (args.size() < 2) return usage();
  if (args[0] == "import") return importCsv<Lineitem>(args[1]), 0;
  const MappedTable<Lineitem> table(args[1]);
  if (args[0] == "sweep") return sweep(table.view()), 0;
  const int runs = args.size() > 2 ? std::max(1, std::atoi(argv[3])) : 31;
  if (args[0] == "bench") return bench(table.view(), runs), 0;
  if (args[0] == "selectivity") return selectivity(table.view(), runs), 0;
  if (args[0] != "q6") return usage();
  Compiler compiler;
  std::println("{}", show(runQ6(compileQ6(compiler, table.view().rows(), Strategy::Branchless, {}), table.view())));
  return 0;
} catch (const std::exception& e) {
  std::println(stderr, "umbrette: {}", e.what());
  return 1;
}
